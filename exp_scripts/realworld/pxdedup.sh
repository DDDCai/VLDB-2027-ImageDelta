#!/bin/bash
#
# pxdedup 真实数据集综合表现实验流水线:
#   逐量化系数 (改头文件 + 全量重编) x 逐真实数据集
#   (compress -> restore (bench 时延统计) -> iqa)
#
# 与 compass.sh 的区别:
#   - 方法为 PXDedup (像素块级去重, 独立子项目 pxdedup/), 变量维度为
#     量化系数宏 PXDEDUP_QUANT_DIV (pxdedup/pxdedup.h 编译期宏, Makefile
#     不经命令行传入, 本脚本用 sed 改头文件后 clean 全量重编;
#     运行结束 (含中途出错/中断) 经 trap 自动把头文件恢复为原值)
#   - pxdedup 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+pxdedup.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/realworld/pxdedup.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                  压缩输出 (cmp + fp_index_*.dat, 不按量化分级, 每轮运行前清空重建)
#   <数据集>/restore/                   bench 恢复输出 (恢复 jpg, 供 iqa, 不按量化分级, 每轮运行前清空重建)
#   <数据集>/pxdedup/compress_results/q<量化>/  压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/pxdedup/restore_results/q<量化>.txt  bench 恢复时延箱线图统计 summary (不生成 csv;
#                                               含 base / 不含 base 两段, base 图数取自压缩报告的
#                                               "保留原 JPEG 数", 即仅作 base 的未压缩图, 计 0ms)
#   <数据集>/pxdedup/iqa_results/<方法>/q<量化>.txt  iqa 评估输出 (每个指定方法各一份)
#   (results 统计结果之上套一层方法目录 pxdedup/, 与 compass 等其他方法并列,
#    互不覆盖; 量化 = QUANT_DIVS 数组内容, 默认 2/5/8/11/14/17)

set -euo pipefail

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIVS=(5)           # 依次测试的量化系数 (pxdedup.h 编译期宏)
IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 二进制与文件路径
PXD_BIN="${PROJECT_ROOT}/pxdedup/bin/pxdedup"
PXD_HEADER="${PROJECT_ROOT}/pxdedup/pxdedup.h"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_pxdedup"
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
#   $1 文件名 glob (如 '*+pxdedup.txt')  $2 目标目录  $3 运行前创建的 marker 文件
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

# 从压缩结果报告 (<COMPRESS_RESULTS>/*+pxdedup.txt, exp_stats 产物) 解析
# 仅作 base 的未压缩图张数: 优先 "保留原 JPEG 数: N", 兜底 "总图片数: T" -
# "生成 .cmp 数: M"。取目录内最新一份报告 (即本次运行刚拷贝的那份;
# pxdedup 的 stdout 只有两行摘要, 报告不落 compress.log, 故不能像
# run_restore.sh 那样解析日志)。成功回显数字, 失败返回非 0。
# $1: 压缩结果目录 (<数据集>/pxdedup/compress_results/q<量化>/)
parse_base_images() {
    local dir="$1" report n total cmps
    report="$(ls -t "${dir}"/*+pxdedup.txt 2>/dev/null | head -n 1 || true)"
    if [ -z "${report}" ]; then
        return 1
    fi
    n="$(sed -n 's/^保留原 JPEG 数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
    if [ -z "${n}" ]; then
        total="$(sed -n 's/^总图片数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
        cmps="$(sed -n 's/^生成 \.cmp 数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
        if [ -n "${total}" ] && [ -n "${cmps}" ] && [ "${total}" -ge "${cmps}" ]; then
            n=$((total - cmps))
        fi
    fi
    if [ -z "${n}" ]; then
        return 1
    fi
    printf '%s' "${n}"
}

# 恢复 pxdedup.h 的量化系数为运行前原值 (经 trap EXIT 调用, 依赖 PXD_QUANT_ORIG)
restore_pxd_header() {
    sed -i "s/^#define PXDEDUP_QUANT_DIV.*/#define PXDEDUP_QUANT_DIV ${PXD_QUANT_ORIG}/" "${PXD_HEADER}"
    echo "已恢复 ${PXD_HEADER}: PXDEDUP_QUANT_DIV=${PXD_QUANT_ORIG} (原值)"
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
    echo "说明: 方法固定 PXDedup, 对量化系数 PXDEDUP_QUANT_DIV ="
    echo "      ${QUANT_DIVS[*]} (见脚本配置区 QUANT_DIVS 数组) 逐个修改"
    echo "      pxdedup/pxdedup.h 后全量重编, 每轮对每个数据集执行"
    echo "      compress -> restore (bench) -> iqa;"
    echo "      每个数据集的结果输出到 EXP_DIR 下该数据集专门的目录;"
    echo "      运行结束后 pxdedup/pxdedup.h 自动恢复为原值"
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

# 记录量化系数原值, 运行结束 (正常完成/中途出错/中断) 自动恢复头文件
PXD_QUANT_ORIG="$(grep -oP '^#define\s+PXDEDUP_QUANT_DIV\s+\K[0-9]+' "${PXD_HEADER}" | head -1 || true)"
if [ -z "${PXD_QUANT_ORIG}" ]; then
    echo "错误: 无法从 ${PXD_HEADER} 读取 PXDEDUP_QUANT_DIV 原值"
    exit 1
fi
trap restore_pxd_header EXIT

echo "量化系数: ${QUANT_DIVS[*]} (PXDEDUP_QUANT_DIV, 原值: ${PXD_QUANT_ORIG})"
echo "IQA 方法: ${IQA_METHODS[*]}"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 量化系数循环 (改头文件 + 全量重编, 再跑所有数据集) ----
for qdiv in "${QUANT_DIVS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  量化系数: PXDEDUP_QUANT_DIV=${qdiv}"
    echo "############################################################"

    # [1/3] 编译: sed 修改 pxdedup.h 中的量化系数宏, clean 全量重编
    # pxdedup, 再从项目根编 bench_restore_pxdedup (链接同批 pxdedup 对象)
    echo "[1/3] 编译 (PXDEDUP_QUANT_DIV=${qdiv})..."
    sed -i "s/^#define PXDEDUP_QUANT_DIV.*/#define PXDEDUP_QUANT_DIV ${qdiv}/" "${PXD_HEADER}"
    if ! grep -q "^#define PXDEDUP_QUANT_DIV ${qdiv}$" "${PXD_HEADER}"; then
        echo "错误: 头文件量化系数修改未生效: ${PXD_HEADER}" >&2
        exit 1
    fi
    make_quiet -C "${PROJECT_ROOT}/pxdedup" clean
    make_quiet -C "${PROJECT_ROOT}/pxdedup" DEBUG_PRINTF=0
    make_quiet -C "${PROJECT_ROOT}" bench_restore_pxdedup

    # ---- 内层: 数据集循环 (compress -> restore -> iqa, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 输出 (compress/restore) 落 <数据集>/ 下, 不按量化
        # 分级以省空间, 每轮运行前清空上一轮产物 (恢复图仅供当轮 iqa 消费,
        # iqa 结果已持久化为文本, 旧输出无保留价值); results 统计结果
        # (compress_results/restore_results/iqa_results) 之上套方法目录
        # pxdedup/ (与 compass 等其他方法结果并列, 互不覆盖),
        # 内部按量化系数分一级, 互不覆盖
        COMPRESS_OUT="${DS_DIR}/compress"
        RESTORE_OUT="${DS_DIR}/restore"
        COMPRESS_RESULTS="${DS_DIR}/pxdedup/compress_results/q${qdiv}"
        RESTORE_RESULTS="${DS_DIR}/pxdedup/restore_results"
        IQA_RESULTS="${DS_DIR}/pxdedup/iqa_results"
        rm -rf "${COMPRESS_OUT}" "${RESTORE_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
                 "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # [2/3] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+pxdedup.txt,
        # 压缩后拷贝最新一份到 <数据集>/pxdedup/compress_results/q<量化>/)
        echo "[compress] ${ds} (量化: ${qdiv})"
        stats_marker="$(mktemp)"
        if ! "${PXD_BIN}" -c "${DS_PATH}" "${COMPRESS_OUT}" \
                > "${COMPRESS_OUT}/compress.log" 2>&1; then
            echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/compress.log" >&2
            tail -20 "${COMPRESS_OUT}/compress.log" >&2
            rm -f "${stats_marker}"
            exit 1
        fi
        copy_newest_stats '*+pxdedup.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
        rm -f "${stats_marker}"

        # [3/3a] 恢复: bench 法统计时延 (不生成 csv, summary 输出到
        # <数据集>/pxdedup/restore_results/q<量化>.txt); -b 传仅作 base 的
        # 未压缩图张数 (压缩端保留原 JPEG, 恢复时延计 0ms), 使 summary/
        # 控制台输出 [含 base] 与 [不含 base] (nonbase_ 前缀) 两段统计,
        # 含 base 段与 recompress 类全量压缩方法口径一致
        echo "[restore/bench] ${ds} (量化: ${qdiv})"
        base_imgs=0
        if base_imgs="$(parse_base_images "${COMPRESS_RESULTS}")"; then
            echo "  base 图: ${base_imgs} 张 (仅作 base 的未压缩图, 计 0ms)"
        else
            base_imgs=0
            echo "  警告: 未从 ${COMPRESS_RESULTS} 的压缩报告取到 base 图数," \
                 "按 0 计 (summary 仅统计 cmp)"
        fi
        bench_args=(-d "${COMPRESS_OUT}" -o "${RESTORE_OUT}"
                    -s "${RESTORE_RESULTS}/q${qdiv}.txt")
        if [ "${base_imgs}" -gt 0 ]; then
            bench_args+=(-b "${base_imgs}")
        fi
        "${BENCH_BIN}" "${bench_args[@]}"

        # [3/3b] iqa: 恢复输出 vs 原始数据集, 每个指定方法各跑一次,
        # 结果落 <数据集>/pxdedup/iqa_results/<方法>/q<量化>.txt
        # -b 传数据集总图片数, iqa.sh 据此算 base 图数 (总图片数 - 恢复图片数);
        # 未登记总图片数的数据集不传 (iqa 默认不含 base 统计)
        iqa_b=()
        if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
            iqa_b=(-b "${DATASET_TOTAL_IMGS[$ds]}")
        fi
        for im in "${IQA_METHODS[@]}"; do
            echo "[iqa/${im}] ${ds} (量化: ${qdiv})"
            "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${im}" \
                ${iqa_b[@]+"${iqa_b[@]}"} > "${IQA_RESULTS}/${im}/q${qdiv}.txt" 2>&1
            echo "  结果: ${IQA_RESULTS}/${im}/q${qdiv}.txt"
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/pxdedup/"
echo "  (compress/ restore/ pxdedup/{compress_results,restore_results,iqa_results})"
echo "============================================================"
