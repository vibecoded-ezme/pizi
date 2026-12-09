#!/bin/sh
set -eu

build_dir="${PIZI_BUILD_DIR:-build}"
build_type="${PIZI_BUILD_TYPE:-Release}"
jobs="${PIZI_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

cmake_args="-DCMAKE_BUILD_TYPE=$build_type"
if [ "${PIZI_WITH_ISAL:-ON}" = "OFF" ]; then
    cmake_args="$cmake_args -DPIZI_WITH_ISAL=OFF"
fi
if [ "${PIZI_MIMALLOC:-OFF}" = "ON" ]; then
    cmake_args="$cmake_args -DPIZI_MIMALLOC=ON"
fi
if [ "${PIZI_NATIVE:-OFF}" = "ON" ]; then
    cmake_args="$cmake_args -DPIZI_NATIVE=ON"
fi
if [ "${PIZI_LTO:-OFF}" = "ON" ]; then
    cmake_args="$cmake_args -DPIZI_LTO=ON"
fi

# shellcheck disable=SC2086
cmake -S . -B "$build_dir" $cmake_args
cmake --build "$build_dir" -j "$jobs"

if [ "${PIZI_INSTALL:-OFF}" = "ON" ]; then
    prefix="${PREFIX:-$HOME/.local}"
    cmake --install "$build_dir" --prefix "$prefix" --component pizi
fi
