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
| Repetitions | three measured runs; best wall time |
| Date | 2026-12-10 |

Tools and backends:

| Tool | Version | Compression | Decompression |
| --- | --- | --- | --- |
| `pizi` | 0.3.0 | zlib-ng 2.3.3 (chunked), libdeflate 1.27 (single chunk) | libdeflate 1.27 (chunked/one-shot), rapidgzip 0.16.2 + zlib-ng 2.3.3 + ISA-L 2.32.1 (fallback) |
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
| 1 | 2.739× / 108.8 | 2.743× / 126.2 | 3.017× / 68.5 | 2.245× / 285.3 |
| 6 | 3.106× / 36.5 | 3.106× / 37.0 | 3.229× / 14.5 | 3.060× / 90.9 |
| 9 | 3.133× / 15.2 | 3.133× / 15.3 | 3.275× / 2.2 | 3.119× / 37.1 |

At one thread pizi is 2.3–2.6× faster than Info-ZIP and libarchive at every
level. It gives up ratio relative to 7-Zip, especially at level 9, where 7-Zip
allocates far more effort. pizi's level 9 ratio is 3.119×, below
Info-ZIP/libarchive (3.133×) and slightly above pizi level 6 (3.060×).

### Six threads

Only pizi scales; the other tools are single-threaded.

| Level | pizi |
| ---: | ---: |
| 1 | 2.245× / 1373.2 |
| 6 | 3.060× / 511.3 |
| 9 | 3.119× / 207.9 |

### Twelve threads

| Level | pizi |
| ---: | ---: |
| 1 | 2.245× / 1261.2 |
| 6 | 3.060× / 658.1 |
| 9 | 3.119× / 304.4 |

pizi reaches about 1.37 GB/s at level 1 and 658 MB/s at level 6. Level 9 is
compute-bound and reaches 304 MB/s. Level 1 is slightly faster with six threads
than with twelve: the workload is memory-bound and SMT siblings contend. Ratios
are identical across thread counts because every chunk is independently
compressed.

## Decompression

The same two inputs are used for every decompressor:

- Generic ZIP: 7-Zip level 6, 65,634,090 bytes.
- Independent-block ZIP: pizi level 6, 12 threads, 512 KiB chunks,
  69,273,371 bytes.

Both contain the same 211,948,032-byte corpus.

### Generic ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 230.2 | — | — |
| libarchive `bsdtar -xOf` | 479.6 | — | — |
| 7-Zip `t` | 325.9 | 317.5 | 326.6 |
| pizi | 1044.6 | 1503.8 | 1836.0 |

At one thread pizi uses libdeflate for the whole entry and is 2.2× faster than
libarchive and 4.5× faster than Info-ZIP. At multiple threads it falls back to
rapidgzip because the 7-Zip stream has no pizi chunk table. pizi still reaches
1.84 GB/s at 12 threads; the single-threaded tools are unchanged.

### Independent-block ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 232.8 | — | — |
| libarchive `bsdtar -xOf` | 478.5 | — | — |
| 7-Zip `t` | 338.0 | 330.7 | 336.2 |
| pizi | 1264.2 | 5337.3 | 5765.8 |

The independent chunk table lets pizi decode chunks directly with libdeflate
instead of reconstructing rapidgzip windows. At six threads pizi reaches
5.34 GB/s, 11.2× faster than libarchive and 16.1× faster than 7-Zip. Twelve
threads reaches 5.77 GB/s; the scaling curve below shows the peak at ten
threads. Peak RSS is 22 MiB at six threads and 32 MiB at twelve, against
269 MiB for the whole-entry generic path. Optional mimalloc builds raise these
throughputs further; see [Allocator: mimalloc](#allocator-mimalloc).

## Multi-file archive

The Silesia tar was unpacked into its 12 individual files and archived as a
directory. Compression table: level 6. Decompression table: the pizi archive
created with 12 threads.

### Compression

| Tool | Threads | MB/s | Ratio | Peak RSS |
| --- | ---: | ---: | ---: | ---: |
| Info-ZIP `zip -6` | 1 | 35.5 | 3.106× | 13 MiB |
| libarchive level 6 | 1 | 37.0 | 3.107× | 13 MiB |
| 7-Zip `-mx=6` | 1 | 14.3 | 3.229× | 13 MiB |
| pizi | 1 | 90.7 | 3.060× | 13 MiB |
| pizi | 6 | 401.4 | 3.060× | 23 MiB |
| pizi | 12 | 580.0 | 3.060× | 46 MiB |

Per-entry startup and the smaller average entry size cost about 12% versus the
single-file archive at 12 threads (580.0 vs 658.1 MB/s).

### Decompression

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 229.7 | — | — |
| libarchive `bsdtar -xOf` | 476.4 | — | — |
| 7-Zip `t` | 331.8 | 329.3 | 332.3 |
| pizi | 1144.5 | 2345.0 | 2371.9 |

pizi is 2.4× faster than libarchive at one thread and 4.9× at six threads.
Six and twelve threads are within 1% of each other: with 12 entries the
per-entry parallelism, not the chunk pipeline, is the limit.

## Thread scaling

pizi on the single-file Silesia corpus, level 6, default chunk size.
Decompression uses the pizi independent archive or the 7-Zip generic archive
described above.

| Threads | Compress MB/s | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 90.1 | 1257.3 | 1052.9 |
| 2 | 183.9 | 2409.2 | 1034.6 |
| 4 | 359.3 | 4406.3 | 1178.1 |
| 6 | 511.5 | 5476.9 | 1521.9 |
| 8 | 583.5 | 5855.9 | 1732.0 |
| 10 | 644.6 | **6082.8** | 1806.0 |
| 12 | **664.9** | 5679.2 | **1843.4** |

Peak RSS:

| Threads | Compress | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 13 MiB | 13 MiB | 269 MiB |
| 2 | 13 MiB | 14 MiB | 269 MiB |
| 4 | 19 MiB | 18 MiB | 54 MiB |
| 6 | 23 MiB | 22 MiB | 76 MiB |
| 8 | 28 MiB | 26 MiB | 85 MiB |
| 10 | 33 MiB | 30 MiB | 106 MiB |
| 12 | 38 MiB | 32 MiB | 126 MiB |

Notes:

- Generic archives use libdeflate for the whole entry at one and two threads,
  which is fast but needs the full uncompressed buffer in memory. From four
  threads upward they fall back to rapidgzip.
- Independent archives use the bounded-memory chunk pipeline at every thread
  count, so one worker needs about 13 MiB instead of the full entry.
- Compression scales sublinearly because zlib-ng's level-6 compressor is the
  bottleneck and every worker reinitializes a chunk state.
- `-p 0` uses every logical CPU, 12 on this machine. Independent decode peaks
  at ten threads here and drops about 7% at twelve, because the pipeline's
  working set is 26 chunks of 512 KiB at twelve threads (about 26 MiB) and
  the SMT siblings contend for the 32 MiB L3. An explicit `-p 10` is slightly
  faster than the default; `-p 12` is still well ahead of the six-thread
  physical-core count.

## ISA-L effect

pizi-produced archives use the libdeflate chunk decoder, so ISA-L does not
affect their decompression. ISA-L still accelerates the rapidgzip fallback used
for ordinary foreign DEFLATE streams. On the 7-Zip generic input, best of nine
alternating runs:

| Threads | ISA-L off | ISA-L on |
| ---: | ---: | ---: |
| 6 | 1297 MB/s | 1574 MB/s |
| 12 | 1634 MB/s | 1871 MB/s |

ISA-L improves the rapidgzip fallback by 21% at six threads and 15% at twelve.

These numbers predate one change: `pizi` now skips rapidgzip's internal
checksum pass and verifies the entry once with libdeflate's CRC32 instead
(rapidgzip still checks the footer size). On the same input, removing the
duplicate pass is worth 2-6% with ISA-L and 7-8% without it, so the generic-ZIP
numbers above are conservative and ISA-L's remaining benefit is smaller.

## Allocator: mimalloc

Selective mimalloc is the default allocator since 0.2.1. Two modes are
available:

- `-DPIZI_MIMALLOC_SELECTIVE=ON` (default) links mimalloc without a global
  override and uses it only for independent-chunk decompression buffers.
  Generic ZIP paths keep the platform allocator.
- `-DPIZI_MIMALLOC=ON` replaces `malloc`/`new` globally and takes precedence
  over selective mode.

The same independent-block archive as above (pizi level 6, 12 threads, 512 KiB
chunks), decoded with `pizi t`, medians of seven interleaved runs:

| Allocator | 1 thread | 6 threads | 12 threads | Peak RSS, 12T |
| --- | ---: | ---: | ---: | ---: |
| platform | 1259.0 | 5543.0 | 5668.0 | 32 MiB |
| selective mimalloc (default) | 1264.0 | 5976.0 | 6748.0 | 41 MiB |
| global mimalloc | 1245.0 | 6079.0 | 6733.0 | 47 MiB |

At six threads selective mimalloc improves independent decompression by 7.8%
and at twelve threads by 19.1%, at the cost of about 9 MiB more RSS at twelve
threads. One thread is unaffected because the pipeline barely allocates after
startup.

Effect on the other paths at 12 threads:

| Workload | platform | selective | global |
| --- | ---: | ---: | ---: |
| Generic 7-Zip ZIP | 1837.3 | 1850.0 | 1450.2 |
| Multi-file archive | 2398.6 | 2447.9 | 2477.0 |

The multi-file archive improves slightly because its larger entries use the
chunk pipeline. Selective mimalloc leaves the generic rapidgzip fallback
unchanged, while the global override makes it about 21% slower. For mixed
workloads, selective mode is the better default choice; global mode only makes
sense when every workload is a pizi independent archive.

Selective mimalloc is enabled by default. To build without mimalloc, use
`-DPIZI_MIMALLOC_SELECTIVE=OFF`; for the global override use
`-DPIZI_MIMALLOC=ON`.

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
pbgz's rapidgzip path: 5.34 GB/s at six threads and 5.77 GB/s at twelve, versus
3.62 GB/s at twelve for pbgz. The two use different containers, so the
comparison is about the engines rather than archive compatibility.

## Reproducing

Full matrix:

```bash
python3 bench/matrix.py \
  --pizi build/pizi \
  --corpus /path/to/silesia.tar \
  --outdir /tmp/pizi-matrix \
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
  --repeats 3 \
  --pbgz /path/to/pbgz
```

Both scripts record wall time, CPU time, and peak RSS with `wait4()` and use
the tuned competitor settings above.

## Limitations of these measurements

- tmpfs removes storage variance but also hides page-cache and I/O effects.
- The machine has 6 physical cores and SMT; 12-thread results are not 12
  independent cores. The background desktop load also varies, which is why
  the fastest of several runs is reported.
- Peak RSS comes from `wait4()` on a process forked from Python. The forked
  parent's pages are counted, so values near 13 MiB are at the measurement
  floor; read them as "about 13 MiB or less".
- Compression ratios depend heavily on level and chunk size. The independent
  chunk metadata is ignored by other tools.
