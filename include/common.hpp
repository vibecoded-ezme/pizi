// Shared helpers: endian encoding, CRC32, file I/O and metadata.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <libdeflate.h>

// ZIP64 offsets, sizes and the decoders assume a 64-bit address space.
static_assert(sizeof(std::size_t) >= 8, "pizi requires a 64-bit size_t");

namespace pizi
{
namespace fs = std::filesystem;

inline uint16_t
load_u16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

inline uint32_t
load_u32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8U)
        | (static_cast<uint32_t>(p[2]) << 16U)
        | (static_cast<uint32_t>(p[3]) << 24U);
}

inline uint64_t
load_u64(const uint8_t* p)
{
    return static_cast<uint64_t>(load_u32(p))
        | (static_cast<uint64_t>(load_u32(p + 4)) << 32U);
}

inline void
store_u16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8U);
}

inline void
store_u32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8U);
    p[2] = static_cast<uint8_t>(v >> 16U);
    p[3] = static_cast<uint8_t>(v >> 24U);
}

inline void
store_u64(uint8_t* p, uint64_t v)
{
    store_u32(p, static_cast<uint32_t>(v));
    store_u32(p + 4, static_cast<uint32_t>(v >> 32U));
}

// Returns true when a + b would overflow uint64_t; otherwise stores the result.
inline bool
add_overflow_u64(uint64_t a, uint64_t b, uint64_t& result)
{
    if (a > (std::numeric_limits<uint64_t>::max() - b)) {
        return true;
    }
    result = a + b;
    return false;
}

inline uint32_t
crc32_update(uint32_t crc, const void* data, size_t size)
{
    return libdeflate_crc32(crc, data, size);
}

// ---------------------------------------------------------------------------
// File I/O wrappers
// ---------------------------------------------------------------------------

#if defined(_WIN32)
inline int
file_seek(FILE* file, uint64_t offset)
{
    return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET);
}
inline int64_t
file_tell(FILE* file)
{
    return static_cast<int64_t>(_ftelli64(file));
}
#else
inline int
file_seek(FILE* file, uint64_t offset)
{
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET);
}
inline int64_t
file_tell(FILE* file)
{
    return static_cast<int64_t>(ftello(file));
}
#endif

inline uint64_t
file_size(FILE* file)
{
    const int64_t saved = file_tell(file);
    if ((saved < 0) || (file_seek(file, 0) != 0)) {
        throw std::runtime_error("cannot seek file");
    }
#if defined(_WIN32)
    if (_fseeki64(file, 0, SEEK_END) != 0) {
        throw std::runtime_error("cannot seek file");
    }
    const int64_t size = static_cast<int64_t>(_ftelli64(file));
#else
    if (fseeko(file, 0, SEEK_END) != 0) {
        throw std::runtime_error("cannot seek file");
    }
    const int64_t size = static_cast<int64_t>(ftello(file));
#endif
    if ((size < 0) || (file_seek(file, static_cast<uint64_t>(saved)) != 0)) {
        throw std::runtime_error("cannot seek file");
    }
    return static_cast<uint64_t>(size);
}

inline void
read_exact(FILE* file, void* buffer, size_t size)
{
    auto* p = static_cast<uint8_t*>(buffer);
    while (size > 0) {
        const size_t n = std::fread(p, 1, size, file);
        if (n == 0) {
            if (std::ferror(file)) {
                throw std::runtime_error("read error");
            }
            throw std::runtime_error("unexpected end of file");
        }
        p += n;
        size -= n;
    }
}

inline void
write_all(FILE* file, const void* buffer, size_t size)
{
    const auto* p = static_cast<const uint8_t*>(buffer);
    while (size > 0) {
        const size_t n = std::fwrite(p, 1, size, file);
        if (n == 0) {
            throw std::runtime_error("write error");
        }
        p += n;
        size -= n;
    }
}

inline void
write_u16(FILE* file, uint16_t v)
{
    uint8_t b[2];
    store_u16(b, v);
    write_all(file, b, sizeof(b));
}

inline void
write_u32(FILE* file, uint32_t v)
{
    uint8_t b[4];
    store_u32(b, v);
    write_all(file, b, sizeof(b));
}

inline void
write_u64(FILE* file, uint64_t v)
{
    uint8_t b[8];
    store_u64(b, v);
    write_all(file, b, sizeof(b));
}

// Flush and truncate a seekable output file to `size` bytes.
void truncate_file(FILE* file, uint64_t size);

// ---------------------------------------------------------------------------
// Metadata
// ---------------------------------------------------------------------------

struct FileInfo
{
    uint64_t size{ 0 };
    int64_t mtime{ 0 };
    uint32_t mode{ 0 };
    bool isDirectory{ false };
    bool isSymlink{ false };
};

FileInfo file_info(const fs::path& path);

std::string path_to_utf8(const fs::path& path);

// Replace control characters so an archived name cannot corrupt a terminal.
std::string printable_name(const std::string& name);

// Convert a Unix timestamp to a DOS date/time pair.
void dos_datetime(int64_t mtime, uint16_t& dosDate, uint16_t& dosTime);

// Write an extended timestamp extra field (0x5455).  Returns the number of
// bytes written (0 when the timestamp is out of range).
size_t build_timestamp_extra(uint8_t* out, size_t capacity, int64_t mtime);

// Apply Unix permissions and modification time to a path (best effort).
void apply_metadata(const fs::path& path, uint32_t mode, int64_t mtime, bool isDirectory);

// Atomically replace `target` with `temp` (same directory).
void commit_file(const fs::path& temp, const fs::path& target, bool force);

// Remove a path, ignoring errors.
void remove_quiet(const fs::path& path);

// Open a binary file. Throws on failure.
FILE* open_file(const fs::path& path, const char* mode);

// Create a uniquely named temporary file next to `path` using an exclusive
// create, so an existing path or symlink can never be followed.  The chosen
// path is written to `tempPath`.
FILE* open_temp_file(const fs::path& path, fs::path& tempPath);

}  // namespace pizi
