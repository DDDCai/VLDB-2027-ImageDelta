#!/bin/bash
#
# tie_break 实验: Compass 特征窗口因 tie-breaking 被丢弃的比例
#
# 对每个数据集逐张 JPEG 解码 Y 平面, 复用特征提取同一套 Compass 判定
# (src/feature/feature_window.c 的 bits / 4 角 popcount / 起点方向选择),
# 统计:
#   - start_tie: 四个 4×4 角块 popcount 最大值不唯一 → 放弃窗口
#   - dir_tie:   起点相邻水平/垂直两角 popcount 相等 → 放弃窗口
#   - kept:      起点与方向均唯一, 正常拼装 hash
# 不跑压缩/恢复, 不改变特征提取与压缩流程; 只产出窗口级统计。
#
# 目录布局 (均位于 EXP_DIR 下, 参考 abs_delta):
#   <数据集>/compass/tie_break_results/
#     summary.txt      窗口总数 / kept / start_tie / dir_tie / 百分比、
#                      逐图窗口数与丢弃率分布、耗时 (key=value)
#     per_image.csv    逐图明细: rel,status,width,height,windows,kept,
#                      start_tie,dir_tie,discard_rate_pct
#   summary_all_datasets.txt / summary_all_datasets.csv
#                      所有已跑数据集的横向汇总 (脚本结束时生成)
#
# 用法:
#   exp_scripts/tie_break/tie_break.sh [-d <数据集>[,<数据集>...]] \
#                                      [-j <线程数>] [-n <每数据集最多图片数>]
#   数据集 (默认: mix,seed-data-edit,imagepulsev2; all = 全部):
#     mix / seed-data-edit / imagepulsev2 / tiny-imagepulsev2
#   -n 用于冒烟或抽样 (默认全部图片)
#   环境变量 EXP_DIR 指定结果根目录 (默认: 当前工作目录)
#
# 例:
#   cd exp_scripts/tie_break && ./tie_break.sh -d tiny-imagepulsev2
#   cd exp_scripts/tie_break && ./tie_break.sh

set -euo pipefail

trap 'rc=$?; echo ""; echo "[错误] tie_break.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2' ERR

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 tiny-imagepulsev2)
DEFAULT_DATASETS=(mix seed-data-edit imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tiny-imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
)

THREADS="$(nproc 2>/dev/null || echo 16)"
LIMIT=0

# ==================== 函数定义 ====================

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]] [-j <线程数>] [-n <最多图片数>]"
    echo "选项:"
    echo "  -d <名称>  数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "             all = 全部"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "               ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -j <N>     工作线程数 (默认: nproc = ${THREADS})"
    echo "  -n <N>     每个数据集只处理排序后的前 N 张 (冒烟/抽样, 默认 0 = 全部)"
    echo "  -h         显示帮助"
    echo "环境变量:"
    echo "  EXP_DIR    结果根目录 (默认: 当前工作目录)"
    exit 0
}

# ==================== 主逻辑 ====================

SELECTED_RAW=""
while getopts "d:j:n:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        j) THREADS="$OPTARG" ;;
        n) LIMIT="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

if [ "$THREADS" -lt 1 ] 2>/dev/null; then
    echo "错误: -j 需要正整数: ${THREADS}"
    exit 1
fi
if [ "$LIMIT" -lt 0 ] 2>/dev/null; then
    echo "错误: -n 需要非负整数: ${LIMIT}"
    exit 1
fi

EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -d 选择数据集
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
elif [ "${SELECTED_RAW:-}" = "all" ]; then
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
else
    SELECTED_DATASETS=("${DEFAULT_DATASETS[@]}")
fi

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

echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "线程数:   ${THREADS}"
echo "图片上限: $( [ "${LIMIT}" -gt 0 ] && echo "${LIMIT} 张/数据集 (抽样)" || echo '全部' )"
echo "结果根:   ${EXP_DIR}"

# [1/3] 编译 bench_tie_break (复用主程序对象, 仅替换 main; 按当前 config.mk)
echo "[1/3] 编译 bench_tie_break..."
"${EXP_SCRIPTS}/build.sh" -t bench_tie_break
if [ ! -x "${PROJECT_ROOT}/bin/bench_tie_break" ]; then
    echo "错误: bench_tie_break 编译产物缺失: ${PROJECT_ROOT}/bin/bench_tie_break"
    exit 1
fi

# [2/3] 逐数据集统计
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    RESULTS="${EXP_DIR}/${ds}/compass/tie_break_results"
    mkdir -p "${RESULTS}"
    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"
    tb_args=(-d "${DS_PATH}" -s "${RESULTS}/summary.txt" \
             -c "${RESULTS}/per_image.csv" -j "${THREADS}")
    if [ "${LIMIT}" -gt 0 ]; then
        tb_args+=(-n "${LIMIT}")
    fi
    (cd "${PROJECT_ROOT}" && ./bin/bench_tie_break "${tb_args[@]}")
    echo "  结果: ${RESULTS}/summary.txt, per_image.csv"
done

# [3/3] 横向汇总
echo ""
echo "[3/3] 汇总各数据集结果..."
python3 "${SCRIPT_DIR}/summarize_tie_break.py" \
    --root "${EXP_DIR}" --datasets "${SELECTED_DATASETS[@]}"

echo ""
echo "============================================================"
echo "  tie_break 实验完成! 结果位于 ${EXP_DIR}"
echo "    <数据集>/compass/tie_break_results/{summary.txt,per_image.csv}"
echo "    ${EXP_DIR}/summary_all_datasets.{txt,csv}"
echo "============================================================"
