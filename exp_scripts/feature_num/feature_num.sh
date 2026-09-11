#!/bin/bash
#
# feature_num 压缩实验流水线: 测试每张图特征个数 (NUM_FEATURES) 的影响
#   逐特征数量 (build) x 逐数据集 (compress) —— 只统计压缩, 不做恢复与 iqa
#
# 与 chain_len.sh 的区别:
#   - 变量维度由 CHAIN_MAX_DEPTH 换为 NUM_FEATURES: 编译期宏, 每轮全量重编
#   - 只运行压缩 (无 restore / batch / iqa)
#
# 数据集选取 (参考 realworld/compass.sh):
#   默认对数据集注册表中的全部数据集执行 (见 -d all); 可用 -d 从注册表挑选
#   多个 (逗号分隔), 或用 -i 直接给定任意数据集目录 (逗号分隔多个, 数据集名
#   取目录 basename, 与 -d 互斥)
#
# 产物保留策略 (空间有限):
#   压缩产物 (output) 为中间产物, 不按数据集保留, 全部数据集共用同一份目录,
#   由 run_compress.sh 在每次运行前清空重建; 仅统计结果
#   (compress_results/f<特征数>/<数据集>/) 按特征数/数据集分目录保存
#
# 用法:
#   exp_scripts/feature_num/feature_num.sh [-d <数据集名>[,<数据集名>...]]
#   exp_scripts/feature_num/feature_num.sh -i <数据集目录>[,<数据集目录>...]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为注册表名或 -i 目录 basename):
#   output/feature_num/                  压缩输出 (中间产物, 不按数据集保留, 每次运行前清空重建)
#   compress_results/f<特征数>/<数据集>/ 压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   (特征数 = FEATURE_NUMS 数组内容, 默认 8/16/24/32)

set -euo pipefail

# 脚本位于 exp_scripts/feature_num/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

FEATURE_NUMS=(8 16 24 32)           # 依次测试的每张图特征个数 (编译期宏) 8 12 16 20 24 28 32
COMPRESS_MODE="pixel"                  # 压缩策略 (固定 auto)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(tb seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [tb]="${HOME}/data/imdedup_plus/tb"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=2  差量链最大层数 (链条长度)
#   NUM_FEATURES       每张图提取的特征个数, 每轮由 FEATURE_NUMS 逐个替换
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回)
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 DELTA_QUANT_DIV=10)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]]"
    echo "      $0 -i <数据集目录>[,<数据集目录>...]"
    echo "选项:"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -i <目录>     直接给定任意数据集目录, 逗号分隔可多个 (数据集名取目录"
    echo "                basename, 需互不相同), 与 -d 互斥; 目录内原图与派生图"
    echo "                同在一棵目录树内, 直接作为压缩输入"
    echo "  -h            显示帮助"
    echo "说明: 对 NUM_FEATURES = ${FEATURE_NUMS[*]} 各执行一遍流水线"
    echo "      (特征数集合见脚本配置区 FEATURE_NUMS 数组);"
    echo "      每个特征数下对每个数据集压缩一遍, 只统计压缩, 不做恢复与 iqa"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 统计结果"
    echo "                compress_results 按特征数/数据集分目录, 中间产物"
    echo "                output 不分数据集 (每次运行前清空重建)"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:i:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        i) INPUT_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
if [ -n "${SELECTED_RAW:-}" ] && [ -n "${INPUT_RAW:-}" ]; then
    echo "错误: -d 与 -i 不能同时指定"
    exit 1
fi

# 解析数据集: SELECTED_DATASETS 为数据集名数组, DATASET_PATH_ABS 关联各自绝对路径
SELECTED_DATASETS=()
declare -A DATASET_PATH_ABS=()
if [ -n "${INPUT_RAW:-}" ]; then
    # -i: 逗号分隔的目录列表, 数据集名取目录 basename
    IFS=',' read -r -a INPUT_DIRS <<< "${INPUT_RAW}"
    for ds_dir in "${INPUT_DIRS[@]}"; do
        ds_path="$(abspath "${ds_dir}")"
        if [ ! -d "${ds_path}" ]; then
            echo "错误: 数据集目录不存在: ${ds_path}"
            exit 1
        fi
        ds="$(basename "${ds_path}")"
        if [ -n "${DATASET_PATH_ABS[$ds]:-}" ]; then
            echo "错误: 数据集名重复 '${ds}' (多个 -i 目录的 basename 需互不相同)"
            exit 1
        fi
        SELECTED_DATASETS+=("${ds}")
        DATASET_PATH_ABS[$ds]="${ds_path}"
    done
else
    # -d: 逗号分隔展开为数组, "all" 或空 = 全部注册数据集
    if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
        IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
    else
        SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
    fi
    # 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
    for ds in "${SELECTED_DATASETS[@]}"; do
        if [ -z "${DATASET_PATHS[$ds]:-}" ]; then
            echo "错误: 未知数据集 '${ds}' (可选: ${ALL_DATASET_NAMES[*]} 或 all)"
            exit 1
        fi
        ds_path="$(abspath "${DATASET_PATHS[$ds]}")"
        if [ ! -d "${ds_path}" ]; then
            echo "错误: 数据集目录不存在: ${ds_path} (${ds})"
            exit 1
        fi
        DATASET_PATH_ABS[$ds]="${ds_path}"
    done
fi

# 中间产物目录: 压缩输出不按数据集保留 (空间有限), 全部数据集共用一份,
# 由 run_compress.sh 在每次运行前清空重建 (上一轮产物不留)
COMPRESS_OUT="${EXP_DIR}/output/feature_num"
# 结果根: 内部按特征数 (f8/f16/...) x 数据集分目录, 统计结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"

mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS_ROOT}"

echo "特征数量: ${FEATURE_NUMS[*]}"
echo "压缩策略: ${COMPRESS_MODE}"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 特征数量循环, 内层: 数据集循环 ----
# 每个特征数全量重编一次, 再对该特征数下每个数据集压缩一遍, 统计结果按
# 特征数/数据集分目录, 互不覆盖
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

    # [2/2] 压缩: 逐数据集 (EXP_STATS_DIR 把压缩实验日志重定向到
    # compress_results/f<特征数>/<数据集>/, 统计结果分数据集; 压缩产物为中间
    # 产物, run_compress.sh 会先清空输出目录, 不按数据集保留)
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        echo "[2/2] [compress] ${ds} (${DS_PATH}) (特征数: ${num}, 策略: ${COMPRESS_MODE})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}/${ds}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" \
            -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
