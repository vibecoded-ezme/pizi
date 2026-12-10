// Raw DEFLATE decompression engines.
#include "decompress.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <new>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <libdeflate.h>
#include <rapidgzip.hpp>
#include <zlib.h>

#if defined(PIZI_SELECTIVE_MIMALLOC)
    #include <mimalloc.h>
#endif

#include "common.hpp"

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
#if defined(PIZI_SELECTIVE_MIMALLOC)
template<typename T>
struct MimallocAllocator
{
    using value_type = T;

    MimallocAllocator() = default;
    template<typename U>
    MimallocAllocator(const MimallocAllocator<U>&) noexcept {}

    T*
    allocate(std::size_t n)
    {
        if (n > (std::numeric_limits<std::size_t>::max() / sizeof(T))) {
            throw std::bad_alloc();
        }
        void* pointer = mi_malloc(n * sizeof(T));
        if (pointer == nullptr) {
            throw std::bad_alloc();
        }
        return static_cast<T*>(pointer);
    }

    void
    deallocate(T* pointer, std::size_t) noexcept
    {
        mi_free(pointer);
    }

    template<typename U>
    bool
    operator==(const MimallocAllocator<U>&) const noexcept { return true; }

    template<typename U>
    bool
    operator!=(const MimallocAllocator<U>&) const noexcept { return false; }
};

using ChunkBytes = std::vector<uint8_t, MimallocAllocator<uint8_t>>;
#else
using ChunkBytes = std::vector<uint8_t>;
#endif

namespace
{
class GzipWrapperReader final : public rapidgzip::FileReader
{
public:
    GzipWrapperReader(fs::path path,
                      uint64_t dataOffset,
                      uint64_t dataSize,
                      uint32_t crc,
                      uint64_t uncompressedSize) :
        m_path(std::move(path)),
        m_dataOffset(dataOffset),
        m_dataSize(dataSize)
    {
        m_header = { 0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF };
        m_footer.resize(8);
        store_u32(m_footer.data(), crc);
        store_u32(m_footer.data() + 4, static_cast<uint32_t>(uncompressedSize & 0xFFFFFFFFULL));
#if defined(_WIN32)
        const int fd = _wopen(m_path.wstring().c_str(), _O_RDONLY | _O_BINARY);
#else
        const int fd = ::open(m_path.c_str(), O_RDONLY);
#endif
        if (fd < 0) {
            throw std::runtime_error("cannot open archive for decompression: " + m_path.string());
        }
        m_file = std::make_shared<SharedFile>();
        m_file->fd = fd;
    }

    ~GzipWrapperReader() override
    {
        GzipWrapperReader::close();
    }

    [[nodiscard]] rapidgzip::UniqueFileReader
    cloneRaw() const override
    {
#if defined(_WIN32)
        // Windows uses a seek+read pair, so each clone needs its own handle.
        return std::unique_ptr<GzipWrapperReader>(new GzipWrapperReader(
            m_path, m_dataOffset, m_dataSize,
            load_u32(m_footer.data()), load_u32(m_footer.data() + 4)));
#else
        // Share the underlying descriptor: pread-style reads are independent,
        // and this avoids one descriptor per decoder worker.
        return std::unique_ptr<GzipWrapperReader>(new GzipWrapperReader(
            m_path, m_dataOffset, m_dataSize, m_header, m_footer, m_file));
#endif
    }

    void
    close() override
    {
        m_file.reset();
        m_closed = true;
    }

    [[nodiscard]] bool
    closed() const override
    {
        return m_closed;
    }

    [[nodiscard]] bool
    eof() const override
    {
        return m_position >= size();
    }

    [[nodiscard]] bool
    fail() const override
    {
        return false;
    }

    [[nodiscard]] int
    fileno() const override
    {
        return m_file ? m_file->fd : -1;
    }

    [[nodiscard]] bool
    seekable() const override
    {
        return true;
    }

    size_t
    read(char* buffer, size_t nMaxBytesToRead) override
    {
        if (m_closed) {
            throw rapidgzip::ReaderClosed();
        }
        if (nMaxBytesToRead == 0 || eof()) {
            return 0;
        }
        const uint64_t total = static_cast<uint64_t>(m_header.size() + m_dataSize + m_footer.size());
        const size_t available = static_cast<size_t>(std::min<uint64_t>(nMaxBytesToRead, total - m_position));
        size_t copied = 0;
        while (copied < available) {
            const uint64_t virtualOffset = m_position + copied;
            if (virtualOffset < m_header.size()) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(
                    available - copied, m_header.size() - virtualOffset));
                std::memcpy(buffer + copied, m_header.data() + virtualOffset, n);
                copied += n;
            } else if (virtualOffset < m_header.size() + m_dataSize) {
                const uint64_t dataVirtual = virtualOffset - m_header.size();
                const size_t n = static_cast<size_t>(std::min<uint64_t>(
                    available - copied, m_dataSize - dataVirtual));
                read_data(dataVirtual, buffer + copied, n);
                copied += n;
            } else {
                const uint64_t footerVirtual = virtualOffset - m_header.size() - m_dataSize;
                const size_t n = static_cast<size_t>(std::min<uint64_t>(
                    available - copied, m_footer.size() - footerVirtual));
                std::memcpy(buffer + copied, m_footer.data() + footerVirtual, n);
                copied += n;
            }
        }
        m_position += copied;
        return copied;
    }

    size_t
    seek(long long int offset, int origin = SEEK_SET) override
    {
        if (m_closed) {
            throw rapidgzip::ReaderClosed();
        }
        const auto target = resolveOffset(offset, origin);
        if (target < 0 || static_cast<uint64_t>(target) > size()) {
            throw std::invalid_argument("seek outside ZIP entry");
        }
        m_position = static_cast<uint64_t>(target);
        return static_cast<size_t>(m_position);
    }

    [[nodiscard]] std::optional<size_t>
    size() const override
    {
        return static_cast<size_t>(m_header.size() + m_dataSize + m_footer.size());
    }

    [[nodiscard]] size_t
    tell() const override
    {
        return static_cast<size_t>(m_position);
    }

    void
    clearerr() override
    {
    }

private:
    struct SharedFile
    {
        int fd{ -1 };
#if defined(_WIN32)
        mutable std::mutex mutex;
#endif
        ~SharedFile()
        {
            if (fd >= 0) {
#if defined(_WIN32)
                _close(fd);
#else
                ::close(fd);
#endif
            }
        }
    };

    GzipWrapperReader(fs::path path,
                      uint64_t dataOffset,
                      uint64_t dataSize,
                      std::vector<uint8_t> header,
                      std::vector<uint8_t> footer,
                      std::shared_ptr<SharedFile> file) :
        m_path(std::move(path)),
        m_dataOffset(dataOffset),
        m_dataSize(dataSize),
        m_header(std::move(header)),
        m_footer(std::move(footer)),
        m_file(std::move(file))
    {
    }

    void
    read_data(uint64_t offset, char* buffer, size_t size) const
    {
        auto* p = static_cast<uint8_t*>(static_cast<void*>(buffer));
        uint64_t position = m_dataOffset + offset;
        if (!m_file || m_file->fd < 0) {
            throw std::runtime_error("cannot read archive");
        }
#if defined(_WIN32)
        std::lock_guard<std::mutex> lock(m_file->mutex);
#endif
        while (size > 0) {
#if defined(_WIN32)
            if (_lseeki64(m_file->fd, static_cast<__int64>(position), SEEK_SET) < 0) {
                throw std::runtime_error("cannot seek archive");
            }
            const int n = _read(m_file->fd, p, static_cast<unsigned>(std::min<size_t>(size, 1U << 20)));
            if (n <= 0) {
                throw std::runtime_error("cannot read archive");
            }
            const size_t count = static_cast<size_t>(n);
#else
            const ssize_t n = ::pread(m_file->fd, p, size, static_cast<off_t>(position));
            if (n <= 0) {
                throw std::runtime_error("cannot read archive");
            }
            const size_t count = static_cast<size_t>(n);
#endif
            p += count;
            position += count;
            size -= count;
        }
    }

    fs::path m_path;
    uint64_t m_dataOffset{ 0 };
    uint64_t m_dataSize{ 0 };
    std::vector<uint8_t> m_header;
    std::vector<uint8_t> m_footer;
    uint64_t m_position{ 0 };
    std::shared_ptr<SharedFile> m_file;
    bool m_closed{ false };
};



}  // namespace

bool
decompress_libdeflate(FILE* archive, const DeflateStream& stream, FILE* output, bool testOnly)
{
    constexpr uint64_t LIMIT = 256ULL << 20;
    if (stream.compressedSize > LIMIT || stream.uncompressedSize > LIMIT) {
        return false;
    }
    if (file_seek(archive, stream.dataOffset) != 0) {
        throw std::runtime_error("cannot seek archive");
    }
    // unique_ptr<uint8_t[]> default-initialises, unlike std::vector, which
    // value-initialises (zero-fills) both buffers before they are overwritten.
    const size_t compressedSize = static_cast<size_t>(stream.compressedSize);
    const size_t outputSize =
        static_cast<size_t>(std::max<uint64_t>(stream.uncompressedSize, 1));
    std::unique_ptr<uint8_t[]> compressed;
    std::unique_ptr<uint8_t[]> outputBuffer;
    try {
        compressed.reset(new uint8_t[compressedSize == 0 ? 1 : compressedSize]);
        outputBuffer.reset(new uint8_t[outputSize]);
    } catch (const std::bad_alloc&) {
        // Not enough memory for a one-shot decode; the bounded streaming
        // decoder can still handle the entry.
        return false;
    }
    if (compressedSize != 0) {
        read_exact(archive, compressed.get(), compressedSize);
    }
    auto* decompressor = libdeflate_alloc_decompressor();
    if (decompressor == nullptr) {
        throw std::runtime_error("libdeflate_alloc_decompressor failed");
    }
    size_t actualIn = 0;
    size_t actualOut = 0;
    const auto result = libdeflate_deflate_decompress_ex(
        decompressor,
        compressed.get(), compressedSize,
        outputBuffer.get(), outputSize,
        &actualIn, &actualOut);
    libdeflate_free_decompressor(decompressor);
    if (result != LIBDEFLATE_SUCCESS) {
        throw std::runtime_error("invalid DEFLATE data: " + stream.name);
    }
    if ((actualOut != stream.uncompressedSize)
        || (actualIn > compressedSize)) {
        throw std::runtime_error("uncompressed size mismatch: " + stream.name);
    }
    const uint32_t crc = crc32_update(0, outputBuffer.get(), actualOut);
    if (crc != stream.crc) {
        throw std::runtime_error("CRC32 mismatch: " + stream.name);
    }
    if (!testOnly && actualOut > 0) {
        write_all(output, outputBuffer.get(), actualOut);
    }
    return true;
}

class ParallelInflater
{
public:
    ParallelInflater(size_t threads, size_t window) :
        m_window(window),
        m_slots(window),
        m_workers(threads)
    {
        try {
            for (size_t i = 0; i < threads; ++i) {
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

    ~ParallelInflater()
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

    void submit(size_t index,
                ChunkBytes& input,
                size_t inputSize,
                size_t outputSize)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto& slot = m_slots[index % m_window];
            // Swap instead of move so the caller keeps a reusable buffer.
            slot.input.swap(input);
            slot.inputSize = inputSize;
            // Only resize when the size actually changes.  resize() value-
            // initialises the new elements, so resizing a buffer that is
            // already outputSize long would zero-fill the whole chunk again:
            // a full extra pass over every decompressed byte.
            if (slot.output.size() != outputSize) {
                slot.output.resize(outputSize);
            }
            slot.done = false;
            slot.failed = false;
            m_ready.push_back(index);
        }
        m_work.notify_one();
    }

    bool wait(size_t index, ChunkBytes& output)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_done.wait(lock, [this, index] {
            return m_slots[index % m_window].done;
        });
        auto& slot = m_slots[index % m_window];
        const bool ok = !slot.failed;
        if (ok) {
            // Swap rather than clear so both vectors keep their capacity and
            // their exact size.  A cleared buffer would be re-initialised by
            // the next resize(), zero-filling the whole chunk again.
            output.swap(slot.output);
        } else {
            output.clear();
        }
        return ok;
    }

private:
    struct Slot
    {
        ChunkBytes input;
        size_t inputSize{ 0 };
        ChunkBytes output;
        bool done{ false };
        bool failed{ false };
    };

    void worker_loop()
    {
        auto* decompressor = libdeflate_alloc_decompressor();
        for (;;) {
            size_t index = 0;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_work.wait(lock, [this] { return m_stop || !m_ready.empty(); });
                if (m_stop) {
                    break;
                }
                index = m_ready.front();
                m_ready.pop_front();
            }
            auto& slot = m_slots[index % m_window];
            size_t actualIn = 0;
            size_t actualOut = 0;
            const auto status = decompressor == nullptr
                ? LIBDEFLATE_BAD_DATA
                : libdeflate_deflate_decompress_ex(
                    decompressor,
                    slot.input.data(), slot.inputSize,
                    slot.output.data(), slot.output.size(),
                    &actualIn, &actualOut);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                slot.failed = (status != LIBDEFLATE_SUCCESS)
                    || (actualOut != slot.output.size());
                slot.done = true;
                m_done.notify_one();
            }
        }
        if (decompressor != nullptr) {
            libdeflate_free_decompressor(decompressor);
        }
    }

    size_t m_window;
    std::vector<Slot> m_slots;
    std::vector<std::thread> m_workers;
    std::mutex m_mutex;
    std::condition_variable m_work;
    std::condition_variable m_done;
    std::deque<size_t> m_ready;
    bool m_stop{ false };
};

// Decode a DEFLATE stream produced with independent chunks.  The writer stores
// the compressed chunk offsets and the uncompressed chunk size in an optional
// extra field.  Every chunk (except the last) is followed by an empty stored
// block; appending one final empty fixed-Huffman block turns it into a
// standalone stream that libdeflate can decode independently.
bool
decompress_independent(const DeflateStream& stream,
                       FILE* output,
                       bool testOnly,
                       size_t threads)
{
    constexpr uint64_t MAX_CHUNK_SIZE = 128ULL << 20;
    constexpr uint64_t MAX_WINDOW_BYTES = 256ULL << 20;
    constexpr size_t MAX_CHUNKS = 1U << 20;

    if (!stream.independent || stream.chunkSize < 16384
        || stream.chunkSize > MAX_CHUNK_SIZE
        || stream.chunkOffsets.empty()
        || stream.chunkOffsets.size() > MAX_CHUNKS) {
        return false;
    }
    const size_t chunks = stream.chunkOffsets.size() + 1;
    const uint64_t expectedChunks64 = stream.uncompressedSize / stream.chunkSize
        + ((stream.uncompressedSize % stream.chunkSize) != 0 ? 1 : 0);
    if (expectedChunks64 > std::numeric_limits<size_t>::max()) {
        return false;
    }
    const size_t expectedChunks = static_cast<size_t>(expectedChunks64);
    if (chunks != expectedChunks) {
        return false;
    }

    FILE* archive = open_file(stream.archivePath, "rb");
    if (file_seek(archive, stream.dataOffset) != 0) {
        std::fclose(archive);
        throw std::runtime_error("cannot seek archive");
    }

    const size_t nThreads = std::min<size_t>(
        std::max<size_t>(1, threads), chunks);
    const size_t memoryWindow = static_cast<size_t>(
        std::max<uint64_t>(2, MAX_WINDOW_BYTES / stream.chunkSize));
    const size_t window = std::min<size_t>(
        std::min<size_t>(chunks, nThreads * 2 + 2), memoryWindow);
    ParallelInflater inflater(nThreads, window);

    ChunkBytes buffer;
    uint64_t total = 0;
    uint32_t crc = 0;
    bool failed = false;
    size_t submitIndex = 0;
    size_t writeIndex = 0;

    // Keep buffers alive across chunks so the steady state does not allocate
    // per chunk.  The initial reservation is capped so a large -b value does
    // not over-allocate; capacity is retained once the first chunk grows it.
    buffer.reserve(std::min<size_t>(static_cast<size_t>(stream.chunkSize) + 2,
                                   8U << 20));
    ChunkBytes decoded;

    auto drainOne = [&](bool waitAll) {
        while (writeIndex < submitIndex) {
            if (!waitAll && (submitIndex - writeIndex) < window) {
                break;
            }
            const bool ok = inflater.wait(writeIndex, decoded);
            const uint64_t offset = static_cast<uint64_t>(writeIndex) * stream.chunkSize;
            const size_t expected = static_cast<size_t>(std::min<uint64_t>(
                stream.chunkSize, stream.uncompressedSize - offset));
            if (!ok || decoded.size() != expected) {
                failed = true;
                return;
            }
            crc = crc32_update(crc, decoded.data(), decoded.size());
            total += decoded.size();
            if (!testOnly && !decoded.empty()) {
                write_all(output, decoded.data(), decoded.size());
            }
            ++writeIndex;
        }
    };

    try {
        for (size_t i = 0; i < chunks; ++i) {
            const uint64_t begin = i == 0 ? 0 : stream.chunkOffsets[i - 1];
            const uint64_t end = i + 1 < chunks
                ? stream.chunkOffsets[i]
                : stream.compressedSize;
            if (end <= begin || end > stream.compressedSize) {
                failed = true;
                break;
            }
            const uint64_t span = end - begin;
            if (span > MAX_CHUNK_SIZE + (MAX_CHUNK_SIZE / 8) + 65536) {
                failed = true;
                break;
            }
            // Grow only: resize() zero-fills the new tail, so shrinking the
            // buffer between chunks would make every chunk pay that cost.
            const size_t needed = static_cast<size_t>(span) + (i + 1 < chunks ? 2 : 0);
            if (buffer.size() < needed) {
                buffer.resize(needed);
            }
            read_exact(archive, buffer.data(), static_cast<size_t>(span));
            if (i + 1 < chunks) {
                buffer[static_cast<size_t>(span)] = 0x03;
                buffer[static_cast<size_t>(span) + 1] = 0x00;
            }
            const uint64_t offset = static_cast<uint64_t>(i) * stream.chunkSize;
            const size_t expected = static_cast<size_t>(std::min<uint64_t>(
                stream.chunkSize, stream.uncompressedSize - offset));
            inflater.submit(i, buffer, needed, expected);
            ++submitIndex;
            drainOne(false);
            if (failed) {
                break;
            }
        }
        if (!failed) {
            drainOne(true);
        }
    } catch (...) {
        std::fclose(archive);
        throw;
    }
    std::fclose(archive);

    if (!failed && (total == stream.uncompressedSize) && (crc == stream.crc)) {
        return true;
    }

    if (!testOnly && output != nullptr) {
        std::fflush(output);
        const int fd = fileno(output);
#if defined(_WIN32)
        (void)_chsize_s(fd, 0);
#else
        (void)::ftruncate(fd, 0);
#endif
        (void)file_seek(output, 0);
    }
    return false;
}

void
decompress_zlib(FILE* archive, const DeflateStream& stream, FILE* output, bool testOnly)
{
    if (file_seek(archive, stream.dataOffset) != 0) {
        throw std::runtime_error("cannot seek archive");
    }

    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) {
        throw std::runtime_error("inflateInit2 failed");
    }

    std::vector<uint8_t> in(1U << 20);
    std::vector<uint8_t> out(1U << 20);
    uint64_t remaining = stream.compressedSize;
    uint64_t total = 0;
    uint32_t crc = 0;
    bool streamEnd = false;

    try {
        while (remaining > 0 && !streamEnd) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, in.size()));
            read_exact(archive, in.data(), n);
            remaining -= n;
            zs.next_in = in.data();
            zs.avail_in = static_cast<uInt>(n);

            while (zs.avail_in > 0) {
                zs.next_out = out.data();
                zs.avail_out = static_cast<uInt>(out.size());
                const int result = inflate(&zs, Z_NO_FLUSH);
                if (result != Z_OK && result != Z_STREAM_END) {
                    throw std::runtime_error("invalid DEFLATE data: " + stream.name);
                }
                const size_t produced = out.size() - zs.avail_out;
                total += produced;
                if (total > stream.uncompressedSize) {
                    throw std::runtime_error("entry exceeds declared size: " + stream.name);
                }
                if (!testOnly && produced > 0) {
                    write_all(output, out.data(), produced);
                }
                crc = crc32_update(crc, out.data(), produced);
                if (result == Z_STREAM_END) {
                    streamEnd = true;
                    break;
                }
            }
        }

        while (!streamEnd) {
            zs.next_out = out.data();
            zs.avail_out = static_cast<uInt>(out.size());
            const int result = inflate(&zs, Z_FINISH);
            if (result != Z_OK && result != Z_STREAM_END) {
                break;
            }
            const size_t produced = out.size() - zs.avail_out;
            total += produced;
            if (total > stream.uncompressedSize) {
                throw std::runtime_error("entry exceeds declared size: " + stream.name);
            }
            if (!testOnly && produced > 0) {
                write_all(output, out.data(), produced);
            }
            crc = crc32_update(crc, out.data(), produced);
            if (result == Z_STREAM_END) {
                streamEnd = true;
            } else if (produced == 0) {
                break;
            }
        }
        inflateEnd(&zs);
    } catch (...) {
        inflateEnd(&zs);
        throw;
    }

    if (!streamEnd) {
        throw std::runtime_error("truncated DEFLATE stream: " + stream.name);
    }
    if (total != stream.uncompressedSize) {
        throw std::runtime_error("uncompressed size mismatch: " + stream.name);
    }
    if (crc != stream.crc) {
        throw std::runtime_error("CRC32 mismatch: " + stream.name);
    }
}

void
decompress_rapidgzip(const DeflateStream& stream,
                     int outputFd,
                     size_t threads,
                     size_t chunkSize)
{
    auto reader = std::make_unique<GzipWrapperReader>(
        stream.archivePath, stream.dataOffset, stream.compressedSize,
        stream.crc, stream.uncompressedSize);
    rapidgzip::ParallelGzipReader<rapidgzip::ChunkData> gzip(
        std::move(reader), threads, chunkSize);
    gzip.setKeepIndex(false);
    // Every decoded byte is verified against the ZIP entry CRC below with
    // libdeflate's CRC32, which is faster than the checksum pass rapidgzip
    // would otherwise run (slicing-by-N without ISA-L, ISA-L's CRC with it).
    // Skipping the duplicate pass saves one read of the decoded data.
    gzip.setCRC32Enabled(false);

    uint64_t total = 0;
    uint32_t crc = 0;
    const auto callback = [&](const std::shared_ptr<rapidgzip::ChunkData>& chunk,
                              size_t offset,
                              size_t size) {
        if (size == 0) {
            return;
        }
        // Write and checksum in a single traversal.  rapidgzip's writeAll()
        // walks the same buffers, so doing both here avoids reading every
        // decoded byte twice.
        for (auto it = rapidgzip::deflate::DecodedData::Iterator(*chunk, offset, size);
             static_cast<bool>(it); ++it) {
            const auto& [buffer, bufferSize] = *it;
            if (rapidgzip::writeAllToFd(outputFd, buffer, bufferSize) != 0) {
                throw std::runtime_error("failed to write decompressed output");
            }
            crc = crc32_update(crc, buffer, bufferSize);
        }
        total += size;
        if (total > stream.uncompressedSize) {
            throw std::runtime_error("entry exceeds declared size: " + stream.name);
        }
    };
    gzip.read(callback);

    if (total != stream.uncompressedSize) {
        throw std::runtime_error("uncompressed size mismatch: " + stream.name);
    }
    if (crc != stream.crc) {
        throw std::runtime_error("CRC32 mismatch: " + stream.name);
    }
}

}  // namespace pizi
