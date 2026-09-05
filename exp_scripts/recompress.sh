#!/bin/bash
#
# recompress 实验脚本
#
# 用法:
#   ./run_recompress.sh -m <方法名> [-i <输入目录>] [-q <质量>]
#
# 可用方法:
#   naive          - JPEG Q 估计 + Q-5 重压缩 (可以通过 -q 指定质量下降量)
#   jxl            - JPEG XL 无损压缩 (需 -q 指定effort 1-9)
#   jxl_restore    - JPEG XL 恢复为 JPEG
#   cheng          - Cheng2020 AI 压缩 (需 -q 指定模型质量 1-6)
#   cheng_restore  - Cheng2020 恢复为 JPEG (-q 可省略，自动检测)
#   mlic           - MLIC++ AI 压缩 (需 -q 指定模型质量 1-6)
#   mlic_restore   - MLIC++ 恢复为 JPEG (-q 可省略，自动检测)
#
# 示例:
#   ./run_recompress.sh -m naive -i test/input
#   ./run_recompress.sh -m cheng -q 1 -i test/input
#   ./run_recompress.sh -m cheng_restore -q 1 -i recompress/test/out_cheng
#

set -euo pipefail

# 脚本位于 exp_scripts/, 项目根目录为其上一级
PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RECOMPRESS_DIR="${PROJECT_ROOT}/recompress"
BIN="${RECOMPRESS_DIR}/bin/recompress"
MAKE_DIR="${RECOMPRESS_DIR}"

INPUT_DIR="test/input"
METHOD=""
QUALITY=""            # 空表示未指定, 由下方按方法赋予默认值
QUALITY_SET=0


usage() {
    echo "用法: $0 -m <方法> [-i <输入目录>] [-o <输出目录>] [-q <质量>] [-h]"
    echo ""
    echo "选项:"
    echo "  -m <方法>     压缩/恢复方法 (必选)"
    echo "  -i <目录>     输入目录 (默认: test/input)"
    echo "  -o <目录>     输出目录 (默认: recompress/test/out_<方法>)"
    echo "  -q <质量>     cheng/mlic: 模型质量 (1-6, 默认:6) | jxl: effort (1-9, 默认:7) | naive: 质量下降量 (默认:5) | restore: 0=自动检测"
    echo "  -h            帮助"
    echo ""
    echo "示例:"
    echo "  $0 -m naive -i test/input"
    echo "  $0 -m cheng -q 1 -i test/input -o recompress/test/out_cheng_q1"
    echo "  $0 -m cheng_restore -i recompress/test/out_cheng   # 自动检测"
    echo "  $0 -m mlic -q 3 -i test/input"
    echo "  $0 -m mlic_restore -i test/output/mlic_3           # 自动检测"
    echo ""
    echo "可用方法:"
    echo "  naive          JPEG Q 估计 + Q-5 重压缩"
    echo "  jxl            JPEG XL 无损压缩"
    echo "  jxl_restore    JPEG XL 恢复为 JPEG"
    echo "  cheng          Cheng2020 AI 压缩"
    echo "  cheng_restore  Cheng2020 恢复为 JPEG"
    echo "  mlic           MLIC++ AI 压缩"
    echo "  mlic_restore   MLIC++ 恢复为 JPEG"
    exit 0
}

while getopts "m:i:q:o:h" opt; do
    case $opt in
        m) METHOD="$OPTARG" ;;
        i) INPUT_DIR="$OPTARG" ;;
        q) QUALITY="$OPTARG"; QUALITY_SET=1 ;;
        o) OUTPUT_DIR="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done

if [ -z "${METHOD}" ]; then
    echo "错误: 必须指定方法 (-m)"
    usage
fi

# 未指定 -q 时, 按方法赋予默认值
if [ "${QUALITY_SET}" = 0 ]; then
    case "${METHOD}" in
        naive)          QUALITY=5 ;;   # 质量下降量
        jxl)            QUALITY=7 ;;   # effort (libjxl 默认)
        cheng|mlic)     QUALITY=6 ;;   # 模型质量等级
        cheng_restore|mlic_restore) QUALITY=0 ;;  # 自动检测
    esac
fi

# 验证 quality
case "${METHOD}" in
    cheng|mlic)
        if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 1 ] || [ "${QUALITY}" -gt 6 ]; then
            echo "错误: 模型质量等级必须在 1-6 之间"
            exit 1
        fi
        ;;
    cheng_restore|mlic_restore)
        if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 0 ] || [ "${QUALITY}" -gt 6 ]; then
            echo "错误: 质量等级必须在 0 (自动) 或 1-6 之间"
            exit 1
        fi
        ;;
    jxl)
        if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 1 ] || [ "${QUALITY}" -gt 9 ]; then
            echo "错误: jxl effort 必须在 1-9 之间"
            exit 1
        fi
        ;;
    naive)
        if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 1 ]; then
            echo "错误: naive 质量下降量必须是正整数"
            exit 1
        fi
        ;;
esac

cd "${PROJECT_ROOT}"

# 确定输出目录
if [ -z "${OUTPUT_DIR+x}" ]; then
    if [ "${METHOD}" = "cheng_restore" ] || [ "${METHOD}" = "jxl_restore" ] || [ "${METHOD}" = "mlic_restore" ]; then
        OUTPUT_DIR="test/restore/${METHOD}_${QUALITY}"
    else
        OUTPUT_DIR="test/output/${METHOD}_${QUALITY}"
    fi
fi

# ---- 编译 ----
echo "[build] 编译..."
make -C "${MAKE_DIR}" clean > /dev/null 2>&1
make -C "${MAKE_DIR}" DEBUG_PRINTF=0 2>&1 | tail -1

if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 输入目录不存在: ${INPUT_DIR}"
    exit 1
fi

# ---- 统计输入 (递归遍历所有子目录) ----
IMG_COUNT=$(find "${INPUT_DIR}" -type f 2>/dev/null | wc -l)
INPUT_BYTES=$(du -sb "${INPUT_DIR}" 2>/dev/null | awk '{print $1}')
INPUT_MB=$(awk "BEGIN {printf \"%.2f\", ${INPUT_BYTES} / 1048576}")

echo ""
echo "============================================================"
echo "  recompress 实验"
echo "============================================================"
echo "  方法:       ${METHOD}"
echo "  输入目录:    ${INPUT_DIR}"
echo "  输出目录:    ${OUTPUT_DIR}"
echo "  文件数量:    ${IMG_COUNT}"
echo "  输入总大小:  ${INPUT_MB} MB"
echo "============================================================"

if [ "${IMG_COUNT}" -eq 0 ]; then
    echo "错误: 输入目录中没有文件"
    exit 1
fi

# ---- 清理输出目录 ----
rm -rf "${OUTPUT_DIR}"
mkdir -p "${OUTPUT_DIR}"

# ---- 执行 ----
echo ""
echo "[run] 执行方法: ${METHOD} (质量: ${QUALITY})..."

START_NS=$(date +%s%N)

# 构建参数
ARGS=(-m "${METHOD}" -i "${INPUT_DIR}" -o "${OUTPUT_DIR}")
case "${METHOD}" in
    cheng|cheng_restore|mlic|mlic_restore|naive|jxl)
        ARGS+=(-q "${QUALITY}")
        ;;
esac

"${BIN}" "${ARGS[@]}" > "${OUTPUT_DIR}/run.log" 2>&1 || {
    echo "      执行失败! 日志: ${OUTPUT_DIR}/run.log"
    echo "--- 最后 30 行 ---"
    tail -30 "${OUTPUT_DIR}/run.log"
    exit 1
}

END_NS=$(date +%s%N)
ELAPSED_MS=$(( (END_NS - START_NS) / 1000000 ))

# ---- 统计输出 (递归遍历所有子目录) ----
OUT_COUNT=$(find "${OUTPUT_DIR}" -type f 2>/dev/null | wc -l)
OUT_BYTES=$(du -sb "${OUTPUT_DIR}" 2>/dev/null | awk '{print $1}')
OUT_MB=$(awk "BEGIN {printf \"%.2f\", ${OUT_BYTES} / 1048576}")
if [ "${INPUT_BYTES}" -gt 0 ]; then
    OUT_RATIO=$(echo "scale=1; ${OUT_BYTES} * 100 / ${INPUT_BYTES}" | bc)
else
    OUT_RATIO="N/A"
fi

# ---- 输出结果 ----
echo ""
echo "  ┌──────────────────────────────────────────────────────────┐"
printf  "  │ %-56s │\n" "recompress 实验结果"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ 方法:        %-42s │\n" "${METHOD}"
printf  "  │ 输入文件数:  %-5d                                       │\n" "${IMG_COUNT}"
printf  "  │ 输入总大小:  %-8s MB                                    │\n" "${INPUT_MB}"
echo    "  ├──────────────────────────────────────────────────────────┤"
printf  "  │ 输出文件数:  %-5d                                       │\n" "${OUT_COUNT}"
printf  "  │ 输出总大小:  %-8s MB  (压缩率: %s%%)                     │\n" "${OUT_MB}" "${OUT_RATIO}"
printf  "  │ 耗时:        %-6d ms                                    │\n" "${ELAPSED_MS}"
echo    "  └──────────────────────────────────────────────────────────┘"
echo ""
echo "  日志:   ${OUTPUT_DIR}/run.log"
echo "  输出:   ${OUTPUT_DIR}/"
echo ""
