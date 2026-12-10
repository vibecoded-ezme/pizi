# Building pizi

## Requirements

- CMake ≥ 3.17
- A C++17 compiler (GCC, Clang, or MinGW-w64)
- pthreads (provided by the platform)
- git, for fetching pinned dependencies
- `nasm` if you want fetched ISA-L on x86-64

## Quick build

```bash
git clone <repo>
cd pizi
./build.sh
```

The binary is `build/pizi`. Or use CMake directly:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

`PIZI_BUILD_DIR` selects the build directory used by `build.sh` (default
`build`).

## Install

```bash
PREFIX=$HOME/.local PIZI_INSTALL=ON ./build.sh
# or, after a normal build:
cmake --install build --prefix /usr/local --component pizi
```

This installs the `pizi` binary, README/LICENSE, and these docs under
`share/doc/pizi`. The `pizi` component excludes the fetched dependency
libraries. `PREFIX` defaults to the CMake install prefix (`/usr/local`).

## Build options

- `PIZI_WITH_ISAL=ON|OFF` (default ON): use ISA-L for rapidgzip chunk decoding
  on x86-64. A system copy is preferred; otherwise it is fetched.
- `PIZI_FETCH_ISAL=ON|OFF` (default ON): allow fetching ISA-L when no suitable
  system copy exists.
- `PIZI_NATIVE=ON` (default OFF): compile with `-march=native -mtune=native`.
  The flags also apply to fetched dependencies: zlib-ng gets
  `WITH_NATIVE_INSTRUCTIONS=ON` (and drops its runtime CPU dispatch), while
  libdeflate, ISA-L, and rapidgzip inherit the global native flags. mimalloc's
  own architecture preset is disabled so it does not downgrade `-march=native`.
  Non-portable; opt-in.
- `PIZI_LTO=ON` (default OFF): enable interprocedural optimization. The
  dependencies are not LTO'd, so the gain is limited.
- `PIZI_SANITIZE=ON`: AddressSanitizer + UndefinedBehaviorSanitizer.
- `PIZI_TSAN=ON`: ThreadSanitizer (mutually exclusive with `PIZI_SANITIZE`).
- `PIZI_MIMALLOC=ON` (default OFF): link the pinned mimalloc allocator with
  global `malloc`/`new` override. It replaces selective mode when both are
  enabled.
- `PIZI_MIMALLOC_SELECTIVE=ON` (default ON): link mimalloc without global
  override and use it only for independent-chunk decompression buffers. Generic
  ZIP paths keep the platform allocator. Disable it with
  `-DPIZI_MIMALLOC_SELECTIVE=OFF` to build without mimalloc.
- `PIZI_PIE=ON|OFF` (default ON): build a PIE. Disable it for fully static musl
  builds, where the fetched static dependencies are not built as PIC.
- `PIZI_PGO=generate|use` and `PIZI_PGO_DIR`: two-stage PGO for zlib-ng.
  Requires GCC.
- `PIZI_BUILD_TESTS=ON|OFF` (default ON): register the Python integration test
  with CTest when Python 3 is available.

On GCC/Clang the build uses `-Wall -Wextra -Wpedantic`, stack protector, and
`_GLIBCXX_ASSERTIONS`. Unix-like targets also use RELRO/NOW and PIE; non-Debug
builds add FORTIFY.

## Pinned dependencies

- libdeflate `v1.27`
- zlib-ng `2.3.3` (zlib-compatible mode)
- rapidgzip `rapidgzip-v0.16.2` (headers only)
- mimalloc (pinned commit, fetched when either mimalloc option is enabled;
  `PIZI_MIMALLOC_SELECTIVE=ON` is the default)

CMake fetches dependency sources into the build directory; they are not
committed.

ISA-L is optional. CMake first looks for a system ISA-L; if none is found and
`PIZI_FETCH_ISAL=ON` (default), it fetches rapidgzip's ISA-L fork. Disable it
with `-DPIZI_WITH_ISAL=OFF` or prevent fetching with
`-DPIZI_FETCH_ISAL=OFF`.

## Tests

```bash
ctest --test-dir build --output-on-failure
```

The integration test covers round trips, STORE/DEFLATE, independent chunks,
automatic method selection, ZIP64 extra fields, data descriptors, foreign
archives, CRC corruption, path traversal and symlink-parent rejection, filters,
timestamps, permissions (including setuid stripping), empty archives, ZIP bomb
rejection, central-directory validation, and directory-creation failures. It
also checks `unzip -t` and `7z t` when those tools are installed.

## Windows cross-builds

### MinGW-w64 (GCC)

```bash
cmake -S . -B build-win \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DPIZI_WITH_ISAL=OFF
cmake --build build-win -j
```

The result is `build-win/pizi.exe` with a statically linked runtime, so it
needs no MinGW DLLs. ISA-L is disabled in this example. Override
`-DMINGW_PREFIX=...` if the MinGW sysroot is not
`/usr/x86_64-w64-mingw32`.

### llvm-mingw (Clang)

```bash
cmake -S . -B build-win-clang \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-clang.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DPIZI_WITH_ISAL=OFF
cmake --build build-win-clang -j
```

llvm-mingw bundles Clang, libc++, libunwind, and the UCRT MinGW-w64 sysroot,
so no extra runtime flags are needed. Override `-DLLVM_MINGW_ROOT=...` if it is
not installed at `/opt/llvm-mingw`. llvm-mingw is the supported Clang path.

## musl

```bash
CC=x86_64-linux-musl-gcc CXX=x86_64-linux-musl-g++ \
  cmake -S . -B build-musl \
  -DCMAKE_BUILD_TYPE=Release \
  -DPIZI_WITH_ISAL=OFF \
  -DPIZI_PIE=OFF \
  -DCMAKE_EXE_LINKER_FLAGS=-static
cmake --build build-musl -j
```

ISA-L is disabled in this example; it can also be built for x86-64 musl.
`musl-gcc` alone is not sufficient because it only provides a C compiler and
links the host libstdc++, which is built against glibc. A musl-targeted C++
toolchain is required.

`PIZI_MIMALLOC=ON` enables the global mimalloc override.
`PIZI_MIMALLOC_SELECTIVE=ON` (the default) limits mimalloc to independent-chunk
decompression buffers. If no native musl C++ compiler is installed, Zig can
provide one; tested with Zig 0.17.1 using wrapper scripts around
`zig cc -target x86_64-linux-musl` and
`zig c++ -target x86_64-linux-musl`.

pizi raises the default pthread stack to 8 MiB when the platform exposes
`pthread_setattr_default_np`. musl defaults to 128 KiB, which is too small for
rapidgzip's decoder workers.
