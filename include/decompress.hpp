// Raw DEFLATE decompression engines, independent of the ZIP container.
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace pizi
{
struct DeflateStream
{
    std::filesystem::path archivePath;
    uint64_t dataOffset{ 0 };
    uint64_t compressedSize{ 0 };
    uint64_t uncompressedSize{ 0 };
    uint32_t crc{ 0 };
    std::string name;

    // Optional independent-chunk metadata.  It is produced by the compression
    // engine and attached to the container as an optional extra field.
    bool independent{ false };
    uint64_t chunkSize{ 0 };
    std::vector<uint64_t> chunkOffsets;
};

// Decode an independent stream with the bounded-memory libdeflate pipeline.
// Returns false when the stream does not have usable chunk metadata or when
// verification fails; the caller may then fall back to rapidgzip.
bool decompress_independent(const DeflateStream& stream,
                            FILE* output,
                            bool testOnly,
                            size_t threads);

// Whole-entry libdeflate path.  Returns false when the stream is too large.
bool decompress_libdeflate(FILE* archive,
                           const DeflateStream& stream,
                           FILE* output,
                           bool testOnly);

void decompress_zlib(FILE* archive,
                     const DeflateStream& stream,
                     FILE* output,
                     bool testOnly);

// Parallel rapidgzip path.  The raw DEFLATE stream is wrapped in a synthetic
// gzip member so rapidgzip's checksum verification validates the ZIP CRC32.
void decompress_rapidgzip(const DeflateStream& stream,
                          int outputFd,
                          size_t threads,
                          size_t chunkSize);

}  // namespace pizi
