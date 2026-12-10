// Parallel raw DEFLATE compression engine.
//
// Every chunk is independently decompressible, as in pigz's independent-block
// mode.  A single chunk
// is compressed with libdeflate, the same backend as pbgz.  Multi-chunk input
// uses zlib-ng's raw deflate API so that each chunk can end at a byte-aligned
// sync point and be assembled into one standard DEFLATE stream.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace pizi
{
struct CompressResult
{
    uint64_t uncompressedSize{ 0 };
    uint64_t compressedSize{ 0 };
    uint32_t crc{ 0 };
    std::vector<uint64_t> chunkOffsets;
};

// Compress from the current position of `input` to the current position of
// `output`.  `inputSize` may be UINT64_MAX when unknown.
CompressResult compress_deflate(FILE* input,
                                uint64_t inputSize,
                                FILE* output,
                                int level,
                                size_t threads,
                                size_t chunkSize);

}  // namespace pizi
