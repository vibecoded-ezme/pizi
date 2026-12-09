# Benchmarks

Single-machine measurements. Absolute numbers are indicative; relative
behavior and scaling are the useful part.

## Setup

| Item | Value |
| --- | --- |
| CPU | AMD Ryzen 5 5600, 6 cores / 12 threads |
| Memory | 31 GiB |
| OS | Arch Linux, kernel 7.3.7-zen1 |
| Compiler | GCC 16.2.1 |
| Corpus | Silesia tar, 211,948,032 bytes (202.1 MiB) |
| Storage | tmpfs (`/tmp`), so timings exclude disk I/O |
| Repetitions | two or three measured runs; best wall time |
| Date | 2026-12-09 |

Tools and backends:

| Tool | Version | Compression | Decompression |
| --- | --- | --- | --- |
| `pizi` | 0.2.0 | zlib-ng 2.3.3 (chunked), libdeflate 1.27 (single chunk) | libdeflate 1.27 (1T), rapidgzip 0.16.2 + zlib-ng 2.3.3 (parallel/fallback) |
| Info-ZIP `zip` / `unzip` | 3.0 / 6.00 | zlib 1.4 | zlib 1.4 |
| 7-Zip | 26.06 | DEFLATE | DEFLATE |
| libarchive `bsdtar` | 3.8.11 | zlib 1.4 | zlib 1.4 |

`pizi` was built in Release mode with default options, including ISA-L 2.32.1
for rapidgzip decoding. Compression is unaffected by ISA-L. The main tables use
the default platform allocator; the optional mimalloc builds are covered in
[Allocator: mimalloc](#allocator-mimalloc).

Competitor settings are their strongest configurations:

- Info-ZIP: `zip -1/-6/-9`, `unzip -p`.
- 7-Zip: `-mx=1/-mx=6/-mx=9 -mmt=on`, `7z t -mmt=N`.
- libarchive: `--format zip --options zip:compression-level=1/6/9`,
  `bsdtar -xOf`.

Info-ZIP `zip`, Info-ZIP `unzip`, and `bsdtar` are single-threaded. 7-Zip's ZIP
writer and test command are effectively single-threaded as well: `-mmt=1`, `6`,
and `12` produce the same archive and nearly identical timings. They therefore
appear only in the one-thread compression table and in the decompression tables
where the thread count column is still meaningful.

All pizi archives were verified with `unzip -t` and `7z t`.

## Compression

Each cell is compression ratio / throughput in MB/s. Larger ratio is better.

### One thread

| Level | Info-ZIP `zip` | 7-Zip | libarchive | pizi |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 2.739× / 109.0 | 3.017× / 69.1 | 2.743× / 129.0 | 2.249× / 291.2 |
| 6 | 3.106× / 36.6 | 3.229× / 14.4 | 3.106× / 37.3 | 3.068× / 90.3 |
| 9 | 3.133× / 15.2 | 3.275× / 2.2 | 3.133× / 15.1 | 3.128× / 37.0 |

At one thread pizi is 2.4× faster than Info-ZIP and libarchive at level 6, and
2.4–2.7× faster at levels 1 and 9. It gives up ratio relative to 7-Zip,
especially at level 9, where 7-Zip allocates far more effort. pizi's level 9
ratio is 3.128×, between Info-ZIP/libarchive (3.133×) and pizi level 6
(3.068×).

### Six threads

Only pizi scales; the other tools are single-threaded.

| Level | pizi |
| ---: | ---: |
| 1 | 2.249× / 1323.5 |
| 6 | 3.068× / 498.6 |
| 9 | 3.128× / 207.0 |

### Twelve threads

| Level | pizi |
| ---: | ---: |
| 1 | 2.249× / 1267.9 |
| 6 | 3.068× / 633.5 |
| 9 | 3.128× / 303.9 |

pizi reaches about 1.3 GB/s at level 1 and 634 MB/s at level 6. Level 9 is
compute-bound and reaches 304 MB/s. Level 1 is slightly faster with six threads
than with twelve: the workload is memory-bound and SMT siblings contend. The
chunk size is 1 MiB; ratios are identical across thread counts because every
chunk is independently compressed.

## Decompression

The same two inputs are used for every decompressor:

- Generic ZIP: 7-Zip level 6, 65,631,679 bytes.
- Independent-block ZIP: pizi level 6, 12 threads, 1 MiB chunks,
  69,090,242 bytes.

Both contain the same 211,948,032-byte corpus.

### Generic ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 229.9 | — | — |
| 7-Zip `t` | 321.1 | 319.0 | 324.9 |
| libarchive `bsdtar -xOf` | 478.1 | — | — |
| pizi | 1014.7 | 1604.6 | 1797.2 |

At one thread pizi uses libdeflate for the whole entry and is 2.1× faster than
libarchive and 4.4× faster than Info-ZIP. At multiple threads it falls back to
rapidgzip because the 7-Zip stream has no pizi chunk table. pizi still reaches
1.80 GB/s at 12 threads; the single-threaded tools are unchanged.

### Independent-block ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 234.4 | — | — |
| 7-Zip `t` | 334.4 | 334.1 | 330.4 |
| libarchive `bsdtar -xOf` | 484.9 | — | — |
| pizi | 1023.0 | 4809.5 | 3793.2 |

The independent chunk table lets pizi decode chunks directly with libdeflate
instead of reconstructing rapidgzip windows. At six threads pizi reaches
4.81 GB/s, 9.9× faster than libarchive and 14.4× faster than 7-Zip. Twelve
threads are slower than six on this machine because of scheduling and
output-write overhead. Peak RSS is about 34 MiB at six threads versus 273 MiB
for the whole-entry one-thread path. Optional mimalloc builds raise these
throughputs further; see [Allocator: mimalloc](#allocator-mimalloc).

## Multi-file archive

The Silesia tar was unpacked into its 12 individual files and archived as a
directory. Compression table: level 6. Decompression table: the pizi archive
created with 12 threads.

### Compression

| Tool | Threads | MB/s | Ratio | Peak RSS |
| --- | ---: | ---: | ---: | ---: |
| pizi | 1 | 90.3 | 3.068× | 13 MiB |
| pizi | 6 | 373.5 | 3.068× | 40 MiB |
| pizi | 12 | 498.3 | 3.068× | 70 MiB |
| Info-ZIP `zip -6` | 1 | 36.4 | 3.106× | 13 MiB |
| 7-Zip `-mx=6` | 1 | 14.3 | 3.229× | 13 MiB |
| libarchive level 6 | 1 | 37.2 | 3.107× | 13 MiB |

Per-entry startup and the smaller average entry size cost about 21% versus the
single-file archive at 12 threads (498.3 vs 633.5 MB/s).

### Decompression

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 230.7 | — | — |
| 7-Zip `t` | 331.4 | 335.7 | 333.7 |
| libarchive `bsdtar -xOf` | 478.6 | — | — |
| pizi | 1007.2 | 2120.8 | 1870.5 |

pizi is 4.4× faster than libarchive at one thread and 4.4× faster at six
threads. As with the single-file independent archive, six threads beat twelve
on this machine.

## Thread scaling

pizi on the single-file Silesia corpus. Compression is level 6 with 1 MiB
chunks. Decompression uses the pizi independent archive or the 7-Zip generic
archive described above.

| Threads | Compress MB/s | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 88.5 | 998.2 | 1050.2 |
| 2 | 178.9 | 1021.6 | 1050.3 |
| 4 | 352.1 | 4060.9 | 1219.9 |
| 6 | 501.0 | 4878.2 | 1618.4 |
| 8 | 550.1 | 4783.9 | 1765.5 |
| 12 | 646.9 | 3804.5 | 1776.2 |

Peak RSS:

| Threads | Compress | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 13 MiB | 273 MiB | 269 MiB |
| 2 | 21 MiB | 273 MiB | 269 MiB |
| 4 | 30 MiB | 28 MiB | 81 MiB |
| 6 | 39 MiB | 34 MiB | 93 MiB |
| 8 | 48 MiB | 43 MiB | 136 MiB |
| 12 | 67 MiB | 57 MiB | 182 MiB |

Notes:

- One and two threads use libdeflate for the whole entry, which is fast but
  needs the full uncompressed buffer in memory.
- From four threads upward, independent archives use the bounded-memory chunk
  pipeline; generic archives fall back to rapidgzip.
- Compression scales sublinearly because zlib-ng's level-6 compressor is the
  bottleneck and every worker reinitializes a chunk state.

## ISA-L effect

pizi-produced archives use the libdeflate chunk decoder, so ISA-L does not
affect their decompression. ISA-L still accelerates the rapidgzip fallback used
for ordinary foreign DEFLATE streams. On the 7-Zip generic input at 12 threads:

| Build | Generic ZIP decompression |
| --- | ---: |
| ISA-L off | 1656 MB/s |
| ISA-L on | 1886 MB/s |

ISA-L improves the rapidgzip fallback by about 14%.

## Allocator: mimalloc

mimalloc is optional and off by default. Two modes are available:

- `-DPIZI_MIMALLOC_SELECTIVE=ON` links mimalloc without a global override and
  uses it only for independent-chunk decompression buffers. Generic ZIP paths
  keep the platform allocator.
- `-DPIZI_MIMALLOC=ON` replaces `malloc`/`new` globally.

The same independent-block archive as above (pizi level 6, 12 threads, 1 MiB
chunks, 69,090,242 bytes), decoded with `pizi t`:

| Allocator | 1 thread | 6 threads | 12 threads | Peak RSS, 12T |
| --- | ---: | ---: | ---: | ---: |
| default | 1028.0 | 4764.9 | 3668.7 | 57 MiB |
| selective mimalloc | 1016.3 | 5713.9 | 4847.0 | 66 MiB |
| global mimalloc | 1031.7 | 5721.6 | 4805.8 | 73 MiB |

These runs are separate from the tables above, so the default column differs
from them by a few percent.

At six threads selective mimalloc improves independent decompression by 19.9%
and at twelve threads by 32.1%, at the cost of about 9 MiB more RSS at twelve
threads. One thread is unaffected because it uses the whole-entry libdeflate
path, which does not allocate chunk buffers.

Effect on the other paths at 12 threads:

| Workload | default | selective | global |
| --- | ---: | ---: | ---: |
| Generic 7-Zip ZIP | 1835.4 | 1866.1 | 1377.2 |
| Multi-file archive | 1860.5 | 2226.4 | 2307.3 |

The multi-file archive improves as well because its large entries use the
chunk pipeline. Selective mimalloc leaves the generic rapidgzip fallback
unchanged, while the global override makes it about 25% slower. For mixed
workloads, selective mode is the better default choice; global mode only makes
sense when every workload is a pizi independent archive.

Build with:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPIZI_MIMALLOC_SELECTIVE=ON
```

## Reference: pbgz 0.4.1

pbgz is the ancestor of pizi's compression engine. Its build here has ISA-L
disabled, so the decompression numbers are a lower bound for pbgz.

| Threads | pbgz compression | pbgz decompression |
| ---: | ---: | ---: |
| 1 | 136 MB/s | 1011 MB/s |
| 6 | 758 MB/s | 2526 MB/s |
| 12 | 867 MB/s | 3616 MB/s |

pbgz's BGZF compression uses libdeflate directly and is faster than pizi's
parallel chunked compression. pizi's independent decompression is faster than
pbgz's rapidgzip path: 4.81 GB/s at six threads versus 3.62 GB/s at twelve for
pbgz, and 3.79 GB/s at twelve threads. The two use different containers, so the
comparison is about the engines rather than archive compatibility.

## Reproducing

Full matrix:

```bash
python3 bench/matrix.py \
  --pizi build/pizi \
  --corpus /path/to/silesia.tar \
  --outdir /tmp/pizi-matrix
```

This produces the compression-by-level/thread matrix, both decompression
inputs, multi-file results, and the scaling table as JSON/CSV. A shorter
single-configuration summary is available from `bench/benchmark.py`:

```bash
python3 bench/benchmark.py \
  --pizi build/pizi \
  --corpus /path/to/silesia.tar \
  --outdir /tmp/pizi-bench \
  --threads 12 \
  --repeats 3 \
  --pbgz /path/to/pbgz
```

Both scripts record wall time, CPU time, and peak RSS with `wait4()` and use
the tuned competitor settings above.

## Limitations of these measurements

- tmpfs removes storage variance but also hides page-cache and I/O effects.
- The machine has 6 physical cores and SMT; 12-thread results are not 12
  independent cores.
- 7-Zip, Info-ZIP, and libarchive are configured at their strongest settings,
  not their fastest settings.
- Compression ratios depend heavily on level and chunk size. The independent
  chunk metadata is ignored by other tools.
