#!/bin/bash
#
# jxl 真实数据集综合表现实验流水线 (无损方法, 无变量):
#   逐真实数据集 (compress -> restore bench 时延统计), 每数据集各跑一遍
#
# 与 abs_delta/jxl_base.sh 的区别:
#   - 压缩端为独立子项目 recompress 的 JPEG XL 方法 (纯 .jxl 产物),
#     不涉及 cmp 差量链; 本脚本只统计 .jxl 的恢复时延
#   - 压缩 effort 固定 (JXL_EFFORT, 默认 7 = libjxl 默认), 见配置区
#   - 恢复端用 jxl 专用 bench_restore_jxl: .jxl 的恢复 = JXL 解码出整张图
#     的像素 (RGB8, 全分辨率), 时延一直计到全部像素产出为止; 不做 JPEG 重建
#     (旧 jxl_restore 路径), 不做 JPEG 重编码, 不落盘, 不产出恢复 jpg
#   - JXL 为 DCT 域无损重压缩, 恢复像素即原图, iqa 无需逐图计算 (旧流程
#     对全部恢复 jpg 跑 iqa.sh 恒得满分, 纯属开销); 但 iqa 统计仍然保留:
#     -q 指定方法时, 由 bench 内联把全部 .jxl 按无损完美值计入, 不落盘
#     恢复 jpg, 也不做像素级打分计算
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+jxl.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/abs_delta/jxl.sh [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]]
#   (-q 可选: psnr|ssim; 不指定则不输出 iqa 统计)
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (.jxl, 每轮运行时重建)
#   <数据集>/jxl/compress_results/    压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/jxl/restore_results/summary.txt  bench 恢复时延统计
#                                     (jxl 解码到整图像素为止; 含 base / 不含 base /
#                                      仅 cmp / 仅 jxl 四段, 无 cmp 时后两段省略)
#   <数据集>/jxl/restore_results/bench_samples.csv  逐样本时延明细
#   <数据集>/jxl/iqa_results/<方法>/summary.txt  iqa 统计 (仅 -q; .jxl 无损,
#                                     不计算像素, 按完美值计入; 不落盘恢复 jpg)
#   (results 统计结果之上套一层方法目录 jxl/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖; 不产出 restore/)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
trap 'rc=$?; echo ""; echo "[错误] jxl.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

JXL_EFFORT=7                          # jxl 压缩 effort (1-9, 越大压缩率越高越慢, 默认 7)

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 (psnr|ssim)

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_jxl"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# iqa 口径: jxl 为 DCT 域无损重压缩, 恢复像素与原图逐位一致, 因此不需要
# 逐图计算 iqa (旧流程需把恢复 jpg 落盘再评分, 结果恒为满分); 但统计仍
# 保留: -q 指定方法后由 bench_restore_jxl 内联把全部 .jxl 按无损完美值
# 计入 iqa summary。jxl_base.sh 的混合产物中, .cmp 恢复图另行实际计算。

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
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                JXL 无损: 不计算像素, 按完美值计入 iqa 统计;"
    echo "                不指定则不输出 iqa"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG XL (无损, effort=${JXL_EFFORT}, 无变量), 编译一次后"
    echo "      对每个数据集执行 compress -> restore bench (bench_restore_jxl);"
    echo "      .jxl 恢复 = 解码出整张图的像素, 时延止于全部像素产出,"
    echo "      不重建/重编码 JPEG、不落盘、不计算 iqa;"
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

# 解析 -q (可选; 非空时输出内联 iqa 统计):
# jxl 无损, bench 不做像素级打分, 仅按完美值计入; 方法限 psnr|ssim;
# none = 显式关闭 iqa
if [ "${IQA_METHOD}" = "none" ]; then
    IQA_METHODS=()
elif [ -n "${IQA_METHOD}" ]; then
    IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"
    for im in "${IQA_METHODS[@]}"; do
        case "${im}" in
            psnr|ssim) ;;
            none)
                echo "错误: -q none 不能与其他 iqa 方法混用"
                exit 1
                ;;
            *)
                echo "错误: 不支持的 iqa 方法 '${im}' (bench 内联仅支持 psnr|ssim;"
                echo "      JXL 无损, 其他方法不再逐图计算; none = 不跑 iqa)"
                exit 1
                ;;
        esac
    done
fi
IQA_CSV="$(IFS=','; echo "${IQA_METHODS[*]}")"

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
if [ ${#IQA_METHODS[@]} -gt 0 ]; then
    echo "IQA 方法: ${IQA_METHODS[*]} (JXL 无损, 按完美值计入, 不做像素计算)"
else
    echo "IQA 方法: none (-q none 或未指定, 不跑 iqa)"
fi
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: recompress (压缩端) + bench_restore_jxl (恢复时延), 只编译一次 ----
echo ""
echo "[build] 编译 (recompress + bench_restore_jxl)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_jxl
if [ ! -x "${RC_BIN}" ]; then
    echo "错误: recompress 二进制缺失: ${RC_BIN}"
    exit 1
fi
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: bench_restore_jxl 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi

# ---- 数据集循环 (compress -> restore bench, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 压缩输出落 <数据集>/compress;
    # results 统计结果之上套方法目录 jxl/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    COMPRESS_RESULTS="${DS_DIR}/jxl/compress_results"
    RESTORE_RESULTS="${DS_DIR}/jxl/restore_results"
    IQA_RESULTS="${DS_DIR}/jxl/iqa_results"
    mkdir -p "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}"
    for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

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

    # [2/2] 恢复时延: bench_restore_jxl 逐 .jxl 解码出整张图的像素
    # (RGB8, 全分辨率), 时延止于全部像素产出; 不重建/重编码 JPEG,
    # 不落盘, 不产出恢复 jpg; -q 时同一次解码内联输出 iqa 统计
    # (jxl 无损: 不做像素计算, 按完美值计入)
    echo "[restore/bench] ${ds}"
    bench_or=()
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        bench_or=(-q "${IQA_CSV}" -Q "${IQA_RESULTS}/%s/summary.txt")
    fi
    "${BENCH_BIN}" \
        -d "${COMPRESS_OUT}" \
        -r "${RESTORE_RESULTS}/summary.txt" \
        -C "${RESTORE_RESULTS}/bench_samples.csv" \
        ${bench_or[@]+"${bench_or[@]}"}
    echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        for im in "${IQA_METHODS[@]}"; do
            echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im}, jxl 按无损计入)"
        done
    fi
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jxl/"
echo "  (compress_results/restore_results"
echo "   $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo ',iqa_results' ); 不产出 restore/)"
echo "============================================================"
