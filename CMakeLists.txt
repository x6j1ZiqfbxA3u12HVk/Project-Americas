cmake_minimum_required(VERSION 3.28)
# C for the third-party libraries only (libopus); our code is C++.
project(ProjectAmericas VERSION 0.1.0 LANGUAGES C CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR
    "Project Americas builds with 64-bit MSVC only. Enter the x64 developer environment first: . .\\scripts\\env.ps1")
endif()

# Generated files never land in the repository: the build tree has to live outside it.
cmake_path(IS_PREFIX PROJECT_SOURCE_DIR "${PROJECT_BINARY_DIR}" NORMALIZE build_inside_source)
if(build_inside_source)
  message(FATAL_ERROR "Configure with a preset (cmake --preset release): build trees belong under C:/Project Americas/build.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
# Debug information inside the objects (/Z7): parallel Ninja builds never fight over one PDB.
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/lib")

# Options every target of ours builds with.
add_library(am_options INTERFACE)
target_compile_options(am_options INTERFACE
  /W4 /WX /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /Zc:inline /EHsc /diagnostics:caret)
target_compile_definitions(am_options INTERFACE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
  # Windows 10 2004: the floor that declares placeholders (VirtualAlloc2, MapViewOfFile3).
  NTDDI_VERSION=0x0A000008)
target_link_options(am_options INTERFACE /DEBUG $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>)

# Third-party libraries, fetched into the build tree at pinned hashes (never in the repository).
# libopus: the Opus codec's reference implementation (RFC 6716), for the console's Opus decoder
# (xapu.dll). Decoder only at run time; the encoder is used by tests. BSD licence.
include(FetchContent)
set(OPUS_BUILD_SHARED_LIBRARY OFF)
set(OPUS_BUILD_TESTING OFF)
set(OPUS_BUILD_PROGRAMS OFF)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF)
FetchContent_Declare(opus
  URL https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
  URL_HASH SHA256=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(opus)
# libdeflate: DEFLATE/zlib decompression, several times faster than our own decoder (which stays
# for what it cannot do: a destination that fills before the stream ends keeps what fits, as the
# console's decompression hardware does). Decompression only, static. MIT licence.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)  # its option()s take the values set here
set(LIBDEFLATE_BUILD_SHARED_LIB OFF)
set(LIBDEFLATE_COMPRESSION_SUPPORT OFF)
set(LIBDEFLATE_GZIP_SUPPORT OFF)
set(LIBDEFLATE_BUILD_GZIP OFF)
set(LIBDEFLATE_BUILD_TESTS OFF)
FetchContent_Declare(libdeflate
  URL https://github.com/ebiggers/libdeflate/archive/refs/tags/v1.24.tar.gz
  URL_HASH SHA256=ad8d3723d0065c4723ab738be9723f2ff1cb0f1571e8bfcf0301ff9661f475e8
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(libdeflate)
# The D3D12 Agility SDK: the D3D12 runtime the game loads (bin/D3D12/D3D12Core.dll, named by
# americas.exe's D3D12SDKVersion and D3D12SDKPath exports) and its headers, for every target of
# ours. It brings buffer views placed by byte offset (D3D12RevisedCreateViews: the console's V#s
# take addresses D3D12's element-placed views cannot), which Windows' own runtime lacks. Microsoft
# licence (redistributable).
FetchContent_Declare(agility
  URL https://www.nuget.org/api/v2/package/Microsoft.Direct3D.D3D12/1.620.2
  URL_HASH SHA256=70489669c2bbeaf318b62d72b0ac3e753d521387bfc848c9763791c4e920bfcc
  DOWNLOAD_NAME agility-1.620.2.zip
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(agility)
set(AM_AGILITY_BIN "${agility_SOURCE_DIR}/build/native/bin/x64")
target_include_directories(am_options SYSTEM BEFORE INTERFACE "${agility_SOURCE_DIR}/build/native/include")

add_subdirectory(src/core)
add_subdirectory(src/pe)
add_subdirectory(src/host)
add_subdirectory(src/x86)
add_subdirectory(src/formats)
add_subdirectory(src/audio)
add_subdirectory(src/shader)
add_subdirectory(src/loader)
add_subdirectory(src/tls_carrier)
add_subdirectory(src/runtime)
add_subdirectory(src/launcher)
add_subdirectory(src/tools/am-probe)
add_subdirectory(src/tools/am-inspect)
add_subdirectory(src/tools/am-cpuscan)
add_subdirectory(src/tools/am-bcpack)
add_subdirectory(src/tools/am-opus)
add_subdirectory(src/tools/am-shaders)
# Lab only: the console compiler's round trip, where the GDK's PC-side tools are unpacked.
set(AM_GDKX_DEVPC "C:/Project Americas/tools/gdkx-tools/Microsoft GDK/261000/xbox" CACHE PATH "The GDK's xbox folder (devpctools)")
if(EXISTS "${AM_GDKX_DEVPC}/include/devpctools/gen9/d3d12_xs.h")
  add_subdirectory(src/tools/xbox-roundtrip)
endif()

# Lab only: the reader of Radeon Memory Visualizer traces, where RMV's source is unpacked.
set(AM_RMV_SOURCE "C:/Project Americas/tools/rmv-src" CACHE PATH "Radeon Memory Visualizer's source (GPUOpen-Tools)")
if(EXISTS "${AM_RMV_SOURCE}/source/backend/rmt_data_set.h")
  add_subdirectory(src/tools/am-rmv)
endif()

enable_testing()
add_subdirectory(tests)
