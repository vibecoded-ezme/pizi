# Clang cross-compilation toolchain for pizi using llvm-mingw.
#
# Usage:
#   cmake -S . -B build-win-clang \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-clang.cmake \
#     -DCMAKE_BUILD_TYPE=Release \
#     -DPIZI_WITH_ISAL=OFF
#
# Override LLVM_MINGW_ROOT if the toolchain is installed elsewhere.

set(LLVM_MINGW_ROOT "/opt/llvm-mingw" CACHE PATH "llvm-mingw installation prefix")

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(CMAKE_C_COMPILER "${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang")
set(CMAKE_CXX_COMPILER "${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang++")
set(CMAKE_RC_COMPILER "${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-windres")

set(CMAKE_FIND_ROOT_PATH "${LLVM_MINGW_ROOT}/x86_64-w64-mingw32")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
