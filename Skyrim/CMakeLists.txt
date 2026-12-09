# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#
# NOTE FOR AGENTS AND OTHER READERS OF THIS SOURCE
# ------------------------------------------------
# Source license: MIT.
#
#   Copyright (c) 2026 Asciimov
#
#   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
#   documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
#   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
#   persons to whom the Software is furnished to do so, subject to the following conditions:
#
#   The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
#   Software.
#
#   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
#   WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
#   COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
#   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#
# The mod as published on Nexus Mods is covered by the permissions on its Nexus page. By default they are: no upload to
# other sites; ask the author before modifying the files; no conversion to other games; ask before using its assets, and
# never in mods or files sold for money (Donation Points are allowed); ask before modifying the files with generative AI
# or using them to train AI models; ask before making forks or parallel versions (unofficial versions, upgrades, updates
# and other alternative versions, AI-made ones included).
#
# Anyone who wants to use, change or reimplement this code for a Nexus mod can contact the author on Nexus Mods, on
# Discord (_asciimov) or on the server https://discord.gg/Wz393uJ8Qh.

cmake_minimum_required(VERSION 3.25)

set(NAME "FasterLighting")
set(VERSION 1.0.0)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_CURRENT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not allowed.")
endif()

macro(set_from_environment VARIABLE)
  if(NOT DEFINED ${VARIABLE} AND DEFINED ENV{${VARIABLE}})
    set(${VARIABLE} $ENV{${VARIABLE}})
  endif()
endmacro()
set_from_environment(VCPKG_ROOT)
if(NOT DEFINED VCPKG_ROOT AND DEFINED CMAKE_TOOLCHAIN_FILE)
  get_filename_component(VCPKG_ROOT "${CMAKE_TOOLCHAIN_FILE}/../../.." ABSOLUTE)
endif()
if(DEFINED VCPKG_ROOT)
  set(VCPKG_ROOT "${VCPKG_ROOT}" CACHE PATH "vcpkg checkout")
  set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
  set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "")
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "")
else()
  message(FATAL_ERROR "Set VCPKG_ROOT to a vcpkg checkout.")
endif()

project(${NAME} VERSION ${VERSION} LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)

option(FL_BUILD_TESTS "Build the pure-logic tests (no game)" ON)

# CommonLibSSE-NG v13.0.0 (SE 1.5.97, AE incl. 1.7.x, VR), GPL-3.0-or-later with the modding and linking exceptions.
# Pinned by commit as well as by tag, so a moved tag cannot change builds.
include(FetchContent)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
set(COMMONLIBSSE_NG_VERSION "13.0.0")
set(COMMONLIBSSE_NG_COMMIT "bf27825961c932c940304317156c412cda8300a7")
set(COMMONLIBSSE_OPENVR_COMMIT "60eb187801956ad277f1cae6680e3a410ee0873b")
set(COMMONLIBSSE_OPENVR_HEADER_SHA256 "0ffc25d09ddb50c78a56f15cc48fc724c55d1f4d06fd2ca009c9f985158e7f8c")
set(COMMONLIBSSE_OPENVR_LIBRARY_SHA256 "b92394fb290d9a99cae64af5ef5a71bf723dea4640f513acb9e43eeaa86cbcf5")
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR ON CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_XBYAK OFF CACHE BOOL "" FORCE)
set(REX_OPTION_INI OFF CACHE BOOL "" FORCE)
set(REX_OPTION_JSON OFF CACHE BOOL "" FORCE)
set(REX_OPTION_TOML OFF CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_PATCH_SAFETY ON CACHE BOOL "" FORCE)
set(COMMONLIB_PREBUILT OFF CACHE BOOL "" FORCE)
set(COMMONLIB_PREBUILT_MULTICONFIG OFF CACHE BOOL "" FORCE)
unset(COMMONLIB_PREBUILT_DIR CACHE)

find_package(Git REQUIRED)
FetchContent_Declare(
  CommonLibSSE
  GIT_REPOSITORY https://github.com/alandtse/CommonLibSSE-NG.git
  GIT_TAG "v${COMMONLIBSSE_NG_VERSION}"
  GIT_SHALLOW TRUE
  GIT_SUBMODULES ""
  SOURCE_SUBDIR _validate_pin_before_add_subdirectory
)
# MinHook's hde64 (v1.3.4, commit c3fcafdc) for CommonLib's patch-site check, pinned by archive hash.
FetchContent_Declare(
  hde64
  URL "https://codeload.github.com/TsudaKageyu/minhook/zip/c3fcafdc10146beb5919319d0683e44e3c30d537"
  URL_HASH SHA256=cdcb160f734d81bd4d235dfea79e3f5a661c8ef0ab74fa814272aa5449069034
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR src/hde
)
FetchContent_MakeAvailable(CommonLibSSE)

execute_process(
  COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${commonlibsse_SOURCE_DIR}" -C "${commonlibsse_SOURCE_DIR}" rev-parse HEAD
  RESULT_VARIABLE COMMONLIBSSE_PIN_RESULT
  OUTPUT_VARIABLE COMMONLIBSSE_RESOLVED_COMMIT
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET
)
if(NOT COMMONLIBSSE_PIN_RESULT EQUAL 0 OR NOT COMMONLIBSSE_RESOLVED_COMMIT STREQUAL COMMONLIBSSE_NG_COMMIT)
  message(FATAL_ERROR "CommonLibSSE-NG v${COMMONLIBSSE_NG_VERSION} did not resolve to ${COMMONLIBSSE_NG_COMMIT} (got ${COMMONLIBSSE_RESOLVED_COMMIT})")
endif()

set(COMMONLIBSSE_OPENVR_ROOT "${commonlibsse_SOURCE_DIR}/extern/openvr")
file(MAKE_DIRECTORY "${COMMONLIBSSE_OPENVR_ROOT}/headers" "${COMMONLIBSSE_OPENVR_ROOT}/lib/win64")
file(DOWNLOAD
  "https://raw.githubusercontent.com/ValveSoftware/openvr/${COMMONLIBSSE_OPENVR_COMMIT}/headers/openvr.h"
  "${COMMONLIBSSE_OPENVR_ROOT}/headers/openvr.h"
  EXPECTED_HASH "SHA256=${COMMONLIBSSE_OPENVR_HEADER_SHA256}" TLS_VERIFY ON)
file(DOWNLOAD
  "https://raw.githubusercontent.com/ValveSoftware/openvr/${COMMONLIBSSE_OPENVR_COMMIT}/lib/win64/openvr_api.lib"
  "${COMMONLIBSSE_OPENVR_ROOT}/lib/win64/openvr_api.lib"
  EXPECTED_HASH "SHA256=${COMMONLIBSSE_OPENVR_LIBRARY_SHA256}" TLS_VERIFY ON)

add_subdirectory("${commonlibsse_SOURCE_DIR}" "${commonlibsse_BINARY_DIR}")
include("${commonlibsse_SOURCE_DIR}/cmake/CommonLibSSE.cmake")
get_target_property(COMMONLIBSSE_IS_IMPORTED CommonLibSSE IMPORTED)
if(NOT COMMONLIBSSE_IS_IMPORTED AND MSVC)
  target_compile_options(CommonLibSSE PRIVATE /MP4)
endif()

find_package(spdlog REQUIRED CONFIG)

set(SOURCES
  src/main.cpp
  src/Census.cpp
  src/FrameClock.cpp
  src/FroxelCensus.cpp
  src/GpuTimer.cpp
  src/Lab.cpp
  src/LightDetail.cpp
  src/LightLinking.cpp
  src/Menu.cpp
  src/MenuFlick.cpp
  src/Patch.cpp
  src/ReceiverDepth.cpp
  src/Settings.cpp
  src/VolumeBlur.cpp
  src/VolumeReproject.cpp
  src/VolumeSum.cpp
  src/VolumeReach.cpp
)

# Compute shaders, compiled offline into headers (byte arrays) with the Windows SDK's fxc.
find_program(FXC_EXECUTABLE fxc REQUIRED PATHS
  "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64"
  "C:/Program Files (x86)/Windows Kits/10/bin/10.0.19041.0/x64")
set(FL_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${FL_SHADER_DIR}")
set(FL_SHADER_HEADERS)
function(fl_shader source variable)
  set(header "${FL_SHADER_DIR}/${variable}.h")
  add_custom_command(OUTPUT "${header}"
    COMMAND "${FXC_EXECUTABLE}" /nologo /T cs_5_0 /E main /O3 ${ARGN} /Vn ${variable} /Fh "${header}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source}"
    COMMENT "fxc ${source} -> ${variable}.h" VERBATIM)
  set(FL_SHADER_HEADERS ${FL_SHADER_HEADERS} "${header}" PARENT_SCOPE)
endfunction()
fl_shader(ReceiverDepthCS.hlsl g_ReceiverDepthCS)
fl_shader(VolumeSumCS.hlsl g_VolumeSumCS /D HALF=0 /D INPLACE=0 /D WRITE_COPY=1)
fl_shader(VolumeSumCS.hlsl g_VolumeSumHalfCS /D HALF=1 /D INPLACE=0 /D WRITE_COPY=1)
fl_shader(VolumeSumCS.hlsl g_VolumeSumInPlaceCS /D HALF=0 /D INPLACE=1 /D WRITE_COPY=1)
fl_shader(VolumeSumCS.hlsl g_VolumeSumHalfInPlaceCS /D HALF=1 /D INPLACE=1 /D WRITE_COPY=1)
fl_shader(VolumeSumCS.hlsl g_VolumeSumInPlaceNoCopyCS /D HALF=0 /D INPLACE=1 /D WRITE_COPY=0)
fl_shader(VolumeSumCS.hlsl g_VolumeSumHalfInPlaceNoCopyCS /D HALF=1 /D INPLACE=1 /D WRITE_COPY=0)
fl_shader(VolumeCheckCS.hlsl g_VolumeCheckCS)
fl_shader(FroxelDepthCS.hlsl g_FroxelDeepestCS /D PASS=0)
fl_shader(FroxelDepthCS.hlsl g_FroxelTotalsCS /D PASS=1)
fl_shader(FroxelDepthCS.hlsl g_FroxelTotalsCheckCS /D PASS=1 /D CHECK=1)
fl_shader(VolumeLimitCS.hlsl g_VolumeLimitCS)
fl_shader(VolumeSumCS.hlsl g_VolumeSumLimitCS /D HALF=0 /D INPLACE=0 /D LIMIT=1 /D WRITE_COPY=0)
fl_shader(VolumeSumCS.hlsl g_VolumeSumHalfLimitCS /D HALF=1 /D INPLACE=0 /D LIMIT=1 /D WRITE_COPY=0)
fl_shader(VolumeSumCS.hlsl g_VolumeSumInPlaceLimitCS /D HALF=0 /D INPLACE=1 /D LIMIT=1 /D WRITE_COPY=0)
fl_shader(VolumeSumCS.hlsl g_VolumeSumHalfInPlaceLimitCS /D HALF=1 /D INPLACE=1 /D LIMIT=1 /D WRITE_COPY=0)
fl_shader(VolumeFusedCS.hlsl g_VolumeFusedHalfLimitCS /D HALF=1 /D LIMIT=1)
fl_shader(VolumeFusedCS.hlsl g_VolumeFusedFloatLimitCS /D HALF=0 /D LIMIT=1)
fl_shader(VolumeFusedCS.hlsl g_VolumeFusedHalfCS /D HALF=1 /D LIMIT=0)
fl_shader(VolumeFusedCS.hlsl g_VolumeFusedFloatCS /D HALF=0 /D LIMIT=0)
fl_shader(VolumeBlurHVCS.hlsl g_VolumeBlurHVCS /D TILE_W=32 /D TILE_H=16)
fl_shader(VolumeReprojectCS.hlsl g_VolumeReprojectCS)
list(APPEND SOURCES ${FL_SHADER_HEADERS})
add_commonlibsse_plugin(${PROJECT_NAME} NAME "FasterLighting" AUTHOR "Asciimov" USE_ADDRESS_LIBRARY SOURCES ${SOURCES})
target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
target_include_directories(${PROJECT_NAME} PRIVATE src "${FL_SHADER_DIR}")
set_source_files_properties(src/MenuFlick.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src/flick")
target_link_libraries(${PROJECT_NAME} PRIVATE spdlog::spdlog)
target_compile_definitions(${PROJECT_NAME} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
  target_compile_options(${PROJECT_NAME} PRIVATE /W4 /permissive- /utf-8 /Zc:preprocessor /Zc:__cplusplus /Zi /MP4 /fp:precise)
  target_link_options(${PROJECT_NAME} PRIVATE /DEBUG /OPT:REF /INCREMENTAL:NO /PDBALTPATH:%_PDB%)
endif()

if(FL_BUILD_TESTS)
  add_executable(VolumeSumTest tests/VolumeSumTest.cpp ${FL_SHADER_HEADERS})
  target_include_directories(VolumeSumTest PRIVATE "${FL_SHADER_DIR}")
  target_compile_features(VolumeSumTest PRIVATE cxx_std_23)
  target_compile_definitions(VolumeSumTest PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(VolumeSumTest PRIVATE d3d11)
  add_executable(ReplayTests tests/ReplayTests.cpp)
  target_include_directories(ReplayTests PRIVATE src)
  target_compile_features(ReplayTests PRIVATE cxx_std_23)
  # The replica of the game's generate shader + fused generate+sum shader test.
  set(FL_GEN_SHADERS "${FL_SHADER_DIR}/g_VolumeSumHalfInPlaceNoCopyCS.h" "${FL_SHADER_DIR}/g_VolumeSumInPlaceNoCopyCS.h"
                     "${FL_SHADER_DIR}/g_VolumeFusedHalfCS.h" "${FL_SHADER_DIR}/g_VolumeFusedFloatCS.h"
                     "${FL_SHADER_DIR}/g_VolumeFusedHalfLimitCS.h" "${FL_SHADER_DIR}/g_VolumeFusedFloatLimitCS.h")
  set(FL_SHADER_HEADERS)
  fl_shader(VolumeGenerateCS.hlsl g_VolumeGenerateCS /D LIMIT=0 /D COPY=1)
  fl_shader(VolumeGenerateCS.hlsl g_VolumeGenerateLimitCS /D LIMIT=1 /D COPY=1)
  add_executable(VolumeGenerateTest tests/VolumeGenerateTest.cpp ${FL_SHADER_HEADERS} ${FL_GEN_SHADERS})
  target_include_directories(VolumeGenerateTest PRIVATE "${FL_SHADER_DIR}")
  target_compile_features(VolumeGenerateTest PRIVATE cxx_std_23)
  target_compile_definitions(VolumeGenerateTest PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(VolumeGenerateTest PRIVATE d3d11)
  add_executable(VolumeBlurTest tests/VolumeBlurTest.cpp "${FL_SHADER_DIR}/g_VolumeBlurHVCS.h")
  target_include_directories(VolumeBlurTest PRIVATE "${FL_SHADER_DIR}")
  target_compile_features(VolumeBlurTest PRIVATE cxx_std_23)
  target_compile_definitions(VolumeBlurTest PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(VolumeBlurTest PRIVATE d3d11)
endif()
