#include "zip_read.hpp"
#include "cpu_topology.hpp"
#include "decompress.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <exception>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <fcntl.h>
    #include <io.h>
#else
    #include <fcntl.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <unistd.h>
#endif

namespace pizi
{
namespace
{
constexpr uint32_t LOCAL_HEADER_SIGNATURE = 0x04034b50U;
constexpr uint32_t CENTRAL_HEADER_SIGNATURE = 0x02014b50U;
constexpr uint32_t EOCD_SIGNATURE = 0x06054b50U;
constexpr uint32_t ZIP64_EOCD_SIGNATURE = 0x06064b50U;
constexpr uint32_t ZIP64_LOCATOR_SIGNATURE = 0x07064b50U;
constexpr uint16_t FLAG_UTF8 = 0x0800;
constexpr uint64_t MAX_ENTRIES = 1000000;

void
validate_entry_name(const std::string& name)
{
    // NUL can never appear in a filesystem path and would truncate it.
    if (name.find('\0') != std::string::npos) {
        throw std::runtime_error("unsafe ZIP entry path (NUL byte)");
    }
}

#if defined(_WIN32)
// Windows paths are case-insensitive and may carry a trailing separator, so a
// component-wise case-sensitive comparison can accept a path that the
// filesystem resolves outside the root.  Compare the resolved prefix
// ordinally, ignoring case, and require a separator or the end afterwards.
bool
path_is_within(const fs::path& root, const fs::path& candidate)
{
    std::wstring base = root.wstring();
    while (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    const std::wstring path = candidate.wstring();
    if (path.size() < base.size()) {
        return false;
    }
    const int length = static_cast<int>(base.size());
    if (CompareStringOrdinal(base.c_str(), length, path.c_str(), length, TRUE)
        != CSTR_EQUAL) {
        return false;
    }
    return path.size() == base.size()
        || path[base.size()] == L'\\' || path[base.size()] == L'/';
}

// GetFinalPathNameByHandle() resolves every reparse point, so a handle opened
// through a symlinked directory reports the real target.  Returns an empty
// string when the platform cannot report it.
std::wstring
final_path_of_handle(HANDLE handle)
{
    DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0,
                                           FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (size == 0) {
        return {};
    }
    std::wstring buffer(size, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(
        handle, buffer.data(), size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= size) {
        return {};
    }
    buffer.resize(written);
    // Drop the \\?\ prefix; \\?\UNC\server\share becomes \\server\share.
    if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        buffer = L"\\\\" + buffer.substr(8);
    } else if (buffer.rfind(L"\\\\?\\", 0) == 0) {
        buffer.erase(0, 4);
    }
    return buffer;
}

// Reject a handle whose resolved target lies outside the extraction root.
// This closes the check-then-create race: the file is already open, so a
// symlink swapped in afterwards cannot redirect the writes that follow.
void
ensure_handle_within_root(HANDLE handle, const fs::path& root,
                          const std::string& name)
{
    const std::wstring resolved = final_path_of_handle(handle);
    if (!resolved.empty() && !path_is_within(root, fs::path(resolved))) {
        throw std::runtime_error("unsafe ZIP entry path: " + name);
    }
}

// Reject a path with an existing reparse point (symlink, junction, mount
// point) in any component.  GetFinalPathNameByHandle() is the stronger check,
// but not every platform resolves reparse points through it, so walk the
// components explicitly.  Components that do not exist yet cannot redirect
// anything and end the walk.
bool
has_reparse_component(const fs::path& root, const fs::path& relative)
{
    fs::path current = root;
    for (const auto& part : relative) {
        current /= part;
        const DWORD attributes = GetFileAttributesW(current.wstring().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            return false;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            return true;
        }
    }
    return false;
}

// Apply the archived modification time through the open handle, so a path
// swapped after the containment check cannot redirect it.
void
apply_metadata_handle(HANDLE handle, int64_t mtime)
{
    constexpr int64_t EPOCH_DIFFERENCE = 11644473600LL;
    if (handle == INVALID_HANDLE_VALUE || mtime <= 0
        || mtime > (std::numeric_limits<int64_t>::max() / 10000000LL) - EPOCH_DIFFERENCE) {
        return;
    }
    const uint64_t ticks =
        static_cast<uint64_t>(mtime + EPOCH_DIFFERENCE) * 10000000ULL;
    FILETIME time;
    time.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    time.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    (void)SetFileTime(handle, nullptr, nullptr, &time);
}
#endif

#if defined(_WIN32)
bool
is_reserved_windows_name(const std::string& component)
{
    std::string base = component.substr(0, component.find('.'));
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) {
        base.pop_back();
    }
    std::string upper;
    upper.reserve(base.size());
    for (char c : base) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") {
        return true;
    }
    return upper.size() == 4
        && (upper.compare(0, 3, "COM") == 0 || upper.compare(0, 3, "LPT") == 0)
        && upper[3] >= '1' && upper[3] <= '9';
}
#endif

struct EocdInfo
{
    uint64_t entries{ 0 };
    uint64_t centralSize{ 0 };
    uint64_t centralOffset{ 0 };
    uint64_t eocdOffset{ 0 };
    uint64_t centralEnd{ 0 };
};

void
read_at(FILE* file, uint64_t offset, void* buffer, size_t size)
{
    if (file_seek(file, offset) != 0) {
        throw std::runtime_error("cannot seek archive");
    }
    read_exact(file, buffer, size);
}

// Sequential reader over the central directory.  Reads large blocks instead of
// issuing one seek/read per entry, while still handling entries that straddle a
// block boundary.
class WindowReader
{
public:
    WindowReader(FILE* file, uint64_t start, uint64_t size) :
        m_file(file),
        m_start(start),
        m_size(size)
    {
    }

    const uint8_t*
    get(uint64_t relative, size_t needed)
    {
        if (needed > m_window.size()) {
            m_exact.resize(needed);
            read_at(m_file, m_start + relative, m_exact.data(), needed);
            return m_exact.data();
        }
        if (relative < m_windowStart
            || relative + needed > m_windowStart + m_windowBytes) {
            m_windowStart = relative;
            const uint64_t available = m_size - relative;
            m_windowBytes = static_cast<size_t>(
                std::min<uint64_t>(m_window.size(), available));
            read_at(m_file, m_start + relative, m_window.data(), m_windowBytes);
        }
        return m_window.data() + (relative - m_windowStart);
    }

private:
    FILE* m_file;
    uint64_t m_start;
    uint64_t m_size;
    std::vector<uint8_t> m_window = std::vector<uint8_t>(4U << 20);
    std::vector<uint8_t> m_exact;
    uint64_t m_windowStart{ 0 };
    size_t m_windowBytes{ 0 };
};

int64_t
read_mtime_extra(const uint8_t* extra, size_t size)
{
    size_t pos = 0;
    while (pos + 4 <= size) {
        const uint16_t id = load_u16(extra + pos);
        const uint16_t length = load_u16(extra + pos + 2);
        pos += 4;
        if (pos + length > size) {
            break;
        }
        if (id == 0x5455 && length >= 5 && (extra[pos] & 1) != 0) {
            return static_cast<int64_t>(load_u32(extra + pos + 1));
        }
        pos += length;
    }
    return 0;
}

std::string
unicode_path_extra(const uint8_t* extra, size_t size, const std::string& original)
{
    size_t pos = 0;
    while (pos + 4 <= size) {
        const uint16_t id = load_u16(extra + pos);
        const uint16_t length = load_u16(extra + pos + 2);
        pos += 4;
        if (pos + length > size) {
            break;
        }
        if (id == 0x7075 && length >= 5 && extra[pos] == 1) {
            const uint32_t expected = load_u32(extra + pos + 1);
            const uint32_t actual = crc32_update(0, original.data(), original.size());
            if (expected == actual) {
                return std::string(reinterpret_cast<const char*>(extra + pos + 5),
                                   length - 5);
            }
        }
        pos += length;
    }
    return {};
}

int64_t
dos_to_unix(uint16_t dosDate, uint16_t dosTime)
{
    // mktime is expensive and timestamps often repeat within an archive, so
    // memoize the conversion.  The cache is bounded to keep memory predictable.
    static std::unordered_map<uint32_t, int64_t> cache;
    static std::mutex cacheMutex;
    std::lock_guard<std::mutex> cacheLock(cacheMutex);
    cache.reserve(256);
    const uint32_t key = (static_cast<uint32_t>(dosDate) << 16) | dosTime;
    const auto cached = cache.find(key);
    if (cached != cache.end()) {
        return cached->second;
    }

    std::tm tm{};
    tm.tm_year = ((dosDate >> 9) & 0x7F) + 80;
    tm.tm_mon = ((dosDate >> 5) & 0x0F) - 1;
    tm.tm_mday = dosDate & 0x1F;
    tm.tm_hour = (dosTime >> 11) & 0x1F;
    tm.tm_min = (dosTime >> 5) & 0x3F;
    tm.tm_sec = (dosTime & 0x1F) * 2;
    if (tm.tm_mon < 0) {
        tm.tm_mon = 0;
    }
    if (tm.tm_mday < 1) {
        tm.tm_mday = 1;
    }
    tm.tm_isdst = -1;
    const std::time_t value = std::mktime(&tm);
    const int64_t result = value == static_cast<std::time_t>(-1)
        ? 0
        : static_cast<int64_t>(value);
    if (cache.size() < 65536) {
        cache.emplace(key, result);
    }
    return result;
}

EocdInfo
find_eocd(FILE* file, uint64_t fileSize)
{
    if (fileSize < 22) {
        throw std::runtime_error("not a ZIP archive (too small)");
    }
    const size_t tailSize = static_cast<size_t>(std::min<uint64_t>(fileSize, 22 + 0xFFFF));
    std::vector<uint8_t> tail(tailSize);
    read_at(file, fileSize - tailSize, tail.data(), tail.size());

    size_t position = std::numeric_limits<size_t>::max();
    for (size_t i = tail.size() - 22 + 1; i-- > 0;) {
        if (load_u32(tail.data() + i) == EOCD_SIGNATURE) {
            const uint16_t commentLength = load_u16(tail.data() + i + 20);
            if (i + 22 + commentLength == tail.size()) {
                position = i;
                break;
            }
        }
    }
    if (position == std::numeric_limits<size_t>::max()) {
        throw std::runtime_error("not a ZIP archive (end record not found)");
    }

    const uint64_t eocdOffset = fileSize - tailSize + position;
    const uint8_t* eocd = tail.data() + position;
    EocdInfo info;
    info.eocdOffset = eocdOffset;
    info.entries = load_u16(eocd + 10);
    info.centralSize = load_u32(eocd + 12);
    info.centralOffset = load_u32(eocd + 16);
    info.centralEnd = eocdOffset;

    const bool needZip64 = (info.entries == 0xFFFF)
        || (info.centralSize == 0xFFFFFFFFULL)
        || (info.centralOffset == 0xFFFFFFFFULL);
    if (!needZip64) {
        return info;
    }

    if (eocdOffset < 20) {
        throw std::runtime_error("invalid ZIP64 archive (missing locator)");
    }
    uint8_t locator[20];
    read_at(file, eocdOffset - 20, locator, sizeof(locator));
    if (load_u32(locator) != ZIP64_LOCATOR_SIGNATURE) {
        if ((info.centralSize == 0xFFFFFFFFULL)
            || (info.centralOffset == 0xFFFFFFFFULL)) {
            throw std::runtime_error("invalid ZIP64 archive (bad locator)");
        }
        // Exactly 65535 entries without a ZIP64 record is valid.
        return info;
    }
    const uint64_t zip64Offset = load_u64(locator + 8);
    if (zip64Offset > fileSize || (fileSize - zip64Offset) < 56) {
        throw std::runtime_error("invalid ZIP64 archive (end record out of range)");
    }
    uint8_t record[56];
    read_at(file, zip64Offset, record, sizeof(record));
    if (load_u32(record) != ZIP64_EOCD_SIGNATURE) {
        throw std::runtime_error("invalid ZIP64 archive (bad end record)");
    }
    if (load_u64(record + 4) < 44) {
        throw std::runtime_error("invalid ZIP64 archive (short end record)");
    }
    info.entries = load_u64(record + 32);
    info.centralSize = load_u64(record + 40);
    info.centralOffset = load_u64(record + 48);
    info.centralEnd = zip64Offset;
    return info;
}

int
open_null_fd()
{
#if defined(_WIN32)
    return _open("NUL", _O_WRONLY | _O_BINARY);
#else
    return ::open("/dev/null", O_WRONLY);
#endif
}

void
close_fd(int fd)
{
    if (fd < 0) {
        return;
    }
#if defined(_WIN32)
    _close(fd);
#else
    ::close(fd);
#endif
}

#if !defined(_WIN32)
// Race-safe extraction helpers.  Paths are walked component by component with
// openat(O_NOFOLLOW), so a symlink swapped in by another process can never
// redirect a write outside the destination directory.
class ScopedFd
{
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : m_fd(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept
    {
        if (this != &other) {
            reset();
            m_fd = other.m_fd;
            other.m_fd = -1;
        }
        return *this;
    }
    int get() const noexcept { return m_fd; }
    bool valid() const noexcept { return m_fd >= 0; }
    int release() noexcept
    {
        const int fd = m_fd;
        m_fd = -1;
        return fd;
    }
    void reset(int fd = -1) noexcept
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
        m_fd = fd;
    }

private:
    int m_fd{ -1 };
};

std::vector<std::string>
split_components(const std::string& clean)
{
    std::vector<std::string> components;
    size_t start = 0;
    while (start <= clean.size()) {
        const size_t end = clean.find('/', start);
        if (end == std::string::npos) {
            if (start < clean.size()) {
                components.push_back(clean.substr(start));
            }
            break;
        }
        if (end > start) {
            components.push_back(clean.substr(start, end - start));
        }
        start = end + 1;
    }
    return components;
}

[[noreturn]] void
throw_path_error(const std::string& what, const std::string& path)
{
    throw std::runtime_error(what + " '" + path + "': " + std::strerror(errno));
}

// Open `clean` relative to `rootFd`, optionally creating missing components.
// Every component is opened with O_NOFOLLOW and must be a directory.
int
open_or_create_directory(int rootFd, const std::string& clean, bool create)
{
    const int dupFd = ::fcntl(rootFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        throw std::runtime_error("cannot duplicate extraction directory handle");
    }
    ScopedFd current(dupFd);
    for (const auto& component : split_components(clean)) {
        int next = ::openat(current.get(), component.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if ((next < 0) && (errno == ENOENT) && create) {
            if ((::mkdirat(current.get(), component.c_str(), 0777) != 0)
                && (errno != EEXIST)) {
                throw_path_error("cannot create directory", component);
            }
            next = ::openat(current.get(), component.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (next < 0) {
            throw_path_error("unsafe or missing directory component", component);
        }
        current.reset(next);
    }
    return current.release();
}

void
apply_metadata_fd(int fd, uint32_t mode, int64_t mtime)
{
    if ((mode & 0777U) != 0) {
        (void)::fchmod(fd, static_cast<mode_t>(mode & 0777U));
    }
    if (mtime > 0) {
        struct timespec times[2];
        times[0].tv_sec = 0;
        times[0].tv_nsec = UTIME_OMIT;
        times[1].tv_sec = static_cast<time_t>(mtime);
        times[1].tv_nsec = 0;
        (void)::futimens(fd, times);
    }
}

// Create an exclusive temporary file inside `dirFd`.  O_EXCL guarantees that an
// existing file or symlink is never followed.
ScopedFd
create_temp_at(int dirFd, const std::string& base, std::string& tempName)
{
    static thread_local std::mt19937_64 generator = [] {
        std::random_device device;
        return std::mt19937_64(device());
    }();
    for (int attempt = 0; attempt < 64; ++attempt) {
        char suffix[24];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%016llx",
                      static_cast<unsigned long long>(generator()));
        std::string candidate = base + suffix;
        const int fd = ::openat(dirFd, candidate.c_str(),
                                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                0600);
        if (fd >= 0) {
            tempName = std::move(candidate);
            return ScopedFd(fd);
        }
        if (errno != EEXIST) {
            throw_path_error("cannot create temporary file", candidate);
        }
    }
    throw std::runtime_error("cannot create a temporary file for '" + base + "'");
}
#endif

void
copy_stored(FILE* archive, const ZipEntry& entry, FILE* output, bool testOnly)
{
    if (entry.compressedSize != entry.uncompressedSize) {
        throw std::runtime_error("stored entry size mismatch: " + entry.name);
    }
    if (file_seek(archive, entry.dataOffset) != 0) {
        throw std::runtime_error("cannot seek archive");
    }
    std::vector<uint8_t> buffer(1U << 20);
    uint64_t remaining = entry.compressedSize;
    uint32_t crc = 0;
    while (remaining > 0) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, buffer.size()));
        read_exact(archive, buffer.data(), n);
        crc = crc32_update(crc, buffer.data(), n);
        if (!testOnly) {
            write_all(output, buffer.data(), n);
        }
        remaining -= n;
    }
    if (crc != entry.crc) {
        throw std::runtime_error("CRC32 mismatch: " + entry.name);
    }
}

void
decode_entry(const ZipEntry& entry,
             const fs::path& archivePath,
             FILE* archive,
             FILE* output,
             bool testOnly,
             const ReadOptions& options)
{
    if (entry.method == 0) {
        copy_stored(archive, entry, output, testOnly);
        return;
    }
    if (entry.method != 8) {
        throw std::runtime_error("unsupported compression method "
                                 + std::to_string(entry.method) + ": " + entry.name);
    }
    if ((entry.flags & 0x0041U) != 0) {
        throw std::runtime_error("encrypted ZIP entries are not supported: " + entry.name);
    }

    DeflateStream stream;
    stream.archivePath = archivePath;
    stream.dataOffset = entry.dataOffset;
    stream.compressedSize = entry.compressedSize;
    stream.uncompressedSize = entry.uncompressedSize;
    stream.crc = entry.crc;
    stream.name = entry.name;
    stream.independent = entry.independent;
    stream.chunkSize = entry.chunkSize;
    stream.chunkOffsets = entry.chunkOffsets;

    // `-p 0` uses every available logical CPU, for every command.
    const size_t decodeThreads = options.threads;

    const bool largeEntry = entry.compressedSize >= (4U << 20)
        && entry.uncompressedSize >= (4U << 20);
    // The bounded pipeline beats every serial engine even with a single
    // worker, and unlike the one-shot decoder it never buffers the whole
    // entry, so it is used at any thread count.
    const bool pipeline = largeEntry && entry.independent;
    const bool rapidgzip = largeEntry && (decodeThreads >= 4);

    // rapidgzip holds roughly one chunk buffer per decoder worker.  Bound that
    // working set so a large -b or -p cannot balloon memory, independently of
    // what the archive claims.
    constexpr size_t RAPIDGZIP_MEMORY_BUDGET = 256U << 20;
    constexpr size_t RAPIDGZIP_MIN_CHUNK = 64U << 10;
    size_t rapidChunkSize = options.chunkSize;
    if (options.threads > 0) {
        const size_t perThread = RAPIDGZIP_MEMORY_BUDGET / options.threads;
        if (perThread < rapidChunkSize) {
            rapidChunkSize = std::max(RAPIDGZIP_MIN_CHUNK, perThread);
        }
    }

    bool decoded = false;
    if (pipeline) {
        decoded = decompress_independent(stream, output, testOnly, decodeThreads);
    }
    if (!decoded) {
        if (rapidgzip) {
            if (testOnly) {
                const int nullFd = open_null_fd();
                if (nullFd < 0) {
                    throw std::runtime_error("cannot open null device");
                }
                try {
                    decompress_rapidgzip(stream, nullFd, options.threads, rapidChunkSize);
                } catch (...) {
                    close_fd(nullFd);
                    throw;
                }
                close_fd(nullFd);
            } else {
                std::fflush(output);
                const int fd = output ? fileno(output) : -1;
                if (fd < 0) {
                    throw std::runtime_error("cannot obtain output descriptor");
                }
                decompress_rapidgzip(stream, fd, options.threads, rapidChunkSize);
            }
        } else if (!decompress_libdeflate(archive, stream, output, testOnly)) {
            decompress_zlib(archive, stream, output, testOnly);
        }
    }
}

}  // namespace

std::string
sanitize_entry_name(const std::string& name, bool& isDirectory)
{
    std::string normalized;
    normalized.reserve(name.size());
    for (char c : name) {
        if (c == '\0') {
            throw std::runtime_error("unsafe ZIP entry path (NUL byte)");
        }
        normalized.push_back(c == '\\' ? '/' : c);
    }
    isDirectory = !normalized.empty() && normalized.back() == '/';
    if (normalized.empty() || normalized[0] == '/') {
        throw std::runtime_error("unsafe ZIP entry path: " + name);
    }
    if (normalized.size() >= 2 && normalized[1] == ':') {
        throw std::runtime_error("unsafe ZIP entry path: " + name);
    }

    std::string result;
    size_t start = 0;
    while (start <= normalized.size()) {
        const size_t end = normalized.find('/', start);
        const std::string component = normalized.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!component.empty() && component != ".") {
            if (component == "..") {
                throw std::runtime_error("unsafe ZIP entry path: " + name);
            }
#if defined(_WIN32)
            if (component.find(':') != std::string::npos
                || component.back() == ' ' || component.back() == '.'
                || is_reserved_windows_name(component)) {
                throw std::runtime_error("unsafe ZIP entry path: " + name);
            }
            for (char c : component) {
                if (static_cast<unsigned char>(c) < 0x20) {
                    throw std::runtime_error("unsafe ZIP entry path: " + name);
                }
            }
#endif
            if (!result.empty()) {
                result.push_back('/');
            }
            result += component;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    if (result.empty()) {
        throw std::runtime_error("empty ZIP entry path: " + name);
    }
    return result;
}

ZipReader::ZipReader(const fs::path& path) :
    m_path(path)
{
    FILE* file = open_file(path, "rb");
    try {
        const uint64_t size = file_size(file);
        m_fileSize = size;
        const EocdInfo eocd = find_eocd(file, size);

        if (eocd.entries == 0 && eocd.centralSize == 0) {
            m_baseOffset = 0;
            std::fclose(file);
            return;
        }

        uint64_t baseOffset = 0;
        bool valid = false;
        uint64_t centralEnd = 0;
        if (!add_overflow_u64(eocd.centralOffset, eocd.centralSize, centralEnd)
            && centralEnd <= size) {
            uint8_t signature[4];
            read_at(file, eocd.centralOffset, signature, sizeof(signature));
            if (load_u32(signature) == CENTRAL_HEADER_SIGNATURE) {
                baseOffset = 0;
                valid = true;
            }
        }
        if (!valid && eocd.centralEnd >= eocd.centralSize) {
            const uint64_t actual = eocd.centralEnd - eocd.centralSize;
            if (actual >= eocd.centralOffset && actual <= size) {
                uint8_t signature[4];
                read_at(file, actual, signature, sizeof(signature));
                if (load_u32(signature) == CENTRAL_HEADER_SIGNATURE) {
                    baseOffset = actual - eocd.centralOffset;
                    valid = true;
                }
            }
        }
        if (!valid) {
            throw std::runtime_error("invalid ZIP central directory");
        }

        uint64_t centralOffset = 0;
        if (add_overflow_u64(eocd.centralOffset, baseOffset, centralOffset)
            || centralOffset > size
            || eocd.centralSize > (size - centralOffset)) {
            throw std::runtime_error("invalid ZIP central directory");
        }
        if (add_overflow_u64(centralOffset, eocd.centralSize, centralEnd)
            || centralEnd > eocd.centralEnd) {
            throw std::runtime_error("invalid ZIP central directory (overlaps end record)");
        }

        m_baseOffset = baseOffset;
        parse_central_directory(file, centralOffset, eocd.centralSize, eocd.entries);
        std::fclose(file);
    } catch (...) {
        std::fclose(file);
        throw;
    }
}

void
ZipReader::parse_central_directory(FILE* file,
                                   uint64_t offset,
                                   uint64_t size,
                                   uint64_t count)
{
    if (size > m_fileSize) {
        throw std::runtime_error("central directory is out of range");
    }

    constexpr uint64_t MAX_METADATA_BYTES = 256ULL << 20;
    uint64_t metadataBytes = 0;
    uint64_t pos = 0;
    WindowReader reader(file, offset, size);
    while ((size - pos) >= 46 && m_entries.size() < count) {
        if (m_entries.size() >= MAX_ENTRIES) {
            throw std::runtime_error("ZIP archive has too many entries");
        }
        const uint8_t* p = reader.get(pos, 46);
        if (load_u32(p) != CENTRAL_HEADER_SIGNATURE) {
            break;
        }
        const uint16_t versionNeeded = load_u16(p + 6);
        const uint16_t flags = load_u16(p + 8);
        const uint16_t method = load_u16(p + 10);
        const uint16_t dosTime = load_u16(p + 12);
        const uint16_t dosDate = load_u16(p + 14);
        const uint32_t crc = load_u32(p + 16);
        uint64_t compressedSize = load_u32(p + 20);
        uint64_t uncompressedSize = load_u32(p + 24);
        const uint16_t nameLength = load_u16(p + 28);
        const uint16_t extraLength = load_u16(p + 30);
        const uint16_t commentLength = load_u16(p + 32);
        const uint32_t external = load_u32(p + 38);
        uint64_t localOffset = load_u32(p + 42);
        const uint64_t entrySize = 46ULL + nameLength + extraLength + commentLength;
        if (entrySize > (size - pos)) {
            throw std::runtime_error("truncated central directory");
        }
        const size_t variableSize = static_cast<size_t>(entrySize - 46);
        const uint8_t* variable = variableSize == 0
            ? nullptr
            : reader.get(pos + 46, variableSize);
        const std::string name = nameLength == 0
            ? std::string()
            : std::string(reinterpret_cast<const char*>(variable), nameLength);
        validate_entry_name(name);
        const uint8_t* extra = variable == nullptr ? nullptr : variable + nameLength;
        const size_t extraSize = extraLength;

        bool entryFlagsIndependent = false;
        uint64_t entryChunkSize = 0;
        std::vector<uint64_t> chunkOffsets;
        size_t extraPos = 0;
        while (extraPos + 4 <= extraSize) {
            const uint16_t id = load_u16(extra + extraPos);
            const uint16_t length = load_u16(extra + extraPos + 2);
            extraPos += 4;
            if (extraPos + length > extraSize) {
                throw std::runtime_error("invalid ZIP extra field");
            }
            if (id == 0x707A && length >= 10 && extra[extraPos] == 1) {
                const uint8_t chunkFlags = extra[extraPos + 1];
                entryFlagsIndependent = (chunkFlags & 0x01) != 0;
                entryChunkSize = load_u32(extra + extraPos + 2);
                const bool wide = (chunkFlags & 0x02) != 0;
                const uint32_t count = load_u32(extra + extraPos + 6);
                const size_t width = wide ? 8 : 4;
                if ((length >= 10)
                    && (static_cast<size_t>(count) <= (static_cast<size_t>(length) - 10) / width)) {
                    chunkOffsets.clear();
                    chunkOffsets.reserve(count);
                    const uint8_t* q = extra + extraPos + 10;
                    for (uint32_t i = 0; i < count; ++i) {
                        chunkOffsets.push_back(wide ? load_u64(q) : load_u32(q));
                        q += width;
                    }
                }
            }
            if (id == 0x0001) {
                size_t fieldPos = 0;
                if (uncompressedSize == 0xFFFFFFFFULL && fieldPos + 8 <= length) {
                    uncompressedSize = load_u64(extra + extraPos + fieldPos);
                    fieldPos += 8;
                }
                if (compressedSize == 0xFFFFFFFFULL && fieldPos + 8 <= length) {
                    compressedSize = load_u64(extra + extraPos + fieldPos);
                    fieldPos += 8;
                }
                if (localOffset == 0xFFFFFFFFULL && fieldPos + 8 <= length) {
                    localOffset = load_u64(extra + extraPos + fieldPos);
                    fieldPos += 8;
                }
            }
            extraPos += length;
        }

        if (name.empty()) {
            throw std::runtime_error("empty ZIP entry name");
        }
        if ((uncompressedSize == 0xFFFFFFFFULL)
            || (compressedSize == 0xFFFFFFFFULL)
            || (localOffset == 0xFFFFFFFFULL)) {
            throw std::runtime_error("missing ZIP64 extra field: " + name);
        }
        if (entryFlagsIndependent) {
            bool valid = !chunkOffsets.empty() && (entryChunkSize != 0);
            uint64_t previous = 0;
            for (size_t i = 0; valid && i < chunkOffsets.size(); ++i) {
                const uint64_t value = chunkOffsets[i];
                if ((value <= previous) || (value >= compressedSize)) {
                    valid = false;
                }
                previous = value;
            }
            if (!valid) {
                entryFlagsIndependent = false;
                chunkOffsets.clear();
            }
        }

        ZipEntry entry;
        entry.name = name;
        if ((flags & FLAG_UTF8) == 0) {
            const std::string unicode = unicode_path_extra(extra, extraSize, name);
            if (!unicode.empty()) {
                validate_entry_name(unicode);
                entry.name = unicode;
            }
        }
        entry.versionNeeded = versionNeeded;
        entry.flags = flags;
        entry.method = method;
        entry.dosTime = dosTime;
        entry.dosDate = dosDate;
        entry.crc = crc;
        entry.compressedSize = compressedSize;
        entry.uncompressedSize = uncompressedSize;
        entry.localHeaderOffset = localOffset;
        entry.externalAttributes = external;
        entry.mtime = read_mtime_extra(extra, extraSize);
        if (entry.mtime == 0) {
            entry.mtime = dos_to_unix(dosDate, dosTime);
        }
        entry.independent = entryFlagsIndependent;
        entry.chunkSize = entryChunkSize;
        entry.chunkOffsets = std::move(chunkOffsets);
        entry.isDirectory = (!entry.name.empty() && entry.name.back() == '/')
            || ((external & 0x10U) != 0)
            || (method == 0 && compressedSize == 0 && uncompressedSize == 0
                && !entry.name.empty() && entry.name.back() == '/');

        const uint64_t entryMetadata = static_cast<uint64_t>(entry.name.size())
            + static_cast<uint64_t>(entry.chunkOffsets.size()) * sizeof(uint64_t);
        if (entryMetadata > MAX_METADATA_BYTES - metadataBytes) {
            throw std::runtime_error("ZIP metadata is too large");
        }
        metadataBytes += entryMetadata;

        uint64_t localHeaderOffset = 0;
        if (add_overflow_u64(entry.localHeaderOffset, m_baseOffset, localHeaderOffset)
            || localHeaderOffset >= offset) {
            throw std::runtime_error("invalid local header offset: " + entry.name);
        }
        if (!entry.isDirectory) {
            parse_local_header(file, entry);
            uint64_t dataEnd = 0;
            if (add_overflow_u64(entry.dataOffset, entry.compressedSize, dataEnd)
                || dataEnd > offset) {
                throw std::runtime_error("entry data overlaps central directory: "
                                         + entry.name);
            }
        }
        m_entries.push_back(entry);
        pos += entrySize;
    }

    if (m_entries.size() != count && count != 0xFFFF) {
        // Some archives have an incorrect count; accept if we parsed at least
        // one entry and the directory ended cleanly.
        if (m_entries.empty() && count != 0) {
            throw std::runtime_error("no ZIP entries found");
        }
    }
}

void
ZipReader::parse_local_header(FILE* file, ZipEntry& entry)
{
    uint64_t headerOffset = 0;
    if (add_overflow_u64(entry.localHeaderOffset, m_baseOffset, headerOffset)
        || headerOffset > m_fileSize || (m_fileSize - headerOffset) < 30) {
        throw std::runtime_error("invalid local header offset: " + entry.name);
    }
    uint8_t header[30];
    read_at(file, headerOffset, header, sizeof(header));
    if (load_u32(header) != LOCAL_HEADER_SIGNATURE) {
        throw std::runtime_error("invalid local header: " + entry.name);
    }
    const uint16_t nameLength = load_u16(header + 26);
    const uint16_t extraLength = load_u16(header + 28);
    uint64_t dataOffset = 0;
    if (add_overflow_u64(headerOffset, 30, dataOffset)
        || add_overflow_u64(dataOffset, nameLength, dataOffset)
        || add_overflow_u64(dataOffset, extraLength, dataOffset)
        || dataOffset > m_fileSize
        || entry.compressedSize > (m_fileSize - dataOffset)) {
        throw std::runtime_error("invalid local header: " + entry.name);
    }
    entry.dataOffset = dataOffset;
}

void
ZipReader::validate_entry_layout() const
{
    struct Span
    {
        uint64_t begin{ 0 };
        uint64_t end{ 0 };
        const std::string* name{ nullptr };
    };

    std::vector<Span> spans;
    spans.reserve(m_entries.size());
    for (const auto& entry : m_entries) {
        // Directories carry no file data, and some archives omit their local
        // headers.  They cannot amplify output, so leave them out.
        if (entry.isDirectory) {
            continue;
        }
        Span span;
        if (add_overflow_u64(entry.localHeaderOffset, m_baseOffset, span.begin)
            || add_overflow_u64(entry.dataOffset, entry.compressedSize, span.end)) {
            throw std::runtime_error("invalid ZIP entry bounds: " + entry.name);
        }
        span.name = &entry.name;
        spans.push_back(span);
    }

    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) {
        return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
    });
    for (size_t i = 1; i < spans.size(); ++i) {
        if (spans[i].begin < spans[i - 1].end) {
            throw std::runtime_error(
                "overlapping ZIP entries (possible ZIP bomb): "
                + *spans[i - 1].name + " and " + *spans[i].name);
        }
    }
}

bool
ZipReader::matches(const ZipEntry& entry, const std::vector<std::string>& filters)
{
    if (filters.empty()) {
        return true;
    }
    for (const auto& filter : filters) {
        if (entry.name == filter) {
            return true;
        }
        if (entry.name.size() > filter.size()
            && entry.name.compare(0, filter.size(), filter) == 0
            && entry.name[filter.size()] == '/') {
            return true;
        }
        if (entry.name.size() > filter.size()
            && entry.name.compare(entry.name.size() - filter.size(), filter.size(), filter) == 0
            && entry.name[entry.name.size() - filter.size() - 1] == '/') {
            return true;
        }
    }
    return false;
}

void
ZipReader::ensure_directory(ExtractCache& cache, const std::string& clean)
{
    if (clean.empty()) {
        return;
    }
    std::unique_lock<std::mutex> lock(cache.dirMutex);
    for (;;) {
        const auto it = cache.dirState.find(clean);
        if (it == cache.dirState.end()) {
            cache.dirState.emplace(clean, 0);
            break;
        }
        if (it->second == 1) {
            return;
        }
        if (it->second == 2) {
            throw std::runtime_error("cannot create directory '" + clean + "'");
        }
        cache.dirCond.wait(lock);
    }
    lock.unlock();

    std::string failure;
    try {
#if defined(_WIN32)
        std::error_code error;
        const fs::path directory = cache.root / fs::u8path(clean);
        fs::create_directories(directory, error);
        if (error) {
            failure = error.message();
        } else {
            // Verify that a pre-existing reparse point did not redirect the
            // directory outside the extraction root.  Best effort: if the
            // platform cannot report the final path, keep the earlier check.
            HANDLE handle = CreateFileW(directory.wstring().c_str(),
                                        FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
                try {
                    ensure_handle_within_root(handle, cache.root, clean);
                } catch (const std::exception& error) {
                    failure = error.what();
                }
                CloseHandle(handle);
            }
        }
#else
        ScopedFd directory(open_or_create_directory(cache.rootFd, clean, true));
#endif
    } catch (const std::exception& error) {
        failure = error.what();
    } catch (...) {
        failure = "unknown error";
    }

    lock.lock();
    cache.dirState[clean] = failure.empty() ? 1 : 2;
    lock.unlock();
    cache.dirCond.notify_all();
    if (!failure.empty()) {
        throw std::runtime_error("cannot create directory '" + clean + "': " + failure);
    }
}

void
ZipReader::extract_one(const ZipEntry& entry,
                       FILE* archive,
                       const fs::path& destination,
                       const ReadOptions& options,
                       bool testOnly,
                       ExtractCache& cache)
{
    bool directory = false;
    const std::string clean = sanitize_entry_name(entry.name, directory);
    directory = directory || entry.isDirectory;
    const std::string displayName = options.verbose ? printable_name(clean) : std::string();

    if (directory && testOnly) {
        return;
    }
    if (testOnly) {
        if (options.verbose) {
            std::fprintf(stderr, "    testing: %s\n", displayName.c_str());
        }
        decode_entry(entry, m_path, archive, nullptr, true, options);
        return;
    }

#if defined(_WIN32)
    const fs::path target = destination / fs::u8path(clean);
    std::error_code targetError;
    const fs::path resolved = fs::weakly_canonical(target, targetError);
    if (targetError) {
        throw std::runtime_error("cannot resolve extraction path: " + entry.name);
    }
    if (!path_is_within(cache.root, resolved)) {
        throw std::runtime_error("unsafe ZIP entry path: " + entry.name);
    }
    if (has_reparse_component(cache.root, fs::u8path(clean))) {
        throw std::runtime_error("unsafe ZIP entry path (reparse point): "
                                 + entry.name);
    }

    if (directory) {
        ensure_directory(cache, clean);
        apply_metadata(target, entry.externalAttributes >> 16U, entry.mtime, true);
        if (options.verbose) {
            std::fprintf(stderr, "   creating: %s/\n", displayName.c_str());
        }
        return;
    }

    const size_t slash = clean.rfind('/');
    ensure_directory(cache, slash == std::string::npos ? std::string() : clean.substr(0, slash));
    // Re-check after the parent directory was created: a reparse point could
    // have appeared in a component that did not exist during the first check.
    if (has_reparse_component(cache.root, fs::u8path(clean))) {
        throw std::runtime_error("unsafe ZIP entry path (reparse point): "
                                 + entry.name);
    }

    std::error_code error;
    if (fs::exists(target, error) && !options.force) {
        throw std::runtime_error("output exists: " + target.string() + " (use -f)");
    }

    fs::path temp;
    FILE* output = nullptr;
    try {
        output = open_temp_file(target, temp);
        // The temp file may have been created through a symlinked directory.
        // Check the opened handle, not the path: the writes below go through
        // this handle, so a later swap cannot redirect them.
        ensure_handle_within_root(
            reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(output))),
            cache.root, entry.name);
        if (options.verbose) {
            std::fprintf(stderr, "%s: %s\n",
                         entry.method == 0 ? " extracting" : "  inflating",
                         displayName.c_str());
        }
        decode_entry(entry, m_path, archive, output, false, options);
        if (std::fflush(output) != 0) {
            output = nullptr;
            throw std::runtime_error("failed to flush output: " + temp.string());
        }
        apply_metadata_handle(
            reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(output))),
            entry.mtime);
        if (std::fclose(output) != 0) {
            output = nullptr;
            throw std::runtime_error("failed to close output: " + temp.string());
        }
        output = nullptr;
        commit_file(temp, target, options.force);
    } catch (...) {
        if (output != nullptr) {
            std::fclose(output);
        }
        if (!temp.empty()) {
            remove_quiet(temp);
        }
        throw;
    }
#else
    (void)destination;
    const size_t slash = clean.rfind('/');
    const std::string parent = slash == std::string::npos
        ? std::string()
        : clean.substr(0, slash);
    const std::string base = slash == std::string::npos
        ? clean
        : clean.substr(slash + 1);
    const uint32_t mode = entry.externalAttributes >> 16U;

    ensure_directory(cache, directory ? clean : parent);
    if (directory) {
        ScopedFd dirFd(open_or_create_directory(cache.rootFd, clean, false));
        apply_metadata_fd(dirFd.get(), mode, entry.mtime);
        if (options.verbose) {
            std::fprintf(stderr, "   creating: %s/\n", displayName.c_str());
        }
        return;
    }

    ScopedFd parentFd(open_or_create_directory(cache.rootFd, parent, false));
    struct stat existing {};
    if (!options.force
        && (::fstatat(parentFd.get(), base.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0)) {
        throw std::runtime_error("output exists: " + clean + " (use -f)");
    }

    std::string tempName;
    ScopedFd tempFd = create_temp_at(parentFd.get(), base, tempName);
    FILE* output = ::fdopen(tempFd.get(), "wb");
    if (output == nullptr) {
        (void)::unlinkat(parentFd.get(), tempName.c_str(), 0);
        throw_path_error("cannot open temporary file", tempName);
    }
    tempFd.release();
    try {
        if (options.verbose) {
            std::fprintf(stderr, "%s: %s\n",
                         entry.method == 0 ? " extracting" : "  inflating",
                         displayName.c_str());
        }
        decode_entry(entry, m_path, archive, output, false, options);
        if (std::fflush(output) != 0) {
            output = nullptr;
            throw std::runtime_error("failed to flush output: " + tempName);
        }
        apply_metadata_fd(fileno(output), mode, entry.mtime);
        if (std::fclose(output) != 0) {
            output = nullptr;
            throw std::runtime_error("failed to close output: " + tempName);
        }
        output = nullptr;
        if (!options.force) {
            // linkat() fails with EEXIST if the output appeared after the
            // earlier check, so it cannot clobber a concurrently created file.
            if (::linkat(parentFd.get(), tempName.c_str(),
                         parentFd.get(), base.c_str(), 0) == 0) {
                (void)::unlinkat(parentFd.get(), tempName.c_str(), 0);
                tempName.clear();
            } else if (errno == EEXIST) {
                throw std::runtime_error("output exists: " + clean + " (use -f)");
            } else if (::renameat(parentFd.get(), tempName.c_str(),
                                  parentFd.get(), base.c_str()) != 0) {
                // Filesystems without hard links: fall back to rename().
                throw_path_error("cannot commit output", base);
            } else {
                tempName.clear();
            }
        } else if (::renameat(parentFd.get(), tempName.c_str(),
                              parentFd.get(), base.c_str()) != 0) {
            throw_path_error("cannot commit output", base);
        } else {
            tempName.clear();
        }
    } catch (...) {
        if (output != nullptr) {
            std::fclose(output);
        }
        if (!tempName.empty()) {
            (void)::unlinkat(parentFd.get(), tempName.c_str(), 0);
        }
        throw;
    }
#endif
}

namespace
{
uint64_t
expansion_limit(uint64_t archiveSize)
{
    // DEFLATE cannot exceed roughly 1032:1, so 10000:1 leaves generous room for
    // legitimate archives while rejecting classic zip bombs by a wide margin.
    constexpr uint64_t RATIO = 10000;
    if (archiveSize > (std::numeric_limits<uint64_t>::max() / RATIO)) {
        return std::numeric_limits<uint64_t>::max();
    }
    return archiveSize * RATIO;
}
}  // namespace

void
ZipReader::extract(const std::vector<std::string>& filters,
                   const fs::path& destination,
                   const ReadOptions& options,
                   bool testOnly)
{
    // Check this before creating the destination directory or any files.
    validate_entry_layout();

    ExtractCache cache;
#if defined(_WIN32)
    if (!testOnly) {
        std::error_code createError;
        fs::create_directories(destination, createError);
    }
    std::error_code rootError;
    cache.root = fs::weakly_canonical(destination, rootError);
    if (rootError) {
        throw std::runtime_error("cannot resolve extraction directory: "
                                 + destination.string());
    }
#else
    ScopedFd rootFd;
    if (!testOnly) {
        std::error_code createError;
        fs::create_directories(destination, createError);
        const int fd = ::open(destination.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            throw std::runtime_error("cannot open extraction directory '"
                                     + destination.string() + "': "
                                     + std::strerror(errno));
        }
        rootFd.reset(fd);
        cache.rootFd = rootFd.get();
    }
#endif

    std::vector<const ZipEntry*> files;
    uint64_t declaredTotal = 0;
    for (const auto& entry : m_entries) {
        if (!matches(entry, filters)) {
            continue;
        }
        if (entry.isDirectory) {
            extract_one(entry, nullptr, destination, options, testOnly, cache);
            continue;
        }
        if (entry.uncompressedSize > (std::numeric_limits<uint64_t>::max() - declaredTotal)) {
            throw std::runtime_error("archive declares an impossible uncompressed size");
        }
        declaredTotal += entry.uncompressedSize;
        files.push_back(&entry);
    }

    const uint64_t limit = expansion_limit(m_fileSize);
    if (declaredTotal > limit) {
        throw std::runtime_error("archive expands to " + std::to_string(declaredTotal)
                                 + " bytes, above the safe limit of "
                                 + std::to_string(limit)
                                 + "; refusing a possible ZIP bomb");
    }

    const size_t threads = std::min<size_t>(
        64,
        options.threads == 0
            ? std::max<size_t>(1, cpu_topology().logical)
            : options.threads);
    ReadOptions effective = options;
    effective.threads = threads;

    bool concurrent = false;
    if (files.size() >= 2 && threads >= 4) {
        uint64_t largest = 0;
        for (const auto* entry : files) {
            largest = std::max(largest, entry->uncompressedSize);
        }
        concurrent = largest <= (8ULL << 20);
    }

    if (!concurrent) {
        FILE* archive = open_file(m_path, "rb");
        try {
            for (const auto* entry : files) {
                extract_one(*entry, archive, destination, effective, testOnly, cache);
            }
        } catch (...) {
            std::fclose(archive);
            throw;
        }
        std::fclose(archive);
        return;
    }

    const size_t jobs = std::min(files.size(), threads);
    const size_t perJob = std::max<size_t>(1, threads / jobs);
    ReadOptions childOptions = effective;
    childOptions.threads = perJob;

    std::atomic<size_t> next{ 0 };
    std::atomic<bool> failed{ false };
    std::mutex errorMutex;
    std::exception_ptr error;

    std::vector<std::thread> workers;
    workers.reserve(jobs);
    try {
        for (size_t i = 0; i < jobs; ++i) {
            workers.emplace_back([&] {
                FILE* archive = nullptr;
                try {
                    archive = open_file(m_path, "rb");
                } catch (...) {
                    failed.store(true);
                    std::lock_guard<std::mutex> lock(errorMutex);
                    if (error == nullptr) {
                        error = std::current_exception();
                    }
                    return;
                }
                for (;;) {
                    const size_t index = next.fetch_add(1);
                    if (index >= files.size() || failed.load()) {
                        break;
                    }
                    try {
                        extract_one(*files[index], archive, destination,
                                    childOptions, testOnly, cache);
                    } catch (...) {
                        failed.store(true);
                        std::lock_guard<std::mutex> lock(errorMutex);
                        if (error == nullptr) {
                            error = std::current_exception();
                        }
                        break;
                    }
                }
                std::fclose(archive);
            });
        }
    } catch (...) {
        failed.store(true);
        for (auto& worker : workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        throw;
    }
    for (auto& worker : workers) {
        worker.join();
    }
    if (error != nullptr) {
        std::rethrow_exception(error);
    }
}

}  // namespace pizi
