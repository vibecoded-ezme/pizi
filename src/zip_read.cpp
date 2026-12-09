#include "zip_read.hpp"
#include "decompress.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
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
    return value == static_cast<std::time_t>(-1) ? 0 : static_cast<int64_t>(value);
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
        const EocdInfo eocd = find_eocd(file, size);

        if (eocd.entries == 0 && eocd.centralSize == 0) {
            m_baseOffset = 0;
            std::fclose(file);
            return;
        }

        uint64_t baseOffset = 0;
        bool valid = false;
        if (eocd.centralOffset + eocd.centralSize <= size) {
            uint8_t signature[4];
            read_at(file, eocd.centralOffset, signature, sizeof(signature));
            if (load_u32(signature) == CENTRAL_HEADER_SIGNATURE) {
                baseOffset = 0;
                valid = true;
            }
        }
        if (!valid && eocd.centralEnd >= eocd.centralSize) {
            const uint64_t actual = eocd.centralEnd - eocd.centralSize;
            uint8_t signature[4];
            read_at(file, actual, signature, sizeof(signature));
            if (load_u32(signature) == CENTRAL_HEADER_SIGNATURE) {
                baseOffset = actual - eocd.centralOffset;
                valid = true;
            }
        }
        if (!valid) {
            throw std::runtime_error("invalid ZIP central directory");
        }

        m_baseOffset = baseOffset;
        parse_central_directory(file, eocd.centralOffset + baseOffset, eocd.centralSize, eocd.entries);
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
    if (size > (1ULL << 31)) {
        throw std::runtime_error("central directory is unreasonably large");
    }
    std::vector<uint8_t> directory(static_cast<size_t>(size));
    read_at(file, offset, directory.data(), directory.size());

    size_t pos = 0;
    while (pos + 46 <= directory.size() && m_entries.size() < count) {
        const uint8_t* p = directory.data() + pos;
        if (load_u32(p) != CENTRAL_HEADER_SIGNATURE) {
            break;
        }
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
        const size_t entrySize = 46 + nameLength + extraLength + commentLength;
        if (pos + entrySize > directory.size()) {
            throw std::runtime_error("truncated central directory");
        }
        const std::string name(reinterpret_cast<const char*>(p + 46), nameLength);
        const uint8_t* extra = p + 46 + nameLength;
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
                entry.name = unicode;
            }
        }
        entry.versionNeeded = load_u16(p + 6);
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

        parse_local_header(file, entry);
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
    uint8_t header[30];
    read_at(file, entry.localHeaderOffset + m_baseOffset, header, sizeof(header));
    if (load_u32(header) != LOCAL_HEADER_SIGNATURE) {
        throw std::runtime_error("invalid local header: " + entry.name);
    }
    const uint16_t nameLength = load_u16(header + 26);
    const uint16_t extraLength = load_u16(header + 28);
    entry.dataOffset = entry.localHeaderOffset + m_baseOffset + 30 + nameLength + extraLength;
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
                       const fs::path& destination,
                       const ReadOptions& options,
                       bool testOnly)
{
    bool directory = false;
    const std::string clean = sanitize_entry_name(entry.name, directory);
    directory = directory || entry.isDirectory;
    const fs::path target = destination / fs::u8path(clean);

    if (directory) {
        if (!testOnly) {
            std::error_code error;
            fs::create_directories(target, error);
            if (error) {
                throw std::runtime_error("cannot create directory '" + target.string() + "': " + error.message());
            }
            apply_metadata(target, entry.externalAttributes >> 16U, entry.mtime, true);
        }
        return;
    }

    if (!testOnly) {
        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        if (error) {
            throw std::runtime_error("cannot create directory '" + target.parent_path().string()
                                     + "': " + error.message());
        }
        if (fs::exists(target, error) && !options.force) {
            throw std::runtime_error("output exists: " + target.string() + " (use -f)");
        }
    }

    FILE* archive = open_file(m_path, "rb");
    fs::path temp;
    FILE* output = nullptr;
    int outputFd = -1;
    try {
        if (!testOnly) {
            temp = make_temp_path(target);
            output = open_file(temp, "wb");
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
                        outputFd = open_null_fd();
                    } else {
                        std::fflush(output);
                        outputFd = output ? fileno(output) : -1;
                    }
                    if (outputFd < 0) {
                        throw std::runtime_error("cannot obtain output descriptor");
                    }
                    decompress_rapidgzip(stream, outputFd,
                                         options.threads, options.chunkSize);
                    if (testOnly) {
                        close_fd(outputFd);
                        outputFd = -1;
                    }
                }
            } else if (!decompress_libdeflate(archive, stream, output, testOnly)) {
                decompress_zlib(archive, stream, output, testOnly);
            }
        } else {
            throw std::runtime_error("unsupported compression method " + std::to_string(entry.method)
                                     + ": " + entry.name);
        }

        std::fclose(archive);
        archive = nullptr;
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
        if (archive != nullptr) {
            std::fclose(archive);
        }
        if (output != nullptr) {
            std::fclose(output);
        }
        if (outputFd >= 0) {
            close_fd(outputFd);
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
    std::vector<const ZipEntry*> files;
    for (const auto& entry : m_entries) {
        if (!matches(entry, filters)) {
            continue;
        }
        if (entry.isDirectory) {
            extract_one(entry, destination, options, testOnly);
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
        for (const auto* entry : files) {
            extract_one(*entry, destination, options, testOnly);
        }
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
    for (size_t i = 0; i < jobs; ++i) {
        workers.emplace_back([&] {
            for (;;) {
                const size_t index = next.fetch_add(1);
                if (index >= files.size() || failed.load()) {
                    return;
                }
                try {
                    extract_one(*files[index], destination, childOptions, testOnly);
                } catch (...) {
                    failed.store(true);
                    std::lock_guard<std::mutex> lock(errorMutex);
                    if (error == nullptr) {
                        error = std::current_exception();
                    }
                    return;
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    if (error != nullptr) {
        std::rethrow_exception(error);
    }
}

}  // namespace pizi
