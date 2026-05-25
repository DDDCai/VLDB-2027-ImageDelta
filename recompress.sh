#!/bin/bash
#
# recompress 实验脚本
#
# 用法:
#   ./run_recompress.sh -m <方法名> [-i <输入目录>] [-q <质量>]
#
# 可用方法:
#   naive          - JPEG Q 估计 + Q-5 重压缩
#   jxl            - JPEG XL 无损压缩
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

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RECOMPRESS_DIR="${SCRIPT_DIR}/recompress"
BIN="${RECOMPRESS_DIR}/bin/recompress"
MAKE_DIR="${RECOMPRESS_DIR}"

INPUT_DIR="test/input"
METHOD=""
QUALITY=6
DO_RESTORE_VERIFY=false
RESTORE_INPUT_DIR=""   # 用于 restore 方法的原始输入 (做 MD5 比对)

usage() {
    echo "用法: $0 -m <方法> [-i <输入目录>] [-o <输出目录>] [-q <质量>] [-r <原始目录>] [-h]"
    echo ""
    echo "选项:"
    echo "  -m <方法>     压缩/恢复方法 (必选)"
    echo "  -i <目录>     输入目录 (默认: test/input)"
    echo "  -o <目录>     输出目录 (默认: recompress/test/out_<方法>)"
    echo "  -q <质量>     compress: 模型质量 (1-6, 默认:6) | restore: 0=自动 (从文件检测) | naive: 质量下降量 (默认:5)"
    echo "  -r <目录>     原始图片目录 (仅 restore 方法做一致性验证用)"
    echo "  -h            帮助"
    echo ""
    echo "示例:"
    echo "  $0 -m naive -i test/input"
    echo "  $0 -m cheng -q 1 -i test/input -o recompress/test/out_cheng_q1"
    echo "  $0 -m cheng_restore -i recompress/test/out_cheng -r test/input   # 自动检测"
    echo "  $0 -m mlic -q 3 -i test/input"
    echo "  $0 -m mlic_restore -i test/output/mlic_3 -r test/input           # 自动检测"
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

while getopts "m:i:q:o:r:h" opt; do
    case $opt in
        m) METHOD="$OPTARG" ;;
        i) INPUT_DIR="$OPTARG" ;;
        q) QUALITY="$OPTARG" ;;
        o) OUTPUT_DIR="$OPTARG" ;;
        r) RESTORE_INPUT_DIR="$OPTARG"; DO_RESTORE_VERIFY=true ;;
        h) usage ;;
        *) usage ;;
    esac
done

if [ -z "${METHOD}" ]; then
    echo "错误: 必须指定方法 (-m)"
    usage
fi

if [ -z "${QUALITY}" ]; then
    if [ "${METHOD}" = "cheng" ] || [ "${METHOD}" = "mlic" ]; then
        QUALITY=6
    fi
    if [ "${METHOD}" = "naive" ]; then
        QUALITY=5
    fi
    # restore 方法: 未指定 -q 则自动检测
    if [ "${METHOD}" = "cheng_restore" ] || [ "${METHOD}" = "mlic_restore" ]; then
        QUALITY=0
    fi
fi

# 验证 quality
if [ "${METHOD}" = "cheng" ] || [ "${METHOD}" = "mlic" ]; then
    if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 1 ] || [ "${QUALITY}" -gt 6 ]; then
        echo "错误: 质量等级必须在 1-6 之间"
        exit 1
    fi
fi
# restore 方法: quality 可为 0 (自动) 或 1-6
if [ "${METHOD}" = "cheng_restore" ] || [ "${METHOD}" = "mlic_restore" ]; then
    if ! [[ "${QUALITY}" =~ ^[0-9]+$ ]] || [ "${QUALITY}" -lt 0 ] || [ "${QUALITY}" -gt 6 ]; then
        echo "错误: 质量等级必须在 0 (自动) 或 1-6 之间"
        exit 1
    fi
fi

cd "${SCRIPT_DIR}"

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
make -C "${MAKE_DIR}" 2>&1 | tail -1

if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 输入目录不存在: ${INPUT_DIR}"
    exit 1
fi

# ---- 统计输入 ----
IMG_COUNT=$(find "${INPUT_DIR}" -maxdepth 1 -type f 2>/dev/null | wc -l)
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
if [ "${METHOD}" = "cheng" ] || [ "${METHOD}" = "cheng_restore" ] || [ "${METHOD}" = "mlic" ] || [ "${METHOD}" = "mlic_restore" ] || [ "${METHOD}" = "naive" ]; then
    ARGS+=(-q "${QUALITY}")
fi

"${BIN}" "${ARGS[@]}" > "${OUTPUT_DIR}/run.log" 2>&1 || {
    echo "      执行失败! 日志: ${OUTPUT_DIR}/run.log"
    echo "--- 最后 30 行 ---"
    tail -30 "${OUTPUT_DIR}/run.log"
    exit 1
}

END_NS=$(date +%s%N)
ELAPSED_MS=$(( (END_NS - START_NS) / 1000000 ))

# ---- 统计输出 ----
OUT_COUNT=$(find "${OUTPUT_DIR}" -maxdepth 1 -type f 2>/dev/null | wc -l)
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
echo    "  ├──────────────────────────────────────────────────────────┤"

# restore 方法额外做一致性验证
if [ "${DO_RESTORE_VERIFY}" = true ] && [ -d "${RESTORE_INPUT_DIR}" ]; then
    MISMATCH=0
    TOTAL=0
    for f in "${RESTORE_INPUT_DIR}"/*; do
        [ -f "$f" ] || continue
        base=$(basename "$f")
        name_noext="${base%.*}"
        # 尝试找 .jpg 输出
        found=""
        for ext in jpg jpeg; do
            if [ -f "${OUTPUT_DIR}/${name_noext}.${ext}" ]; then
                found="${OUTPUT_DIR}/${name_noext}.${ext}"
                break
            fi
        done
        # 也尝试搜索输出目录中的所有 jpg
        if [ -z "$found" ]; then
            for out_f in "${OUTPUT_DIR}"/*.jpg; do
                [ -f "$out_f" ] || continue
                out_base=$(basename "$out_f" .jpg)
                if [ "${name_noext}" = "${out_base}" ]; then
                    found="$out_f"
                    break
                fi
            done
        fi
        if [ -n "$found" ] && [ -f "$found" ]; then
            TOTAL=$((TOTAL + 1))
            if ! cmp -s "$f" "$found"; then
                MISMATCH=$((MISMATCH + 1))
            fi
        fi
    done
    echo "  ├──────────────────────────────────────────────────────────┤"
    printf  "  │ 一致性检查:   %-5d 一致 / %-5d 不一致                   │\n" "$((TOTAL - MISMATCH))" "${MISMATCH}"
fi

echo    "  └──────────────────────────────────────────────────────────┘"
echo ""
echo "  日志:   ${OUTPUT_DIR}/run.log"
echo "  输出:   ${OUTPUT_DIR}/"
echo ""
