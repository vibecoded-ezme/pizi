#!/usr/bin/env python3
"""Reproducible benchmarks for pizi.

The script measures wall time, CPU time and peak RSS with wait4(), so it does
not depend on /usr/bin/time.  Outputs a CSV and a Markdown table.

Example:
  python3 bench/benchmark.py --pizi build/pizi --corpus /tmp/silesia.tar \
      --outdir /tmp/pizi-bench --threads 12
"""

import argparse
import csv
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CORPUS = None


def run_measured(cmd, stdout_path=os.devnull, cwd=None):
    """Run cmd, returning (wall_s, rss_mib, cpu_pct, exit_code)."""
    out_fd = os.open(stdout_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o666)
    err_fd = os.open(os.devnull, os.O_WRONLY)
    start = time.monotonic()
    pid = os.fork()
    if pid == 0:
        try:
            os.dup2(out_fd, 1)
            os.dup2(err_fd, 2)
            if cwd:
                os.chdir(cwd)
            os.execvp(cmd[0], cmd)
        finally:
            os._exit(127)
    os.close(out_fd)
    os.close(err_fd)
    _, status, usage = os.wait4(pid, 0)
    wall = time.monotonic() - start
    code = os.waitstatus_to_exitcode(status)
    cpu = usage.ru_utime + usage.ru_stime
    return wall, usage.ru_maxrss / 1024.0, (cpu / wall * 100.0 if wall else 0.0), code


def measure(cmd, repeats=3, stdout_path=os.devnull, cwd=None):
    best = None
    for _ in range(repeats):
        wall, rss, cpu, code = run_measured(cmd, stdout_path, cwd)
        if code != 0:
            raise RuntimeError(f"command failed ({code}): {' '.join(str(x) for x in cmd)}")
        if best is None or wall < best[0]:
            best = (wall, rss, cpu)
    return best


def archive_size(path):
    return Path(path).stat().st_size


def rows_for_compression(pizi, corpus, work, threads, repeats, pbgz=None):
    name = Path(corpus).name
    size = Path(corpus).stat().st_size
    rows = []

    configs = [
        ("pizi-l6", [pizi, "a", "-f", "-6", "-p", str(threads)]),
        ("pizi-l1", [pizi, "a", "-f", "-1", "-p", str(threads)]),
        ("pizi-l9", [pizi, "a", "-f", "-9", "-p", str(threads)]),
    ]
    for label, command in configs:
        archive = work / f"{label}.zip"
        wall, rss, cpu = measure(command + [str(archive), str(corpus)], repeats)
        rows.append({
            "tool": label, "input": name, "input_size": size,
            "output_size": archive_size(archive),
            "wall_s": round(wall, 4), "speed_mbs": round(size / 1e6 / wall, 1),
            "ratio": round(size / archive_size(archive), 3),
            "rss_mib": round(rss, 1), "cpu_pct": round(cpu),
        })
        print(f"{label:24} {size/1e6/wall:8.1f} MB/s  ratio {size/archive_size(archive):5.3f}  "
              f"RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("7z"):
        archive = work / "7z-l9.zip"
        wall, rss, cpu = measure(["7z", "a", "-tzip", "-mx=9", "-mmt=on",
                                  str(archive), corpus], repeats)
        rows.append({
            "tool": "7z-l9", "input": name, "input_size": size,
            "output_size": archive_size(archive),
            "wall_s": round(wall, 4), "speed_mbs": round(size / 1e6 / wall, 1),
            "ratio": round(size / archive_size(archive), 3),
            "rss_mib": round(rss, 1), "cpu_pct": round(cpu),
        })
        print(f"{'7z-l9':24} {size/1e6/wall:8.1f} MB/s  ratio {size/archive_size(archive):5.3f}  "
              f"RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if pbgz:
        archive = work / "pbgz.gz"
        wall, rss, cpu = measure([pbgz, "-6", "-T", str(threads), "-c",
                                  str(corpus)], repeats, stdout_path=str(archive))
        rows.append({
            "tool": "pbgz-l6 (gzip reference)", "input": name, "input_size": size,
            "output_size": archive_size(archive),
            "wall_s": round(wall, 4), "speed_mbs": round(size / 1e6 / wall, 1),
            "ratio": round(size / archive_size(archive), 3),
            "rss_mib": round(rss, 1), "cpu_pct": round(cpu),
        })
        print(f"{'pbgz-l6 (gzip reference)':24} {size/1e6/wall:8.1f} MB/s  ratio {size/archive_size(archive):5.3f}  "
              f"RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("zip"):
        archive = work / "infozip-l9.zip"
        if archive.exists():
            archive.unlink()
        wall, rss, cpu = measure(["zip", "-9", "-q", str(archive), "-j", str(corpus)],
                                 repeats)
        rows.append({
            "tool": "Info-ZIP zip -9", "input": name, "input_size": size,
            "output_size": archive_size(archive),
            "wall_s": round(wall, 4), "speed_mbs": round(size / 1e6 / wall, 1),
            "ratio": round(size / archive_size(archive), 3),
            "rss_mib": round(rss, 1), "cpu_pct": round(cpu),
        })
        print(f"{'Info-ZIP zip -9':24} {size/1e6/wall:8.1f} MB/s  ratio {size/archive_size(archive):5.3f}  "
              f"RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("bsdtar"):
        archive = work / "bsdtar-l9.zip"
        if archive.exists():
            archive.unlink()
        wall, rss, cpu = measure(["bsdtar", "--format", "zip", "--options",
                                  "zip:compression-level=9", "-cf", str(archive),
                                  "-C", str(Path(corpus).parent), Path(corpus).name],
                                 repeats)
        rows.append({
            "tool": "bsdtar l9", "input": name, "input_size": size,
            "output_size": archive_size(archive),
            "wall_s": round(wall, 4), "speed_mbs": round(size / 1e6 / wall, 1),
            "ratio": round(size / archive_size(archive), 3),
            "rss_mib": round(rss, 1), "cpu_pct": round(cpu),
        })
        print(f"{'bsdtar l9':24} {size/1e6/wall:8.1f} MB/s  ratio {size/archive_size(archive):5.3f}  "
              f"RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")
    return rows


def rows_for_decompression(pizi, work, threads, repeats, pbgz=None):
    rows = []
    archives = [
        ("pizi-l6", work / "pizi-l6.zip"),
    ]
    for label, archive in archives:
        if not archive.exists():
            continue
        best = None
        for _ in range(repeats):
            wall, rss, cpu, code = run_measured([pizi, "t", "-p", str(threads), str(archive)])
            if code != 0:
                raise RuntimeError(f"pizi test failed: {archive}")
            if best is None or wall < best[0]:
                best = (wall, rss, cpu)
        wall, rss, cpu = best
        rows.append({"tool": label, "archive": archive.name,
                     "wall_s": round(wall, 4), "rss_mib": round(rss, 1),
                     "cpu_pct": round(cpu)})
        print(f"{label:24} {CORPUS/1e6/wall:8.1f} MB/s  RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("7z") and (work / "7z-l9.zip").exists():
        best = None
        for _ in range(repeats):
            wall, rss, cpu, code = run_measured(
                ["7z", "t", "-mmt=on", str(work / "7z-l9.zip")])
            if code != 0:
                raise RuntimeError("7z test failed")
            if best is None or wall < best[0]:
                best = (wall, rss, cpu)
        wall, rss, cpu = best
        rows.append({"tool": "7z-l9", "archive": "7z-l9.zip",
                     "wall_s": round(wall, 4), "rss_mib": round(rss, 1),
                     "cpu_pct": round(cpu)})
        print(f"{'7z-l9':24} {CORPUS/1e6/wall:8.1f} MB/s  RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if pbgz and (work / "pbgz.gz").exists():
        best = None
        for _ in range(repeats):
            wall, rss, cpu, code = run_measured(
                [pbgz, "-d", "-T", str(threads), "-c", str(work / "pbgz.gz")])
            if code != 0:
                raise RuntimeError("pbgz test failed")
            if best is None or wall < best[0]:
                best = (wall, rss, cpu)
        wall, rss, cpu = best
        rows.append({"tool": "pbgz (gzip reference)", "archive": "pbgz.gz",
                     "wall_s": round(wall, 4), "rss_mib": round(rss, 1),
                     "cpu_pct": round(cpu)})
        print(f"{'pbgz (gzip reference)':24} {CORPUS/1e6/wall:8.1f} MB/s  RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("bsdtar") and (work / "pizi-l6.zip").exists():
        best = None
        for _ in range(repeats):
            wall, rss, cpu, code = run_measured(
                ["bsdtar", "-xOf", str(work / "pizi-l6.zip")])
            if code != 0:
                raise RuntimeError("bsdtar test failed")
            if best is None or wall < best[0]:
                best = (wall, rss, cpu)
        wall, rss, cpu = best
        rows.append({"tool": "bsdtar -xOf", "archive": "pizi-l6.zip",
                     "wall_s": round(wall, 4), "rss_mib": round(rss, 1),
                     "cpu_pct": round(cpu)})
        print(f"{'bsdtar -xOf':24} {CORPUS/1e6/wall:8.1f} MB/s  RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")

    if shutil.which("unzip") and (work / "pizi-l6.zip").exists():
        best = None
        for _ in range(repeats):
            wall, rss, cpu, code = run_measured(
                ["unzip", "-p", str(work / "pizi-l6.zip")])
            if code != 0:
                raise RuntimeError("unzip test failed")
            if best is None or wall < best[0]:
                best = (wall, rss, cpu)
        wall, rss, cpu = best
        rows.append({"tool": "unzip -p", "archive": "pizi-l6.zip",
                     "wall_s": round(wall, 4), "rss_mib": round(rss, 1),
                     "cpu_pct": round(cpu)})
        print(f"{'unzip -p':24} {CORPUS/1e6/wall:8.1f} MB/s  RSS {rss:6.1f} MiB  CPU {cpu:5.0f}%")
    return rows


def main():
    global CORPUS
    parser = argparse.ArgumentParser()
    parser.add_argument("--pizi", default="build/pizi")
    parser.add_argument("--corpus", required=True)
    parser.add_argument("--outdir", default=None)
    parser.add_argument("--threads", type=int, default=12)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--pbgz", default=None,
                        help="optional pbgz binary for a gzip/BGZF reference")
    args = parser.parse_args()

    pizi = str(Path(args.pizi).resolve())
    corpus = Path(args.corpus).resolve()
    CORPUS = corpus.stat().st_size
    if args.outdir:
        work = Path(args.outdir).resolve()
        work.mkdir(parents=True, exist_ok=True)
    else:
        work = Path(tempfile.mkdtemp(prefix="pizi-bench-"))

    print(f"corpus: {corpus} ({CORPUS} bytes)")
    compression = rows_for_compression(pizi, corpus, work, args.threads,
                                       args.repeats, args.pbgz)
    decompression = rows_for_decompression(pizi, work, args.threads,
                                           args.repeats, args.pbgz)

    with open(work / "compression.csv", "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(compression[0].keys()))
        writer.writeheader()
        writer.writerows(compression)
    with open(work / "decompression.csv", "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(decompression[0].keys()))
        writer.writeheader()
        writer.writerows(decompression)

    print("\nCompression:")
    print("| Tool | Size (B) | Ratio | MB/s | RSS (MiB) | CPU |")
    print("| --- | ---: | ---: | ---: | ---: | ---: |")
    for row in compression:
        print(f"| {row['tool']} | {row['output_size']} | {row['ratio']} | "
              f"{row['speed_mbs']} | {row['rss_mib']} | {row['cpu_pct']}% |")
    print("\nDecompression:")
    print("| Tool | MB/s | RSS (MiB) | CPU |")
    print("| --- | ---: | ---: | ---: |")
    for row in decompression:
        speed = CORPUS / 1e6 / row["wall_s"]
        print(f"| {row['tool']} | {speed:.1f} | {row['rss_mib']} | {row['cpu_pct']}% |")
    print(f"\nCSV files: {work}")


if __name__ == "__main__":
    sys.exit(main())
