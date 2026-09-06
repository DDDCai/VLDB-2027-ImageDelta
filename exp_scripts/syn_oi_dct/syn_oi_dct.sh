#!/bin/bash
#
# syn_oi (dct) 完整实验流水线:
#   build (compass) -> 逐策略 (compress -> restore (bench 时延统计) -> iqa)
#
# 用法:
#   exp_scripts/syn_oi_dct/syn_oi_dct.sh -q <iqa方法> [-i <数据集根目录>]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 默认对 dct 与 pixel 两种压缩策略各执行一遍完整流水线 (方法循环在最外侧);
# 需要调整策略集合时改配置区的 COMPRESS_MODES 数组。
#
# 目录布局 (均位于 EXP_DIR 下):
#   output/syn_oi/<数据集>/        压缩输出 (cmp + base 原图, 各策略运行时重建)
#   restore/syn_oi/<数据集>/       bench 恢复输出 (恢复 jpg, 供 iqa, 各策略运行时重建)
#   compress_results/<策略>/<数据集>/   压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   restore_results/<策略>/<数据集>.txt bench 恢复时延箱线图统计 summary (不生成 csv)
#   iqa_results/<策略>/<数据集>.txt     iqa 评估输出
#   (策略 = COMPRESS_MODES 数组内容, 默认 dct|pixel)

set -euo pipefail

# 脚本位于 exp_scripts/syn_oi_dct/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/dct"   # 数据集根目录, 其下每个子目录为一个测试输入
COMPRESS_MODES=(dct pixel)            # 依次执行的压缩策略 (方法循环为最外层)
IQA_METHOD=""                         # iqa 方法 psnr|ssim|alex|vgg|squeeze|diff (用户指定)

# 编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应)
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=16    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回)
BUILD_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=16 DELTA_QUANT_DIV=10)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 -q <iqa方法> [-i <数据集根目录>]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须)"
    echo "  -i <目录>     数据集根目录 (默认: \${HOME}/data/syn_oi/dct,"
    echo "                其下每个 sub_dataset 子目录为一个测试输入)"
    echo "  -h            显示帮助"
    echo "说明: 默认对 dct 与 pixel 两种压缩策略各执行一遍完整流水线"
    echo "      (策略集合见脚本配置区 COMPRESS_MODES 数组)"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), compress_results /"
    echo "                restore_results / iqa_results (内按策略分目录) /"
    echo "                output / restore 等均建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "q:i:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        i) INPUT_DIR="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
INPUT_DIR="$(abspath "${INPUT_DIR}")"
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi

# 共享目录: 压缩/恢复输出为中间产物, 各策略运行时重建
COMPRESS_OUT="${EXP_DIR}/output/syn_oi"
RESTORE_OUT="${EXP_DIR}/restore/syn_oi"
# 结果根: 内部按压缩策略 (dct/pixel/...) 再分一级, 不同策略结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"
RESTORE_RESULTS_ROOT="${EXP_DIR}/restore_results"
IQA_RESULTS_ROOT="${EXP_DIR}/iqa_results"

mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
         "${COMPRESS_RESULTS_ROOT}" "${RESTORE_RESULTS_ROOT}" "${IQA_RESULTS_ROOT}"

sub_dataset=(
    "0_reencode-none"
    "0_corner"
    "0_small"
    "0_large"
    "5_reencode-none"
    "5_corner"
    "5_small"
    "5_large"
    "10_reencode-none"
    "10_corner"
    "10_small"
    "10_large"
    "20_reencode-none"
    "20_corner"
    "20_small"
    "20_large"
)

echo "压缩策略: ${COMPRESS_MODES[*]}"
echo "IQA 方法: ${IQA_METHOD}"
echo "数据集根: ${INPUT_DIR}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: compass + 链条长度 8 + 特征数量 16 + 量化系数 10, 并保持 bench_restore 二进制一致 ----
echo ""
echo "[1/4] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=16, DELTA_QUANT_DIV=10)..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_ARGS[@]}"
# 补编 bench_restore: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带删除
# 上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编 bench_restore.o 并链接
"${EXP_SCRIPTS}/build.sh" -t bench_restore CHAIN_MAX_DEPTH=8 NUM_FEATURES=16 DELTA_QUANT_DIV=10

# ---- 外层: 压缩策略循环 (每种策略完整跑一遍 compress -> restore -> iqa) ----
for mode in "${COMPRESS_MODES[@]}"; do
    COMPRESS_RESULTS="${COMPRESS_RESULTS_ROOT}/${mode}"
    RESTORE_RESULTS="${RESTORE_RESULTS_ROOT}/${mode}"
    IQA_RESULTS="${IQA_RESULTS_ROOT}/${mode}"
    mkdir -p "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"

    echo ""
    echo "############################################################"
    echo "#  压缩策略: ${mode}"
    echo "############################################################"

    # ---- 内层: 逐数据集 compress -> restore(bench) -> iqa ----
    for name in "${sub_dataset[@]}"; do
        src="${INPUT_DIR}/${name}"
        if [ ! -d "${src}" ]; then
            echo "警告: 数据集不存在, 跳过: ${src}"
            continue
        fi

        echo ""
        echo "============================================================"
        echo "  [${mode}] 数据集: ${name}"
        echo "============================================================"

        # 压缩 (EXP_STATS_DIR 把压缩实验日志重定向到 compress_results/<策略>/<数据集>/)
        echo "[compress] ${name}"
        mv "${src}" "${INPUT_DIR}/openimages_validation_low"
        EXP_STATS_DIR="${COMPRESS_RESULTS}/${name}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${INPUT_DIR}/openimages_validation_low" -o "${COMPRESS_OUT}/${name}" -m "${mode}"

        # 恢复: bench 法统计时延 (不生成 csv, summary 输出到 restore_results/<策略>/)
        echo "[restore/bench] ${name}"
        "${EXP_SCRIPTS}/run_restore.sh" -B \
            -d "${COMPRESS_OUT}/${name}" \
            -o "${RESTORE_OUT}/${name}" \
            -s "${RESTORE_RESULTS}/${name}.txt"

        # iqa: 恢复输出 vs 原始数据集, 结果落 iqa_results/<策略>/<数据集>.txt
        echo "[iqa] ${name}"
        "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}/${name}" -o "${INPUT_DIR}/openimages_validation_low" -m "${IQA_METHOD}" \
            > "${IQA_RESULTS}/${name}.txt" 2>&1
        echo "  结果: ${IQA_RESULTS}/${name}.txt"

        mv "${INPUT_DIR}/openimages_validation_low/${name}" "${INPUT_DIR}"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
