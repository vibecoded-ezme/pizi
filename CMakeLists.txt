cmake_minimum_required(VERSION 3.17)
project(pizi VERSION 0.3.4 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PIZI_WITH_ISAL "Use ISA-L for rapidgzip chunk decoding on x86-64" ON)
option(PIZI_FETCH_ISAL "Fetch ISA-L if no system copy is found" ON)
option(PIZI_NATIVE "Compile with -march=native (non-portable)" OFF)
option(PIZI_LTO "Enable interprocedural optimization (dependencies are not LTO)" OFF)
option(PIZI_SANITIZE "Enable AddressSanitizer/UBSan" OFF)
option(PIZI_TSAN "Enable ThreadSanitizer" OFF)
option(PIZI_MIMALLOC "Use mimalloc as the process allocator" OFF)
option(PIZI_MIMALLOC_SELECTIVE "Use mimalloc only for independent-chunk decompression buffers" ON)
option(PIZI_PIE "Build a position-independent executable" ON)
option(PIZI_STATIC "Link a fully static executable where supported" OFF)

set(PIZI_PGO "OFF" CACHE STRING "Profile-guided optimization: OFF, generate, or use")
set(PIZI_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH "Directory holding PGO profile data")

if(NOT PIZI_PGO STREQUAL "OFF")
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "PIZI_PGO currently requires GCC")
  endif()
  if(NOT (PIZI_PGO STREQUAL "generate") AND NOT (PIZI_PGO STREQUAL "use"))
    message(FATAL_ERROR "PIZI_PGO must be OFF, generate, or use")
  endif()
endif()
if(PIZI_PGO STREQUAL "generate")
  file(MAKE_DIRECTORY "${PIZI_PGO_DIR}")
endif()

find_package(Threads REQUIRED)

# musl's default thread stack (128 KiB) is too small for rapidgzip's decoder
# workers.  Set a saner default when the platform offers the GNU/musl API.
include(CheckSymbolExists)
set(CMAKE_REQUIRED_DEFINITIONS "-D_GNU_SOURCE")
check_symbol_exists(pthread_setattr_default_np "pthread.h" PIZI_HAS_PTHREAD_SETATTR_DEFAULT_NP)
unset(CMAKE_REQUIRED_DEFINITIONS)

if(PIZI_NATIVE)
  include(CheckCCompilerFlag)
  include(CheckCXXCompilerFlag)
  check_c_compiler_flag("-march=native" PIZI_HAS_MARCH_NATIVE_C)
  check_cxx_compiler_flag("-march=native" PIZI_HAS_MARCH_NATIVE_CXX)
  if(PIZI_HAS_MARCH_NATIVE_C)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -march=native -mtune=native")
  endif()
  if(PIZI_HAS_MARCH_NATIVE_CXX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native -mtune=native")
  endif()
  if(NOT PIZI_HAS_MARCH_NATIVE_C AND NOT PIZI_HAS_MARCH_NATIVE_CXX)
    message(STATUS "pizi: -march=native is not supported; using default tuning")
  endif()
endif()

if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()
include(FetchContent)

# --- libdeflate -------------------------------------------------------------
set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libdeflate
  GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git
  GIT_TAG d168ceba9e89e6db03f463dfb0b05e1cf5dd2cf3)
FetchContent_MakeAvailable(libdeflate)

# --- zlib-ng, zlib-compatible API ------------------------------------------
set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(WITH_GTEST OFF CACHE BOOL "" FORCE)
set(WITH_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
set(ZLIBNG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
if(PIZI_NATIVE)
  # Let zlib-ng use -march=native/-mcpu=native and compile out its runtime CPU
  # dispatch, matching pizi's own PIZI_NATIVE build.
  set(WITH_NATIVE_INSTRUCTIONS ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(zlibng
  GIT_REPOSITORY https://github.com/zlib-ng/zlib-ng.git
  GIT_TAG 12731092979c6d07f42da27da673a9f6c7b13586)
FetchContent_MakeAvailable(zlibng)

if(PIZI_PGO STREQUAL "generate")
  target_compile_options(zlib-ng PRIVATE
    -fprofile-generate=${PIZI_PGO_DIR} -fprofile-update=atomic)
elseif(PIZI_PGO STREQUAL "use")
  target_compile_options(zlib-ng PRIVATE
    -fprofile-use=${PIZI_PGO_DIR} -fprofile-correction
    -fprofile-partial-training -Wno-missing-profile)
endif()

# --- rapidgzip headers ------------------------------------------------------
FetchContent_Declare(rapidgzip
  GIT_REPOSITORY https://github.com/mxmlnkn/rapidgzip.git
  GIT_TAG 0c895cbe67a44436d785307a6125ef0eb6d2e3e4
  GIT_SUBMODULES "librapidarchive"
  GIT_SUBMODULES_RECURSE FALSE)
FetchContent_GetProperties(rapidgzip)
if(NOT rapidgzip_POPULATED)
  FetchContent_Populate(rapidgzip)
endif()
set(PIZI_RAPIDGZIP_SRC "${rapidgzip_SOURCE_DIR}/librapidarchive/src")
if(NOT EXISTS "${PIZI_RAPIDGZIP_SRC}/rapidgzip/rapidgzip.hpp")
  message(FATAL_ERROR "rapidgzip headers were not fetched correctly")
endif()

configure_file(config/pizi_version.h.in
               "${CMAKE_CURRENT_BINARY_DIR}/include/pizi_version.h" @ONLY)

add_executable(pizi
  src/main.cpp
  src/common.cpp
  src/compress.cpp
  src/cpu_topology.cpp
  src/decompress.cpp
  src/zip_write.cpp
  src/zip_read.cpp)

if(PIZI_HAS_PTHREAD_SETATTR_DEFAULT_NP)
  target_compile_definitions(pizi PRIVATE PIZI_HAS_PTHREAD_SETATTR_DEFAULT_NP=1)
endif()

if(PIZI_PGO STREQUAL "generate")
  target_link_options(pizi PRIVATE -fprofile-generate=${PIZI_PGO_DIR})
endif()

if(PIZI_SANITIZE AND PIZI_TSAN)
  message(FATAL_ERROR "PIZI_SANITIZE and PIZI_TSAN are mutually exclusive")
endif()

if(PIZI_STATIC AND (PIZI_SANITIZE OR PIZI_TSAN))
  message(FATAL_ERROR "PIZI_STATIC cannot be combined with sanitizers")
endif()

if(PIZI_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pizi PRIVATE
    -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(pizi PRIVATE -fsanitize=address,undefined)
endif()

if(PIZI_TSAN AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pizi PRIVATE
    -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(pizi PRIVATE -fsanitize=thread)
endif()

if(PIZI_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT PIZI_IPO_SUPPORTED OUTPUT PIZI_IPO_ERROR)
  if(PIZI_IPO_SUPPORTED)
    set_target_properties(pizi PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(STATUS "pizi: LTO not supported: ${PIZI_IPO_ERROR}")
  endif()
endif()

target_include_directories(pizi PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}/include")
target_include_directories(pizi SYSTEM PRIVATE
  "${PIZI_RAPIDGZIP_SRC}"
  "${PIZI_RAPIDGZIP_SRC}/core"
  "${PIZI_RAPIDGZIP_SRC}/rapidgzip"
  "${zlibng_BINARY_DIR}"
  "${zlibng_SOURCE_DIR}")
target_link_libraries(pizi PRIVATE
  Threads::Threads
  libdeflate::libdeflate_static
  zlibstatic
  ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
  target_link_libraries(pizi PRIVATE m)
endif()
target_compile_definitions(pizi PRIVATE PIZI_VERSION="${PROJECT_VERSION}")

if(NOT WIN32)
  target_compile_definitions(pizi PRIVATE _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pizi PRIVATE -Wall -Wextra -Wpedantic -fstack-protector-strong -Wformat -Wformat-security)
  target_compile_definitions(pizi PRIVATE _GLIBCXX_ASSERTIONS)
  if(UNIX AND NOT APPLE AND NOT WIN32 AND NOT CYGWIN AND NOT MSYS AND NOT MINGW)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-fstack-clash-protection" PIZI_HAS_STACK_CLASH_PROTECTION)
    if(PIZI_HAS_STACK_CLASH_PROTECTION)
      target_compile_options(pizi PRIVATE -fstack-clash-protection)
    endif()
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
      target_compile_options(pizi PRIVATE -U_FORTIFY_SOURCE)
      target_compile_definitions(pizi PRIVATE _FORTIFY_SOURCE=2)
    endif()
    target_link_options(pizi PRIVATE -Wl,-z,relro,-z,now)
  endif()
endif()

# Fully static linking.  On Windows this removes the libstdc++/libc++/libgcc
# DLL dependencies; on POSIX it produces a self-contained executable (musl or
# glibc).  macOS does not support fully static executables.
if(PIZI_STATIC)
  if(APPLE)
    message(WARNING "pizi: PIZI_STATIC is not supported on macOS; linking dynamically")
  elseif(WIN32 OR MSYS OR CYGWIN)
    target_link_options(pizi PRIVATE -static)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      target_link_options(pizi PRIVATE -static-libgcc -static-libstdc++)
    endif()
  else()
    target_link_options(pizi PRIVATE -static -no-pie)
  endif()
endif()

if(PIZI_PIE AND NOT (PIZI_STATIC AND NOT WIN32 AND NOT APPLE))
  include(CheckPIESupported)
  check_pie_supported()
  set_target_properties(pizi PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-fconstexpr-ops-limit=67108864" PIZI_HAS_CONSTEXPR_OPS_LIMIT)
  if(PIZI_HAS_CONSTEXPR_OPS_LIMIT)
    target_compile_options(pizi PRIVATE -fconstexpr-ops-limit=67108864)
  else()
    check_cxx_compiler_flag("-fconstexpr-steps=67108864" PIZI_HAS_CONSTEXPR_STEPS)
    if(PIZI_HAS_CONSTEXPR_STEPS)
      target_compile_options(pizi PRIVATE -fconstexpr-steps=67108864)
    endif()
  endif()
endif()

# ISA-L is x86-only.  Prefer a system copy; optionally fetch it.  It is never
# vendored in the source tree.
if(PIZI_WITH_ISAL)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    find_path(PIZI_ISAL_INCLUDE_DIR igzip_lib.h)
    find_library(PIZI_ISAL_LIBRARY isal)
    if(PIZI_ISAL_INCLUDE_DIR AND PIZI_ISAL_LIBRARY)
      file(READ "${PIZI_ISAL_INCLUDE_DIR}/igzip_lib.h" _pizi_isal_header)
      if(NOT _pizi_isal_header MATCHES "points_to_stop_at")
        message(STATUS "pizi: system ISA-L lacks rapidgzip stopping-point support; ignoring it")
        set(PIZI_ISAL_INCLUDE_DIR "")
        set(PIZI_ISAL_LIBRARY "")
      endif()
    endif()
    if(PIZI_ISAL_INCLUDE_DIR AND PIZI_ISAL_LIBRARY)
      target_compile_definitions(pizi PRIVATE LIBRAPIDARCHIVE_WITH_ISAL)
      target_include_directories(pizi SYSTEM PRIVATE "${PIZI_ISAL_INCLUDE_DIR}")
      target_link_libraries(pizi PRIVATE "${PIZI_ISAL_LIBRARY}")
      message(STATUS "pizi: using system ISA-L")
    elseif(PIZI_FETCH_ISAL)
      find_program(PIZI_NASM nasm)
      if(PIZI_NASM)
        set(ISAL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(ISAL_BUILD_PERF_TESTS OFF CACHE BOOL "" FORCE)
        set(ISAL_BUILD_ISAL_SHIM OFF CACHE BOOL "" FORCE)
        set(ISAL_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(isal
          GIT_REPOSITORY https://github.com/mxmlnkn/isa-l.git
          GIT_TAG 63bb128a3254ba05ec8b7b5abf19615b14a0436a)
        FetchContent_MakeAvailable(isal)
        target_compile_definitions(pizi PRIVATE LIBRAPIDARCHIVE_WITH_ISAL)
        target_include_directories(pizi SYSTEM PRIVATE "${isal_SOURCE_DIR}/include")
        target_link_libraries(pizi PRIVATE isal)
        message(STATUS "pizi: fetched ISA-L")
      else()
        message(WARNING "pizi: nasm not found; disabling ISA-L and using zlib-ng")
      endif()
    else()
      message(STATUS "pizi: ISA-L not found; using zlib-ng")
    endif()
  else()
    message(STATUS "pizi: ISA-L disabled on ${CMAKE_SYSTEM_PROCESSOR}; using zlib-ng")
  endif()
else()
  message(STATUS "pizi: ISA-L disabled by PIZI_WITH_ISAL=OFF")
endif()

if(PIZI_MIMALLOC)
  if(PIZI_MIMALLOC_SELECTIVE)
    message(STATUS "pizi: PIZI_MIMALLOC=ON replaces selective mimalloc")
  endif()
  # Global override is only meaningful on its own; selective is the default.
  set(PIZI_MIMALLOC_SELECTIVE OFF CACHE BOOL "" FORCE)
endif()

if(PIZI_MIMALLOC OR PIZI_MIMALLOC_SELECTIVE)
  set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  if(PIZI_NATIVE)
    # mimalloc's own architecture preset would downgrade the global
    # -march=native flags (for example to -march=haswell on x86-64).
    set(MI_OPT_ARCH "OFF" CACHE STRING "" FORCE)
  endif()
  if(PIZI_MIMALLOC_SELECTIVE)
    set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
    set(MI_OVERRIDE_CXX OFF CACHE BOOL "" FORCE)
  else()
    set(MI_OVERRIDE ON CACHE BOOL "" FORCE)
    set(MI_OVERRIDE_CXX ON CACHE BOOL "" FORCE)
  endif()
  FetchContent_Declare(mimalloc
    GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
    GIT_TAG a959ed113802407dfc01bc6a53a5a60fc6ec6f54)
  FetchContent_MakeAvailable(mimalloc)
  target_link_libraries(pizi PRIVATE mimalloc-static)
  target_include_directories(pizi SYSTEM PRIVATE "${mimalloc_SOURCE_DIR}/include")
  if(PIZI_MIMALLOC_SELECTIVE)
    target_compile_definitions(pizi PRIVATE PIZI_SELECTIVE_MIMALLOC=1)
  endif()
endif()

include(GNUInstallDirs)
install(TARGETS pizi RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT pizi)
install(FILES README.md LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT pizi)
install(DIRECTORY docs/ DESTINATION ${CMAKE_INSTALL_DOCDIR}/docs COMPONENT pizi)

option(PIZI_BUILD_TESTS "Register the integration test" ON)
if(PIZI_BUILD_TESTS)
  enable_testing()
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME integration
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.py
                     $<TARGET_FILE:pizi>)
  endif()
endif()
