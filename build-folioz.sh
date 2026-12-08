#!/usr/bin/env bash
# FolioZ cross-build: Linux -> Windows x64, reusing the download-assistant
# winenv (clang-cl 19 + lld-link + llvm-rc + xwin splat SDK/CRT).
# Upstream build.sh expects a different layout ($BE/bin, msvcenv-native.sh,
# toolchain-clang-msvc.cmake); this script adapts it to winenv WITHOUT
# touching src/ (no upstream files modified).
# Usage: bash build-folioz.sh
set -e
cd "$(dirname "$0")"
WINENV=$HOME/workspace/download-assistant/winenv
export PATH=$WINENV/bin:$PATH
# Semicolon-separated, same order as winenv/toolchain.cmake -imsvc roots.
# clang-cl honours INCLUDE on Linux; needed by mkwinrtshadow.sh and by
# CMake's pdfwinrt detection (looks for a dir ending in /winrt whose
# sibling cppwinrt has winrt/base.h).
export INCLUDE="$WINENV/splat/crt/include;$WINENV/splat/sdk/include/ucrt;$WINENV/splat/sdk/include/shared;$WINENV/splat/sdk/include/um;$WINENV/splat/sdk/include/winrt"
mkdir -p build
# C++/WinRT case-shadow include dirs (must exist BEFORE cmake configure:
# CMakeLists checks for build/winrtshadow/winrt).
bash tools/mkwinrtshadow.sh src/pdfwinrt.cpp build/winrtshadow && \
bash tools/mkwinrtshadow.sh src/ocrwinrt.cpp build/winrtshadow || \
    echo "WARN: winrt shadow generation failed; building without WinRT services"
cmake -S src -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$WINENV/toolchain.cmake \
  -DCMAKE_AR=/usr/bin/llvm-lib-19 \
  -DCMAKE_RANLIB=/usr/bin/llvm-ranlib-19 \
  -DCMAKE_BUILD_TYPE=Release
ninja -C build -j4
mkdir -p dist
cp build/uvzreader.exe dist/FolioZ.exe
cp build/FolioZThumb.dll dist/FolioZThumb.dll
echo "DONE: dist/FolioZ.exe ($(stat -c%s dist/FolioZ.exe) bytes)"
echo "      dist/FolioZThumb.dll ($(stat -c%s dist/FolioZThumb.dll) bytes)"
echo "tests: build/uvztests.exe build/thumbtest.exe"
