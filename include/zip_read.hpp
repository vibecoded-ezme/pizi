// ZIP archive reader and extractor.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common.hpp"

namespace pizi
{
struct ReadOptions
{
    size_t threads{ 0 };
    size_t chunkSize{ 512U << 10 };
    bool force{ false };
    bool verbose{ false };
};

struct ZipEntry
{
    std::string name;
    uint16_t versionNeeded{ 0 };
    uint16_t flags{ 0 };
    uint16_t method{ 0 };
    uint16_t dosTime{ 0 };
    uint16_t dosDate{ 0 };
    uint32_t crc{ 0 };
    uint64_t compressedSize{ 0 };
    uint64_t uncompressedSize{ 0 };
    uint64_t localHeaderOffset{ 0 };
    uint64_t dataOffset{ 0 };
    uint32_t externalAttributes{ 0 };
    int64_t mtime{ 0 };
    bool isDirectory{ false };
    bool independent{ false };
    uint64_t chunkSize{ 0 };
    std::vector<uint64_t> chunkOffsets;
};

class ZipReader
{
public:
    explicit ZipReader(const fs::path& path);

    const std::vector<ZipEntry>& entries() const noexcept { return m_entries; }
    const fs::path& path() const noexcept { return m_path; }

    // Extract entries matching `filters` (empty means all).  When `testOnly`
    // is true, data is decoded and verified but no files are written.
    void extract(const std::vector<std::string>& filters,
                 const fs::path& destination,
                 const ReadOptions& options,
                 bool testOnly);

    static bool matches(const ZipEntry& entry, const std::vector<std::string>& filters);

private:
    // Shared extraction state: canonical destination (used on Windows and for
    // path validation), an open destination directory for race-safe POSIX
    // extraction, and a map of directories that are being created or ready.
    struct ExtractCache
    {
        fs::path root;
        int rootFd{ -1 };
        std::mutex dirMutex;
        std::condition_variable dirCond;
        // 0 = being created, 1 = ready, 2 = failed.
        std::unordered_map<std::string, int> dirState;
    };

    struct Parsed
    {
        std::vector<ZipEntry> entries;
        uint64_t centralOffset{ 0 };
        uint64_t centralSize{ 0 };
        uint64_t baseOffset{ 0 };
    };

    Parsed parse();
    void parse_central_directory(FILE* file, uint64_t offset, uint64_t size, uint64_t count);
    void parse_local_header(FILE* file, ZipEntry& entry);

    // Reject archives whose entries share local-header or compressed-data
    // bytes.  Overlapping entries are how non-recursive ZIP bombs multiply
    // their output without a corresponding amount of input.
    void validate_entry_layout() const;

    void extract_one(const ZipEntry& entry,
                     FILE* archive,
                     const fs::path& destination,
                     const ReadOptions& options,
                     bool testOnly,
                     ExtractCache& cache);

    // Create `clean` (relative to the destination) once, letting other workers
    // wait until the directory is ready.
    void ensure_directory(ExtractCache& cache, const std::string& clean);

    fs::path m_path;
    std::vector<ZipEntry> m_entries;
    uint64_t m_baseOffset{ 0 };
    uint64_t m_fileSize{ 0 };
};

std::string sanitize_entry_name(const std::string& name, bool& isDirectory);

}  // namespace pizi
