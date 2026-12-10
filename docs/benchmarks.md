# Benchmarks

Single-machine measurements. Absolute numbers are indicative; relative
behavior and scaling are the useful part.

## Setup

| Item | Value |
| --- | --- |
| CPU | AMD Ryzen 5 5600, 6 cores / 12 threads, 32 MiB L3 |
| Memory | 31 GiB |
| OS | Arch Linux, kernel 7.3.7-zen1 |
| Compiler | GCC 16.2.1 |
| Corpus | Silesia tar, 211,948,032 bytes (202.1 MiB) |
| Storage | tmpfs (`/tmp`), so timings exclude disk I/O |
| Repetitions | five measured runs; best wall time |
| Date | 2026-12-10 |

Tools and backends:

| Tool | Version | Compression | Decompression |
| --- | --- | --- | --- |
| `pizi` | 0.3.3 | zlib-ng 2.3.3 (chunked), libdeflate 1.27 (single chunk) | libdeflate 1.27 (chunked/one-shot), rapidgzip 0.16.2 + zlib-ng 2.3.3 + ISA-L 2.32.1 (fallback) |
| Info-ZIP `zip` / `unzip` | 3.0 / 6.00 | zlib 1.4 | zlib 1.4 |
| libarchive `bsdtar` | 3.8.11 | zlib 1.4 | zlib 1.4 |
| 7-Zip | 26.06 | DEFLATE | DEFLATE |

`pizi` was built in Release mode, including ISA-L 2.32.1 for rapidgzip
decoding. Compression is unaffected by ISA-L. The main tables were measured
with the platform allocator (`-DPIZI_MIMALLOC_SELECTIVE=OFF`) so they isolate
the compression and decompression engines; selective mimalloc is the default
build and is covered in [Allocator: mimalloc](#allocator-mimalloc).

pizi uses its defaults: 512 KiB chunks, and `-p 0` resolves to every logical
CPU. The thread columns below pass `-p N` explicitly.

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

| Level | Info-ZIP `zip` | libarchive | 7-Zip | pizi |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 2.739× / 111.1 | 2.743× / 128.9 | 3.017× / 70.1 | 2.245× / 297.8 |
| 6 | 3.106× / 36.3 | 3.106× / 37.1 | 3.229× / 14.5 | 3.060× / 91.4 |
| 9 | 3.133× / 15.2 | 3.133× / 15.3 | 3.275× / 2.3 | 3.119× / 37.4 |

At one thread pizi is 2.3–2.7× faster than Info-ZIP and libarchive at every
level. It gives up ratio relative to 7-Zip, especially at level 9, where 7-Zip
allocates far more effort. pizi's level 9 ratio is 3.119×, below
Info-ZIP/libarchive (3.133×) and slightly above pizi level 6 (3.060×).

### Six threads

Only pizi scales; the other tools are single-threaded.

| Level | pizi |
| ---: | ---: |
| 1 | 2.245× / 1496.1 |
| 6 | 3.060× / 530.5 |
| 9 | 3.119× / 212.0 |

### Twelve threads

| Level | pizi |
| ---: | ---: |
| 1 | 2.245× / 1528.4 |
| 6 | 3.060× / 705.9 |
| 9 | 3.119× / 311.0 |

pizi reaches about 1.53 GB/s at level 1 and 706 MB/s at level 6. Level 9 is
compute-bound and reaches 311 MB/s. Level 1 gains only 2% from six to twelve
threads because the workload is memory-bound and SMT siblings contend. Ratios
are identical across thread counts because every chunk is independently
compressed.

## Decompression

The same two inputs are used for every decompressor:

- Generic ZIP: 7-Zip level 6, 65,631,679 bytes.
- Independent-block ZIP: pizi level 6, 12 threads, 512 KiB chunks,
  69,273,639 bytes.

Both contain the same 211,948,032-byte corpus.

### Generic ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 228.9 | — | — |
| libarchive `bsdtar -xOf` | 479.3 | — | — |
| 7-Zip `t` | 325.8 | 327.0 | 325.3 |
| pizi | 1114.2 | 1588.5 | 1992.0 |

At one thread pizi uses libdeflate for the whole entry and is 2.3× faster than
libarchive and 4.9× faster than Info-ZIP. At multiple threads it falls back to
rapidgzip because the 7-Zip stream has no pizi chunk table. pizi still reaches
1.99 GB/s at 12 threads; the single-threaded tools are unchanged.

### Independent-block ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 235.2 | — | — |
| libarchive `bsdtar -xOf` | 484.2 | — | — |
| 7-Zip `t` | 339.4 | 338.6 | 339.1 |
| pizi | 1260.9 | 5682.3 | 6085.6 |

The independent chunk table lets pizi decode chunks directly with libdeflate
instead of reconstructing rapidgzip windows. At six threads pizi reaches
5.68 GB/s, 11.7× faster than libarchive and 16.8× faster than 7-Zip. Twelve
threads reaches 6.09 GB/s; the scaling curve below shows the peak at ten
threads. Peak RSS is 22 MiB at six threads and 34 MiB at twelve, against
269 MiB for the whole-entry generic path. Optional mimalloc builds raise these
throughputs further; see [Allocator: mimalloc](#allocator-mimalloc).

## Multi-file archive

The Silesia tar was unpacked into its 12 individual files and archived as a
directory. Compression table: level 6. Decompression table: the pizi archive
created with 12 threads.

### Compression

| Tool | Threads | MB/s | Ratio | Peak RSS |
| --- | ---: | ---: | ---: | ---: |
| Info-ZIP `zip -6` | 1 | 36.6 | 3.106× | 13 MiB |
| libarchive level 6 | 1 | 37.1 | 3.107× | 13 MiB |
| 7-Zip `-mx=6` | 1 | 14.5 | 3.229× | 13 MiB |
| pizi | 1 | 92.5 | 3.060× | 13 MiB |
| pizi | 6 | 409.8 | 3.060× | 23 MiB |
| pizi | 12 | 588.0 | 3.060× | 45 MiB |

Per-entry startup and the smaller average entry size cost about 16% versus the
single-file archive at 12 threads (588.0 vs 705.9 MB/s).

### Decompression

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 234.9 | — | — |
| libarchive `bsdtar -xOf` | 480.6 | — | — |
| 7-Zip `t` | 336.3 | 336.5 | 337.1 |
| pizi | 1180.8 | 2448.1 | 2539.7 |

pizi is 2.5× faster than libarchive at one thread and 5.1× at six threads.
Twelve threads adds about 4% over six: with 12 entries the per-entry
parallelism, not the chunk pipeline, is the limit.

## Thread scaling

pizi on the single-file Silesia corpus, level 6, default chunk size.
Decompression uses the pizi independent archive or the 7-Zip generic archive
described above.

| Threads | Compress MB/s | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 91.5 | 1255.2 | 1113.6 |
| 2 | 187.6 | 2455.8 | 1116.3 |
| 4 | 368.5 | 4505.7 | 1201.4 |
| 6 | 522.0 | 5612.1 | 1634.5 |
| 8 | 592.0 | 6034.7 | 1772.7 |
| 10 | 656.3 | **6244.6** | **1935.9** |
| 12 | **689.8** | 6075.5 | 1917.2 |

Peak RSS:

| Threads | Compress | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 13 MiB | 13 MiB | 269 MiB |
| 2 | 13 MiB | 14 MiB | 269 MiB |
| 4 | 18 MiB | 18 MiB | 54 MiB |
| 6 | 23 MiB | 22 MiB | 70 MiB |
| 8 | 28 MiB | 26 MiB | 86 MiB |
| 10 | 33 MiB | 29 MiB | 112 MiB |
| 12 | 38 MiB | 33 MiB | 118 MiB |

Notes:

- Generic archives use libdeflate for the whole entry at one and two threads,
  which is fast but needs the full uncompressed buffer in memory. From four
  threads upward they fall back to rapidgzip.
- Independent archives use the bounded-memory chunk pipeline at every thread
  count, so one worker needs about 13 MiB instead of the full entry.
- Compression scales sublinearly because zlib-ng's level-6 compressor is the
  bottleneck and every worker reinitializes a chunk state.
- `-p 0` uses every logical CPU, 12 on this machine. Independent decode peaks
  at ten threads here and drops about 2.7% at twelve; the pipeline keeps up to
  26 chunks of 512 KiB in flight at twelve threads, and the SMT siblings
  contend for the 32 MiB L3. An explicit `-p 10` is slightly faster than the
  default; `-p 12` is still well ahead of the six-thread physical-core count.

## ISA-L effect

pizi-produced archives use the libdeflate chunk decoder, so ISA-L does not
affect their decompression. ISA-L still accelerates the rapidgzip fallback used
for ordinary foreign DEFLATE streams. On the 7-Zip generic input, best of five
alternating runs:

| Threads | ISA-L off | ISA-L on |
| ---: | ---: | ---: |
| 6 | 1383.8 MB/s | 1582.2 MB/s |
| 12 | 1717.8 MB/s | 1903.1 MB/s |

ISA-L improves the rapidgzip fallback by 14% at six threads and 11% at twelve.
It does not affect the libdeflate chunk decoder used for pizi's own archives.

These runs already include the single-pass CRC change: `pizi` skips
rapidgzip's internal checksum pass and verifies the entry once with libdeflate's
CRC32 instead (rapidgzip still checks the footer size).

## Allocator: mimalloc

Selective mimalloc is the default allocator since 0.2.1. Two modes are
available:

- `-DPIZI_MIMALLOC_SELECTIVE=ON` (default) links mimalloc without a global
  override and uses it only for independent-chunk decompression buffers.
  Generic ZIP paths keep the platform allocator.
- `-DPIZI_MIMALLOC=ON` replaces `malloc`/`new` globally and takes precedence
  over selective mode.

The same independent-block archive as above (pizi level 6, 12 threads, 512 KiB
chunks), decoded with `pizi t`, medians of five interleaved runs:

| Allocator | 1 thread | 6 threads | 12 threads | Peak RSS, 12T |
| --- | ---: | ---: | ---: | ---: |
| platform | 1254.1 | 5567.2 | 5748.3 | 33 MiB |
| selective mimalloc (default) | 1249.7 | 5971.0 | 6969.7 | 43 MiB |
| global mimalloc | 1250.6 | 6101.7 | 7068.8 | 49 MiB |

At six threads selective mimalloc improves independent decompression by 7.3%
and at twelve threads by 21.3%, at the cost of about 10 MiB more RSS at twelve
threads. One thread is unaffected because the pipeline barely allocates after
startup.

Effect on the other paths at 12 threads:

| Workload | platform | selective | global |
| --- | ---: | ---: | ---: |
| Generic 7-Zip ZIP | 1844.5 | 1846.0 | 1411.3 |
| Multi-file archive | 2464.8 | 2480.2 | 2680.9 |

The multi-file archive improves slightly because its larger entries use the
chunk pipeline. Selective mimalloc leaves the generic rapidgzip fallback
unchanged, while the global override makes it about 24% slower. For mixed
workloads, selective mode is the better default choice; global mode only makes
sense when every workload is a pizi archive (independent or multi-file).

Selective mimalloc is enabled by default. To build without mimalloc, use
`-DPIZI_MIMALLOC_SELECTIVE=OFF`; for the global override use
`-DPIZI_MIMALLOC=ON`.

## Reference: pbgz 0.4.1

pbgz is the ancestor of pizi's compression engine. Its build here has ISA-L
disabled, so the decompression numbers are a lower bound for pbgz.

| Threads | pbgz compression | pbgz decompression |
| ---: | ---: | ---: |
| 1 | 138.9 MB/s | 1020.2 MB/s |
| 6 | 747.6 MB/s | 2683.0 MB/s |
| 12 | 864.4 MB/s | 3598.9 MB/s |

pbgz's BGZF compression uses libdeflate directly and is faster than pizi's
parallel chunked compression. pizi's independent decompression is faster than
pbgz's rapidgzip path: 5.68 GB/s at six threads and 6.09 GB/s at twelve, versus
3.60 GB/s at twelve for pbgz. The two use different containers, so the
comparison is about the engines rather than archive compatibility.

## Reproducing

Full matrix:

```bash
python3 bench/matrix.py \
  --pizi build/pizi \
  --corpus /path/to/silesia.tar \
  --outdir /tmp/pizi-matrix \
  --repeats 5 \
  --scale-threads 1,2,4,6,8,10,12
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
  --repeats 5 \
  --pbgz /path/to/pbgz
```

Both scripts record wall time, CPU time, and peak RSS with `wait4()` and use
the tuned competitor settings above.

## Limitations of these measurements

- tmpfs removes storage variance but also hides page-cache and I/O effects.
- The machine has 6 physical cores and SMT; 12-thread results are not 12
  independent cores. The background desktop load also varies, which is why
  the fastest of five runs is reported.
- Peak RSS comes from `wait4()` on a process forked from Python. The forked
  parent's pages are counted, so values near 13 MiB are at the measurement
  floor; read them as "about 13 MiB or less".
- Compression ratios depend heavily on level and chunk size. The independent
  chunk metadata is ignored by other tools.
