# Design

## Layers

`pizi` is split so that the compression and decompression engines do not depend
on the ZIP container.

### Compression engine (`src/compress.cpp`)

- Produces raw DEFLATE bitstreams, not gzip or BGZF.
- A single chunk is compressed with libdeflate, the same backend as pbgz.
  This covers empty entries and files no larger than the configured chunk.
- Multi-chunk input uses zlib-ng's raw deflate API so every chunk can end at a
  byte-aligned `Z_SYNC_FLUSH` point.
- Every chunk is independent: no dictionary is carried across chunk
  boundaries. This is the only compression mode.
- CRC32 is computed with `libdeflate_crc32` while reading input.

Method selection follows one rule for every path (streamed large entries and
concurrently precompressed small entries):

- `-m auto` (default) stores an entry whenever DEFLATE does not make it
  smaller, including empty entries.
- `-m deflate` always emits DEFLATE, even when it grows the data.
- `-0` or `-m store` always stores.

For a streamed entry that auto mode decides to store, the compressed bytes are
rewritten in place with the raw data and the output is truncated, so the
decision does not require a second archive pass for compressible data.

### Archive container (`src/zip_write.cpp`, `src/zip_read.cpp`)

- Implements local file headers, data descriptors, central directory, ZIP64
  end records, ZIP64 extra fields, UTF-8 flags, Unix external attributes, DOS
  timestamps, and extended UTC timestamps.
- Handles STORE and DEFLATE entries, directories, recursive input, entry
  filters, tests, and safe extraction paths.

### Decompression engine (`src/decompress.cpp`)

- STORE entries are copied directly with CRC verification.
- Small DEFLATE entries are decoded in memory with libdeflate.
- Large ordinary DEFLATE entries use rapidgzip through a synthetic gzip
  wrapper.
- Independent entries with a chunk table use a bounded-memory,
  parallel libdeflate decoder.

## Independent chunks

`pizi` only produces independent chunks, following the useful part of pigz's
independent-block mode:

1. The input is split into `-b`-sized chunks (default 512 KiB).
2. Each chunk is compressed with a fresh zlib-ng raw deflate state.
3. Every chunk except the last ends with a byte-aligned empty stored block
   (`Z_SYNC_FLUSH`); the last ends with `Z_FINISH`.
4. The byte-aligned chunk outputs are concatenated into one standard DEFLATE
   stream and one standard ZIP method 8 entry.

There is no dictionary dependency between chunks. Every chunk is independently
decompressible, and any standard DEFLATE decoder can read the assembled stream.
The ratio cost is small on the benchmark corpus (about 0.3% versus the former
dictionary mode); the benefit is that decompressors can start at every chunk
boundary and avoid window reconstruction.

### Chunk boundaries in the container

Independent archives carry a private extra field `0x707A` in the central
directory when a chunk table fits. It stores:

- a version byte;
- a flags byte (64-bit offsets);
- the uncompressed chunk size;
- the number of chunk boundaries;
- the compressed offset after each non-final chunk.

The field is not required for decompression. Standard tools ignore it. `pizi`
uses it to split the raw stream exactly, then decodes each chunk with a
standalone final empty block appended. This avoids block discovery and window
reconstruction. If the field is absent or unusable, for example because the
archive came from another tool, `pizi` falls back to rapidgzip.

## Raw DEFLATE and rapidgzip

ZIP method 8 stores raw DEFLATE, while rapidgzip consumes gzip streams. Rather
than modify rapidgzip's block finder or duplicate its indexing logic, `pizi`
introduces a tiny `rapidgzip::FileReader` (`GzipWrapperReader`) that presents a
virtual gzip stream:

```
10-byte gzip header | raw entry data | 8-byte gzip footer
```

The footer contains the CRC32 and ISIZE from the ZIP central directory, so the
footer size check validates the decoded length; the CRC32 is verified once by
`pizi` with libdeflate (rapidgzip's own checksum pass is disabled). The reader
supports `read`, `seek`, `size`, `tell`, and cloning, and reads
the underlying entry bytes with `pread` on POSIX (and a locked seek/read on
Windows). No temporary file or full-entry copy is needed.

## Decompression strategy

For each DEFLATE entry:

1. If the entry carries a valid independent-chunk table, use the
   bounded-memory libdeflate pipeline. It is used at every worker count: even
   a single worker decodes faster than the serial engines and never buffers
   the whole entry.
2. Otherwise, if the entry is small (≤ 256 MiB compressed and uncompressed),
   decode it in one libdeflate call. The limit bounds peak memory at roughly
   `uncompressed + compressed`; above it the streaming decoder is used
   instead. If the allocation fails, extraction falls back to streaming.
3. Otherwise, parse the central directory, locate the raw stream, and pass it
   to `rapidgzip::ParallelGzipReader` through `GzipWrapperReader`.
4. Verify uncompressed size and CRC32 over the decoded chunks with libdeflate's
   CRC32, in the same traversal that writes the decoded buffers. rapidgzip's
   own checksum pass is disabled: it would duplicate that work, and
   libdeflate's CRC32 is faster than the slicing-by-N checker
   rapidgzip uses without ISA-L. rapidgzip still validates the footer size.

The independent pipeline uses a fixed window of chunks (`2 × threads + 2`), so
peak memory is bounded by the window rather than the whole entry. A 512 MiB
entry decodes with 15 MiB RSS at one worker and about 41 MiB at the default
thread count.

## Thread management

- `-p 0` (default) uses every available logical CPU, capped at 64, for
  compression and decompression alike.
  <!--- Per-machine tuning of the independent
  decode count may come later; the core split and the shared-cache size are
  already detected and reported by `--cpus`.
- An explicit `-p N` bypasses the automatic choice and uses exactly `N` workers.
 --->
- `pizi --cpus` prints the detected topology and the automatic thread count.
- Compression processes one entry at a time with the requested number of
  threads, except for groups of small files: when there are at least two files
  up to 8 MiB each and at most 512 MiB total, files are compressed concurrently
  into temporary files and then written in input order.
- Extraction uses the requested thread count for one large entry. When
  there are many small entries and at least four threads, entries are
  extracted concurrently with a per-entry thread budget so the total does not
  exceed `-p`.
- No thread pool is shared between compression and extraction; each phase is
  single-purpose.

<!---
## CPU topology detection

The automatic count is based on the CPUs this process is allowed to run on:

- Linux reads `sched_getaffinity`, groups logical CPUs by
  `topology/thread_siblings_list` (falling back to `topology/core_id` and
  `topology/physical_package_id`), and identifies performance cores through
  the Intel hybrid PMU files (`/sys/devices/cpu_core/cpus`,
  `/sys/devices/cpu_atom/cpus`, or their `/sys/bus/event_source/devices/`
  equivalents), then `cpu_capacity`, then a `cpufreq/cpuinfo_max_freq` spread.
  The last two cover ARM big.LITTLE and x86 hybrid systems on older kernels.
- Windows enumerates physical cores with
  `GetLogicalProcessorInformationEx(RelationProcessorCore)` and uses
  `EfficiencyClass`: the highest class is the performance group.
- macOS uses `hw.physicalcpu`, plus `hw.perflevel0.physicalcpu` and
  `hw.perflevel1.physicalcpu` on Apple Silicon.

When detection is unavailable, every logical CPU is treated as a physical
core, so the automatic count falls back to the previous behaviour instead of
under-using the machine.  Thread placement is left to the OS scheduler; `pizi`
only chooses the count.
--->


## Performance notes

- The central directory is read through a 4 MiB block window instead of one
  seek/read per entry; the windowed reader falls back to an exact read for
  entries larger than the window.
- The destination is canonicalized once per extraction, and directories already
  created by a sibling entry are remembered so they are not recreated. One
  archive handle is opened per extraction worker instead of per entry.
- rapidgzip decoder clones share the archive descriptor on POSIX, where reads
  use `pread`; Windows keeps one handle per clone because it uses seek+read.
- The default chunk size is 512 KiB. Decoding is fastest there for every
  thread count, and the compression ratio is only about 0.3% below 1 MiB.
  Chunks above 1 MiB fall out of the shared cache and lose 10-40% on the
  independent decode path.
- The chunk table is stored in a single ZIP extra field, whose length is a
  16-bit value and whose per-chunk offset is 4 bytes (8 for archives above
  4 GiB). The writer therefore grows the chunk size for entries that would
  need more than about 16k chunks, instead of dropping the table and silently
  losing parallel decoding.
- Chunk buffers are swapped between the pipeline and the caller and kept alive
  across chunks, so the steady state does not allocate per chunk.  They also
  keep their size between chunks: resizing an already correctly sized buffer
  would value-initialise it, zeroing every decompressed byte a second time.
  The compression pipeline reuses its buffers the same way: input buffers keep
  their chunk-sized allocation and carry the valid length separately, and
  output buffers only grow, so no chunk is zero-filled before it is
  overwritten. The entry CRC is computed once per chunk.
- DOS timestamps are memoized (bounded cache) to avoid repeated `mktime` calls
  on archives with many entries.

## Memory and safety

- Output files are written to a temporary file in the destination directory and
  committed atomically: `rename` when replacing, and a hard link followed by an
  unlink when not, so a target created concurrently is never clobbered. Windows
  uses `MoveFileEx` for the same guarantee. Temporary files are created with an
  exclusive create so an existing path or symlink cannot be followed.
- On POSIX, extraction walks the destination component by component with
  `openat(..., O_NOFOLLOW)`, so a symlink swapped in by another process cannot
  redirect a write outside the destination. Directory entries and final files
  are created with `mkdirat`/`openat`; the final commit stays inside the opened
  parent directory. On Windows the destination is resolved with
  `weakly_canonical`, any existing reparse point (symlink, junction, mount
  point) in the entry path is rejected, and the opened temp file's final path
  is checked with `GetFinalPathNameByHandle`, so writes go through a verified
  handle rather than a re-resolved path.
- Directory creation is synchronized per relative path: the first worker
  creates the directory, and other workers wait until it is ready (or fail
  together) instead of racing with `mkdir`.
- Extraction rejects absolute paths, drive-letter and drive-relative paths,
  `..` components, NUL and other control characters, and (on Windows) reserved
  device names and trailing dots or spaces.
- Restored permissions are masked to `0777`; setuid, setgid, and sticky bits
  from the archive are never applied.
- ZIP64 sizes and offsets are validated with overflow-checked arithmetic while
  parsing. Local headers must precede the central directory, entry data must
  stay inside the archive and before the central directory, and the central
  directory may not overlap the end record. Missing ZIP64 extra fields are
  rejected rather than treated as 4 GiB values.
- Entry spans, from local header through compressed data, must be disjoint.
  Entries that quote or reuse another entry's header or data are rejected as
  non-recursive ZIP bombs, because they make the same bytes count toward
  multiple outputs.
- Independent-chunk metadata is validated while parsing: offsets must be
  strictly increasing and inside the compressed data, otherwise the metadata is
  ignored and the ordinary decoder is used.
- The central directory is parsed incrementally with entry-count and metadata
  limits instead of being loaded into one attacker-sized buffer.
- Independent-chunk decoding is capped at 128 MiB per chunk and 256 MiB of
  in-flight output buffers, so crafted chunk tables cannot force huge
  allocations.
- rapidgzip's chunk size is reduced when `threads × chunk` would exceed a
  256 MiB working-set budget, so a large `-b` or `-p` cannot balloon memory.
- Archives whose declared total uncompressed size exceeds 10000 times the
  archive size are rejected as possible ZIP bombs. DEFLATE cannot exceed about
  1032:1, so this leaves ample room for legitimate archives.
- Decompression rejects entries that produce more bytes than declared.
- CRC32 is verified for every file, including `t`.
- Thread-creation failures join already-started workers instead of terminating
  the process.

## musl allocator

rapidgzip's parallel decoder and pizi's chunk pipeline allocate many small
objects. musl's allocator can become a bottleneck at high thread counts.

- `-DPIZI_MIMALLOC=ON` links mimalloc with a global `malloc`/`new` override. It
  replaces selective mode when both are enabled.
- `-DPIZI_MIMALLOC_SELECTIVE=ON` (the default) links mimalloc without global
  override and uses it only for independent-chunk decompression buffers. Generic
  ZIP paths keep the platform allocator.

Selective mode is the default. Global mode is opt-in, and selective mode can be
disabled with `-DPIZI_MIMALLOC_SELECTIVE=OFF` for a dependency-free build.
