#include "compress.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <libdeflate.h>
#include <zlib.h>

#include "common.hpp"
#include "cpu_topology.hpp"

namespace pizi
{
namespace
{
constexpr size_t MAX_THREADS = 64;

size_t
clamp_threads(size_t threads)
{
    const size_t hardware = std::max<size_t>(1, cpu_topology().logical);
    const size_t requested = threads == 0 ? hardware : threads;
    return std::min(MAX_THREADS, std::max<size_t>(1, requested));
}

struct CountingWriter
{
    FILE* file;
    uint64_t count{ 0 };

    void
    write(const void* data, size_t size)
    {
        write_all(file, data, size);
        count += size;
    }
};

void
read_chunk(FILE* input, size_t chunkSize, std::vector<uint8_t>& buffer,
           size_t& bytesRead, bool& eof)
{
    buffer.resize(chunkSize);
    bytesRead = std::fread(buffer.data(), 1, chunkSize, input);
    if ((bytesRead == 0) && std::ferror(input)) {
        throw std::runtime_error("read error");
    }
    eof = bytesRead < chunkSize && std::feof(input) != 0;
    buffer.resize(bytesRead);
}

void
init_raw_deflate(z_stream& zs, int level)
{
    std::memset(&zs, 0, sizeof(zs));
    const int result = deflateInit2(&zs, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
    if (result != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
}

// Compress one independent chunk.  Non-final chunks end with a byte-aligned
// empty stored block (Z_SYNC_FLUSH); the final chunk ends with Z_FINISH.
void
compress_job(z_stream& zs,
             const std::vector<uint8_t>& input,
             bool last,
             std::vector<uint8_t>& output)
{
    if (deflateReset(&zs) != Z_OK) {
        throw std::runtime_error("deflateReset failed");
    }

    const uLong bound = deflateBound(&zs, static_cast<uLong>(input.size()));
    output.resize(std::max<size_t>(static_cast<size_t>(bound) + 64, 64));

    zs.next_in = const_cast<Bytef*>(input.data());
    zs.avail_in = static_cast<uInt>(input.size());
    zs.next_out = output.data();
    zs.avail_out = static_cast<uInt>(output.size());

    const int flush = last ? Z_FINISH : Z_SYNC_FLUSH;
    for (;;) {
        const int result = deflate(&zs, flush);
        if (result == Z_STREAM_ERROR) {
            throw std::runtime_error("deflate failed");
        }
        if (last) {
            if (result == Z_STREAM_END) {
                break;
            }
        } else if ((zs.avail_in == 0) && (zs.avail_out > 0)) {
            break;
        }
        if (zs.avail_out == 0) {
            const size_t used = output.size();
            const size_t nextSize = used > (std::numeric_limits<size_t>::max() / 2)
                                        ? used + (1U << 20)
                                        : used * 2;
            output.resize(nextSize);
            zs.next_out = output.data() + used;
            zs.avail_out = static_cast<uInt>(output.size() - used);
        }
    }
    output.resize(output.size() - zs.avail_out);
}

struct Slot
{
    std::vector<uint8_t> input;
    std::vector<uint8_t> output;
    bool last{ false };
    bool done{ false };
};

class ParallelDeflate
{
public:
    ParallelDeflate(size_t threads, int level) :
        m_threads(threads),
        m_level(level),
        m_window(std::max<size_t>(4, threads * 2 + 2)),
        m_slots(m_window),
        m_workers(threads)
    {
        try {
            for (size_t i = 0; i < m_threads; ++i) {
                m_workers[i] = std::thread([this] { worker_loop(); });
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_work.notify_all();
            m_done.notify_all();
            for (auto& worker : m_workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
            throw;
        }
    }

    ~ParallelDeflate()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_work.notify_all();
        m_done.notify_all();
        for (auto& worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    ParallelDeflate(const ParallelDeflate&) = delete;
    ParallelDeflate& operator=(const ParallelDeflate&) = delete;

    void
    submit(size_t index,
           std::vector<uint8_t>& input,
           bool last)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_error != nullptr) {
                throw std::runtime_error("compression failed");
            }
            auto& slot = m_slots[index];
            // Swap instead of move so the caller keeps a reusable buffer.
            slot.input.swap(input);
            slot.output.clear();
            slot.last = last;
            slot.done = false;
            m_ready.push_back(index);
        }
        m_work.notify_one();
    }

    bool
    wait(size_t index, std::vector<uint8_t>& output)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_done.wait(lock, [this, index] {
            return (m_error != nullptr) || m_slots[index].done;
        });
        if (m_error != nullptr) {
            std::rethrow_exception(m_error);
        }
        output.swap(m_slots[index].output);
        const bool last = m_slots[index].last;
        m_slots[index].done = false;
        return last;
    }

private:
    void
    worker_loop()
    {
        z_stream zs{};
        bool initialized = false;
        try {
            init_raw_deflate(zs, m_level);
            initialized = true;
        } catch (...) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_error = std::current_exception();
            m_done.notify_one();
            return;
        }

        for (;;) {
            size_t index = 0;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_work.wait(lock, [this] {
                    return m_stop || (m_error != nullptr) || !m_ready.empty();
                });
                if (m_stop || (m_error != nullptr)) {
                    break;
                }
                index = m_ready.front();
                m_ready.pop_front();
            }

            try {
                auto& slot = m_slots[index];
                compress_job(zs, slot.input, slot.last, slot.output);
                std::lock_guard<std::mutex> lock(m_mutex);
                slot.input.clear();
                slot.done = true;
                m_done.notify_one();
            } catch (...) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_error = std::current_exception();
                m_done.notify_one();
                break;
            }
        }
        if (initialized) {
            deflateEnd(&zs);
        }
    }

    size_t m_threads;
    int m_level;
    size_t m_window;
    std::vector<Slot> m_slots;
    std::vector<std::thread> m_workers;
    std::mutex m_mutex;
    std::condition_variable m_work;
    std::condition_variable m_done;
    std::deque<size_t> m_ready;
    bool m_stop{ false };
    std::exception_ptr m_error;
};

CompressResult
compress_libdeflate(FILE* input, uint64_t inputSize, int level, CountingWriter& writer)
{
    std::vector<uint8_t> data(static_cast<size_t>(inputSize));
    size_t total = 0;
    while (total < data.size()) {
        const size_t n = std::fread(data.data() + total, 1, data.size() - total, input);
        if (n == 0) {
            if (std::ferror(input)) {
                throw std::runtime_error("read error");
            }
            throw std::runtime_error("unexpected end of input");
        }
        total += n;
    }
    uint8_t extra = 0;
    if (std::fread(&extra, 1, 1, input) != 0) {
        throw std::runtime_error("input grew while reading");
    }
    data.resize(total);

    const uint32_t crc = crc32_update(0, data.data(), data.size());
    auto* compressor = libdeflate_alloc_compressor(level);
    if (compressor == nullptr) {
        throw std::runtime_error("libdeflate_alloc_compressor failed");
    }
    const size_t bound = libdeflate_deflate_compress_bound(compressor, data.size());
    std::vector<uint8_t> compressed(bound);
    const size_t compressedSize = libdeflate_deflate_compress(
        compressor, data.data(), data.size(), compressed.data(), compressed.size());
    libdeflate_free_compressor(compressor);
    if ((compressedSize == 0) && !data.empty()) {
        throw std::runtime_error("libdeflate compression failed");
    }
    writer.write(compressed.data(), compressedSize);
    return { data.size(), compressedSize, crc, {} };
}

}  // namespace

CompressResult
compress_deflate(FILE* input,
                 uint64_t inputSize,
                 FILE* output,
                 int level,
                 size_t threads,
                 size_t chunkSize)
{
    if (chunkSize < 16384) {
        chunkSize = 16384;
    }
    if (chunkSize > (1ULL << 30)) {
        chunkSize = 1ULL << 30;
    }
    const size_t nThreads = clamp_threads(threads);
    CountingWriter writer{ output, 0 };

    // A single independent chunk needs no sync points and is fastest with
    // libdeflate.  This includes empty entries and small files.
    if ((inputSize != std::numeric_limits<uint64_t>::max())
        && (inputSize <= chunkSize)) {
        return compress_libdeflate(input, inputSize, level, writer);
    }

    struct Pending
    {
        std::vector<uint8_t> data;
        uint32_t crc{ 0 };
    };

    auto readNext = [&](Pending& pending) -> bool {
        size_t bytesRead = 0;
        bool eof = false;
        read_chunk(input, chunkSize, pending.data, bytesRead, eof);
        if (pending.data.empty() && eof) {
            return false;
        }
        pending.crc = crc32_update(0, pending.data.data(), pending.data.size());
        return true;
    };

    Pending pending;
    if (!readNext(pending)) {
        // Unknown-size empty input: emit an empty final DEFLATE block.
        std::vector<uint8_t> empty;
        std::vector<uint8_t> compressed;
        z_stream zs{};
        init_raw_deflate(zs, level);
        compress_job(zs, empty, true, compressed);
        deflateEnd(&zs);
        writer.write(compressed.data(), compressed.size());
        return { 0, writer.count, 0, {} };
    }

    Pending next;
    bool haveNext = readNext(next);

    auto advance = [&]() {
        pending.data.swap(next.data);
        pending.crc = next.crc;
    };

    if (nThreads == 1) {
        z_stream zs{};
        init_raw_deflate(zs, level);
        std::vector<uint8_t> compressed;
        uint64_t totalUncompressed = 0;
        uint32_t totalCrc = 0;
        std::vector<uint64_t> chunkOffsets;
        try {
            for (;;) {
                const bool last = !haveNext;
                compress_job(zs, pending.data, last, compressed);
                writer.write(compressed.data(), compressed.size());
                chunkOffsets.push_back(writer.count);
                totalCrc = crc32_update(totalCrc, pending.data.data(), pending.data.size());
                totalUncompressed += pending.data.size();
                if (last) {
                    break;
                }
                advance();
                haveNext = readNext(next);
            }
            deflateEnd(&zs);
        } catch (...) {
            deflateEnd(&zs);
            throw;
        }
        if (!chunkOffsets.empty() && chunkOffsets.back() == writer.count) {
            chunkOffsets.pop_back();
        }
        return { totalUncompressed, writer.count, totalCrc, std::move(chunkOffsets) };
    }

    ParallelDeflate pipeline(nThreads, level);
    const size_t window = nThreads * 2 + 2;
    uint64_t totalUncompressed = 0;
    uint32_t totalCrc = 0;
    uint64_t submitIndex = 0;
    uint64_t writeIndex = 0;
    std::vector<uint64_t> chunkOffsets;

    auto submit = [&](Pending& item, bool last) {
        const size_t slot = static_cast<size_t>(submitIndex % window);
        totalCrc = crc32_update(totalCrc, item.data.data(), item.data.size());
        totalUncompressed += item.data.size();
        pipeline.submit(slot, item.data, last);
        ++submitIndex;
    };

    std::vector<uint8_t> compressed;
    auto drain = [&](bool waitAll) {
        while (writeIndex < submitIndex) {
            if (!waitAll && (submitIndex - writeIndex) < window) {
                break;
            }
            pipeline.wait(static_cast<size_t>(writeIndex % window), compressed);
            writer.write(compressed.data(), compressed.size());
            chunkOffsets.push_back(writer.count);
            ++writeIndex;
        }
    };

    for (;;) {
        const bool last = !haveNext;
        submit(pending, last);
        if (last) {
            break;
        }
        advance();
        haveNext = readNext(next);
        drain(false);
    }
    drain(true);

    if (!chunkOffsets.empty() && chunkOffsets.back() == writer.count) {
        chunkOffsets.pop_back();
    }
    return { totalUncompressed, writer.count, totalCrc, std::move(chunkOffsets) };
}

}  // namespace pizi
