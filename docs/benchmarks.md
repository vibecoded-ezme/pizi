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
| `pizi` | 0.1.0 | zlib-ng 2.3.3 (chunked), libdeflate 1.27 (single chunk) | libdeflate 1.27 (1T), rapidgzip 0.16.2 + zlib-ng 2.3.3 (parallel/fallback) |
| Info-ZIP `zip` / `unzip` | 3.0 / 6.00 | zlib 1.4 | zlib 1.4 |
| 7-Zip | 26.06 | DEFLATE | DEFLATE |
| libarchive `bsdtar` | 3.8.11 | zlib 1.4 | zlib 1.4 |

`pizi` was built in Release mode with default options, including ISA-L 2.32.1
for rapidgzip decoding. Compression is unaffected by ISA-L.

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
| 1 | 2.739× / 86.3 | 3.017× / 54.1 | 2.743× / 100.0 | 2.249× / 244.8 |
| 6 | 3.106× / 28.6 | 3.229× / 11.4 | 3.106× / 29.1 | 3.068× / 72.3 |
| 9 | 3.133× / 11.8 | 3.275× / 1.8 | 3.133× / 11.9 | 3.128× / 29.1 |

At one thread pizi is 2.5–2.8× faster than Info-ZIP and libarchive at levels
1 and 6, and 2.5× faster at level 9. It gives up ratio relative to 7-Zip,
especially at level 9, where 7-Zip allocates far more effort. pizi's level 9
ratio is 3.128×, between Info-ZIP/libarchive (3.133×) and pizi level 6
(3.068×).

### Six threads

Only pizi scales; the other tools are single-threaded.

| Level | pizi |
| ---: | ---: |
| 1 | 2.249× / 1209.4 |
| 6 | 3.068× / 403.7 |
| 9 | 3.128× / 164.0 |

### Twelve threads

| Level | pizi |
| ---: | ---: |
| 1 | 2.249× / 1358.1 |
| 6 | 3.068× / 547.6 |
| 9 | 3.128× / 245.9 |

pizi reaches 1.36 GB/s at level 1 and 548 MB/s at level 6. Level 9 is
compute-bound and reaches 246 MB/s. The chunk size is 1 MiB; level-1 and
level-6 ratios are identical across thread counts because every chunk is
independently compressed.

## Decompression

The same two inputs are used for every decompressor:

- Generic ZIP: 7-Zip level 6, 65,631,679 bytes.
- Independent-block ZIP: pizi level 6, 12 threads, 1 MiB chunks,
  69,090,242 bytes.

Both contain the same 211,948,032-byte corpus.

### Generic ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 179.2 | — | — |
| 7-Zip `t` | 252.8 | 251.8 | 252.9 |
| libarchive `bsdtar -xOf` | 372.7 | — | — |
| pizi | 838.2 | 1355.5 | 1627.9 |

At one thread pizi uses libdeflate for the whole entry and is 2.2× faster than
libarchive and 4.7× faster than Info-ZIP. At multiple threads it falls back to
rapidgzip because the 7-Zip stream has no pizi chunk table. pizi still reaches
1.63 GB/s at 12 threads; the single-threaded tools are unchanged.

### Independent-block ZIP input

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 183.8 | — | — |
| 7-Zip `t` | 265.1 | 265.6 | 261.3 |
| libarchive `bsdtar -xOf` | 375.9 | — | — |
| pizi | 840.7 | 3400.3 | 2835.0 |

The independent chunk table lets pizi decode chunks directly with libdeflate
instead of reconstructing rapidgzip windows. At six threads pizi reaches
3.40 GB/s, 9.0× faster than libarchive and 12.8× faster than 7-Zip. Twelve
threads are slower than six on this machine because of scheduling and
output-write overhead. Peak RSS is about 29 MiB at six threads versus 273 MiB
for the whole-entry one-thread path.

## Multi-file archive

The Silesia tar was unpacked into its 12 individual files and archived as a
directory. Compression table: level 6. Decompression table: the pizi archive
created with 12 threads.

### Compression

| Tool | Threads | MB/s | Ratio | Peak RSS |
| --- | ---: | ---: | ---: | ---: |
| pizi | 1 | 71.5 | 3.068× | 9 MiB |
| pizi | 6 | 298.4 | 3.068× | 36 MiB |
| pizi | 12 | 427.5 | 3.068× | 67 MiB |
| Info-ZIP `zip -6` | 1 | 28.5 | 3.106× | 11 MiB |
| 7-Zip `-mx=6` | 1 | 11.3 | 3.229× | 12 MiB |
| libarchive level 6 | 1 | 28.9 | 3.107× | 11 MiB |

Per-entry startup and the smaller average entry size cost about 22% versus the
single-file archive at 12 threads (427.5 vs 547.6 MB/s).

### Decompression

| Decompressor | 1 thread | 6 threads | 12 threads |
| --- | ---: | ---: | ---: |
| Info-ZIP `unzip -p` | 184.0 | — | — |
| 7-Zip `t` | 263.4 | 264.7 | 265.0 |
| libarchive `bsdtar -xOf` | 380.0 | — | — |
| pizi | 803.0 | 1705.3 | 1546.5 |

pizi is 4.5× faster than libarchive at one thread and 4.5× faster at six
threads. As with the single-file independent archive, six threads beat twelve
on this machine.

## Thread scaling

pizi on the single-file Silesia corpus. Compression is level 6 with 1 MiB
chunks. Decompression uses the pizi independent archive or the 7-Zip generic
archive described above.

| Threads | Compress MB/s | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 70.9 | 838.8 | 852.3 |
| 2 | 143.5 | 846.7 | 847.1 |
| 4 | 280.2 | 3040.2 | 1011.9 |
| 6 | 398.6 | 3525.1 | 1320.0 |
| 8 | 463.7 | 3441.2 | 1499.4 |
| 12 | 545.5 | 2669.3 | 1637.6 |

Peak RSS:

| Threads | Compress | Decompress independent | Decompress generic |
| ---: | ---: | ---: | ---: |
| 1 | 11 MiB | 272 MiB | 269 MiB |
| 2 | 18 MiB | 273 MiB | 269 MiB |
| 4 | 29 MiB | 23 MiB | 79 MiB |
| 6 | 39 MiB | 29 MiB | 97 MiB |
| 8 | 51 MiB | 35 MiB | 119 MiB |
| 12 | 77 MiB | 46 MiB | 174 MiB |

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
| ISA-L off | 1396 MB/s |
| ISA-L on | 1558 MB/s |

ISA-L improves the rapidgzip fallback by about 12%.

## Reference: pbgz 0.4.1

pbgz is the ancestor of pizi's compression engine. Its build here has ISA-L
disabled, so the decompression numbers are a lower bound for pbgz.

| Threads | pbgz compression | pbgz decompression |
| ---: | ---: | ---: |
| 1 | 110 MB/s | 797 MB/s |
| 6 | 613 MB/s | 2086 MB/s |
| 12 | 751 MB/s | 2836 MB/s |

pbgz's BGZF compression uses libdeflate directly and is faster than pizi's
parallel chunked compression. pizi's independent decompression is comparable to
pbgz's rapidgzip path at 12 threads on the 202 MiB corpus (2.67 vs 2.84 GB/s)
and faster on the 4× corpus (3.76 GB/s).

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
