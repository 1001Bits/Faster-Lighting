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
project(FasterLightingFO4 VERSION 1.0.2 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# CommonLibF4 (alandtse's fork, MIT) at the commit Faster Shadows for Fallout 4 builds with: Fallout 4 1.10.163, 1.10.984,
# the 1.11 builds and Fallout 4 VR.
include(FetchContent)
set(ENABLE_FALLOUT_F4 ON CACHE BOOL "" FORCE)
set(ENABLE_FALLOUT_NG ON CACHE BOOL "" FORCE)
set(ENABLE_FALLOUT_VR ON CACHE BOOL "" FORCE)
FetchContent_Declare(
  CommonLibF4
  GIT_REPOSITORY https://github.com/alandtse/CommonLibF4.git
  GIT_TAG ba22620e455dffaf1d7021c16b0728dc28f1ddae
  SOURCE_SUBDIR CommonLibF4
)
FetchContent_MakeAvailable(CommonLibF4)

set(SOURCES
  src/main.cpp
  src/Census.cpp
  src/FrameClock.cpp
  src/Godrays.cpp
  src/GpuTimer.cpp
  src/Menu.cpp
  src/Patch.cpp
  src/SAOBlur.cpp
  src/Settings.cpp
  src/TiledLighting.cpp
)
add_library(FasterLightingFO4 SHARED ${SOURCES})
set_target_properties(FasterLightingFO4 PROPERTIES OUTPUT_NAME FasterLighting)
target_include_directories(FasterLightingFO4 PRIVATE src)
target_link_libraries(FasterLightingFO4 PRIVATE CommonLibF4::CommonLibF4 d3d11)
target_compile_definitions(FasterLightingFO4 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_precompile_headers(FasterLightingFO4 PRIVATE src/PCH.h)
target_compile_options(FasterLightingFO4 PRIVATE /W4 /permissive- /utf-8 /EHsc /Zc:preprocessor /Zi /fp:precise)
target_link_options(FasterLightingFO4 PRIVATE /DEBUG /PDBALTPATH:%_PDB%)
