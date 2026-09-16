#!/bin/bash
#
# syn_oi (pixel) 压缩统计流水线:
#   build (compass) -> 逐数据集 (mv 入原图池 -> 以 openimages 为 base 压缩 -> mv 出)
#
# 与 syn_oi_dct.sh 的区别:
#   - 输入目录为 pixel 数据集 (仅统计压缩, 不做恢复与 iqa)
#   - 只运行 pixel 压缩策略
#   - 数据集遍历分两趟: 第一趟正常数据集 (结果归 rot/),
#     第二趟遍历 <数据集>_fixed (结果归 fixed/)
#
# 用法:
#   exp_scripts/syn_oi_pixel/syn_oi_pixel.sh [-i <数据集根目录>]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 目录布局 (均位于 EXP_DIR 下):
#   output/<rot|fixed>/<数据集>/      压缩输出 (中间产物)
#   compress_results/rot/<数据集>/    第一趟 (正常数据集) 压缩实验日志
#   compress_results/fixed/<数据集>/  第二趟 (_fixed 数据集) 压缩实验日志

set -euo pipefail

# 脚本位于 exp_scripts/syn_oi_pixel/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/pixel"  # 数据集根目录 (含原图池 openimages_validation_high)
COMPRESS_MODE="pixel"                  # 压缩策略 (固定 pixel)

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
    echo "用法: $0 [-i <数据集根目录>]"
    echo "选项:"
    echo "  -i <目录>     数据集根目录 (默认: \${HOME}/data/syn_oi/pixel,"
    echo "                其下每个 sub_dataset 子目录为一个测试输入,"
    echo "                并需包含原图池目录 openimages_validation_high)"
    echo "  -h            显示帮助"
    echo "说明: 压缩策略固定为 pixel, 只统计压缩 (不做恢复与 iqa);"
    echo "      数据集遍历两趟 —— 第一趟正常数据集 (结果归 rot/),"
    echo "      第二趟 <数据集>_fixed (结果归 fixed/)"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录)"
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

# 原图池: 作为压缩时的 base; 必须已存在 (否则 mv 会变成改名, 破坏数据集)
POOL_DIR="${INPUT_DIR}/openimages_validation_high"
if [ ! -d "${POOL_DIR}" ]; then
    echo "错误: 原图池目录不存在: ${POOL_DIR}"
    exit 1
fi

sub_dataset=(
    "0_1-32"  
    "0_1-16"  
    "0_1-8"  
    "0_1-4"
    "5_1-32"  
    "5_1-16"  
    "5_1-8"  
    "5_1-4"
    "10_1-32" 
    "10_1-16" 
    "10_1-8" 
    "10_1-4"
    "20_1-32" 
    "20_1-16" 
    "20_1-8" 
    "20_1-4"
)

echo "压缩策略: ${COMPRESS_MODE}"
echo "数据集根: ${INPUT_DIR}"
echo "原图池:   ${POOL_DIR}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: compass + 链条长度 8 + 特征数量 16 + 量化系数 10 ----
echo ""
echo "[1/2] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=16, DELTA_QUANT_DIV=10)..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_ARGS[@]}"

# ---- 单趟遍历: 每个数据集 mv 入原图池 -> 压缩 -> mv 出 ----
# $1 = 趟标签 (results 子目录名);  $2 = 数据集名后缀 ("" 或 "_fixed")
run_pass() {
    local pass="$1"
    local suffix="$2"

    local pass_results="${EXP_DIR}/compress_results/${pass}"
    local pass_output="${EXP_DIR}/output/${pass}"
    mkdir -p "${pass_results}" "${pass_output}"

    echo ""
    echo "############################################################"
    echo "#  生成趟: ${pass} (数据集名后缀: '${suffix}')"
    echo "############################################################"

    for name in "${sub_dataset[@]}"; do
        local ds="${name}${suffix}"
        local src="${INPUT_DIR}/${ds}"

        # 异常退出恢复: 上趟遗留嵌套在原图池里时先移出
        if [ ! -d "${src}" ] && [ -d "${POOL_DIR}/${ds}" ]; then
            mv "${POOL_DIR}/${ds}" "${src}"
        fi
        if [ ! -d "${src}" ]; then
            echo "警告: 数据集不存在, 跳过: ${src}"
            continue
        fi

        echo ""
        echo "============================================================"
        echo "  [${pass}] 数据集: ${ds}"
        echo "============================================================"

        # mv 入原图池 -> 以 openimages 作为 base 压缩 -> mv 出
        echo "[compress] ${ds}"
        mv "${src}" "${POOL_DIR}/${ds}"
        EXP_STATS_DIR="${pass_results}/${ds}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${POOL_DIR}" -o "${pass_output}/${ds}" -m "${COMPRESS_MODE}"
        mv "${POOL_DIR}/${ds}" "${src}"
    done
}

run_pass "rot" ""
run_pass "fixed" "_fixed"

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
