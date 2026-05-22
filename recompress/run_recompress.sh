#!/bin/bash
#
# recompress 实验脚本
#
# 用法:
#   ./run_recompress.sh                            # 使用默认 test/input/ 目录
#   ./run_recompress.sh -d <输入目录>               # 指定输入目录
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="${SCRIPT_DIR}/bin/recompress"
MAKE_DIR="${SCRIPT_DIR}"

INPUT_DIR="test/input"
OUT_NAIVE_DIR="test/out_naive"
OUT_JXL_DIR="test/out_jxl"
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
IMG_COUNT=$(find "${INPUT_DIR}" -maxdepth 1 \( -name '*.jpg' -o -name '*.jpeg' \) 2>/dev/null | wc -l)
INPUT_BYTES=$(du -sb "${INPUT_DIR}" | awk '{print $1}')
INPUT_MB=$(awk "BEGIN {printf \"%.2f\", ${INPUT_BYTES} / 1048576}")

echo ""
echo "============================================================"
echo "  recompress 实验"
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
rm -rf "${OUT_NAIVE_DIR}" "${OUT_JXL_DIR}" "${RESTORE_DIR}"
mkdir -p "${OUT_NAIVE_DIR}" "${OUT_JXL_DIR}" "${RESTORE_DIR}"

# ---- naive 压缩 ----
echo ""
echo "[1/3] naive 压缩 (Q-5)..."
NAIVE_START=$(date +%s%N)
"${BIN}" -m naive -i "${INPUT_DIR}" -o "${OUT_NAIVE_DIR}" > "${OUT_NAIVE_DIR}/run.log" 2>&1 || {
    echo "      naive 压缩失败! 日志: ${OUT_NAIVE_DIR}/run.log"
    tail -20 "${OUT_NAIVE_DIR}/run.log"
    exit 1
}
NAIVE_END=$(date +%s%N)
NAIVE_MS=$(( (NAIVE_END - NAIVE_START) / 1000000 ))
NAIVE_COUNT=$(find "${OUT_NAIVE_DIR}" -maxdepth 1 -name '*.jpg' 2>/dev/null | wc -l)
NAIVE_BYTES=$(du -sb "${OUT_NAIVE_DIR}" 2>/dev/null | awk '{print $1}')
NAIVE_MB=$(awk "BEGIN {printf \"%.2f\", ${NAIVE_BYTES} / 1048576}")
NAIVE_RATIO=$(echo "scale=1; ${NAIVE_BYTES} * 100 / ${INPUT_BYTES}" | bc)

# ---- JXL 压缩 ----
echo "[2/3] JXL 压缩..."
JXL_START=$(date +%s%N)
"${BIN}" -m jxl -i "${INPUT_DIR}" -o "${OUT_JXL_DIR}" > "${OUT_JXL_DIR}/run.log" 2>&1 || {
    echo "      JXL 压缩失败! 日志: ${OUT_JXL_DIR}/run.log"
    tail -20 "${OUT_JXL_DIR}/run.log"
    exit 1
}
JXL_END=$(date +%s%N)
JXL_MS=$(( (JXL_END - JXL_START) / 1000000 ))
JXL_COUNT=$(find "${OUT_JXL_DIR}" -maxdepth 1 -name '*.jxl' 2>/dev/null | wc -l)
JXL_BYTES=$(du -sb "${OUT_JXL_DIR}" 2>/dev/null | awk '{print $1}')
JXL_MB=$(awk "BEGIN {printf \"%.2f\", ${JXL_BYTES} / 1048576}")
JXL_RATIO=$(echo "scale=1; ${JXL_BYTES} * 100 / ${INPUT_BYTES}" | bc)

# ---- JXL 恢复 ----
echo "[3/3] JXL 恢复..."
RESTORE_START=$(date +%s%N)
"${BIN}" -m jxl_restore -i "${OUT_JXL_DIR}" -o "${RESTORE_DIR}" > "${RESTORE_DIR}/run.log" 2>&1 || {
    echo "      JXL 恢复失败! 日志: ${RESTORE_DIR}/run.log"
    tail -20 "${RESTORE_DIR}/run.log"
    exit 1
}
RESTORE_END=$(date +%s%N)
RESTORE_MS=$(( (RESTORE_END - RESTORE_START) / 1000000 ))
RESTORE_COUNT=$(find "${RESTORE_DIR}" -maxdepth 1 -name '*.jpg' 2>/dev/null | wc -l)

# ---- 验证恢复一致性 ----
MISMATCH=0
for f in "${INPUT_DIR}"/*.jpg; do
    base=$(basename "$f")
    if [ -f "${RESTORE_DIR}/${base}" ]; then
        if ! cmp -s "$f" "${RESTORE_DIR}/${base}"; then
            MISMATCH=$((MISMATCH + 1))
        fi
    fi
done

# ---- 输出结果 ----
echo ""
echo "  ┌──────────────────────────────────────────────────────────┐"
printf  "  │ %-56s │\n" "recompress 实验结果"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ 输入图片数:   %-5d                                       │\n" "${IMG_COUNT}"
printf  "  │ 输入总大小:   %-8s MB                                     │\n" "${INPUT_MB}"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ [naive Q-5]                                              │\n"
printf  "  │   输出 .jpg 数: %-5d   大小: %-8s MB  (压缩率: %s%%)      │\n" "${NAIVE_COUNT}" "${NAIVE_MB}" "${NAIVE_RATIO}"
printf  "  │   耗时:         %-6d ms                                   │\n" "${NAIVE_MS}"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ [jxl]                                                    │\n"
printf  "  │   输出 .jxl 数: %-5d   大小: %-8s MB  (压缩率: %s%%)      │\n" "${JXL_COUNT}" "${JXL_MB}" "${JXL_RATIO}"
printf  "  │   耗时:         %-6d ms                                   │\n" "${JXL_MS}"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ [jxl_restore]                                            │\n"
printf  "  │   恢复 .jpg 数: %-5d   耗时: %-6d ms                       │\n" "${RESTORE_COUNT}" "${RESTORE_MS}"
printf  "  │   一致性检查:   %-5d 一致 / %-5d 不一致                   │\n" "$((RESTORE_COUNT - MISMATCH))" "${MISMATCH}"
echo    "  └──────────────────────────────────────────────────────────┘"
echo ""

echo "  日志文件:"
echo "    naive:     ${OUT_NAIVE_DIR}/run.log"
echo "    jxl:       ${OUT_JXL_DIR}/run.log"
echo "    restore:   ${RESTORE_DIR}/run.log"
echo "    naive 输出: ${OUT_NAIVE_DIR}/"
echo "    jxl 输出:   ${OUT_JXL_DIR}/"
echo "    restore:    ${RESTORE_DIR}/"
echo ""
