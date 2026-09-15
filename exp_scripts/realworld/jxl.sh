#!/bin/bash
#
# jxl 真实数据集综合表现实验流水线 (无损方法, 无变量):
#   逐真实数据集 (compress -> restore (bench 时延统计) -> iqa), 每数据集各跑一遍
#
# 与 compass.sh 的区别:
#   - 方法为 JPEG XL (无损重压缩, 独立子项目 recompress/), 无变量, 整个实验
#     只编译一次, 每个数据集执行一遍完整流水线
#   - 压缩 effort 固定 (JXL_EFFORT, 默认 7 = libjxl 默认), 见配置区
#   - iqa 经 -q 指定方法 (与 compass.sh 一致), 恢复输出与原始数据集比对
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+jxl.txt, 压缩完成后拷贝最新一份
#   - bench 恢复用 bench_restore_recompress -m jxl_restore (无链深度,
#     不需要 -q, 质量等级仅 cheng/mlic 使用)
#
# 用法:
#   exp_scripts/realworld/jxl.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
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
#   <数据集>/restore/                 bench 恢复输出 (无损恢复 = 原图, 供 iqa, 每轮重建)
#   <数据集>/jxl/compress_results/    压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/jxl/restore_results/summary.txt  bench 恢复时延箱线图统计 summary (不生成 csv)
#   <数据集>/jxl/iqa_results/<方法>/summary.txt  iqa 评估输出 (每个指定方法各一份)
#   (results 统计结果之上套一层方法目录 jxl/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的结果文件
trap 'rc=$?; echo ""; echo "[错误] jxl.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 iqa 等输出被重定向的步骤, 错误详情见对应 <数据集>/jxl/iqa_results 下的结果文件" >&2' ERR

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

JXL_EFFORT=7                          # jxl 压缩 effort (1-9, 越大压缩率越高越慢, 默认 7)

IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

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

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# iqa.sh 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计 (两节箱线图数据相同)
declare -A DATASET_TOTAL_IMGS=(
    [tb]=317812
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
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
    echo "用法: $0 -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须),"
    echo "                逗号分隔可提供两个, 每个方法各跑一次 iqa"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG XL (无损, effort=${JXL_EFFORT}, 无变量), 编译一次后"
    echo "      对每个数据集执行 compress -> restore (bench) -> iqa;"
    echo "      每个数据集的结果输出到 EXP_DIR 下该数据集专门的目录"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "q:d:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi

# 解析 -q: 逗号分隔展开为数组 (可 1-2 个, 每个方法各跑一次 iqa)
IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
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
echo "IQA 方法: ${IQA_METHODS[*]}"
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
    IQA_RESULTS="${DS_DIR}/jxl/iqa_results"
    mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
             "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
    for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/3] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+jxl.txt,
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

    # [2/3] 恢复: bench 法统计时延 (jxl_restore 无需 -q; 恢复 jpg 供 iqa;
    # 不生成 csv, summary 输出到 <数据集>/jxl/restore_results/summary.txt)
    echo "[restore/bench] ${ds}"
    rm -rf "${RESTORE_OUT}"
    mkdir -p "${RESTORE_OUT}"
    "${BENCH_BIN}" -m jxl_restore \
        -d "${COMPRESS_OUT}" \
        -o "${RESTORE_OUT}" \
        -s "${RESTORE_RESULTS}/summary.txt"

    # [3/3] iqa: 恢复输出 vs 原始数据集, 每个指定方法各跑一次,
    # 结果落 <数据集>/jxl/iqa_results/<方法>/summary.txt
    # -b 传数据集总图片数, iqa.sh 据此算 base 图数 (总图片数 - 恢复图片数);
    # 未登记总图片数的数据集不传 (iqa 默认不含 base 统计)
    iqa_b=()
    if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
        iqa_b=(-b "${DATASET_TOTAL_IMGS[$ds]}")
    fi
    for im in "${IQA_METHODS[@]}"; do
        echo "[iqa/${im}] ${ds}"
        "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${im}" \
            ${iqa_b[@]+"${iqa_b[@]}"} > "${IQA_RESULTS}/${im}/summary.txt" 2>&1
        echo "  结果: ${IQA_RESULTS}/${im}/summary.txt"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jxl/"
echo "  (compress/ restore/ jxl/{compress_results,restore_results,iqa_results})"
echo "============================================================"
