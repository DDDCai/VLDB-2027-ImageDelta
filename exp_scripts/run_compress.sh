#!/bin/bash
#
# 独立压缩脚本 - 对指定输入目录执行一次图像去重压缩并输出统计
#
# 从 run_experiment.sh 剥离而来, 供各实验脚本复用:
#   - run_experiment.sh 通过本脚本执行压缩;
#   - 其他实验也可直接调用:
#       exp_scripts/run_compress.sh -d <输入目录> -o <输出目录> [-m auto|dct|pixel] \
#                                    [-j] [-b <二进制>] [-- <透传参数>...]
#
#   `--` 之后的参数原样透传给压缩二进制 (例如局部特征基线的
#   `-- --lf-extractor sift --lf-min-votes 4`), 供 xfeat.sh 等实验使用。
#
# 行为:
#   1. 清空并重建输出目录 (保证从干净状态开始)
#   2. 执行压缩, 全部输出写入 <输出目录>/compress.log
#   3. 解析日志, 打印压缩统计框图
#
# 运行时自动 cd 到项目根目录 (脚本位于 exp_scripts/), 相对路径均按项目根解析。

set -euo pipefail

# ==================== 配置区 ====================

INPUT_DIR="test/input/"
OUT_DIR=""
COMPRESS_MODE=""
JXL_BASE=0
JLS_BASE=0
BIN="./bin/image_dedup"

# ==================== 函数定义 ====================

usage() {
    echo "用法: $0 -d <输入目录> -o <输出目录> [-m auto|dct|pixel] [-j] [-l] [-b <二进制路径>]"
    echo "选项:"
    echo "  -d <目录>    输入图片目录 (默认: test/input/)"
    echo "  -o <目录>    压缩输出目录 (必须)"
    echo "  -m <策略>    压缩策略 auto|dct|pixel (默认: 空 = 二进制默认)"
    echo "  -j           开启 base 图 JPEG-XL 压缩 (--jxl-base): base 与反压缩"
    echo "               放弃图退化为 .jxl 落盘, 输出自包含 (默认关闭)"
    echo "  -l           开启 base 图 JPEG-LS 压缩 (--base-codec jpegls): base 图"
    echo "               以 .jls 近无损落盘 (Near=DELTA_QUANT_DIV-1), 反压缩放弃图"
    echo "               保留原图, 输出自包含 (默认关闭; 与 -j 互斥)"
    echo "  -b <路径>    压缩二进制路径 (默认: ./bin/image_dedup)"
    echo "  -- <参数...> 原样透传给压缩二进制 (须放在所有选项之后)"
    echo "  -h           显示帮助"
    exit 0
}

# 打印压缩统计框图 (解析 compress.log)
print_compress_stats() {
    local out_dir="$1"
    local compress_log="$2"

    local total_images base_images nonbase_images
    local orig_total output_total overall_ratio nonbase_ratio

    local info_line
    info_line=$(grep '总图片数:' "${compress_log}" || true)
    total_images=$(echo "${info_line}" | sed -n 's/.*总图片数:\s*\([0-9]*\).*/\1/p')
    base_images=$(echo "${info_line}" | sed -n 's/.*base:\s*\([0-9]*\),.*/\1/p')
    nonbase_images=$(echo "${info_line}" | sed -n 's/.*非base:\s*\([0-9]*\).*/\1/p')
    total_images=${total_images:-?}
    base_images=${base_images:-?}
    nonbase_images=${nonbase_images:-?}

    orig_total=$(grep '原始总大小:' "${compress_log}" | grep -oP '原始总大小:\s*\K[0-9.]+' || echo "?")
    output_total=$(grep '输出总大小:' "${compress_log}" | grep -oP '输出总大小:\s*\K[0-9.]+' || echo "?")
    overall_ratio=$(grep '整体压缩率:' "${compress_log}" | grep -oP '整体压缩率:\s*\K[0-9.]+' || echo "?")
    nonbase_ratio=$(grep '非base压缩率:' "${compress_log}" | grep -oP '非base压缩率:\s*\K[0-9.]+' || echo "?")

    local cmp_count
    cmp_count=$(find "${out_dir}" -name "*.cmp" | wc -l)
    local jxl_count
    jxl_count=$(find "${out_dir}" -name "*.jxl" | wc -l)
    local jls_count
    jls_count=$(find "${out_dir}" -name "*.jls" | wc -l)

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ 总图片数:     ${total_images} (base: ${base_images}, 非base: ${nonbase_images})"
    echo "  │ 原始总大小:   ${orig_total:-?} MB"
    echo "  │ 输出总大小:   ${output_total:-?} MB"
    echo "  │ 整体压缩率:   ${overall_ratio:-?}%  (输出/原始, 均含base图)"
    echo "  │ 非base压缩率: ${nonbase_ratio:-?}%  (非base输出/非base原始, 均不含base图)"
    echo "  │ CMP文件数:    ${cmp_count}"
    if [ "${jxl_count}" -gt 0 ]; then
        echo "  │ JXL文件数:    ${jxl_count}"
    fi
    if [ "${jls_count}" -gt 0 ]; then
        echo "  │ JLS文件数:    ${jls_count}"
    fi
    echo "  └───────────────────────────────────────────────┘"
    echo ""
}

# ==================== 主逻辑 ====================

while getopts "d:o:m:jlb:h" opt; do
    case $opt in
        d) INPUT_DIR="$OPTARG" ;;
        o) OUT_DIR="$OPTARG" ;;
        m) COMPRESS_MODE="$OPTARG" ;;
        j) JXL_BASE=1 ;;
        l) JLS_BASE=1 ;;
        b) BIN="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
# `--` 之后的参数原样透传给压缩二进制 (getopts 在 `--` 处停止解析)
EXTRA_ARGS=("$@")

if [ "${JXL_BASE}" = "1" ] && [ "${JLS_BASE}" = "1" ]; then
    echo "错误: -j (--jxl-base) 与 -l (--base-codec jpegls) 互斥, 请只用其一"
    exit 1
fi

# 脚本位于 exp_scripts/, cd 到项目根目录 (相对路径按项目根解析)
cd "$(dirname "$0")/.."

if [ -z "${OUT_DIR}" ]; then
    echo "错误: 必须通过 -o 指定压缩输出目录"
    exit 1
fi

# 校验压缩策略取值 (与二进制 parse_compress_mode 一致)
case "${COMPRESS_MODE}" in
    ""|auto|dct|pixel) ;;
    *)
        echo "错误: 无效的压缩策略 '${COMPRESS_MODE}' (可选: auto|dct|pixel)"
        exit 1
        ;;
esac

if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 输入目录不存在: ${INPUT_DIR}"
    exit 1
fi

if [ ! -x "${BIN}" ]; then
    echo "错误: 压缩二进制不存在或不可执行: ${BIN} (请先在项目根目录执行 make, 或用 -b 指定)"
    exit 1
fi

# 清理并准备输出目录 (保证从干净状态开始)
rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}"

COMPRESS_LOG="${OUT_DIR}/compress.log"
COMPRESS_CMD=("${BIN}" -c "${INPUT_DIR}" "${OUT_DIR}")
if [ -n "${COMPRESS_MODE}" ]; then
    COMPRESS_CMD+=(-m "${COMPRESS_MODE}")
fi
if [ "${JXL_BASE}" = "1" ]; then
    COMPRESS_CMD+=(--jxl-base)
fi
if [ "${JLS_BASE}" = "1" ]; then
    COMPRESS_CMD+=(--base-codec jpegls)
fi
if [ ${#EXTRA_ARGS[@]} -gt 0 ]; then
    COMPRESS_CMD+=("${EXTRA_ARGS[@]}")
fi

echo "输入目录: ${INPUT_DIR}"
echo "输出目录: ${OUT_DIR}"
echo "压缩策略: ${COMPRESS_MODE:-auto (二进制默认)}$( [ "${JXL_BASE}" = "1" ] && echo ' + --jxl-base' )$( [ "${JLS_BASE}" = "1" ] && echo ' + --base-codec jpegls' )"
if [ ${#EXTRA_ARGS[@]} -gt 0 ]; then
    echo "透传参数: ${EXTRA_ARGS[*]}"
fi

# 压缩 (线程数已在编译期由 COMPASS_NTHREADS 宏固定, 见 config.mk)
echo "[1/2] 压缩... (日志: ${COMPRESS_LOG})"
time "${COMPRESS_CMD[@]}" > "${COMPRESS_LOG}" 2>&1

# 统计
echo "[2/2] 统计..."
print_compress_stats "${OUT_DIR}" "${COMPRESS_LOG}"
