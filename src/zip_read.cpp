#include "zip_read.hpp"
#include "decompress.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <exception>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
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

bool
path_is_within(const fs::path& root, const fs::path& candidate)
{
    auto rootIt = root.begin();
    auto candidateIt = candidate.begin();
    for (; rootIt != root.end(); ++rootIt, ++candidateIt) {
        if (candidateIt == candidate.end() || *rootIt != *candidateIt) {
            return false;
        }
    }
    return true;
}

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
                if ((size_t(10) + static_cast<size_t>(count) * width) <= length) {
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

        if (!entry.isDirectory) {
            parse_local_header(file, entry);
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
    const fs::path target = destination / fs::u8path(clean);

    std::error_code targetError;
    const fs::path resolved = fs::weakly_canonical(target, targetError);
    if (targetError) {
        throw std::runtime_error("cannot resolve extraction path: " + entry.name);
    }
    if (!path_is_within(cache.root, resolved)) {
        throw std::runtime_error("unsafe ZIP entry path: " + entry.name);
    }

    auto ensure_directory = [&cache](const fs::path& dir) {
        if (dir.empty()) {
            return;
        }
        const std::string key = dir.string();
        {
            std::lock_guard<std::mutex> lock(cache.dirMutex);
            if (!cache.createdDirs.insert(key).second) {
                return;
            }
        }
        std::error_code error;
        fs::create_directories(dir, error);
        if (error) {
            {
                std::lock_guard<std::mutex> lock(cache.dirMutex);
                cache.createdDirs.erase(key);
            }
            throw std::runtime_error("cannot create directory '" + dir.string()
                                     + "': " + error.message());
        }
    };

    if (directory) {
        if (!testOnly) {
            ensure_directory(target);
            apply_metadata(target, entry.externalAttributes >> 16U, entry.mtime, true);
        }
        return;
    }

    if (!testOnly) {
        ensure_directory(target.parent_path());
        std::error_code error;
        if (fs::exists(target, error) && !options.force) {
            throw std::runtime_error("output exists: " + target.string() + " (use -f)");
        }
    }

    fs::path temp;
    FILE* output = nullptr;
    int nullFd = -1;
    try {
        if (!testOnly) {
            output = open_temp_file(target, temp);
        }

        if (entry.method == 0) {
            copy_stored(archive, entry, output, testOnly);
        } else if (entry.method == 8) {
            DeflateStream stream;
            stream.archivePath = m_path;
            stream.dataOffset = entry.dataOffset;
            stream.compressedSize = entry.compressedSize;
            stream.uncompressedSize = entry.uncompressedSize;
            stream.crc = entry.crc;
            stream.name = entry.name;
            stream.independent = entry.independent;
            stream.chunkSize = entry.chunkSize;
            stream.chunkOffsets = entry.chunkOffsets;

            const bool parallel = options.threads >= 4
                && entry.compressedSize >= (4U << 20)
                && entry.uncompressedSize >= (4U << 20);
            if (parallel) {
                if (!decompress_independent(stream, output, testOnly, options.threads)) {
                    if (testOnly) {
                        nullFd = open_null_fd();
                        if (nullFd < 0) {
                            throw std::runtime_error("cannot open null device");
                        }
                        decompress_rapidgzip(stream, nullFd,
                                             options.threads, options.chunkSize);
                        close_fd(nullFd);
                        nullFd = -1;
                    } else {
                        std::fflush(output);
                        const int fd = output ? fileno(output) : -1;
                        if (fd < 0) {
                            throw std::runtime_error("cannot obtain output descriptor");
                        }
                        decompress_rapidgzip(stream, fd,
                                             options.threads, options.chunkSize);
                    }
                }
            } else if (!decompress_libdeflate(archive, stream, output, testOnly)) {
                decompress_zlib(archive, stream, output, testOnly);
            }
        } else {
            throw std::runtime_error("unsupported compression method " + std::to_string(entry.method)
                                     + ": " + entry.name);
        }

        if (output != nullptr) {
            if (std::fflush(output) != 0 || std::fclose(output) != 0) {
                output = nullptr;
                throw std::runtime_error("failed to close output: " + temp.string());
            }
            output = nullptr;
            apply_metadata(temp, entry.externalAttributes >> 16U, entry.mtime, false);
            commit_file(temp, target, options.force);
        }
    } catch (...) {
        if (output != nullptr) {
            std::fclose(output);
        }
        if (nullFd >= 0) {
            close_fd(nullFd);
        }
        if (!temp.empty()) {
            remove_quiet(temp);
        }
        throw;
    }
}

void
ZipReader::extract(const std::vector<std::string>& filters,
                   const fs::path& destination,
                   const ReadOptions& options,
                   bool testOnly)
{
    ExtractCache cache;
    std::error_code rootError;
    cache.root = fs::weakly_canonical(destination, rootError);
    if (rootError) {
        throw std::runtime_error("cannot resolve extraction directory: "
                                 + destination.string());
    }

    std::vector<const ZipEntry*> files;
    for (const auto& entry : m_entries) {
        if (!matches(entry, filters)) {
            continue;
        }
        if (entry.isDirectory) {
            extract_one(entry, nullptr, destination, options, testOnly, cache);
        } else {
            files.push_back(&entry);
        }
    }

    const size_t threads = options.threads == 0
        ? std::max<size_t>(1, std::thread::hardware_concurrency())
        : options.threads;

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
                extract_one(*entry, archive, destination, options, testOnly, cache);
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
    ReadOptions childOptions = options;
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
