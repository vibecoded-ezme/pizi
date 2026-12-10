#include "zip_write.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>

#include "compress.hpp"
#include "cpu_topology.hpp"

namespace pizi
{
namespace
{
constexpr uint32_t LOCAL_HEADER_SIGNATURE = 0x04034b50U;
constexpr uint32_t CENTRAL_HEADER_SIGNATURE = 0x02014b50U;
constexpr uint32_t DATA_DESCRIPTOR_SIGNATURE = 0x08074b50U;
constexpr uint32_t ZIP64_EOCD_SIGNATURE = 0x06064b50U;
constexpr uint32_t ZIP64_LOCATOR_SIGNATURE = 0x07064b50U;
constexpr uint32_t EOCD_SIGNATURE = 0x06054b50U;
constexpr uint16_t FLAG_DATA_DESCRIPTOR = 0x0008;
constexpr uint16_t FLAG_UTF8 = 0x0800;
constexpr uint64_t ZIP64_THRESHOLD = 0xFFFFFFFFULL - (16ULL << 20);


std::string
filename_utf8(const fs::path& path)
{
    return path_to_utf8(path.filename());
}

// Single decision rule for automatic method selection, shared by the
// precompressed (small-file) and streamed (large-file) paths: in auto mode a
// stored entry is used whenever compression does not make the data smaller.
// The chunk table is stored in a single ZIP extra field, whose payload length
// is a 16-bit value, and each entry costs 4 bytes (8 for archives that may
// exceed 4 GiB).  Entries larger than what the requested chunk size can cover
// need larger chunks; otherwise the table would not fit and the archive would
// silently lose parallel decoding.
uint64_t
chunk_size_for(uint64_t entrySize, uint64_t requested)
{
    // Worst-case extra field: 4 header bytes, 10 fixed payload bytes, the
    // chunk offsets, a ZIP64 size record (24) and a ZIP64 offset record (12),
    // plus the 9-byte timestamp field.
    constexpr uint64_t MAX_NARROW_CHUNKS = 16369;  // 4-byte offsets
    constexpr uint64_t MAX_WIDE_CHUNKS = 8184;     // 8-byte offsets
    if (entrySize == 0) {
        return requested;
    }
    const uint64_t maxChunks = entrySize >= ZIP64_THRESHOLD
        ? MAX_WIDE_CHUNKS
        : MAX_NARROW_CHUNKS;
    // Round up without `entrySize + maxChunks - 1`, which can overflow.
    const uint64_t minimum = entrySize / maxChunks
        + ((entrySize % maxChunks) != 0 ? 1 : 0);
    return std::max(requested, minimum);
}

bool
store_in_auto_mode(const WriteOptions& options,
                   uint64_t compressedSize,
                   uint64_t uncompressedSize)
{
    return options.method == Method::Auto
        && options.level > 0
        && compressedSize >= uncompressedSize;
}

}  // namespace

ZipWriter::ZipWriter(const fs::path& path, const WriteOptions& options) :
    m_target(path),
    m_options(options)
{
    if (m_options.level < 0) {
        m_options.level = 0;
    }
    if (m_options.level > 12) {
        m_options.level = 12;
    }
    if (m_options.chunkSize < 16384) {
        m_options.chunkSize = 16384;
    }
    // The reader rejects chunk tables above 128 MiB, so a larger size would
    // only lose parallel decoding.
    if (m_options.chunkSize > (128ULL << 20)) {
        m_options.chunkSize = 128ULL << 20;
    }
    if (m_options.threads == 0) {
        m_options.threads = std::max<size_t>(1, cpu_topology().logical);
    }
    m_options.threads = std::min<size_t>(64, std::max<size_t>(1, m_options.threads));

    std::error_code error;
    if (fs::exists(m_target, error)) {
        if (!m_options.force) {
            throw std::runtime_error("output exists: " + m_target.string() + " (use -f)");
        }
        if (fs::is_directory(m_target, error)) {
            throw std::runtime_error("output is a directory: " + m_target.string());
        }
    }

    m_file = open_temp_file(m_target, m_temp);

    std::error_code canonicalError;
    m_targetCanonical = fs::weakly_canonical(m_target, canonicalError);
    if (canonicalError) {
        m_targetCanonical.clear();
    }
    m_tempCanonical = fs::weakly_canonical(m_temp, canonicalError);
    if (canonicalError) {
        m_tempCanonical.clear();
    }
}

ZipWriter::~ZipWriter()
{
    if (m_file != nullptr) {
        std::fclose(m_file);
        m_file = nullptr;
    }
    if (!m_finished) {
        remove_quiet(m_temp);
    }
}

bool
ZipWriter::is_own_output(const fs::path& path) const
{
    std::error_code error;
    const auto a = fs::weakly_canonical(path, error);
    if (error) {
        return false;
    }
    if (!m_targetCanonical.empty() && a == m_targetCanonical) {
        return true;
    }
    return !m_tempCanonical.empty() && a == m_tempCanonical;
}

void
ZipWriter::collect_path(const fs::path& path, std::vector<PendingEntry>& entries)
{
    std::error_code error;
    const auto linkStatus = fs::symlink_status(path, error);
    if (error) {
        throw std::runtime_error("cannot inspect '" + path.string() + "': " + error.message());
    }
    if (fs::is_symlink(linkStatus)) {
        throw std::runtime_error("symlink inputs are not supported: " + path.string());
    }
    const auto status = fs::status(path, error);
    if (error) {
        throw std::runtime_error("cannot inspect '" + path.string() + "': " + error.message());
    }
    if (is_own_output(path)) {
        throw std::runtime_error("refusing to archive the output archive: " + path.string());
    }
    std::string name = filename_utf8(path);
    if (name.empty()) {
        name = "archive";
    }
    if (fs::is_directory(status)) {
        collect_tree(path, name, entries);
    } else if (fs::is_regular_file(status)) {
        entries.push_back({ path, name, file_info(path), false });
    } else {
        throw std::runtime_error("unsupported input type: " + path.string());
    }
}

void
ZipWriter::collect_tree(const fs::path& path, const std::string& name,
                        std::vector<PendingEntry>& entries)
{
    FileInfo info = file_info(path);
    std::string directoryName = name;
    if (directoryName.empty() || directoryName.back() != '/') {
        directoryName.push_back('/');
    }
    entries.push_back({ path, directoryName, info, true });

    std::vector<fs::directory_entry> children;
    std::error_code error;
    for (fs::directory_iterator it(path, error), end; !error && it != end; it.increment(error)) {
        children.push_back(*it);
    }
    if (error) {
        throw std::runtime_error("cannot list '" + path.string() + "': " + error.message());
    }
    std::sort(children.begin(), children.end(),
              [](const fs::directory_entry& a, const fs::directory_entry& b) {
                  return a.path().filename().u8string() < b.path().filename().u8string();
              });
    for (const auto& child : children) {
        if (is_own_output(child.path())) {
            continue;
        }
        std::error_code childError;
        const auto linkStatus = fs::symlink_status(child.path(), childError);
        if (childError) {
            throw std::runtime_error("cannot inspect '" + child.path().string() + "': " + childError.message());
        }
        if (fs::is_symlink(linkStatus)) {
            if (m_options.verbose) {
                std::fprintf(stderr, "pizi: skipping symlink: %s\n", child.path().string().c_str());
            }
            continue;
        }
        const auto status = fs::status(child.path(), childError);
        if (childError) {
            throw std::runtime_error("cannot inspect '" + child.path().string() + "': " + childError.message());
        }
        const std::string childName = name + "/" + filename_utf8(child.path());
        if (fs::is_directory(status)) {
            collect_tree(child.path(), childName, entries);
        } else if (fs::is_regular_file(status)) {
            entries.push_back({ child.path(), childName, file_info(child.path()), false });
        } else if (m_options.verbose) {
            std::fprintf(stderr, "pizi: skipping unsupported entry: %s\n", child.path().string().c_str());
        }
    }
}

void
ZipWriter::add_paths(const std::vector<fs::path>& paths)
{
    std::vector<PendingEntry> entries;
    for (const auto& path : paths) {
        collect_path(path, entries);
    }

    const bool compressFiles = (m_options.method != Method::Store) && (m_options.level > 0);
    std::vector<size_t> small;
    uint64_t smallTotal = 0;
    if (compressFiles && (m_options.threads > 1)) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].isDirectory && entries[i].info.size <= (8ULL << 20)) {
                small.push_back(i);
                smallTotal += entries[i].info.size;
            }
        }
    }

    std::vector<Precompressed> precompressed(entries.size());
    if (small.size() >= 2 && smallTotal <= (512ULL << 20)) {
        const size_t jobs = std::min(small.size(), m_options.threads);
        const size_t perJob = std::max<size_t>(1, m_options.threads / jobs);
        std::atomic<size_t> next{ 0 };
        std::atomic<bool> aborted{ false };
        std::mutex errorMutex;
        std::exception_ptr error;
        std::vector<std::thread> workers;
        workers.reserve(jobs);
        try {
            for (size_t worker = 0; worker < jobs; ++worker) {
                workers.emplace_back([&] {
                    for (;;) {
                        const size_t position = next.fetch_add(1);
                        if (position >= small.size() || aborted.load()) {
                            return;
                        }
                        const size_t index = small[position];
                        Precompressed result;
                        FILE* input = nullptr;
                        FILE* output = nullptr;
                        try {
                            input = open_file(entries[index].path, "rb");
                            output = open_temp_file(m_target, result.temp);
                            const uint64_t chunkSize = chunk_size_for(
                                entries[index].info.size, m_options.chunkSize);
                            const CompressResult compressed = compress_deflate(
                                input, entries[index].info.size, output, m_options.level,
                                perJob, static_cast<size_t>(chunkSize));
                            std::fclose(input);
                            input = nullptr;
                            if (std::fflush(output) != 0 || std::fclose(output) != 0) {
                                output = nullptr;
                                throw std::runtime_error("failed to write temporary compressed data");
                            }
                            output = nullptr;
                            result.compressedSize = compressed.compressedSize;
                            result.uncompressedSize = compressed.uncompressedSize;
                            result.crc = compressed.crc;
                            result.chunkSize = chunkSize;
                            result.chunkOffsets = compressed.chunkOffsets;
                            result.ready = true;
                            precompressed[index] = std::move(result);
                        } catch (...) {
                            if (input != nullptr) {
                                std::fclose(input);
                            }
                            if (output != nullptr) {
                                std::fclose(output);
                            }
                            if (!result.temp.empty()) {
                                remove_quiet(result.temp);
                            }
                            std::lock_guard<std::mutex> lock(errorMutex);
                            if (error == nullptr) {
                                error = std::current_exception();
                            }
                            aborted.store(true);
                            return;
                        }
                    }
                });
            }
        } catch (...) {
            aborted.store(true);
            for (auto& worker : workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
            for (auto& item : precompressed) {
                if (!item.temp.empty()) {
                    remove_quiet(item.temp);
                }
            }
            throw;
        }
        for (auto& worker : workers) {
            worker.join();
        }
        if (error != nullptr) {
            for (auto& item : precompressed) {
                if (!item.temp.empty()) {
                    remove_quiet(item.temp);
                }
            }
            std::rethrow_exception(error);
        }
    }

    try {
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
            if (entry.isDirectory) {
                add_directory(entry.name, entry.info);
            } else if (precompressed[i].ready) {
                write_precompressed(entry, precompressed[i]);
            } else {
                add_file(entry.path, entry.name, entry.info);
            }
        }
    } catch (...) {
        for (auto& item : precompressed) {
            if (!item.temp.empty()) {
                remove_quiet(item.temp);
            }
        }
        throw;
    }
    for (auto& item : precompressed) {
        if (!item.temp.empty()) {
            remove_quiet(item.temp);
        }
    }
}

void
ZipWriter::add_path(const fs::path& path)
{
    add_paths({ path });
}

void
ZipWriter::write_precompressed(const PendingEntry& pending, const Precompressed& data)
{
    CentralEntry entry;
    entry.name = pending.name;
    entry.mtime = pending.info.mtime;
    entry.crc = data.crc;
    const bool store = store_in_auto_mode(m_options, data.compressedSize,
                                          data.uncompressedSize);
    entry.method = store ? 0 : 8;
    entry.flags = FLAG_UTF8;
    entry.compressedSize = store ? data.uncompressedSize : data.compressedSize;
    entry.uncompressedSize = data.uncompressedSize;
    entry.zip64 = entry.uncompressedSize >= ZIP64_THRESHOLD
        || entry.compressedSize >= ZIP64_THRESHOLD;
    entry.versionNeeded = entry.zip64 ? 45 : 20;
    entry.externalAttributes = (pending.info.mode & 0xFFFFU) << 16U;
    entry.localOffset = m_offset;
    entry.independent = !store;
    entry.chunkSize = store ? 0 : data.chunkSize;
    entry.chunkOffsets = store ? std::vector<uint64_t>{} : data.chunkOffsets;
    dos_datetime(pending.info.mtime, entry.dosDate, entry.dosTime);

    std::vector<uint8_t> extra;
    write_extra_fields(entry, true, extra);
    uint8_t header[30]{};
    store_u32(header, LOCAL_HEADER_SIGNATURE);
    store_u16(header + 4, entry.versionNeeded);
    store_u16(header + 6, entry.flags);
    store_u16(header + 8, entry.method);
    store_u16(header + 10, entry.dosTime);
    store_u16(header + 12, entry.dosDate);
    store_u32(header + 14, entry.crc);
    store_u32(header + 18, entry.zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.compressedSize));
    store_u32(header + 22, entry.zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.uncompressedSize));
    store_u16(header + 26, static_cast<uint16_t>(entry.name.size()));
    store_u16(header + 28, static_cast<uint16_t>(extra.size()));
    write_all(m_file, header, sizeof(header));
    m_offset += sizeof(header);
    write_all(m_file, entry.name.data(), entry.name.size());
    m_offset += entry.name.size();
    write_all(m_file, extra.data(), extra.size());
    m_offset += extra.size();

    FILE* source = open_file(store ? pending.path : data.temp, "rb");
    try {
        constexpr size_t BUFFER_SIZE = 1U << 20;
        std::unique_ptr<uint8_t[]> buffer(new uint8_t[BUFFER_SIZE]);
        uint64_t remaining = entry.compressedSize;
        uint32_t crc = 0;
        while (remaining > 0) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, BUFFER_SIZE));
            read_exact(source, buffer.get(), n);
            if (store) {
                crc = crc32_update(crc, buffer.get(), n);
            }
            write_all(m_file, buffer.get(), n);
            m_offset += n;
            remaining -= n;
        }
        if (store && (crc != data.crc)) {
            throw std::runtime_error("input changed while reading: " + pending.path.string());
        }
        std::fclose(source);
    } catch (...) {
        std::fclose(source);
        throw;
    }
    m_entries.push_back(entry);
    if (m_options.verbose) {
        std::fprintf(stderr, "%s: %llu -> %llu bytes\n", entry.name.c_str(),
                     static_cast<unsigned long long>(entry.uncompressedSize),
                     static_cast<unsigned long long>(entry.compressedSize));
    }
}



void
ZipWriter::add_directory(const std::string& name, const FileInfo& info)
{
    CentralEntry entry;
    entry.name = name;
    entry.method = 0;
    entry.flags = FLAG_UTF8;
    entry.versionNeeded = 20;
    entry.externalAttributes = ((info.mode & 0xFFFFU) << 16U) | 0x10U;
    entry.mtime = info.mtime;
    dos_datetime(info.mtime, entry.dosDate, entry.dosTime);
    entry.localOffset = m_offset;

    std::vector<uint8_t> extra;
    write_extra_fields(entry, true, extra);
    write_local_header(entry, extra.size());
    write_all(m_file, extra.data(), extra.size());
    m_offset += extra.size();
    m_entries.push_back(entry);
}

void
ZipWriter::write_local_header(const CentralEntry& entry, size_t extraSize)
{
    if (entry.name.size() > 0xFFFF || extraSize > 0xFFFF) {
        throw std::runtime_error("ZIP name or extra field is too large: " + entry.name);
    }
    uint8_t header[30]{};
    store_u32(header, LOCAL_HEADER_SIGNATURE);
    store_u16(header + 4, entry.versionNeeded);
    store_u16(header + 6, entry.flags);
    store_u16(header + 8, entry.method);
    store_u16(header + 10, entry.dosTime);
    store_u16(header + 12, entry.dosDate);
    store_u32(header + 14, entry.crc);
    const bool descriptor = (entry.flags & FLAG_DATA_DESCRIPTOR) != 0;
    if (descriptor) {
        store_u32(header + 18, entry.zip64 ? 0xFFFFFFFFU : 0U);
        store_u32(header + 22, entry.zip64 ? 0xFFFFFFFFU : 0U);
    } else {
        store_u32(header + 18, entry.zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.compressedSize));
        store_u32(header + 22, entry.zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.uncompressedSize));
    }
    store_u16(header + 26, static_cast<uint16_t>(entry.name.size()));
    store_u16(header + 28, static_cast<uint16_t>(extraSize));
    write_all(m_file, header, sizeof(header));
    m_offset += sizeof(header);
    write_all(m_file, entry.name.data(), entry.name.size());
    m_offset += entry.name.size();
}

void
ZipWriter::write_extra_fields(const CentralEntry& entry, bool local, std::vector<uint8_t>& extra)
{
    extra.clear();
    const bool needSizes = entry.zip64
        || entry.uncompressedSize >= 0xFFFFFFFFULL
        || entry.compressedSize >= 0xFFFFFFFFULL;
    const bool needOffset = !local && (entry.localOffset >= 0xFFFFFFFFULL);
    const size_t payload = (needSizes ? 16 : 0) + (needOffset ? 8 : 0);
    if (payload > 0) {
        const size_t base = extra.size();
        extra.resize(base + 4 + payload, 0);
        store_u16(extra.data() + base, 0x0001);
        store_u16(extra.data() + base + 2, static_cast<uint16_t>(payload));
        uint8_t* p = extra.data() + base + 4;
        const bool descriptor = (entry.flags & FLAG_DATA_DESCRIPTOR) != 0;
        if (needSizes) {
            if (!local || !descriptor) {
                store_u64(p, entry.uncompressedSize);
                store_u64(p + 8, entry.compressedSize);
            }
            p += 16;
        }
        if (needOffset) {
            store_u64(p, entry.localOffset);
        }
    }

    if (!local && entry.independent && !entry.chunkOffsets.empty()) {
        const bool wide = entry.compressedSize > 0xFFFFFFFFULL;
        const size_t width = wide ? 8 : 4;
        const size_t chunkPayload = 10 + entry.chunkOffsets.size() * width;
        if ((chunkPayload + extra.size() + 4 + 9) <= 0xFFFF) {
            const size_t base = extra.size();
            extra.resize(base + 4 + chunkPayload, 0);
            store_u16(extra.data() + base, 0x707A);
            store_u16(extra.data() + base + 2, static_cast<uint16_t>(chunkPayload));
            uint8_t* p = extra.data() + base + 4;
            p[0] = 1;  // version
            p[1] = static_cast<uint8_t>(0x01 | (wide ? 0x02 : 0x00));
            store_u32(p + 2, static_cast<uint32_t>(entry.chunkSize));
            store_u32(p + 6, static_cast<uint32_t>(entry.chunkOffsets.size()));
            p += 10;
            for (uint64_t offset : entry.chunkOffsets) {
                if (wide) {
                    store_u64(p, offset);
                    p += 8;
                } else {
                    store_u32(p, static_cast<uint32_t>(offset));
                    p += 4;
                }
            }
        } else {
            throw std::runtime_error("chunk table for '" + entry.name
                                     + "' does not fit in a ZIP extra field");
        }
    }

    uint8_t timestamp[9];
    const size_t timestampSize = build_timestamp_extra(timestamp, sizeof(timestamp), entry.mtime);
    if (timestampSize != 0) {
        const size_t base = extra.size();
        extra.resize(base + timestampSize);
        std::memcpy(extra.data() + base, timestamp, timestampSize);
    }
}

void
ZipWriter::add_file(const fs::path& path, const std::string& name, const FileInfo& info)
{
    FILE* input = open_file(path, "rb");
    try {
        CentralEntry entry;
        entry.name = name;
        entry.mtime = info.mtime;
        entry.uncompressedSize = info.size;
        entry.zip64 = info.size >= ZIP64_THRESHOLD;
        entry.externalAttributes = (info.mode & 0xFFFFU) << 16U;
        entry.localOffset = m_offset;
        entry.flags = FLAG_UTF8 | FLAG_DATA_DESCRIPTOR;
        dos_datetime(info.mtime, entry.dosDate, entry.dosTime);

        const bool store = (m_options.method == Method::Store) || (m_options.level <= 0);
        entry.method = store ? 0 : 8;
        entry.versionNeeded = entry.zip64 ? 45 : 20;

        std::vector<uint8_t> extra;
        write_extra_fields(entry, true, extra);

        write_local_header(entry, extra.size());
        write_all(m_file, extra.data(), extra.size());
        m_offset += extra.size();

        constexpr size_t BUFFER_SIZE = 1U << 20;
        std::unique_ptr<uint8_t[]> buffer;
        if (store) {
            buffer.reset(new uint8_t[BUFFER_SIZE]);
            uint32_t crc = 0;
            uint64_t total = 0;
            for (;;) {
                const size_t n = std::fread(buffer.get(), 1, BUFFER_SIZE, input);
                if (n == 0) {
                    if (std::ferror(input)) {
                        throw std::runtime_error("read error: " + path.string());
                    }
                    break;
                }
                crc = crc32_update(crc, buffer.get(), n);
                total += n;
                write_all(m_file, buffer.get(), n);
                m_offset += n;
            }
            if (total != entry.uncompressedSize) {
                throw std::runtime_error("input changed while reading: " + path.string());
            }
            entry.crc = crc;
            entry.compressedSize = total;
            entry.uncompressedSize = total;
        } else {
            const uint64_t payloadOffset = m_offset;
            const uint64_t chunkSize = chunk_size_for(info.size, m_options.chunkSize);
            const CompressResult result = compress_deflate(
                input, info.size, m_file, m_options.level, m_options.threads,
                static_cast<size_t>(chunkSize));
            entry.crc = result.crc;
            entry.uncompressedSize = result.uncompressedSize;
            entry.compressedSize = result.compressedSize;
            entry.independent = true;
            entry.chunkSize = chunkSize;
            entry.chunkOffsets = result.chunkOffsets;
            m_offset += result.compressedSize;

            if (store_in_auto_mode(m_options, result.compressedSize,
                                   result.uncompressedSize)) {
                // Auto mode: compression did not shrink the data.  Rewrite the
                // entry as stored so the streamed and precompressed paths make
                // exactly the same decision.
                if (file_seek(input, 0) != 0) {
                    throw std::runtime_error("cannot rewind input: " + path.string());
                }
                if (file_seek(m_file, payloadOffset) != 0) {
                    throw std::runtime_error("cannot seek output: " + path.string());
                }
                buffer.reset(new uint8_t[BUFFER_SIZE]);
                uint32_t crc = 0;
                uint64_t total = 0;
                for (;;) {
                    const size_t n = std::fread(buffer.get(), 1, BUFFER_SIZE, input);
                    if (n == 0) {
                        if (std::ferror(input)) {
                            throw std::runtime_error("read error: " + path.string());
                        }
                        break;
                    }
                    crc = crc32_update(crc, buffer.get(), n);
                    total += n;
                    write_all(m_file, buffer.get(), n);
                }
                if ((total != result.uncompressedSize) || (crc != result.crc)) {
                    throw std::runtime_error("input changed while reading: " + path.string());
                }
                truncate_file(m_file, payloadOffset + total);
                m_offset = payloadOffset + total;

                entry.method = 0;
                entry.crc = crc;
                entry.compressedSize = total;
                entry.uncompressedSize = total;
                entry.independent = false;
                entry.chunkOffsets.clear();

                // The local header was written before compression; patch its
                // method field now that the entry is stored.
                if (file_seek(m_file, entry.localOffset + 8) != 0) {
                    throw std::runtime_error("cannot seek output: " + path.string());
                }
                write_u16(m_file, 0);
                if (file_seek(m_file, m_offset) != 0) {
                    throw std::runtime_error("cannot seek output: " + path.string());
                }
            }

            if (((entry.uncompressedSize >= ZIP64_THRESHOLD)
                 || (entry.compressedSize >= 0xFFFFFFFFULL)) && !entry.zip64) {
                throw std::runtime_error("entry grew into ZIP64 range unexpectedly: " + path.string());
            }
        }
        write_data_descriptor(entry);
        std::fclose(input);
        input = nullptr;
        m_entries.push_back(entry);
        if (m_options.verbose) {
            std::fprintf(stderr, "%s: %llu -> %llu bytes\n", name.c_str(),
                         static_cast<unsigned long long>(entry.uncompressedSize),
                         static_cast<unsigned long long>(entry.compressedSize));
        }

    } catch (...) {
        if (input != nullptr) {
            std::fclose(input);
        }
        throw;
    }
}

void
ZipWriter::write_data_descriptor(const CentralEntry& entry)
{
    write_u32(m_file, DATA_DESCRIPTOR_SIGNATURE);
    m_offset += 4;
    write_u32(m_file, entry.crc);
    m_offset += 4;
    if (entry.zip64) {
        write_u64(m_file, entry.compressedSize);
        write_u64(m_file, entry.uncompressedSize);
        m_offset += 16;
    } else {
        write_u32(m_file, static_cast<uint32_t>(entry.compressedSize));
        write_u32(m_file, static_cast<uint32_t>(entry.uncompressedSize));
        m_offset += 8;
    }
}

void
ZipWriter::write_central_directory()
{
    const uint64_t centralOffset = m_offset;
    for (auto& entry : m_entries) {
        std::vector<uint8_t> extra;
        write_extra_fields(entry, false, extra);
        if (entry.name.size() > 0xFFFF || extra.size() > 0xFFFF) {
            throw std::runtime_error("ZIP name or extra field is too large: " + entry.name);
        }

        uint8_t header[46]{};
        store_u32(header, CENTRAL_HEADER_SIGNATURE);
        store_u16(header + 4, entry.zip64 ? 0x032DU : 0x031EU);
        store_u16(header + 6, entry.versionNeeded);
        store_u16(header + 8, entry.flags);
        store_u16(header + 10, entry.method);
        store_u16(header + 12, entry.dosTime);
        store_u16(header + 14, entry.dosDate);
        store_u32(header + 16, entry.crc);
        const bool needSize64 = entry.zip64
            || entry.compressedSize >= 0xFFFFFFFFULL
            || entry.uncompressedSize >= 0xFFFFFFFFULL;
        const bool needOffset64 = entry.localOffset >= 0xFFFFFFFFULL;
        store_u32(header + 20, needSize64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.compressedSize));
        store_u32(header + 24, needSize64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.uncompressedSize));
        store_u16(header + 28, static_cast<uint16_t>(entry.name.size()));
        store_u16(header + 30, static_cast<uint16_t>(extra.size()));
        store_u16(header + 32, 0);
        store_u16(header + 34, 0);
        store_u16(header + 36, 0);
        store_u32(header + 38, entry.externalAttributes);
        store_u32(header + 42, needOffset64 ? 0xFFFFFFFFU : static_cast<uint32_t>(entry.localOffset));

        write_all(m_file, header, sizeof(header));
        m_offset += sizeof(header);
        write_all(m_file, entry.name.data(), entry.name.size());
        m_offset += entry.name.size();
        write_all(m_file, extra.data(), extra.size());
        m_offset += extra.size();
    }
    const uint64_t centralSize = m_offset - centralOffset;

    const bool needZip64 = m_entries.size() >= 0xFFFFULL
        || centralOffset >= 0xFFFFFFFFULL
        || centralSize >= 0xFFFFFFFFULL
        || std::any_of(m_entries.begin(), m_entries.end(),
                       [](const CentralEntry& e) { return e.zip64; });

    if (needZip64) {
        const uint64_t zip64Offset = m_offset;
        uint8_t record[56]{};
        store_u32(record, ZIP64_EOCD_SIGNATURE);
        store_u64(record + 4, 44);
        store_u16(record + 12, 0x032D);
        store_u16(record + 14, 45);
        store_u32(record + 16, 0);
        store_u32(record + 20, 0);
        store_u64(record + 24, m_entries.size());
        store_u64(record + 32, m_entries.size());
        store_u64(record + 40, centralSize);
        store_u64(record + 48, centralOffset);
        write_all(m_file, record, sizeof(record));
        m_offset += sizeof(record);

        uint8_t locator[20]{};
        store_u32(locator, ZIP64_LOCATOR_SIGNATURE);
        store_u32(locator + 4, 0);
        store_u64(locator + 8, zip64Offset);
        store_u32(locator + 16, 1);
        write_all(m_file, locator, sizeof(locator));
        m_offset += sizeof(locator);
    }

    uint8_t eocd[22]{};
    store_u32(eocd, EOCD_SIGNATURE);
    store_u16(eocd + 4, 0);
    store_u16(eocd + 6, 0);
    store_u16(eocd + 8, static_cast<uint16_t>(std::min<uint64_t>(m_entries.size(), 0xFFFF)));
    store_u16(eocd + 10, static_cast<uint16_t>(std::min<uint64_t>(m_entries.size(), 0xFFFF)));
    store_u32(eocd + 12, static_cast<uint32_t>(std::min<uint64_t>(centralSize, 0xFFFFFFFF)));
    store_u32(eocd + 16, static_cast<uint32_t>(std::min<uint64_t>(centralOffset, 0xFFFFFFFF)));
    store_u16(eocd + 20, 0);
    write_all(m_file, eocd, sizeof(eocd));
    m_offset += sizeof(eocd);
}

void
ZipWriter::finish()
{
    if (m_finished) {
        return;
    }
    write_central_directory();
    if (std::fflush(m_file) != 0) {
        throw std::runtime_error("flush failed: " + m_temp.string());
    }
    if (std::fclose(m_file) != 0) {
        m_file = nullptr;
        throw std::runtime_error("close failed: " + m_temp.string());
    }
    m_file = nullptr;
    commit_file(m_temp, m_target, m_options.force);
    m_finished = true;
}

}  // namespace pizi
