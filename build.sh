#!/usr/bin/env bash
# 新版 UVZ 阅读器一键构建：clang-cl + MSVC STL + Win SDK（复用 build-env 工具链）
# 产物: dist/uvzreader.exe（主程序）、dist/FolioZThumb.dll（资源管理器集成：
# UVZ 封面缩略图 + 悬停书目信息）、build/uvztests.exe（原生测试）、
# build/thumbtest.exe（缩略图/悬停提示离线测试，不随产品发布）
set -e
cd "$(dirname "$0")"
BE=${UVZ_BUILD_ENV:-$HOME/workspace/build-env}
export PATH=$BE/bin:$PATH
BIN=$BE/msvc/bin/x64 . $BE/src/msvc-wine-master/msvcenv-native.sh
# C++/WinRT 大小写影子包含目录（pdfwinrt.cpp / ocrwinrt.cpp 用；两个 TU
# 依次补链到同一影子目录；失败则 WinRT 服务自动降级）
bash tools/mkwinrtshadow.sh src/pdfwinrt.cpp build/winrtshadow && \
bash tools/mkwinrtshadow.sh src/ocrwinrt.cpp build/winrtshadow || \
    echo "WARN: winrt shadow generation failed; building without WinRT services"
cmake -S src -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$BE/toolchain-clang-msvc.cmake \
  -DCMAKE_BUILD_TYPE=Release
ninja -C build -j4
mkdir -p dist
cp build/uvzreader.exe dist/FolioZ.exe
cp build/FolioZThumb.dll dist/FolioZThumb.dll
echo "DONE: dist/FolioZ.exe ($(stat -c%s dist/FolioZ.exe) bytes)"
echo "      dist/FolioZThumb.dll ($(stat -c%s dist/FolioZThumb.dll) bytes)"
echo "tests: build/uvztests.exe build/thumbtest.exe"
