#!/bin/bash
#
# compress_mode 完整实验流水线:
#   build (compass) -> 逐压缩策略 x 逐数据集 (compress -> restore (bench 时延统计) -> iqa)
#
# 与 syn_oi_dct.sh 的区别:
#   - 输入为自恰的完整数据集 (原图 + 派生图同在一棵目录树内),
#     直接作为压缩输入与 iqa 原图参照, 无需 mv 组合
#   - 压缩策略为 dct / pixel / auto 三种
#
# 数据集选取 (参考 realworld/compass.sh):
#   默认对数据集注册表中的全部数据集执行 (见 -d all); 可用 -d 从注册表挑选
#   多个 (逗号分隔), 或用 -i 直接给定任意数据集目录 (逗号分隔多个, 数据集名
#   取目录 basename, 与 -d 互斥); 每个数据集各自完整跑一遍流水线
#
# 产物保留策略 (空间有限):
#   压缩/恢复产物 (output / restore) 为中间产物, 不按数据集保留, 全部数据集
#   共用同一份目录, 由 helper 脚本在每次运行前清空重建 (上一轮的产物不留);
#   仅统计结果 (compress_results / restore_results / iqa_results) 按策略/数据集
#   分目录保存, 互不覆盖
#
# 用法:
#   exp_scripts/compress_mode/compress_mode.sh -q <iqa方法> [-d <数据集名>[,<数据集名>...]]
#   exp_scripts/compress_mode/compress_mode.sh -q <iqa方法> -i <数据集目录>[,<数据集目录>...]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为注册表名或 -i 目录 basename):
#   output/compress_mode/                 压缩输出 (cmp + base 原图, 中间产物,
#                                         不按数据集保留, 每次运行前清空重建)
#   restore/compress_mode/                bench 恢复输出 (恢复 jpg, 供 iqa,
#                                         中间产物, 不按数据集保留, 每次运行前清空重建)
#   compress_results/<策略>/<数据集>/     压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   restore_results/<策略>/<数据集>.txt   bench 恢复时延箱线图统计 summary (不生成 csv)
#   iqa_results/<策略>/<数据集>.txt       iqa 评估输出
#   (策略 = COMPRESS_MODES 数组内容, 默认 dct|pixel|auto)

set -euo pipefail

# 脚本位于 exp_scripts/compress_mode/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

COMPRESS_MODES=(dct pixel auto)       # 依次执行的压缩策略 (方法循环为最外层)
IQA_METHOD=""                         # iqa 方法 psnr|ssim|alex|vgg|squeeze|diff (用户指定)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(tb seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [tb]="${HOME}/data/imdedup_plus/tb"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# 编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应)
#   CHAIN_MAX_DEPTH=2  差量链最大层数 (链条长度)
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
    echo "用法: $0 -q <iqa方法> [-d <数据集名>[,<数据集名>...]]"
    echo "      $0 -q <iqa方法> -i <数据集目录>[,<数据集目录>...]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须)"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -i <目录>     直接给定任意数据集目录, 逗号分隔可多个 (数据集名取目录"
    echo "                basename, 需互不相同), 与 -d 互斥; 目录内原图与派生图"
    echo "                同在一棵目录树内, 直接作为压缩输入与 iqa 原图参照"
    echo "  -h            显示帮助"
    echo "说明: 对 dct / pixel / auto 三种压缩策略 x 每个数据集各执行一遍完整"
    echo "      流水线 (策略集合见脚本配置区 COMPRESS_MODES 数组)"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录); 统计结果"
    echo "                compress_results / restore_results / iqa_results 按"
    echo "                策略/数据集分目录, 中间产物 output / restore 不分"
    echo "                数据集 (每次运行前清空重建)"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "q:d:i:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        i) INPUT_RAW="$OPTARG" ;;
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

# 中间产物目录: 压缩/恢复输出不按数据集保留 (空间有限), 全部数据集共用一份,
# 由 run_compress.sh / run_restore.sh 在每次运行前清空重建 (上一轮产物不留)
COMPRESS_OUT="${EXP_DIR}/output/compress_mode"
RESTORE_OUT="${EXP_DIR}/restore/compress_mode"
# 结果根: 内部按压缩策略 x 数据集分目录/分文件, 统计结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"
RESTORE_RESULTS_ROOT="${EXP_DIR}/restore_results"
IQA_RESULTS_ROOT="${EXP_DIR}/iqa_results"

mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
         "${COMPRESS_RESULTS_ROOT}" "${RESTORE_RESULTS_ROOT}" "${IQA_RESULTS_ROOT}"

echo "压缩策略: ${COMPRESS_MODES[*]}"
echo "IQA 方法: ${IQA_METHOD}"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: compass + 链条长度 2 + 特征数量 16 + 量化系数 10, 并保持 bench_restore 二进制一致 ----
echo ""
echo "[1/4] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=2, NUM_FEATURES=16, DELTA_QUANT_DIV=10)..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_ARGS[@]}"
# 补编 bench_restore: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带删除
# 上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编 bench_restore.o 并链接
"${EXP_SCRIPTS}/build.sh" -t bench_restore CHAIN_MAX_DEPTH=2 NUM_FEATURES=16 DELTA_QUANT_DIV=10

# ---- 外层: 压缩策略循环, 内层: 数据集循环 ----
# 每种策略下对每个数据集完整跑一遍 compress -> restore -> iqa, 结果按数据集
# 分目录/分文件, 互不覆盖
for mode in "${COMPRESS_MODES[@]}"; do
    COMPRESS_RESULTS="${COMPRESS_RESULTS_ROOT}/${mode}"
    RESTORE_RESULTS="${RESTORE_RESULTS_ROOT}/${mode}"
    IQA_RESULTS="${IQA_RESULTS_ROOT}/${mode}"
    mkdir -p "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"

    echo ""
    echo "############################################################"
    echo "#  压缩策略: ${mode}"
    echo "############################################################"

    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # 压缩: 输入即自恰数据集本身 (EXP_STATS_DIR 把压缩实验日志重定向到
        # compress_results/<策略>/<数据集>/, 统计结果分数据集; 压缩产物为中间
        # 产物, run_compress.sh 会先清空输出目录, 不按数据集保留)
        echo "[compress] ${ds} (策略: ${mode})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}/${ds}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" -m "${mode}"

        # 恢复: bench 法统计时延 (不生成 csv, summary 输出到 restore_results/<策略>/<数据集>.txt;
        # 恢复产物同上为中间产物, run_restore.sh 会先清空输出目录)
        echo "[restore/bench] ${ds} (策略: ${mode})"
        "${EXP_SCRIPTS}/run_restore.sh" -B \
            -d "${COMPRESS_OUT}" \
            -o "${RESTORE_OUT}" \
            -s "${RESTORE_RESULTS}/${ds}.txt"

        # iqa: 恢复输出 vs 原始数据集 (数据集目录本身), 结果落 iqa_results/<策略>/<数据集>.txt
        echo "[iqa] ${ds} (策略: ${mode})"
        "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${IQA_METHOD}" \
            > "${IQA_RESULTS}/${ds}.txt" 2>&1
        echo "  结果: ${IQA_RESULTS}/${ds}.txt"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
