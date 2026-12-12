# pizi

`pizi` is a **p**arallel **i**mplementation of **ZIP** using **i**ndependent
chunks. It combines a pbgz-derived DEFLATE compression engine with rapidgzip
for parallel decompression, while producing ordinary ZIP archives that standard
tools can read.

The project is intentionally split into independent layers:

- **Compression engine** — raw DEFLATE, independent chunks, CRC32.
- **Archive container** — local headers, central directory, ZIP64, metadata.
- **Decompression engine** — [libdeflate](https://github.com/ebiggers/libdeflate) for whole streams and independent
  chunks, [rapidgzip](https://github.com/mxmlnkn/rapidgzip) for general parallel DEFLATE.

## Features

- STORE (method 0) and DEFLATE (method 8).
- Single-file, multi-file, and recursive directory archives.
- ZIP64 for large entries, large archives, and more than 65,535 entries.
- Data descriptors for streamed DEFLATE entries.
- CRC32 validation on extraction and `t`.
- Rejection of overlapping ZIP entries, including quoted-header non-recursive
  ZIP bombs, while still allowing `l` to inspect the archive.
- UTF-8 filenames (general-purpose bit 11).
- Unix permissions, DOS timestamps, and extended UTC timestamps where the
  platform provides them.
- Parallel compression in independent chunks: every chunk is self-contained
  and byte-aligned, and all chunks form one standard DEFLATE stream.
- Parallel decompression with rapidgzip, plus a chunk table that lets
  independent archives be decoded directly with libdeflate.
- Concurrent extraction of many small entries.
- Linux and Windows builds (MinGW-w64 and llvm-mingw).

## Build

```bash
make
```

The binary is `build/pizi`. `make STATIC=1` produces a fully static executable
(no libstdc++/libc++ DLL dependencies on Windows). `make help` lists the
available targets and variables. See [docs/build.md](docs/build.md) for install,
sanitizers, musl, Windows cross-builds, and dependency pinning. See
[docs/design.md](docs/design.md) for the engine/container separation and
parallel decompression details.

Requirements:

- CMake ≥ 3.17
- a C++17 compiler (GCC, Clang, or MinGW-w64)
- pthreads (provided by the platform on Windows via winpthreads)
- git, to fetch pinned dependencies
- `nasm` for the optional ISA-L backend

## Usage

```bash
# Create an archive
pizi a archive.zip files/

# Extract into the current directory
pizi x archive.zip

# Extract into a directory
pizi x -C out archive.zip

# Show each entry as it is processed
pizi x -v archive.zip
pizi t -v archive.zip

# List contents
pizi l archive.zip

# Test integrity
pizi t archive.zip
```

Options:

```text
-0 .. -9       Compression level (0 = store, 1..9 = deflate)
-p N           Worker threads (0 = auto, default)
-b N           Chunk size in KiB for parallel DEFLATE (default 512)
-m METHOD      Compression method: store, deflate, auto (default auto)
-C DIR         Extraction directory (default .)
-f             Overwrite existing files
-v, --verbose  Per-entry progress for a, x, and t
--cpus         Print detected CPU topology and exit
-h, --help     Help
-V, --version  Version
```

`-p 0` uses every available logical CPU (capped at 64) for compression and
decompression alike.  `pizi --cpus` shows what was detected; an explicit
`-p N` always uses exactly `N` workers.

`pizi x archive.zip path...` extracts only the matching entry or directory
prefix. `pizi t` decodes everything and verifies sizes and CRC32
without writing files. `-v`/`--verbose` prints one line per entry, so a large
archive shows progress instead of staying silent. `pizi l` uses the same column
order as `unzip -v`: length, method, compressed size, ratio, date, time, CRC-32,
and name. It also reports the independent-chunk size, if the archive uses
`pizi`'s chunk table (for example `independent chunks: 512 KiB (5 entries)`).

`-m auto` stores an entry whenever DEFLATE would not make it smaller, and the
same decision applies to large streamed entries and small concurrently
compressed entries. `-m deflate` always deflates; `-0` or `-m store` always
stores.

## Compatibility

Archives use only standard ZIP method 0 and method 8. Compression never
requires any private extension to decompress. Independent archives carry a
private extra field (`0x707A`) containing compressed chunk offsets and
the uncompressed chunk size. Standard ZIP tools ignore it; `pizi` uses it to
choose a faster libdeflate-based decoder. If the field is absent, extraction
falls back to rapidgzip.

The integration tests verify archives with:

- Info-ZIP `unzip -t`
- 7-Zip `7z t`
- libarchive `bsdtar`
- Python's `zipfile`

and verify extraction of archives produced by 7-Zip, Python `zipfile`,
non-seekable stream writers (data descriptors), and forced ZIP64 entries.

## Performance summary

On Silesia (`silesia.tar`, 202 MiB, Ryzen 5 5600, 6 cores / 12 threads),
with the default independent-chunk archive:

| Workload | Throughput | Ratio | Peak RSS |
| --- | ---: | ---: | ---: |
| compression, level 6, 12 threads | 658 MB/s | 3.060× | 38 MiB |
| decompression, auto (12 threads) | 5.8 GB/s | — | 32 MiB |

Independent decode peaks at ten threads on this machine (6.1 GB/s); twelve
threads is about 7% lower because the pipeline's working set leaves little L3
headroom for SMT siblings. An explicit `-p 10` is slightly faster than the
default.

See [docs/benchmarks.md](docs/benchmarks.md) for full tables, thread scaling,
and comparisons with 7-Zip, Info-ZIP, and pbgz (which uses rapidgzip for
decompression).

## Limitations

- No ZIP encryption or password support.
- No bzip2/LZMA/Zstandard methods.
- Symlink entries are not created during extraction; they are rejected as
  unsafe. Symlinks encountered while creating an archive are skipped, and a
  symlink used as a top-level input is rejected. Regular files and directories
  are supported.
- Archive comments and per-entry comments are ignored.
- Creating archives is non-recursive only in the sense that directory inputs
  are walked recursively; there is no update/append mode.
- The independent-chunk extra field is private metadata. It is never required
  for standard decompression.
- On Windows, `main` receives arguments in the active code page. Unicode entry
  names inside archives are preserved and extracted correctly; non-ASCII
  command-line paths depend on the console code page.

## License

MIT. See [LICENSE](LICENSE).
