#!/usr/bin/env python3
"""Full benchmark matrix for pizi.

Produces the data used by docs/benchmarks.md: compression by level/thread,
decompression of a generic 7-Zip ZIP and a pizi independent ZIP, multi-file
archives, and thread scaling. Results are written as JSON and CSV.

Example:
  python3 bench/matrix.py --pizi build/pizi \
      --corpus /tmp/silesia.tar --outdir /tmp/pizi-matrix
"""

import argparse
import csv
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def run_measured(cmd, stdout_path=os.devnull):
    out_fd = os.open(stdout_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o666)
    err_fd = os.open(os.devnull, os.O_WRONLY)
    start = time.monotonic()
    pid = os.fork()
    if pid == 0:
        try:
            os.dup2(out_fd, 1)
            os.dup2(err_fd, 2)
            os.execvp(cmd[0], cmd)
        finally:
            os._exit(127)
    os.close(out_fd)
    os.close(err_fd)
    _, status, usage = os.wait4(pid, 0)
    wall = time.monotonic() - start
    code = os.waitstatus_to_exitcode(status)
    cpu = (usage.ru_utime + usage.ru_stime) / wall * 100 if wall else 0.0
    return wall, usage.ru_maxrss / 1024.0, cpu, code


def best(cmd, repeats, stdout_path=os.devnull):
    result = None
    for _ in range(repeats):
        wall, rss, cpu, code = run_measured(cmd, stdout_path)
        if code != 0:
            raise RuntimeError(f"command failed ({code}): {' '.join(cmd)}")
        if result is None or wall < result[0]:
            result = (wall, rss, cpu)
    return result


def unlink(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def compression_row(label, cmd, output, input_size, repeats):
    unlink(output)
    wall, rss, cpu = best(cmd, repeats)
    size = os.path.getsize(output)
    return {
        "tool": label,
        "wall_s": round(wall, 4),
        "speed_mbs": round(input_size / 1e6 / wall, 1),
        "rss_mib": round(rss, 1),
        "cpu_pct": round(cpu),
        "output_size": size,
        "ratio": round(input_size / size, 3),
    }


def decompression_row(label, threads, cmd, input_size, repeats):
    wall, rss, cpu = best(cmd, repeats)
    return {
        "tool": label,
        "threads": threads,
        "wall_s": round(wall, 4),
        "speed_mbs": round(input_size / 1e6 / wall, 1),
        "rss_mib": round(rss, 1),
        "cpu_pct": round(cpu),
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pizi", default="build/pizi")
    parser.add_argument("--corpus", required=True)
    parser.add_argument("--outdir", default=None)
    parser.add_argument("--repeats", type=int, default=2)
    parser.add_argument("--levels", default="1,6,9")
    parser.add_argument("--threads", default="1,6,12")
    parser.add_argument("--scale-threads", default="1,2,4,6,8,12")
    args = parser.parse_args()

    pizi = str(Path(args.pizi).resolve())
    corpus = Path(args.corpus).resolve()
    size = corpus.stat().st_size
    levels = [int(v) for v in args.levels.split(",")]
    threads = [int(v) for v in args.threads.split(",")]
    scale_threads = [int(v) for v in args.scale_threads.split(",")]

    if args.outdir:
        work = Path(args.outdir).resolve()
        work.mkdir(parents=True, exist_ok=True)
    else:
        work = Path(tempfile.mkdtemp(prefix="pizi-matrix-"))

    have = {name: shutil.which(name) is not None
            for name in ("zip", "unzip", "7z", "bsdtar", "tar")}
    results = {"compression": {}, "decompression": {}, "multi": {}, "scaling": {}}

    # ---- compression ------------------------------------------------------
    for level in levels:
        if have["zip"]:
            results["compression"][f"zip-{level}"] = compression_row(
                "Info-ZIP zip", ["zip", f"-{level}", "-q",
                                 str(work / f"zip-{level}.zip"), "-j", str(corpus)],
                str(work / f"zip-{level}.zip"), size, args.repeats)
        if have["bsdtar"]:
            results["compression"][f"bsdtar-{level}"] = compression_row(
                "libarchive", ["bsdtar", "--format", "zip", "--options",
                               f"zip:compression-level={level}", "-cf",
                               str(work / f"bsdtar-{level}.zip"), "-C",
                               str(corpus.parent), corpus.name],
                str(work / f"bsdtar-{level}.zip"), size, args.repeats)
        if have["7z"]:
            # The ZIP writer is effectively single-threaded.
            results["compression"][f"7z-{level}"] = compression_row(
                "7-Zip", ["7z", "a", "-tzip", f"-mx={level}", "-mmt=on",
                          str(work / f"7z-{level}.zip"), str(corpus)],
                str(work / f"7z-{level}.zip"), size,
                1 if level >= 9 else args.repeats)
        for thread in threads:
            results["compression"][f"pizi-{level}-{thread}"] = compression_row(
                "pizi", [pizi, "a", "-f", f"-{level}", "-p", str(thread),
                         str(work / f"pizi-{level}-{thread}.zip"), str(corpus)],
                str(work / f"pizi-{level}-{thread}.zip"), size, args.repeats)
        print(f"compression level {level} done", flush=True)

    # ---- decompression inputs --------------------------------------------
    generic = work / "generic-7z.zip"
    independent = work / "independent-pizi.zip"
    if have["7z"]:
        unlink(generic)
        subprocess.run(["7z", "a", "-tzip", "-mx=6", "-mmt=on",
                        str(generic), str(corpus)], check=True,
                       stdout=subprocess.DEVNULL)
    unlink(independent)
    subprocess.run([pizi, "a", "-f", "-6", "-p", "12", "-b", "1024",
                    str(independent), str(corpus)], check=True,
                   stdout=subprocess.DEVNULL)
    results["inputs"] = {
        "generic": {"size": os.path.getsize(generic), "ratio": round(size / os.path.getsize(generic), 3)},
        "independent": {"size": os.path.getsize(independent), "ratio": round(size / os.path.getsize(independent), 3)},
    }

    # ---- decompression ---------------------------------------------------
    for prefix, archive in (("generic", generic), ("independent", independent)):
        for thread in threads:
            results["decompression"][f"{prefix}-pizi-{thread}"] = decompression_row(
                "pizi", thread, [pizi, "t", "-p", str(thread), str(archive)],
                size, args.repeats)
            if have["7z"]:
                results["decompression"][f"{prefix}-7z-{thread}"] = decompression_row(
                    "7-Zip", thread, ["7z", "t", f"-mmt={thread}", str(archive)],
                    size, args.repeats)
        if have["unzip"]:
            results["decompression"][f"{prefix}-zip-1"] = decompression_row(
                "Info-ZIP unzip", 1, ["unzip", "-p", str(archive)], size, args.repeats)
        if have["bsdtar"]:
            results["decompression"][f"{prefix}-libarchive-1"] = decompression_row(
                "libarchive", 1, ["bsdtar", "-xOf", str(archive)], size, args.repeats)
        print(f"decompression {prefix} done", flush=True)

    # ---- multi-file ------------------------------------------------------
    multi_source = work / "silesia-multi"
    multi_ok = False
    if have["tar"]:
        try:
            if multi_source.exists():
                shutil.rmtree(multi_source)
            multi_source.mkdir(parents=True)
            subprocess.run(["tar", "-xf", str(corpus), "-C", str(multi_source)],
                           check=True, stdout=subprocess.DEVNULL)
            multi_ok = True
        except subprocess.CalledProcessError:
            multi_ok = False
    if multi_ok:
        multi_size = sum(p.stat().st_size for p in multi_source.iterdir() if p.is_file())
        multi_archive = work / "multi-pizi.zip"
        subprocess.run([pizi, "a", "-f", "-6", "-p", "12", "-b", "1024",
                        str(multi_archive), str(multi_source)], check=True,
                       stdout=subprocess.DEVNULL)
        results["multi"]["input_size"] = multi_size
        results["multi"]["archive_size"] = multi_archive.stat().st_size
        for thread in threads:
            results["multi"][f"compress-pizi-{thread}"] = compression_row(
                "pizi", [pizi, "a", "-f", "-6", "-p", str(thread), "-b", "1024",
                         str(work / f"multi-pizi-{thread}.zip"), str(multi_source)],
                str(work / f"multi-pizi-{thread}.zip"), multi_size, args.repeats)
        if have["zip"]:
            results["multi"]["compress-zip-1"] = compression_row(
                "Info-ZIP zip", ["zip", "-6", "-q", "-r",
                                 str(work / "multi-zip.zip"), str(multi_source)],
                str(work / "multi-zip.zip"), multi_size, args.repeats)
        if have["bsdtar"]:
            results["multi"]["compress-bsdtar-1"] = compression_row(
                "libarchive", ["bsdtar", "--format", "zip", "--options",
                               "zip:compression-level=6", "-cf",
                               str(work / "multi-bsdtar.zip"), "-C",
                               str(multi_source.parent), multi_source.name],
                str(work / "multi-bsdtar.zip"), multi_size, args.repeats)
        if have["7z"]:
            results["multi"]["compress-7z-1"] = compression_row(
                "7-Zip", ["7z", "a", "-tzip", "-mx=6", "-mmt=1",
                          str(work / "multi-7z.zip"), str(multi_source)],
                str(work / "multi-7z.zip"), multi_size, args.repeats)
        for thread in threads:
            results["multi"][f"decomp-pizi-{thread}"] = decompression_row(
                "pizi", thread, [pizi, "t", "-p", str(thread), str(multi_archive)],
                multi_size, args.repeats)
            if have["7z"]:
                results["multi"][f"decomp-7z-{thread}"] = decompression_row(
                    "7-Zip", thread, ["7z", "t", f"-mmt={thread}", str(multi_archive)],
                    multi_size, args.repeats)
        if have["unzip"]:
            results["multi"]["decomp-zip-1"] = decompression_row(
                "Info-ZIP unzip", 1, ["unzip", "-p", str(multi_archive)],
                multi_size, args.repeats)
        if have["bsdtar"]:
            results["multi"]["decomp-libarchive-1"] = decompression_row(
                "libarchive", 1, ["bsdtar", "-xOf", str(multi_archive)],
                multi_size, args.repeats)
        print("multi-file done", flush=True)

    # ---- thread scaling --------------------------------------------------
    for thread in scale_threads:
        archive = work / f"scale-{thread}.zip"
        results["scaling"][f"compress-{thread}"] = compression_row(
            "pizi", [pizi, "a", "-f", "-6", "-p", str(thread), "-b", "1024",
                     str(archive), str(corpus)], str(archive), size, args.repeats)
        results["scaling"][f"decomp-independent-{thread}"] = decompression_row(
            "pizi", thread, [pizi, "t", "-p", str(thread), str(independent)],
            size, args.repeats)
        results["scaling"][f"decomp-generic-{thread}"] = decompression_row(
            "pizi", thread, [pizi, "t", "-p", str(thread), str(generic)],
            size, args.repeats)
    print("scaling done", flush=True)

    with open(work / "results.json", "w") as f:
        json.dump(results, f, indent=2, sort_keys=True)
    with open(work / "compression.csv", "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(next(iter(results["compression"].values())).keys()))
        writer.writeheader()
        writer.writerows(results["compression"].values())
    with open(work / "decompression.csv", "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(next(iter(results["decompression"].values())).keys()))
        writer.writeheader()
        writer.writerows(results["decompression"].values())
    print(f"results: {work}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
