#!/usr/bin/env bash
# 生成 C++/WinRT 的「大小写影子包含目录」。
# 背景：SDK 的 cppwinrt 头在磁盘上是全小写文件名，但头内 include 写的是
# 混合大小写（winrt/impl/Windows.Foundation.2.h 等）；Windows 文件系统
# 大小写不敏感没问题，本交叉工具链在大小写敏感的 Linux 上必须补一层
# 影子目录：按编译器实际索要的名字建符号链接指回真文件。
# 用法: mkwinrtshadow.sh <TU源文件> <影子目录>
# 需在 msvcenv 环境里运行（clang-cl 在 PATH、INCLUDE 已设）。
set -u
SRC="$1"
SHADOW="$2"
# 从 INCLUDE 推导 cppwinrt 目录（找以 /winrt 结尾的条目，取其兄弟 cppwinrt）
REAL=""
OLDIFS="$IFS"
IFS=';'
for d in $INCLUDE; do
    case "$d" in
        */winrt)
            cand="$(dirname "$d")/cppwinrt"
            if [ -f "$cand/winrt/base.h" ]; then REAL="$cand"; fi
            ;;
    esac
done
IFS="$OLDIFS"
if [ -z "$REAL" ]; then
    echo "mkwinrtshadow: cppwinrt not found in INCLUDE" >&2
    exit 1
fi
mkdir -p "$SHADOW/winrt/impl"
for i in $(seq 1 80); do
    OUT=$(clang-cl /std:c++20 /EHsc /MD /I"$SHADOW" /I"$REAL" /E "$SRC" 2>&1 >/dev/null)
    MISS=$(printf '%s' "$OUT" | grep -oP "fatal error: '\K(winrt/[^']+)" | head -1)
    if [ -z "$MISS" ]; then
        if printf '%s' "$OUT" | grep -q "error:"; then
            echo "mkwinrtshadow: other compile errors:" >&2
            printf '%s' "$OUT" | grep "error:" | head -10 >&2
            exit 2
        fi
        exit 0
    fi
    BASE=$(basename "$MISS")
    DIRN=$(dirname "$MISS")
    FOUND=$(find "$REAL" -iname "$BASE" | head -1)
    if [ -z "$FOUND" ]; then
        echo "mkwinrtshadow: no case-insensitive match for $MISS" >&2
        exit 3
    fi
    mkdir -p "$SHADOW/$DIRN"
    ln -sf "$FOUND" "$SHADOW/$MISS"
done
echo "mkwinrtshadow: not converged" >&2
exit 4
