#!/bin/bash
#
# abs_delta 实验: JPEG 重压缩基线 (recompress naive, DCT 域重新量化)
#   逐真实数据集 (recompress -> iqa), 每个质量下降幅度各跑一遍。
#
# 方法说明:
#   - recompress -m naive: 估计原图质量 Q, 令 Q' = clamp(Q - drop, 1, 100-drop),
#     在 DCT 域按新量化表重新量化后熵编码 (不解码到像素, 不做 IDCT/FDCT)
#   - 输出目录本身就是最终 jpg, 因此没有 restore 阶段, 重压缩完成后直接 iqa
#   - 压缩端回退 (Q <= drop / 重压缩未变小 / 解码失败) 的图会原样保留为 jpg,
#     iqa 用 -B 按"恢复图与原图逐位一致"识别为 base, 打分时跳过, 按无损计入
#     "含 base" 口径; 成功重压缩的图是逐位不同的有损结果, 正常参与打分
#
# 与 jxl.sh 的区别:
#   - 方法为 naive (JPEG 重压缩), 有变量: QUALITY_DROPS 数组逐个质量下降幅度
#     循环, 每个 drop 压缩一遍后立刻 iqa
#   - 无 restore (不需要恢复), 也不产生恢复时延 bench
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+naive.txt, 压缩完成后拷贝最新一份
#   - 编译只做一次 (naive 的 drop 是运行时参数, 不是编译期宏)
#
# 用法:
#   exp_scripts/abs_delta/jpeg_re.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/jpeg-re/recompressed/                 重压缩输出 (每轮按 drop 重建,
#                                                  仅保留最后一轮图像, 供 iqa)
#   <数据集>/jpeg-re/compress_results/q<drop>/     压缩实验日志
#     <时间>+naive.txt                              (自 exp_results 拷贝的统计报告)
#     run.log                                       (recompress stdout/stderr)
#   <数据集>/jpeg-re/iqa_results/q<drop>/<方法>/summary.txt  iqa 评估输出
#   (results 统计结果之上套一层方法目录 jpeg-re/, 与 compass / jxl 等并列互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的结果文件
trap 'rc=$?; echo ""; echo "[错误] jpeg_re.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 iqa 等输出被重定向的步骤, 错误详情见对应 <数据集>/jpeg-re/iqa_results 下的结果文件" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 质量下降幅度数组 (recompress -m naive -q <drop>): 逐个循环, 每个 drop 一次
# 全量重压缩 + iqa; Q' = clamp(Q - drop, 1, 100-drop)
QUALITY_DROPS=(10)

IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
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
#   $1 文件名 glob (如 '*+naive.txt')  $2 目标目录  $3 运行前创建的 marker 文件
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
    for ds in "${DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG 重压缩 (recompress naive, DCT 域重新量化, 不解码到像素),"
    echo "      质量下降幅度 ${QUALITY_DROPS[*]} 逐个循环; 无 restore, 压缩后直接 iqa"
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
for im in "${IQA_METHODS[@]}"; do
    case "${im}" in
        psnr|ssim|alex|vgg|squeeze|diff) ;;
        *)
            echo "错误: 未知 IQA 方法 '${im}' (可选: psnr|ssim|alex|vgg|squeeze|diff)"
            exit 1
            ;;
    esac
done

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${DATASET_NAMES[@]}")
fi

# 校验质量下降幅度 (recompress.sh 的 naive 要求正整数)
if [ ${#QUALITY_DROPS[@]} -eq 0 ]; then
    echo "错误: QUALITY_DROPS 不能为空"
    exit 1
fi
for q in "${QUALITY_DROPS[@]}"; do
    case "${q}" in
        ''|*[!0-9]*)
            echo "错误: 质量下降幅度必须为正整数: '${q}'"
            exit 1
            ;;
    esac
    if [ "${q}" -lt 1 ]; then
        echo "错误: 质量下降幅度必须 >= 1: ${q}"
        exit 1
    fi
done

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
declare -A DATASET_PATH_ABS=()
for ds in "${SELECTED_DATASETS[@]}"; do
    if [ -z "${DATASET_PATHS[$ds]:-}" ]; then
        echo "错误: 未知数据集 '${ds}' (可选: ${DATASET_NAMES[*]} 或 all)"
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

echo "方法:     JPEG 重压缩 (recompress naive: DCT 域重新量化, 不解码到像素)"
echo "质量下降: ${QUALITY_DROPS[*]} (逐个循环)"
echo "IQA 方法: ${IQA_METHODS[*]} (无 restore, 重压缩输出直接评估)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: recompress (naive 的 drop 是运行时参数, 只编译一次) ----
echo ""
echo "[build] 编译 (recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
if [ ! -x "${RC_BIN}" ]; then
    echo "错误: 编译产物缺失: ${RC_BIN}"
    exit 1
fi

# ---- 质量下降幅度 x 数据集 双层循环 (压缩 -> iqa, 无 restore) ----
for DROP in "${QUALITY_DROPS[@]}"; do
    QDIR="q${DROP}"
    echo ""
    echo "############################################################"
    echo "#  质量下降幅度 drop=${DROP} (Q' = clamp(Q-${DROP}, 1, 100-${DROP}))"
    echo "############################################################"

    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 重压缩输出落 <数据集>/jpeg-re/recompressed/
        # (每轮重建, 仅保留最后一轮图像供 iqa); results 之上套 jpeg-re/
        # 且按 drop 分一级 q<drop>/, 与 compass / jxl 等并列互不覆盖
        WORK_OUT="${DS_DIR}/jpeg-re/recompressed"
        COMPRESS_RESULTS="${DS_DIR}/jpeg-re/compress_results/${QDIR}"
        IQA_RESULTS="${DS_DIR}/jpeg-re/iqa_results/${QDIR}"
        rm -rf "${WORK_OUT}"
        mkdir -p "${WORK_OUT}" "${COMPRESS_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH}) | drop=${DROP}"
        echo "------------------------------------------------------------"

        # [1/2] 重压缩: naive 直接输出 jpg, 无需 restore; 统计写
        # exp_results/<时间>+naive.txt, 完成后拷贝最新一份到结果目录
        echo "[recompress] ${ds} (naive, drop=${DROP})"
        stats_marker="$(mktemp)"
        if ! "${RC_BIN}" -m naive -q "${DROP}" \
                -i "${DS_PATH}" -o "${WORK_OUT}" \
                > "${WORK_OUT}/run.log" 2>&1; then
            echo "重压缩失败! 日志尾部: ${WORK_OUT}/run.log" >&2
            tail -20 "${WORK_OUT}/run.log" >&2
            rm -f "${stats_marker}"
            exit 1
        fi
        copy_newest_stats '*+naive.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
        rm -f "${stats_marker}"
        cp "${WORK_OUT}/run.log" "${COMPRESS_RESULTS}/run.log"

        # [2/2] iqa: 重压缩输出 vs 原始数据集, 每个指定方法各跑一次;
        # -B 把逐位一致的回退原图识别为 base (成功重压缩的图逐位不同,
        # 正常参与打分); 无 restore, 不产出恢复时延
        for im in "${IQA_METHODS[@]}"; do
            echo "[iqa/${im}] ${ds} (drop=${DROP})"
            "${EXP_SCRIPTS}/iqa.sh" -i "${WORK_OUT}" -o "${DS_PATH}" -m "${im}" \
                -B > "${IQA_RESULTS}/${im}/summary.txt" 2>&1
            echo "  结果: ${IQA_RESULTS}/${im}/summary.txt"
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jpeg-re/"
echo "  (recompressed/ compress_results/q<drop>/ iqa_results/q<drop>/<方法>/)"
echo "  质量下降幅度: ${QUALITY_DROPS[*]}"
echo "============================================================"
