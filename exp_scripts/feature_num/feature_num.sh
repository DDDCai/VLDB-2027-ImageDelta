#!/bin/bash
#
# feature_num 压缩实验流水线: 测试每张图特征个数 (NUM_FEATURES) 的影响
#   逐特征数量 (build -> compress) —— 只统计压缩, 不做恢复与 iqa
#
# 与 chain_len.sh 的区别:
#   - 变量维度由 CHAIN_MAX_DEPTH 换为 NUM_FEATURES: 编译期宏, 每轮全量重编
#   - 只运行压缩 (无 restore / batch / iqa)
#
# 用法:
#   exp_scripts/feature_num/feature_num.sh [-i <数据集目录>]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 目录布局 (均位于 EXP_DIR 下):
#   output/feature_num/<数据集>/         压缩输出 (中间产物, 每轮运行时重建)
#   compress_results/f<特征数>/<数据集>/ 压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   (特征数 = FEATURE_NUMS 数组内容, 默认 4/8/16/24/32; 数据集 = 输入目录 basename)

set -euo pipefail

# 脚本位于 exp_scripts/feature_num/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/mix"   # 自恰的完整数据集 (原图 + 派生图同在一棵目录树)
FEATURE_NUMS=(20 20)           # 依次测试的每张图特征个数 (编译期宏) 8 12 16 20 24 28 32
COMPRESS_MODE="auto"                  # 压缩策略 (固定 auto)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=2  差量链最大层数 (链条长度)
#   NUM_FEATURES       每张图提取的特征个数, 每轮由 FEATURE_NUMS 逐个替换
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回)
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=2 DELTA_QUANT_DIV=10)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-i <数据集目录>]"
    echo "选项:"
    echo "  -i <目录>     自恰的完整数据集目录 (默认: \${HOME}/data/syn_oi/mix,"
    echo "                原图与派生图同在一棵目录树内, 直接作为压缩输入)"
    echo "  -h            显示帮助"
    echo "说明: 对 NUM_FEATURES = 4/8/16/24/32 各执行一遍压缩"
    echo "      (特征数集合见脚本配置区 FEATURE_NUMS 数组, 压缩策略固定 auto);"
    echo "      只统计压缩, 不做恢复与 iqa"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), compress_results"
    echo "                (内按特征数分目录) 与 output 均建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "i:h" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
INPUT_DIR="$(abspath "${INPUT_DIR}")"
if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 数据集目录不存在: ${INPUT_DIR}"
    exit 1
fi

# 数据集名 (输出目录层级用): 取输入目录 basename
DS_NAME="$(basename "${INPUT_DIR}")"

# 共享目录: 压缩输出为中间产物, 每轮 (每特征数) 运行时重建
COMPRESS_OUT="${EXP_DIR}/output/feature_num"
# 结果根: 内部按特征数 (f4/f8/...) 再分一级, 不同特征数结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"

mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS_ROOT}"

echo "特征数量: ${FEATURE_NUMS[*]}"
echo "压缩策略: ${COMPRESS_MODE}"
echo "数据集:   ${INPUT_DIR} (名: ${DS_NAME})"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 特征数量循环 (每个特征数全量重编后压缩一遍) ----
for num in "${FEATURE_NUMS[@]}"; do
    COMPRESS_RESULTS="${COMPRESS_RESULTS_ROOT}/f${num}"
    mkdir -p "${COMPRESS_RESULTS}"

    echo ""
    echo "############################################################"
    echo "#  特征数量: NUM_FEATURES=${num}"
    echo "############################################################"

    # [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
    # 换特征数必须全量重编才能生效)
    echo "[1/2] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=2, NUM_FEATURES=${num}, DELTA_QUANT_DIV=10)..."
    "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" NUM_FEATURES="${num}"

    # [2/2] 压缩: 输入即自恰数据集本身 (EXP_STATS_DIR 把压缩实验日志重定向到
    # compress_results/f<特征数>/<数据集>/)
    echo "[2/2] [compress] ${DS_NAME} (策略: ${COMPRESS_MODE})"
    EXP_STATS_DIR="${COMPRESS_RESULTS}/${DS_NAME}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${INPUT_DIR}" \
        -o "${COMPRESS_OUT}/${DS_NAME}" -m "${COMPRESS_MODE}"
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
