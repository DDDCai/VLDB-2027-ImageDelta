#!/bin/bash
#
# jxl 真实数据集综合表现实验流水线 (无损方法, 无变量, 无需 iqa):
#   逐真实数据集 (compress -> restore (bench 时延统计)), 每数据集各跑一遍
#
# 与 compass.sh 的区别:
#   - 方法为 JPEG XL (无损重压缩, 独立子项目 recompress/), 无变量, 整个实验
#     只编译一次, 每个数据集执行一遍完整流水线
#   - 压缩 effort 固定 (JXL_EFFORT, 默认 7 = libjxl 默认), 见配置区
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+jxl.txt, 压缩完成后拷贝最新一份
#   - bench 恢复用 bench_restore_recompress -m jxl_restore (无链深度,
#     不需要 -q, 质量等级仅 cheng/mlic 使用)
#
# 用法:
#   exp_scripts/realworld/jxl.sh [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (.jxl, 每轮运行时重建)
#   <数据集>/restore/                 bench 恢复输出 (无损恢复 = 原图, 每轮重建)
#   <数据集>/jxl/compress_results/    压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/jxl/restore_results/summary.txt  bench 恢复时延箱线图统计 summary (不生成 csv)
#   (results 统计结果之上套一层方法目录 jxl/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖)

set -euo pipefail

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

JXL_EFFORT=7                          # jxl 压缩 effort (1-9, 越大压缩率越高越慢, 默认 7)

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_recompress"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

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

# 静默 make: 成功无输出, 失败回显错误尾部后退出
make_quiet() {
    local log
    log="$(mktemp)"
    if ! make "$@" > "${log}" 2>&1; then
        echo "编译失败: make $*" >&2
        tail -30 "${log}" >&2
        rm -f "${log}"
        exit 1
    fi
    rm -f "${log}"
}

# 拷贝本次运行新写入的 exp_results 统计文件到结果目录
#   $1 文件名 glob (如 '*+jxl.txt')  $2 目标目录  $3 运行前创建的 marker 文件
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" newest
    if [ ! -d "${EXP_RESULTS_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_RESULTS_DIR})"
        return 0
    fi
    newest="$(find "${EXP_RESULTS_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort | tail -1)"
    if [ -n "${newest}" ]; then
        cp "${newest}" "${dest_dir}/"
    else
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern})"
    fi
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG XL (无损, effort=${JXL_EFFORT}, 无变量), 编译一次后"
    echo "      对每个数据集执行 compress -> restore (bench);"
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

echo "方法:     JPEG XL (effort=${JXL_EFFORT}, 无损, 无变量)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: recompress + bench_restore_recompress, 无变量, 整个实验只编译一次 ----
echo ""
echo "[build] 编译 (recompress + bench_restore_recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_recompress

# ---- 数据集循环 (compress -> restore -> iqa, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 输出 (compress/restore) 落 <数据集>/ 下;
    # results 统计结果之上套方法目录 jxl/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    RESTORE_OUT="${DS_DIR}/restore"
    COMPRESS_RESULTS="${DS_DIR}/jxl/compress_results"
    RESTORE_RESULTS="${DS_DIR}/jxl/restore_results"
    mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
             "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}"

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/2] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+jxl.txt,
    # 压缩后拷贝最新一份到 <数据集>/jxl/compress_results/)
    echo "[compress] ${ds} (effort: ${JXL_EFFORT})"
    rm -rf "${COMPRESS_OUT}"
    mkdir -p "${COMPRESS_OUT}"
    stats_marker="$(mktemp)"
    if ! "${RC_BIN}" -m jxl -q "${JXL_EFFORT}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
            > "${COMPRESS_OUT}/run.log" 2>&1; then
        echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/run.log" >&2
        tail -20 "${COMPRESS_OUT}/run.log" >&2
        rm -f "${stats_marker}"
        exit 1
    fi
    copy_newest_stats '*+jxl.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
    rm -f "${stats_marker}"

    # [2/2] 恢复: bench 法统计时延 (jxl_restore 无需 -q; 无损恢复, 无需 iqa;
    # 不生成 csv, summary 输出到 <数据集>/jxl/restore_results/summary.txt)
    echo "[restore/bench] ${ds}"
    rm -rf "${RESTORE_OUT}"
    mkdir -p "${RESTORE_OUT}"
    "${BENCH_BIN}" -m jxl_restore \
        -d "${COMPRESS_OUT}" \
        -o "${RESTORE_OUT}" \
        -s "${RESTORE_RESULTS}/summary.txt"
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jxl/"
echo "  (compress/ restore/ jxl/{compress_results,restore_results})"
echo "============================================================"
