#!/bin/bash
#
# imdedup 真实数据集综合表现实验流水线 (无损方法, 无变量, 无需 iqa):
#   逐真实数据集 (compress -> restore (bench 时延统计)), 每数据集各跑一遍
#
# 与 compass.sh 的区别:
#   - 方法为 IMDedup (主项目 METHOD=3: DCT块去重 + zstd), 无损方法, 无变量,
#     整个实验只编译一次, 每个数据集执行一遍完整流水线
#   - 压缩策略用二进制默认 (auto), 压缩统计经 EXP_STATS_DIR 重定向
#
# 用法:
#   exp_scripts/realworld/imdedup.sh [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (cmp, 每轮运行时重建)
#   <数据集>/restore/                 bench 恢复输出 (无损恢复 = 原图, 每轮重建)
#   <数据集>/imdedup/compress_results/    压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   <数据集>/imdedup/restore_results/summary.txt  bench 恢复时延箱线图统计 summary (不生成 csv)
#   (results 统计结果之上套一层方法目录 imdedup/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖)

set -euo pipefail

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=3           IMDedup (DCT块去重 + zstd), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=2  差量链最大层数 (链条长度)
#   NUM_FEATURES=16    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量量化系数 (imdedup 路径不使用, 仅为参数一致)
BUILD_ARGS=(METHOD=3 CHAIN_MAX_DEPTH=2 NUM_FEATURES=16 DELTA_QUANT_DIV=10)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(tb seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [tb]="${HOME}/data/imdedup_plus/tb"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# ==================== 函数定义 ====================

# 转绝对路径 (相对路径在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 IMDedup (METHOD=3, 无损, 无变量), 编译一次后对每个"
    echo "      数据集执行 compress -> restore (bench);"
    echo "      恢复无损 (与原图一致), 无需 iqa;"
    echo "      每个数据集的结果输出到 EXP_DIR 下该数据集专门的目录"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -d: 逗号分隔展开为数组, 空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
fi

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
declare -A DATASET_PATH_ABS=()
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

mkdir -p "${EXP_DIR}"

echo "方法:     IMDedup (METHOD=3, 无损, 无变量)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: 主项目 METHOD=3 全量重编 + bench_restore (与 image_dedup 同参) ----
echo ""
echo "[build] 编译 (METHOD=3 IMDedup, CHAIN_MAX_DEPTH=2, NUM_FEATURES=16, DELTA_QUANT_DIV=10)..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_ARGS[@]}"
# 补编 bench_restore: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带删除
# 上面刚编好的 image_dedup); bench_restore.c 不含 METHOD 分支 (方法经运行时
# 注册表分发), 对象已按 METHOD=3 编译, 此处仅编 bench_restore.o 并链接
"${EXP_SCRIPTS}/build.sh" -t bench_restore CHAIN_MAX_DEPTH=2 NUM_FEATURES=16 DELTA_QUANT_DIV=10

# ---- 数据集循环 (compress -> restore -> iqa, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 输出 (compress/restore) 落 <数据集>/ 下;
    # results 统计结果之上套方法目录 imdedup/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    RESTORE_OUT="${DS_DIR}/restore"
    COMPRESS_RESULTS="${DS_DIR}/imdedup/compress_results"
    RESTORE_RESULTS="${DS_DIR}/imdedup/restore_results"
    mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
             "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}"

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/2] 压缩: 输入即数据集本身, 策略用二进制默认 auto (EXP_STATS_DIR 把
    # 压缩实验日志重定向到 <数据集>/imdedup/compress_results/)
    echo "[compress] ${ds}"
    EXP_STATS_DIR="${COMPRESS_RESULTS}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}"

    # [2/2] 恢复: bench 法统计时延 (无损恢复, 无需 iqa; 不生成 csv,
    # summary 输出到 <数据集>/imdedup/restore_results/summary.txt)
    echo "[restore/bench] ${ds}"
    "${EXP_SCRIPTS}/run_restore.sh" -B \
        -d "${COMPRESS_OUT}" \
        -o "${RESTORE_OUT}" \
        -s "${RESTORE_RESULTS}/summary.txt"
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/imdedup/"
echo "  (compress/ restore/ imdedup/{compress_results,restore_results})"
echo "============================================================"
