#!/bin/bash
#
# 比较两个目录下的同名文件
# 用法: ./diff_dirs.sh <目录A> <目录B>
#   遍历A下的jpg文件，到B中寻找同名文件进行diff比较

set -uo pipefail

if [ $# -lt 2 ]; then
    echo "用法: $0 <目录A> <目录B>"
    echo "  遍历A下的jpg文件，到B中寻找同名文件进行diff比较"
    exit 1
fi

# 转换为绝对路径
DIR_A=$(realpath "$1")
DIR_B=$(realpath "$2")

if [ ! -d "${DIR_A}" ]; then
    echo "错误: 目录不存在: ${DIR_A}"
    exit 1
fi
if [ ! -d "${DIR_B}" ]; then
    echo "错误: 目录不存在: ${DIR_B}"
    exit 1
fi

match=0
mismatch=0
missing=0

while IFS= read -r -d '' file_a; do
    relpath="${file_a#${DIR_A}/}"
    file_b="${DIR_B}/${relpath}"

    if [ ! -f "${file_b}" ]; then
        echo "[缺失] ${relpath} (B中无此文件)"
        ((missing++))
        continue
    fi

    if diff -q "${file_a}" "${file_b}" > /dev/null 2>&1; then
        echo "[相同] ${relpath}"
        ((match++))
    else
        echo "[不同] ${relpath}"
        diff "${file_a}" "${file_b}" | head -20
        echo "---"
        ((mismatch++))
    fi
done < <(find "${DIR_A}" -type f \( -iname "*.jpg" -o -iname "*.jpeg" \) -print0 | sort -z)

echo ""
echo "统计: 相同=${match}  不同=${mismatch}  缺失=${missing}"
