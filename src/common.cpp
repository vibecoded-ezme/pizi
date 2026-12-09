#include "common.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <random>
#include <system_error>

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
    #include <sys/stat.h>
    #include <sys/utime.h>
#else
    #include <fcntl.h>
    #include <sys/stat.h>
    #include <sys/time.h>
    #include <unistd.h>
#endif

namespace pizi
{
namespace
{
int64_t
to_unix_time(const fs::file_time_type& value)
{
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        value - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return static_cast<int64_t>(std::chrono::system_clock::to_time_t(system));
}


}  // namespace

FileInfo
file_info(const fs::path& path)
{
    FileInfo info;
    std::error_code error;
    const auto linkStatus = fs::symlink_status(path, error);
    if (error) {
        throw std::runtime_error("cannot inspect '" + path.string() + "': " + error.message());
    }
    info.isSymlink = fs::is_symlink(linkStatus);
    const auto status = fs::status(path, error);
    if (error) {
        throw std::runtime_error("cannot inspect '" + path.string() + "': " + error.message());
    }
    info.isDirectory = fs::is_directory(status);
    info.size = fs::is_regular_file(status) ? fs::file_size(path, error) : 0;
    if (error) {
        throw std::runtime_error("cannot inspect '" + path.string() + "': " + error.message());
    }
    const auto mtime = fs::last_write_time(path, error);
    if (!error) {
        info.mtime = to_unix_time(mtime);
    }

#if defined(_WIN32)
    struct _stat64 st{};
    if (_wstat64(path.wstring().c_str(), &st) == 0) {
        info.mode = static_cast<uint32_t>(st.st_mode);
        if (info.mtime == 0) {
            info.mtime = static_cast<int64_t>(st.st_mtime);
        }
    }
#else
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
        info.mode = static_cast<uint32_t>(st.st_mode);
        info.mtime = static_cast<int64_t>(st.st_mtime);
    }
#endif
    if (info.mode == 0) {
        info.mode = info.isDirectory ? 0755U : 0644U;
    }
    if (info.isDirectory) {
        info.mode = (info.mode & 07777U) | 0040000U;
    } else {
        info.mode = (info.mode & 07777U) | 0100000U;
    }
    return info;
}

std::string
path_to_utf8(const fs::path& path)
{
#if defined(__cpp_char8_t)
    const auto value = path.generic_u8string();
    return std::string(value.begin(), value.end());
#else
    return path.generic_u8string();
#endif
}

void
dos_datetime(int64_t mtime, uint16_t& dosDate, uint16_t& dosTime)
{
    std::tm tm{};
    const auto value = static_cast<std::time_t>(mtime);
#if defined(_WIN32)
    if (localtime_s(&tm, &value) != 0) {
        std::memset(&tm, 0, sizeof(tm));
    }
#else
    if (localtime_r(&value, &tm) == nullptr) {
        std::memset(&tm, 0, sizeof(tm));
    }
#endif
    int year = tm.tm_year + 1900;
    if (year < 1980) {
        year = 1980;
        tm.tm_mon = 0;
        tm.tm_mday = 1;
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
    } else if (year > 2107) {
        year = 2107;
    }
    dosDate = static_cast<uint16_t>(((year - 1980) << 9)
                                    | ((tm.tm_mon + 1) << 5)
                                    | tm.tm_mday);
    dosTime = static_cast<uint16_t>((tm.tm_hour << 11)
                                    | (tm.tm_min << 5)
                                    | (tm.tm_sec / 2));
}

size_t
build_timestamp_extra(uint8_t* out, size_t capacity, int64_t mtime)
{
    if ((mtime <= 0) || (static_cast<uint64_t>(mtime) > 0xFFFFFFFFULL) || (capacity < 9)) {
        return 0;
    }
    store_u16(out, 0x5455);
    store_u16(out + 2, 5);
    out[4] = 1;  // modification time present
    store_u32(out + 5, static_cast<uint32_t>(mtime));
    return 9;
}

void
apply_metadata(const fs::path& path, uint32_t mode, int64_t mtime, bool isDirectory)
{
    std::error_code error;
    if (mtime > 0) {
        const auto value = std::chrono::system_clock::from_time_t(static_cast<std::time_t>(mtime));
        fs::last_write_time(path, std::chrono::time_point_cast<fs::file_time_type::duration>(
            value - std::chrono::system_clock::now() + fs::file_time_type::clock::now()), error);
    }
#if !defined(_WIN32)
    // Never restore setuid/setgid/sticky bits from an archive.
    if ((mode & 0777U) != 0) {
        (void)::chmod(path.c_str(), static_cast<mode_t>(mode & 0777U));
    }
    (void)isDirectory;
#else
    (void)mode;
    (void)isDirectory;
#endif
}

FILE*
open_temp_file(const fs::path& path, fs::path& tempPath)
{
    // One generator per thread: constructing random_device per temp file is
    // costly when many files are compressed or extracted concurrently.
    static thread_local std::mt19937_64 generator = [] {
        std::random_device device;
        return std::mt19937_64(device());
    }();
    const auto directory = path.parent_path().empty() ? fs::path(".") : path.parent_path();
    for (int attempt = 0; attempt < 64; ++attempt) {
        char suffix[24];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%016llx",
                      static_cast<unsigned long long>(generator()));
        const auto candidate = directory / (path.filename().string() + suffix);
#if defined(_WIN32)
        const int fd = _wopen(candidate.wstring().c_str(),
                              _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                              _S_IREAD | _S_IWRITE);
#else
        const int fd = ::open(candidate.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
#endif
        if (fd < 0) {
            if (errno == EEXIST) {
                continue;
            }
            throw std::runtime_error("cannot create temporary file near '"
                                     + path.string() + "': " + std::strerror(errno));
        }
#if defined(_WIN32)
        FILE* file = _fdopen(fd, "wb");
#else
        FILE* file = fdopen(fd, "wb");
#endif
        if (file == nullptr) {
#if defined(_WIN32)
            _close(fd);
#else
            ::close(fd);
#endif
            throw std::runtime_error("cannot open temporary file near '"
                                     + path.string() + "': " + std::strerror(errno));
        }
        tempPath = candidate;
        return file;
    }
    throw std::runtime_error("cannot create a temporary file near '" + path.string() + "'");
}

void
truncate_file(FILE* file, uint64_t size)
{
    if (std::fflush(file) != 0) {
        throw std::runtime_error("flush failed");
    }
#if defined(_WIN32)
    if (_chsize_s(_fileno(file), static_cast<__int64>(size)) != 0) {
        throw std::runtime_error("cannot truncate output file");
    }
#else
    if (::ftruncate(fileno(file), static_cast<off_t>(size)) != 0) {
        throw std::runtime_error("cannot truncate output file");
    }
#endif
}

void
commit_file(const fs::path& temp, const fs::path& target, bool force)
{
    std::error_code error;
    if (fs::exists(target, error)) {
        if (!force) {
            fs::remove(temp, error);
            throw std::runtime_error("output exists: " + target.string() + " (use -f)");
        }
        fs::remove(target, error);
        if (error) {
            fs::remove(temp, error);
            throw std::runtime_error("cannot replace '" + target.string() + "': " + error.message());
        }
    }
    fs::rename(temp, target, error);
    if (error) {
        fs::remove(temp, error);
        throw std::runtime_error("cannot commit '" + target.string() + "': " + error.message());
    }
}

void
remove_quiet(const fs::path& path)
{
    std::error_code error;
    fs::remove(path, error);
}

FILE*
open_file(const fs::path& path, const char* mode)
{
#if defined(_WIN32)
    FILE* file = _wfopen(path.wstring().c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    FILE* file = std::fopen(path.c_str(), mode);
#endif
    if (file == nullptr) {
        throw std::runtime_error("cannot open '" + path.string() + "': " + std::strerror(errno));
    }
    return file;
}

}  // namespace pizi
