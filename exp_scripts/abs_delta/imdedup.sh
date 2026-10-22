#!/bin/bash
#
# imdedup 真实数据集综合表现实验流水线 (无损方法, 无变量):
#   逐真实数据集 (compress -> restore (bench 时延统计)), 每数据集各跑一遍
#
# 恢复统一口径 "解码出像素" (与 abs_delta/jxl.sh、jxl_base.sh 一致):
#   - imdedup 的 cmp 恢复产物是 DCT: bench_restore 在 IDCT 解码出像素后
#     即结束, 并**不重编码 JPEG、不落盘** (imdedup 为无损方法, 无需 iqa)
#   - 未产生 cmp、保留为原 JPEG 的 base 图 (压缩端反压缩放弃) 也必须
#     解码成像素: 传 -i 原图数据集目录后, bench 按 -b 张数 (compress.log
#     解析) 对 -i 原图目录做输出差集定位 (imdedup 不写 base_images.txt),
#     逐张 JPEG 解码出像素、实测时延, 计入 [含 base] 与 [仅 base]
#     (不再按 0ms 计)
#
# 与 compass.sh 的区别:
#   - 方法为 IMDedup (主项目 METHOD=3: DCT块去重 + zstd), 无损方法, 无变量,
#     整个实验只编译一次, 每个数据集执行一遍完整流水线
#   - 压缩策略用二进制默认 (auto), 压缩统计经 EXP_STATS_DIR 重定向
#   - 无损方法不跑 iqa, 恢复只统计时延 (bench 不落盘恢复 jpg)
#
# 用法:
#   exp_scripts/abs_delta/imdedup.sh [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (cmp, 每轮运行时重建)
#   <数据集>/imdedup/compress_results/    压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   <数据集>/imdedup/restore_results/summary.txt  bench 恢复时延箱线图统计 summary
#                                     (含 base / 不含 base / 仅 base 三段; cmp 为
#                                     DCT 恢复后立即 IDCT 到像素, base 为原 JPEG
#                                     解码到像素; 不重编码/不落盘; 不生成 csv)
#   (results 统计结果之上套一层方法目录 imdedup/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出)
trap 'rc=$?; echo ""; echo "[错误] imdedup.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=3           IMDedup (DCT块去重 + zstd), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量量化系数 (imdedup 路径不使用, 仅为参数一致)
BUILD_ARGS=(METHOD=3 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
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
    echo "      数据集执行 compress -> restore (bench 时延); 恢复统一口径 ="
    echo "      解码出像素 (cmp 恢复出 DCT 后立即 IDCT 即结束, 不重编码/不落盘;"
    echo "      保留为原 JPEG 的 base 图也从原图解码出像素并计时; 时延含 base /"
    echo "      不含 base / 仅 base 三段); 无损方法不跑 iqa"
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

echo "方法:     IMDedup (METHOD=3, 无损, 无变量; 恢复止于像素, 不跑 iqa)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: 主项目 METHOD=3 全量重编 + bench_restore (与 image_dedup 同参) ----
echo ""
echo "[build] 编译 (METHOD=3 IMDedup, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=10)..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_ARGS[@]}"
# 补编 bench_restore: 传同一组参数并用 -n 关闭自动 clean, 避免 build.sh 因
# METHOD= 触发 clean 删掉刚编好的 image_dedup; 参数与首轮一致时编译戳不变,
# 只编 bench_restore.o 并链接
"${EXP_SCRIPTS}/build.sh" -n -t bench_restore "${BUILD_ARGS[@]}"

# ---- 数据集循环 (compress -> restore, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 压缩输出落 <数据集>/compress; 恢复不落盘 (止于像素);
    # results 统计结果之上套方法目录 imdedup/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    COMPRESS_RESULTS="${DS_DIR}/imdedup/compress_results"
    RESTORE_RESULTS="${DS_DIR}/imdedup/restore_results"
    mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}"

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/2] 压缩: 输入即数据集本身, 策略用二进制默认 auto (EXP_STATS_DIR 把
    # 压缩实验日志重定向到 <数据集>/imdedup/compress_results/)
    echo "[compress] ${ds}"
    EXP_STATS_DIR="${COMPRESS_RESULTS}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}"

    # [2/2] 恢复: bench 法统计时延 (不落盘、不跑 iqa; 不生成 csv,
    # summary 输出到 <数据集>/imdedup/restore_results/summary.txt)
    # 统一口径 "解码出像素": bench_restore 在 DCT 恢复后立即 IDCT 到像素,
    # 得到像素即结束 (不重编码 JPEG、不落盘); -i 传原图目录以定位保留原图
    # base, 逐张 JPEG 解码出像素并计时; -b auto 从 compress.log 解析 base 张数
    echo "[restore/bench] ${ds}"
    "${EXP_SCRIPTS}/run_restore.sh" -B \
        -d "${COMPRESS_OUT}" \
        -i "${DS_PATH}" \
        -b auto \
        -s "${RESTORE_RESULTS}/summary.txt"
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/imdedup/"
echo "  (compress/ imdedup/{compress_results,restore_results})"
echo "============================================================"
