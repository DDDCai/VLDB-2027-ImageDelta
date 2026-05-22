#!/bin/bash
#
# PXDedup 实验脚本
#
# 用法:
#   ./run_pxdedup.sh                            # 使用默认 test/input/ 目录
#   ./run_pxdedup.sh -d <输入目录>               # 指定输入目录
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="${SCRIPT_DIR}/bin/pxdedup"
MAKE_DIR="${SCRIPT_DIR}"

INPUT_DIR="test/input"
OUTPUT_DIR="test/output"
RESTORE_DIR="test/restore"

usage() {
    echo "用法: $0 [-d <输入目录>] [-h]"
    echo "  -d <目录>    输入图片目录 (默认: test/input/)"
    echo "  -h           帮助"
    exit 0
}

while getopts "d:h" opt; do
    case $opt in
        d) INPUT_DIR="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done

cd "${SCRIPT_DIR}"

# ---- 每次重新编译 ----
echo "[build] 编译..."
make -C "${MAKE_DIR}" clean > /dev/null 2>&1
make -C "${MAKE_DIR}" 2>&1 | tail -1

if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 输入目录不存在: ${INPUT_DIR}"
    exit 1
fi

# ---- 统计输入 ----
IMG_COUNT=$(find "${INPUT_DIR}" -name '*.jpg' -o -name '*.jpeg' 2>/dev/null | wc -l)
INPUT_BYTES=$(du -sb "${INPUT_DIR}" | awk '{print $1}')
INPUT_MB=$(awk "BEGIN {printf \"%.2f\", ${INPUT_BYTES} / 1048576}")

echo ""
echo "============================================================"
echo "  PXDedup 实验"
echo "============================================================"
echo "  输入目录: ${INPUT_DIR}"
echo "  图片数量: ${IMG_COUNT}"
echo "  输入总大小: ${INPUT_MB} MB"
echo "============================================================"

if [ "${IMG_COUNT}" -eq 0 ]; then
    echo "错误: 输入目录中没有 .jpg/.jpeg 文件"
    exit 1
fi

# ---- 清理 ----
rm -rf "${OUTPUT_DIR}" "${RESTORE_DIR}"
mkdir -p "${OUTPUT_DIR}" "${RESTORE_DIR}"

# ---- 压缩 ----
echo ""
echo "[1/3] 压缩..."
COMPRESS_START=$(date +%s%N)
"${BIN}" -c "${INPUT_DIR}" "${OUTPUT_DIR}" > "${OUTPUT_DIR}/compress.log" 2>&1 || {
    echo "      压缩失败! 日志: ${OUTPUT_DIR}/compress.log"
    tail -20 "${OUTPUT_DIR}/compress.log"
    exit 1
}
COMPRESS_END=$(date +%s%N)
COMPRESS_MS=$(( (COMPRESS_END - COMPRESS_START) / 1000000 ))

# ---- 恢复 ----
echo "[2/3] 恢复..."
RESTORE_START=$(date +%s%N)
"${BIN}" -r "${OUTPUT_DIR}" "${RESTORE_DIR}" > "${RESTORE_DIR}/restore.log" 2>&1 || {
    echo "      恢复失败! 日志: ${RESTORE_DIR}/restore.log"
    tail -20 "${RESTORE_DIR}/restore.log"
    exit 1
}
RESTORE_END=$(date +%s%N)
RESTORE_MS=$(( (RESTORE_END - RESTORE_START) / 1000000 ))

# ---- 统计 ----
echo "[3/3] 统计..."

CMP_COUNT=$(find "${OUTPUT_DIR}" -name '*.cmp' 2>/dev/null | wc -l)
CMP_BYTES=$(du -sb "${OUTPUT_DIR}" 2>/dev/null | awk '{print $1}')
CMP_MB=$(awk "BEGIN {printf \"%.2f\", ${CMP_BYTES} / 1048576}")
RATIO=$(echo "scale=1; ${CMP_BYTES} * 100 / ${INPUT_BYTES}" | bc)

RESTORE_COUNT=$(find "${RESTORE_DIR}" -name '*.jpg' 2>/dev/null | wc -l)

# 指纹索引大小
IDX_Y_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Y.dat" 2>/dev/null || echo 0)
IDX_CB_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Cb.dat" 2>/dev/null || echo 0)
IDX_CR_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Cr.dat" 2>/dev/null || echo 0)
IDX_TOTAL=$(( IDX_Y_SZ + IDX_CB_SZ + IDX_CR_SZ ))
IDX_MB=$(awk "BEGIN {printf \"%.2f\", ${IDX_TOTAL} / 1048576}")

# 去重统计
Y_ENTRIES=$(grep '序列化 Y:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
CB_ENTRIES=$(grep '序列化 Cb:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
CR_ENTRIES=$(grep '序列化 Cr:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
TOTAL_ENTRIES=$(( ${Y_ENTRIES:-0} + ${CB_ENTRIES:-0} + ${CR_ENTRIES:-0} ))

# ---- 输出结果 ----
echo ""
echo "  ┌──────────────────────────────────────────────────────────┐"
printf  "  │ %-56s │\n" "PXDedup 实验结果"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ 输入图片数:   %-5d  输出 CMP 数:  %-5d                    │\n" "${IMG_COUNT}" "${CMP_COUNT}"
printf  "  │ 输入总大小:   %-8s MB                                     │\n" "${INPUT_MB}"
printf  "  │ CMP 总大小:   %-8s MB  (整体压缩率: %s%%)                    │\n" "${CMP_MB}" "${RATIO}"
[ "${IDX_TOTAL}" -gt 0 ] && printf "  │ 指纹索引:     %-8s MB  (Y:%d Cb:%d Cr:%d 条目)          │\n" \
    "${IDX_MB}" "${Y_ENTRIES:-0}" "${CB_ENTRIES:-0}" "${CR_ENTRIES:-0}"
printf  "  │ 恢复图片数:   %-5d                                       │\n" "${RESTORE_COUNT}"
printf  "  │ 压缩耗时:     %-6d ms  恢复耗时:   %-6d ms                │\n" "${COMPRESS_MS}" "${RESTORE_MS}"
echo    "  └──────────────────────────────────────────────────────────┘"
echo ""

# 指纹索引条目明细
echo "  指纹索引 (唯一块数):  Y=${Y_ENTRIES:-?}  Cb=${CB_ENTRIES:-?}  Cr=${CR_ENTRIES:-?}  合计=${TOTAL_ENTRIES}"

echo ""
echo "  日志文件:"
echo "    压缩: ${OUTPUT_DIR}/compress.log"
echo "    恢复: ${RESTORE_DIR}/restore.log"
echo "    输出: ${OUTPUT_DIR}/"
echo "    恢复: ${RESTORE_DIR}/"
echo ""
