#!/bin/bash
#
# imdedup 真实数据集综合表现实验流水线 (无损方法, 无变量):
#   逐真实数据集 (compress -> restore (bench 时延统计) -> iqa), 每数据集各跑一遍
#
# 与 compass.sh 的区别:
#   - 方法为 IMDedup (主项目 METHOD=3: DCT块去重 + zstd), 无损方法, 无变量,
#     整个实验只编译一次, 每个数据集执行一遍完整流水线
#   - 压缩策略用二进制默认 (auto), 压缩统计经 EXP_STATS_DIR 重定向
#   - iqa 经 -q 指定方法 (与 compass.sh 一致), 恢复输出与原始数据集比对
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
#   <数据集>/restore/                 bench 恢复输出 (无损恢复 = 原图, 供 iqa, 每轮重建)
#   <数据集>/imdedup/compress_results/    压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   <数据集>/imdedup/restore_results/summary.txt  bench 恢复时延箱线图统计 summary (不生成 csv)
#   <数据集>/imdedup/iqa_results/<方法>/summary.txt  iqa 评估输出 (每个指定方法各一份)
#   (results 统计结果之上套一层方法目录 imdedup/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的结果文件
trap 'rc=$?; echo ""; echo "[错误] imdedup.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 iqa 等输出被重定向的步骤, 错误详情见对应 <数据集>/imdedup/iqa_results 下的结果文件" >&2' ERR

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=3           IMDedup (DCT块去重 + zstd), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=2  差量链最大层数 (链条长度)
#   NUM_FEATURES=16    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量量化系数 (imdedup 路径不使用, 仅为参数一致)
BUILD_ARGS=(METHOD=3 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)

IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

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
    echo "说明: 方法固定 IMDedup (METHOD=3, 无损, 无变量), 编译一次后对每个"
    echo "      数据集执行 compress -> restore (bench) -> iqa;"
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

echo "方法:     IMDedup (METHOD=3, 无损, 无变量)"
echo "IQA 方法: ${IQA_METHODS[*]}"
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
    IQA_RESULTS="${DS_DIR}/imdedup/iqa_results"
    mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
             "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
    for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/3] 压缩: 输入即数据集本身, 策略用二进制默认 auto (EXP_STATS_DIR 把
    # 压缩实验日志重定向到 <数据集>/imdedup/compress_results/)
    echo "[compress] ${ds}"
    EXP_STATS_DIR="${COMPRESS_RESULTS}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}"

    # [2/3] 恢复: bench 法统计时延 (恢复 jpg 供 iqa; 不生成 csv,
    # summary 输出到 <数据集>/imdedup/restore_results/summary.txt)
    echo "[restore/bench] ${ds}"
    "${EXP_SCRIPTS}/run_restore.sh" -B \
        -d "${COMPRESS_OUT}" \
        -o "${RESTORE_OUT}" \
        -s "${RESTORE_RESULTS}/summary.txt"

    # [3/3] iqa: 恢复输出 vs 原始数据集, 每个指定方法各跑一次,
    # 结果落 <数据集>/imdedup/iqa_results/<方法>/summary.txt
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
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/imdedup/"
echo "  (compress/ restore/ imdedup/{compress_results,restore_results,iqa_results})"
echo "============================================================"
