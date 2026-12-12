#!/usr/bin/env python3
"""Integration tests for pizi.

Usage: integration.py /path/to/pizi
"""

import hashlib
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib
from pathlib import Path

PIZI = str(Path(sys.argv[1] if len(sys.argv) > 1 else "build/pizi").resolve())
FAILURES = []


def run(args, **kwargs):
    return subprocess.run([PIZI] + args, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, **kwargs)


def check(condition, message):
    if not condition:
        FAILURES.append(message)
        print("FAIL:", message)
    else:
        print("ok:", message)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def chunk_table(info):
    """Return (chunk size, chunk count) from the pizi extra field."""
    extra = info.extra
    pos = 0
    while pos + 4 <= len(extra):
        field = int.from_bytes(extra[pos:pos + 2], "little")
        size = int.from_bytes(extra[pos + 2:pos + 4], "little")
        if field == 0x707A and size >= 10:
            body = extra[pos + 4:pos + 4 + size]
            return (int.from_bytes(body[2:6], "little"),
                    int.from_bytes(body[6:10], "little"))
        pos += 4 + size
    return (0, 0)


def tree(root):
    result = {}
    for path in sorted(Path(root).rglob("*")):
        if path.is_file():
            result[str(path.relative_to(root))] = sha(path)
    return result


def make_source(root):
    root.mkdir(parents=True, exist_ok=True)
    (root / "hello.txt").write_text("hello world\n" * 100)
    (root / "empty").write_bytes(b"")
    (root / "unicode-äöü.txt").write_text("unicode\n")
    sub = root / "sub"
    sub.mkdir()
    (sub / "data.bin").write_bytes(bytes(range(256)) * 4096)
    (sub / "nested").mkdir()
    (sub / "nested" / "deep.txt").write_text("deep\n")
    os.chmod(root / "hello.txt", 0o640)


def test_roundtrip(base, options, label):
    source = base / "source"
    archive = base / f"{label}.zip"
    out = base / f"out-{label}"
    result = run(["a", "-f"] + options + [str(archive), str(source)])
    check(result.returncode == 0, f"{label}: create ({result.stderr.strip()})")
    if result.returncode != 0:
        return
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, f"{label}: extract ({result.stderr.strip()})")
    check(tree(source) == tree(out / "source"), f"{label}: content round trip")

    result = run(["t", str(archive)])
    check(result.returncode == 0, f"{label}: test command")

    result = run(["l", str(archive)])
    check(result.returncode == 0 and "hello.txt" in result.stdout, f"{label}: list command")

    if shutil.which("unzip"):
        result = subprocess.run(["unzip", "-t", str(archive)], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        check(result.returncode == 0, f"{label}: unzip -t")
    if shutil.which("7z"):
        result = subprocess.run(["7z", "t", str(archive)], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        check(result.returncode == 0, f"{label}: 7z t")


def test_foreign_archives(base):
    source = base / "source"
    archive = base / "foreign.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for path in sorted(source.rglob("*")):
            if path.is_file():
                z.write(path, str(path.relative_to(base)))
    out = base / "out-foreign"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, f"foreign: extract ({result.stderr.strip()})")
    check(tree(source) == tree(out / "source"), "foreign: content round trip")

    if shutil.which("7z"):
        seven = base / "seven.zip"
        result = subprocess.run(["7z", "a", "-tzip", str(seven),
                                 str(source / "hello.txt"), str(source / "sub" / "data.bin")],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if result.returncode == 0:
            out7 = base / "out-seven"
            out7.mkdir()
            result = run(["x", "-f", "-C", str(out7), str(seven)])
            check(result.returncode == 0, "7z archive: extract")
            check((out7 / "hello.txt").read_text() == (source / "hello.txt").read_text(),
                  "7z archive: content")

    if shutil.which("bsdtar"):
        bsdtar = base / "bsdtar.zip"
        result = subprocess.run(["bsdtar", "-a", "-cf", str(bsdtar), "-C", str(base),
                                 "source"], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        if result.returncode == 0:
            outb = base / "out-bsdtar"
            outb.mkdir()
            result = run(["x", "-f", "-C", str(outb), str(bsdtar)])
            check(result.returncode == 0, "bsdtar archive: extract")
            check(tree(source) == tree(outb / "source"), "bsdtar archive: content")

    # Stored entries.
    stored = base / "stored.zip"
    with zipfile.ZipFile(stored, "w", zipfile.ZIP_STORED) as z:
        z.write(source / "hello.txt", "source/hello.txt")
    out2 = base / "out-stored"
    out2.mkdir()
    result = run(["x", "-f", "-C", str(out2), str(stored)])
    check(result.returncode == 0, "stored: extract")
    check((out2 / "source" / "hello.txt").read_text() == (source / "hello.txt").read_text(),
          "stored: content")


def test_zip64_extra(base):
    archive = base / "zip64-extra.zip"
    data = b"zip64 test data\n" * 1000
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
        with z.open("zip64.txt", "w", force_zip64=True) as f:
            f.write(data)
    out = base / "out-zip64"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, f"zip64 extra: extract ({result.stderr.strip()})")
    check((out / "zip64.txt").read_bytes() == data, "zip64 extra: content")


def test_data_descriptor(base):
    source = base / "source"
    archive = base / "descriptor.zip"

    class NonSeekable:
        def __init__(self, file):
            self.file = file

        def write(self, data):
            return self.file.write(data)

        def flush(self):
            self.file.flush()

        def tell(self):
            return self.file.tell()

        def seekable(self):
            return False

        def seek(self, *args):
            raise OSError("not seekable")

    with open(archive, "wb") as raw:
        stream = NonSeekable(raw)
        with zipfile.ZipFile(stream, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("descriptor.txt", "descriptor data\n" * 1000)
    out = base / "out-descriptor"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, f"descriptor: extract ({result.stderr.strip()})")
    check((out / "descriptor.txt").read_text() == "descriptor data\n" * 1000,
          "descriptor: content")


def test_corruption(base):
    source = base / "source"
    archive = base / "corrupt.zip"
    result = run(["a", "-f", "-6", str(archive), str(source / "hello.txt")])
    check(result.returncode == 0, "corrupt: create")
    with zipfile.ZipFile(archive) as z:
        info = z.infolist()[0]
        offset = info.header_offset + 30
        with open(archive, "rb") as f:
            f.seek(info.header_offset)
            header = f.read(30)
        name_len = int.from_bytes(header[26:28], "little")
        extra_len = int.from_bytes(header[28:30], "little")
        data_offset = info.header_offset + 30 + name_len + extra_len
    raw = bytearray(archive.read_bytes())
    # Flip a byte in the middle of the compressed payload.
    position = data_offset + max(0, info.compress_size // 2)
    raw[position] ^= 0xFF
    bad = base / "corrupt-bad.zip"
    bad.write_bytes(raw)
    result = run(["t", str(bad)])
    check(result.returncode != 0, "corrupt: test rejects damaged archive")


def test_path_traversal(base):
    archive = base / "traversal.zip"
    with zipfile.ZipFile(archive, "w") as z:
        z.writestr("../evil.txt", "nope")
    out = base / "out-traversal"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode != 0, "traversal: rejected")
    check(not (base / "evil.txt").exists(), "traversal: no file outside destination")


def test_filters(base):
    source = base / "source"
    archive = base / "filters.zip"
    result = run(["a", "-f", str(archive), str(source)])
    check(result.returncode == 0, "filters: create")
    out = base / "out-filters"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive), "source/sub"])
    check(result.returncode == 0, "filters: extract prefix")
    check((out / "source" / "sub" / "data.bin").exists(), "filters: selected file present")
    check(not (out / "source" / "hello.txt").exists(), "filters: unselected file absent")


def test_timestamps(base):
    source = base / "timestamp-source"
    source.mkdir()
    path = source / "stamp.txt"
    path.write_text("timestamp\n")
    stamp = 1_600_000_000
    os.utime(path, (stamp, stamp))
    archive = base / "timestamp.zip"
    result = run(["a", "-f", str(archive), str(source)])
    check(result.returncode == 0, "timestamp: create")
    out = base / "out-timestamp"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, "timestamp: extract")
    extracted = out / "timestamp-source" / "stamp.txt"
    check(abs(extracted.stat().st_mtime - stamp) <= 2,
          "timestamp: mtime preserved")


def test_empty_archive(base):
    archive = base / "empty.zip"
    with zipfile.ZipFile(archive, "w") as z:
        pass
    result = run(["l", str(archive)])
    check(result.returncode == 0 and "0 entries" in result.stdout, "empty: list")
    result = run(["t", str(archive)])
    check(result.returncode == 0, "empty: test")
    out = base / "out-empty"
    out.mkdir()
    result = run(["x", "-C", str(out), str(archive)])
    check(result.returncode == 0, "empty: extract")


def test_permissions(base):
    if os.name != "posix":
        return
    source = base / "source"
    archive = base / "perms.zip"
    result = run(["a", "-f", str(archive), str(source / "hello.txt")])
    check(result.returncode == 0, "perms: create")
    out = base / "out-perms"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, "perms: extract")
    mode = stat.S_IMODE((out / "hello.txt").stat().st_mode)
    check(mode & 0o777 == 0o640, f"perms: mode preserved ({oct(mode)})")


def test_zip_bomb(base):
    archive = base / "bomb.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_STORED) as z:
        z.writestr("bomb.bin", "tiny")
    raw = bytearray(archive.read_bytes())
    eocd = raw.rfind(b"PK\x05\x06")
    central = int.from_bytes(raw[eocd + 16:eocd + 20], "little")
    raw[central + 24:central + 28] = (0xFFFFFFFE).to_bytes(4, "little")
    archive.write_bytes(raw)
    result = run(["t", str(archive)])
    check(result.returncode != 0 and "ZIP bomb" in result.stderr,
          "zip bomb: rejected")

    zeros = base / "zeros.zip"
    with zipfile.ZipFile(zeros, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr("zeros.bin", b"\0" * (5 * 1024 * 1024))
    result = run(["t", str(zeros)])
    check(result.returncode == 0,
          f"zip bomb: compressible archive accepted ({result.stderr.strip()})")


def test_overlapping_entries(base):
    # A tiny quoted-overlap archive: entry 1's local header and data live
    # inside entry 0's stored data.  Both central-directory entries therefore
    # cover the same bytes, which is how non-recursive ZIP bombs multiply
    # their output.
    name0, name1 = b"0", b"1"
    data1 = b"A" * 4096

    def local_header(name, data):
        return struct.pack("<IHHHHHIIIHH", 0x04034b50, 20, 0, 0, 0, 0,
                           zlib.crc32(data), len(data), len(data),
                           len(name), 0) + name

    def central(name, data, offset):
        return struct.pack("<IHHHHHHIIIHHHHHII", 0x02014b50, 20, 20, 0, 0,
                           0, 0, zlib.crc32(data), len(data), len(data),
                           len(name), 0, 0, 0, 0, 0, offset) + name

    lfh1 = local_header(name1, data1)
    entry0 = lfh1 + data1
    lfh0 = local_header(name0, entry0)
    blob = lfh0 + entry0
    directory = central(name0, entry0, 0) + central(name1, data1, len(lfh0))
    eocd = struct.pack("<IHHHHIIH", 0x06054b50, 0, 0, 2, 2,
                       len(directory), len(blob), 0)
    archive = base / "overlap.zip"
    archive.write_bytes(blob + directory + eocd)

    result = run(["l", str(archive)])
    check(result.returncode == 0 and "0" in result.stdout
          and "1" in result.stdout,
          "overlap: listing still works")

    result = run(["t", str(archive)])
    check(result.returncode != 0 and "overlapping" in result.stderr
          and "ZIP bomb" in result.stderr,
          "overlap: test rejects overlapping entries")

    out = base / "overlap-out"
    result = run(["x", "-C", str(out), str(archive)])
    check(result.returncode != 0 and "overlapping" in result.stderr,
          "overlap: extraction rejects overlapping entries")
    check(not out.exists(), "overlap: destination not created")


def test_central_directory_validation(base):
    archive = base / "cd-offset.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_STORED) as z:
        z.writestr("a.txt", "hello")
    raw = bytearray(archive.read_bytes())
    eocd = raw.rfind(b"PK\x05\x06")
    central = int.from_bytes(raw[eocd + 16:eocd + 20], "little")
    raw[central + 42:central + 46] = central.to_bytes(4, "little")
    archive.write_bytes(raw)
    result = run(["l", str(archive)])
    check(result.returncode != 0,
          "central directory: local offset into directory rejected")


def test_symlink_target_not_followed(base):
    if os.name != "posix":
        return
    archive = base / "single.zip"
    with zipfile.ZipFile(archive, "w") as z:
        z.writestr("a.txt", "NEW")
    out = base / "out-symlink-target"
    outside = base / "outside-target"
    out.mkdir()
    outside.write_text("ORIGINAL")
    os.symlink(outside, out / "a.txt")

    result = run(["x", "-C", str(out), str(archive)])
    check(result.returncode != 0, "symlink target: existing link rejected without -f")
    check(outside.read_text() == "ORIGINAL", "symlink target: target untouched")

    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, "symlink target: forced extraction succeeds")
    check(not (out / "a.txt").is_symlink(), "symlink target: link replaced")
    check((out / "a.txt").read_text() == "NEW", "symlink target: content written")
    check(outside.read_text() == "ORIGINAL", "symlink target: target still untouched")


def test_directory_creation_failure(base):
    archive = base / "manydir.zip"
    with zipfile.ZipFile(archive, "w") as z:
        for i in range(50):
            z.writestr(f"dir/f{i}.txt", "x" * 100)
    out = base / "out-dir-failure"
    out.mkdir()
    (out / "dir").write_text("not a directory")
    result = run(["x", "-f", "-p", "4", "-C", str(out), str(archive)], timeout=30)
    check(result.returncode != 0, "directory failure: reported instead of hanging")


def test_auto_method(base):
    root = base / "auto-source"
    root.mkdir()
    random_path = root / "random.bin"
    random_path.write_bytes(os.urandom(300 * 1024))
    text_path = root / "text.txt"
    text_path.write_text("hello world\n" * 20000)
    (root / "empty.bin").write_bytes(b"")

    def methods(path):
        with zipfile.ZipFile(path) as z:
            return {i.filename.rsplit("/", 1)[-1]: i.compress_type
                    for i in z.infolist()}

    # Streamed path: a solo file is never precompressed.
    archive = base / "auto-streamed.zip"
    result = run(["a", "-f", str(archive), str(random_path)])
    check(result.returncode == 0, f"auto: streamed create ({result.stderr.strip()})")
    check(methods(archive)["random.bin"] == zipfile.ZIP_STORED,
          "auto: incompressible streamed entry is stored")

    # Streamed multi-chunk path with a small block size.
    archive = base / "auto-streamed-multichunk.zip"
    result = run(["a", "-f", "-b", "16", "-p", "4", str(archive), str(random_path)])
    check(result.returncode == 0, f"auto: streamed multichunk create ({result.stderr.strip()})")
    check(methods(archive)["random.bin"] == zipfile.ZIP_STORED,
          "auto: incompressible multichunk entry is stored")

    # Precompressed path: several small files are compressed concurrently.
    archive = base / "auto-group.zip"
    result = run(["a", "-f", "-p", "4", str(archive), str(root)])
    check(result.returncode == 0, f"auto: group create ({result.stderr.strip()})")
    grouped = methods(archive)
    check(grouped["random.bin"] == zipfile.ZIP_STORED,
          "auto: incompressible grouped entry is stored")
    check(grouped["text.txt"] == zipfile.ZIP_DEFLATED,
          "auto: compressible grouped entry is deflated")
    check(grouped["empty.bin"] == zipfile.ZIP_STORED, "auto: empty entry is stored")

    out = base / "out-auto-group"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, f"auto: group extract ({result.stderr.strip()})")
    check((out / "auto-source" / "random.bin").read_bytes() == random_path.read_bytes(),
          "auto: stored entry round trip")
    check((out / "auto-source" / "text.txt").read_text() == text_path.read_text(),
          "auto: deflated entry round trip")

    # Explicit deflate never falls back to store, even when it grows.
    archive = base / "auto-forced.zip"
    result = run(["a", "-f", "-m", "deflate", str(archive), str(random_path)])
    check(result.returncode == 0, f"auto: forced deflate create ({result.stderr.strip()})")
    check(methods(archive)["random.bin"] == zipfile.ZIP_DEFLATED,
          "auto: explicit deflate is not overridden")


def test_large_chunk_table(base):
    # The chunk table must fit in one ZIP extra field.  A too-small -b used to
    # drop it silently, turning a parallel archive into a serial one, so the
    # writer now grows the chunk size for the entry instead.
    source = base / "chunk-table.bin"
    blocks = 260
    with open(source, "wb") as handle:
        block = b"\0" * (1 << 20)
        for _ in range(blocks):
            handle.write(block)
    archive = base / "chunk-table.zip"
    result = run(["a", "-f", "-1", "-b", "16", "-m", "deflate",
                  "-p", "4", str(archive), str(source)])
    check(result.returncode == 0, "chunk table: create")
    if result.returncode != 0:
        return
    with zipfile.ZipFile(archive) as z:
        info = z.infolist()[0]
    chunk, count = chunk_table(info)
    check(count > 0, "chunk table: present with a tiny -b")
    check(chunk > (16 << 10), "chunk table: chunk size grown to fit")
    check(info.file_size == blocks << 20, "chunk table: size")
    result = run(["t", "-p", "1", str(archive)])
    check(result.returncode == 0, "chunk table: test -p 1")
    out = base / "out-chunk-table"
    out.mkdir()
    result = run(["x", "-f", "-p", "1", "-C", str(out), str(archive)])
    check(result.returncode == 0, "chunk table: extract -p 1")
    check(sha(source) == sha(out / source.name), "chunk table: content")


def test_cpu_topology(base):
    result = run(["--cpus"])
    check(result.returncode == 0, "cpu topology: command")
    if result.returncode != 0:
        return
    values = {}
    for line in result.stdout.splitlines():
        if ":" in line:
            key, value = line.split(":", 1)
            values[key.strip()] = value.strip()
    try:
        logical = int(values["logical cpus"])
        physical = int(values["physical cores"])
        performance = int(values["performance cores"])
        efficiency = int(values["efficiency cores"])
        automatic = int(values["auto threads"])
    except (KeyError, ValueError):
        check(False, "cpu topology: parse output")
        return
    check(1 <= performance <= physical <= logical, "cpu topology: sane core counts")
    check(efficiency >= 0, "cpu topology: sane efficiency count")
    limit = min(logical, 64)
    check(automatic == limit, "cpu topology: automatic thread count")


def test_auto_threads(base):
    # Exercise the automatic thread cap on an archive that takes the
    # independent-chunk decoder (>= 4 MiB compressed and uncompressed).
    source = base / "auto-threads.bin"
    source.write_bytes(os.urandom(5 << 20))
    archive = base / "auto-threads.zip"
    result = run(["a", "-f", "-6", "-m", "deflate", "-p", "4",
                  str(archive), str(source)])
    check(result.returncode == 0, "auto threads: create")
    if result.returncode != 0:
        return
    result = run(["t", "-p", "0", str(archive)])
    check(result.returncode == 0, "auto threads: test -p 0")
    out = base / "out-auto-threads"
    out.mkdir()
    result = run(["x", "-f", "-p", "0", "-C", str(out), str(archive)])
    check(result.returncode == 0, "auto threads: extract -p 0")
    check(sha(source) == sha(out / source.name), "auto threads: content")


def test_setuid_stripped(base):
    if os.name != "posix":
        return
    archive = base / "setuid.zip"
    with zipfile.ZipFile(archive, "w") as z:
        info = zipfile.ZipInfo("evil.sh")
        info.external_attr = 0o4755 << 16
        z.writestr(info, "#!/bin/sh\n")
    out = base / "out-setuid"
    out.mkdir()
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode == 0, "setuid: extract")
    mode = stat.S_IMODE((out / "evil.sh").stat().st_mode)
    check(mode & (stat.S_ISUID | stat.S_ISGID | stat.S_ISVTX) == 0,
          f"setuid: privileged bits stripped ({oct(mode)})")


def test_symlink_parent_rejected(base):
    if os.name != "posix":
        return
    archive = base / "symlink-parent.zip"
    with zipfile.ZipFile(archive, "w") as z:
        z.writestr("link/pwn.txt", "owned")
    out = base / "out-symlink-parent"
    outside = base / "outside"
    out.mkdir()
    outside.mkdir()
    os.symlink(outside, out / "link")
    result = run(["x", "-f", "-C", str(out), str(archive)])
    check(result.returncode != 0, "symlink parent: rejected")
    check(not (outside / "pwn.txt").exists(), "symlink parent: no file outside destination")


def main():
    if not Path(PIZI).exists():
        print("missing pizi executable:", PIZI)
        return 2
    base = Path(tempfile.mkdtemp(prefix="pizi-test-",
                                 dir=os.environ.get("TMPDIR", "/tmp")))
    try:
        make_source(base / "source")
        test_roundtrip(base, ["-0"], "store")
        test_roundtrip(base, ["-6", "-p", "4"], "independent-default")
        test_roundtrip(base, ["-6", "-p", "4", "-b", "64"], "independent-chunked")
        test_roundtrip(base, ["-1", "-p", "1"], "single")
        test_foreign_archives(base)
        test_zip64_extra(base)
        test_data_descriptor(base)
        test_corruption(base)
        test_path_traversal(base)
        test_filters(base)
        test_empty_archive(base)
        test_timestamps(base)
        test_permissions(base)
        test_zip_bomb(base)
        test_overlapping_entries(base)
        test_central_directory_validation(base)
        test_symlink_target_not_followed(base)
        test_directory_creation_failure(base)
        test_auto_method(base)
        test_large_chunk_table(base)
        test_cpu_topology(base)
        test_auto_threads(base)
        test_setuid_stripped(base)
        test_symlink_parent_rejected(base)
    finally:
        shutil.rmtree(base, ignore_errors=True)

    if FAILURES:
        print(f"\n{len(FAILURES)} failure(s)")
        return 1
    print("\nall tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
