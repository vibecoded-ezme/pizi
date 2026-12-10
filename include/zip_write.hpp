// ZIP archive writer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "common.hpp"

namespace pizi
{
enum class Method
{
    Store = 0,
    Deflate = 8,
    Auto = -1,
};

struct WriteOptions
{
    int level{ 6 };
    size_t threads{ 0 };
    size_t chunkSize{ 512U << 10 };
    Method method{ Method::Auto };
    bool force{ false };
    bool verbose{ false };
};

class ZipWriter
{
public:
    ZipWriter(const fs::path& path, const WriteOptions& options);
    ~ZipWriter();

    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;

    void add_path(const fs::path& path);
    void add_paths(const std::vector<fs::path>& paths);
    void finish();

private:
    struct CentralEntry
    {
        std::string name;
        uint16_t versionNeeded{ 20 };
        uint16_t flags{ 0 };
        uint16_t method{ 0 };
        uint16_t dosTime{ 0 };
        uint16_t dosDate{ 0 };
        uint32_t crc{ 0 };
        uint64_t compressedSize{ 0 };
        uint64_t uncompressedSize{ 0 };
        uint64_t localOffset{ 0 };
        uint32_t externalAttributes{ 0 };
        int64_t mtime{ 0 };
        bool zip64{ false };
        bool independent{ false };
        uint64_t chunkSize{ 0 };
        std::vector<uint64_t> chunkOffsets;
    };

    struct PendingEntry
    {
        fs::path path;
        std::string name;
        FileInfo info;
        bool isDirectory{ false };
    };

    struct Precompressed
    {
        fs::path temp;
        uint64_t compressedSize{ 0 };
        uint64_t uncompressedSize{ 0 };
        uint32_t crc{ 0 };
        uint64_t chunkSize{ 0 };
        std::vector<uint64_t> chunkOffsets;
        bool ready{ false };
    };

    void collect_path(const fs::path& path, std::vector<PendingEntry>& entries);
    void collect_tree(const fs::path& path, const std::string& name,
                      std::vector<PendingEntry>& entries);
    void add_directory(const std::string& name, const FileInfo& info);
    void add_file(const fs::path& path, const std::string& name, const FileInfo& info);
    void write_precompressed(const PendingEntry& entry, const Precompressed& data);
    void write_central_directory();
    void write_local_header(const CentralEntry& entry, size_t extraSize);
    void write_data_descriptor(const CentralEntry& entry);
    void write_extra_fields(const CentralEntry& entry, bool local, std::vector<uint8_t>& extra);
    bool is_own_output(const fs::path& path) const;

    fs::path m_target;
    fs::path m_temp;
    fs::path m_targetCanonical;
    fs::path m_tempCanonical;
    FILE* m_file{ nullptr };
    WriteOptions m_options;
    std::vector<CentralEntry> m_entries;
    uint64_t m_offset{ 0 };
    bool m_finished{ false };
};

}  // namespace pizi
