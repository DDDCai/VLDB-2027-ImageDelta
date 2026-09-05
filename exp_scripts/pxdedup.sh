#!/bin/bash
#
# PXDedup 实验脚本
#
# 用法:
#   ./run_pxdedup.sh                              # 压缩 + 恢复
#   ./run_pxdedup.sh -c -i <jpg目录> -o <cmp目录>   # 仅压缩
#   ./run_pxdedup.sh -r -i <cmp目录> -o <restore目录> # 仅恢复
#

set -euo pipefail

# 脚本位于 exp_scripts/, 项目根目录为其上一级
PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PXDEDUP_DIR="${PROJECT_ROOT}/pxdedup"
BIN="${PXDEDUP_DIR}/bin/pxdedup"
MAKE_DIR="${PXDEDUP_DIR}"

USER_INPUT=""
USER_OUTPUT=""

DO_COMPRESS=true
DO_RESTORE=true
FLAG_C=0
FLAG_R=0

usage() {
    echo "用法: $0 [-i <输入目录>] [-o <输出目录>] [-c] [-r] [-h]"
    echo ""
    echo "  压缩模式 (-c 或默认):"
    echo "    -i <目录>  输入图片目录 (默认: test/input/)"
    echo "    -o <目录>  输出目录 (默认: test/output/pxdedup)"
    echo ""
    echo "  恢复模式 (-r 单独):"
    echo "    -i <目录>  压缩输出目录 (默认: test/output/pxdedup)"
    echo "    -o <目录>  恢复输出目录 (默认: test/restore/pxdedup)"
    echo ""
    echo "  -c           仅执行压缩"
    echo "  -r           仅执行恢复"
    echo "  -h           帮助"
    echo ""
    echo "  注: -c 和 -r 都不指定或都指定时, 同时执行压缩和恢复"
    exit 0
}

while getopts "i:o:crh" opt; do
    case $opt in
        i) USER_INPUT="$OPTARG" ;;
        o) USER_OUTPUT="$OPTARG" ;;
        c) FLAG_C=1 ;;
        r) FLAG_R=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done

# -c/-r 互斥逻辑: 单独指定时只执行一个, 都指定或都不指定时都执行
if [ "${FLAG_C}" = 1 ] && [ "${FLAG_R}" = 0 ]; then
    DO_RESTORE=false
elif [ "${FLAG_R}" = 1 ] && [ "${FLAG_C}" = 0 ]; then
    DO_COMPRESS=false
fi

# ---- 根据模式确定目录语义 ----
if [ "${DO_COMPRESS}" = true ]; then
    # 压缩模式: -i=input(jpg), -o=output(cmp)
    INPUT_DIR="${USER_INPUT:-test/input}"
    OUTPUT_DIR="${USER_OUTPUT:-test/output/pxdedup}"
    RESTORE_DIR="test/restore/pxdedup"
else
    # 仅恢复模式: -i=output(cmp), -o=restore
    OUTPUT_DIR="${USER_INPUT:-test/output/pxdedup}"
    RESTORE_DIR="${USER_OUTPUT:-test/restore/pxdedup}"
    INPUT_DIR=""  # 恢复模式不需要原始图片目录
fi

cd "${PROJECT_ROOT}"

# ---- 编译 ----
echo "[build] 编译..."
make -C "${MAKE_DIR}" clean > /dev/null 2>&1
make -C "${MAKE_DIR}" DEBUG_PRINTF=0 2>&1 | tail -1

# ---- 校验 ----
if [ "${DO_COMPRESS}" = true ]; then
    if [ ! -d "${INPUT_DIR}" ]; then
        echo "错误: 输入目录不存在: ${INPUT_DIR}"
        exit 1
    fi
else
    if [ ! -d "${OUTPUT_DIR}" ]; then
        echo "错误: 恢复源目录不存在 (需要已压缩的输出目录): ${OUTPUT_DIR}"
        exit 1
    fi
fi

# ---- 统计输入 ----
if [ "${DO_COMPRESS}" = true ]; then
    IMG_COUNT=$(find "${INPUT_DIR}" -name '*.jpg' -o -name '*.jpeg' 2>/dev/null | wc -l)
    INPUT_BYTES=$(du -sb "${INPUT_DIR}" | awk '{print $1}')
    INPUT_MB=$(awk "BEGIN {printf \"%.2f\", ${INPUT_BYTES} / 1048576}")
else
    IMG_COUNT=0
    INPUT_BYTES=0
    INPUT_MB="N/A"
fi

echo ""
echo "============================================================"
echo "  PXDedup 实验"
echo "============================================================"
echo "  输入目录: ${INPUT_DIR}"
echo "  输出目录: ${OUTPUT_DIR}"
echo "  恢复目录: ${RESTORE_DIR}"
if [ "${DO_COMPRESS}" = true ]; then
    echo "  图片数量: ${IMG_COUNT}"
    echo "  输入总大小: ${INPUT_MB} MB"
fi
echo "  执行: $( [ "${DO_COMPRESS}" = true ] && echo -n '压缩' ; [ "${DO_COMPRESS}" = true ] && [ "${DO_RESTORE}" = true ] && echo -n ' + ' ; [ "${DO_RESTORE}" = true ] && echo -n '恢复' )"
echo "============================================================"

if [ "${DO_COMPRESS}" = true ] && [ "${IMG_COUNT}" -eq 0 ]; then
    echo "错误: 输入目录中没有 .jpg/.jpeg 文件"
    exit 1
fi

# ---- 清理 ----
if [ "${DO_COMPRESS}" = true ]; then
    rm -rf "${OUTPUT_DIR}"
    mkdir -p "${OUTPUT_DIR}"
fi
if [ "${DO_RESTORE}" = true ]; then
    rm -rf "${RESTORE_DIR}"
    mkdir -p "${RESTORE_DIR}"
fi

STEP=0
TOTAL=1
[ "${DO_COMPRESS}" = true ] && TOTAL=$((TOTAL + 1))
[ "${DO_RESTORE}" = true ] && TOTAL=$((TOTAL + 1))

# ---- 压缩 ----
if [ "${DO_COMPRESS}" = true ]; then
    STEP=$((STEP + 1))
    echo ""
    echo "[${STEP}/${TOTAL}] 压缩..."
    COMPRESS_START=$(date +%s%N)
    "${BIN}" -c "${INPUT_DIR}" "${OUTPUT_DIR}" > "${OUTPUT_DIR}/compress.log" 2>&1 || {
        echo "      压缩失败! 日志: ${OUTPUT_DIR}/compress.log"
        tail -20 "${OUTPUT_DIR}/compress.log"
        exit 1
    }
    COMPRESS_END=$(date +%s%N)
    COMPRESS_MS=$(( (COMPRESS_END - COMPRESS_START) / 1000000 ))
else
    COMPRESS_MS=0
fi

# ---- 恢复 ----
if [ "${DO_RESTORE}" = true ]; then
    STEP=$((STEP + 1))
    echo "[${STEP}/${TOTAL}] 恢复..."
    RESTORE_START=$(date +%s%N)
    "${BIN}" -r "${OUTPUT_DIR}" "${RESTORE_DIR}" > "${RESTORE_DIR}/restore.log" 2>&1 || {
        echo "      恢复失败! 日志: ${RESTORE_DIR}/restore.log"
        tail -20 "${RESTORE_DIR}/restore.log"
        exit 1
    }
    RESTORE_END=$(date +%s%N)
    RESTORE_MS=$(( (RESTORE_END - RESTORE_START) / 1000000 ))
else
    RESTORE_MS=0
fi

# ---- 统计 ----
STEP=$((STEP + 1))
echo "[${STEP}/${TOTAL}] 统计..."

if [ "${DO_COMPRESS}" = true ]; then
    CMP_COUNT=$(find "${OUTPUT_DIR}" -name '*.cmp' 2>/dev/null | wc -l)
    CMP_BYTES=$(du -sb "${OUTPUT_DIR}" 2>/dev/null | awk '{print $1}')
    CMP_MB=$(awk "BEGIN {printf \"%.2f\", ${CMP_BYTES} / 1048576}")
    if [ "${INPUT_BYTES}" -gt 0 ]; then
        RATIO=$(echo "scale=1; ${CMP_BYTES} * 100 / ${INPUT_BYTES}" | bc)
    else
        RATIO="N/A"
    fi
else
    CMP_COUNT=0; CMP_BYTES=0; CMP_MB="N/A"; RATIO="N/A"
fi

RESTORE_COUNT=$(find "${RESTORE_DIR}" -name '*.jpg' 2>/dev/null | wc -l)

# 指纹索引大小
IDX_Y_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Y.dat" 2>/dev/null || echo 0)
IDX_CB_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Cb.dat" 2>/dev/null || echo 0)
IDX_CR_SZ=$(stat -c%s "${OUTPUT_DIR}/fp_index_Cr.dat" 2>/dev/null || echo 0)
IDX_TOTAL=$(( IDX_Y_SZ + IDX_CB_SZ + IDX_CR_SZ ))
IDX_MB=$(awk "BEGIN {printf \"%.2f\", ${IDX_TOTAL} / 1048576}")

# 去重统计
if [ -f "${OUTPUT_DIR}/compress.log" ]; then
    Y_ENTRIES=$(grep '序列化 Y:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
    CB_ENTRIES=$(grep '序列化 Cb:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
    CR_ENTRIES=$(grep '序列化 Cr:' "${OUTPUT_DIR}/compress.log" | grep -oP '\d+(?= 条)' || echo "?")
    TOTAL_ENTRIES=$(( ${Y_ENTRIES:-0} + ${CB_ENTRIES:-0} + ${CR_ENTRIES:-0} ))
else
    Y_ENTRIES="?"; CB_ENTRIES="?"; CR_ENTRIES="?"; TOTAL_ENTRIES=0
fi

# ---- 输出结果 ----
echo ""
echo "  ┌──────────────────────────────────────────────────────────┐"
printf  "  │ %-56s │\n" "PXDedup 实验结果"
echo    "  ├──────────────────────────────────────────────────────────┤"
if [ "${DO_COMPRESS}" = true ]; then
    printf "  │ 输入图片数:   %-5d  输出 CMP 数:  %-5d                    │\n" "${IMG_COUNT}" "${CMP_COUNT}"
    printf "  │ 输入总大小:   %-8s MB                                     │\n" "${INPUT_MB}"
    printf "  │ CMP 总大小:   %-8s MB  (整体压缩率: %s%%)                    │\n" "${CMP_MB}" "${RATIO}"
    [ "${IDX_TOTAL}" -gt 0 ] && printf "  │ 指纹索引:     %-8s MB  (Y:%d Cb:%d Cr:%d 条目)          │\n" \
        "${IDX_MB}" "${Y_ENTRIES:-0}" "${CB_ENTRIES:-0}" "${CR_ENTRIES:-0}"
fi
if [ "${DO_RESTORE}" = true ]; then
    printf "  │ 恢复图片数:   %-5d                                       │\n" "${RESTORE_COUNT}"
fi
printf  "  │ 压缩耗时:     %-6d ms  恢复耗时:   %-6d ms                │\n" "${COMPRESS_MS}" "${RESTORE_MS}"
echo    "  └──────────────────────────────────────────────────────────┘"
echo ""

# 指纹索引条目明细
if [ "${DO_COMPRESS}" = true ]; then
    echo "  指纹索引 (唯一块数):  Y=${Y_ENTRIES:-?}  Cb=${CB_ENTRIES:-?}  Cr=${CR_ENTRIES:-?}  合计=${TOTAL_ENTRIES}"
fi

echo ""
echo "  日志文件:"
[ "${DO_COMPRESS}" = true ] && echo "    压缩: ${OUTPUT_DIR}/compress.log"
[ "${DO_RESTORE}" = true ] && echo "    恢复: ${RESTORE_DIR}/restore.log"
echo "    输出: ${OUTPUT_DIR}/"
echo "    恢复: ${RESTORE_DIR}/"
echo ""
