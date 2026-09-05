#!/bin/bash
#
# 图像去重实验脚本 - 对不同 METHOD 进行批量实验
#
# 用法:
#   exp_scripts/run_experiment.sh          # 运行所有默认实验 (脚本位于 exp_scripts/)
#   exp_scripts/run_experiment.sh -d <输入目录>      # 指定输入目录
#   exp_scripts/run_experiment.sh -o <输出目录>      # 指定实验结果输出目录
#   exp_scripts/run_experiment.sh -r <恢复目录>      # 指定恢复结果目录
#   exp_scripts/run_experiment.sh -l                 # 只列出实验配置, 不运行
#   exp_scripts/run_experiment.sh -e <实验编号>      # 只运行指定编号的实验 (逗号分隔, 如 0,2,4)
#   exp_scripts/run_experiment.sh -m <策略>          # 压缩策略 auto|dct|pixel (默认: auto)
#
# 实验结果默认保存在 test/output/<实验名>/ 目录下
#
# 压缩部分已剥离为独立脚本 run_compress.sh (可直接单独运行):
#   exp_scripts/run_compress.sh -d <输入目录> -o <输出目录> [-m auto|dct|pixel] [-b <二进制>]
# 恢复部分已剥离为独立脚本 run_restore.sh (两种模式: 批量恢复 / bench_restore):
#   exp_scripts/run_restore.sh -d <cmp目录|单个.cmp> -o <恢复输出目录> [-B] [...]
# 编译部分剥离为独立脚本 build.sh:
#   exp_scripts/build.sh [-c] [-t <target>] [VAR=value ...]

set -euo pipefail

# 脚本所在目录 (exp_scripts/), 用于定位同级脚本
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="test/input/"
RESULTS_DIR="test/output/"
RESTORE_DIR="test/restore/"

# 压缩策略 (auto|dct|pixel), 透传给二进制的 -m 选项; 空 = 二进制默认 (动态选择)。
# 仅对 Compass 的双路径分派生效 (见 docs/adaptive_method.md §7.8)。
COMPRESS_MODE=""

BIN="./bin/image_dedup"

# 压缩执行脚本 (剥离出的独立压缩入口, 见 run_compress.sh)
COMPRESS_SCRIPT="${SCRIPT_DIR}/run_compress.sh"

# 实验配置列表:
#   格式: "METHOD编号|名称|说明"
# METHOD (仅保留稳定方法, ID 与历史版本一致):
#   3  = METHOD_IMDEDUP           (DCT块去重 + zstd)
#  10 = METHOD_COMPASS            (旋转/翻转自适应 + 特征投票变换检测)
EXPERIMENTS=(
    "3|ImDedup_zstd|DCT块去重 + zstd压缩"
    "10|Compass|旋转/翻转自适应(特征投票检测变换)"
)

# ==================== 函数定义 ====================

usage() {
    echo "用法: $0 [选项]"
    echo "选项:"
    echo "  -d <目录>    指定输入图片目录 (默认: test/input/)"
    echo "  -o <目录>    指定实验结果输出目录 (默认: test/output/)"
    echo "  -r <目录>    指定恢复结果目录 (默认: test/restore/)"
    echo "  -m <策略>    压缩策略 auto|dct|pixel (默认: auto)"
    echo "               对比不同策略时请用 -o/-r 区分输出目录, 避免覆盖"
    echo "  -l           只列出实验配置, 不运行"
    echo "  -e <编号>    只运行指定编号的实验 (逗号分隔, 如 0,2,4)"
    echo "  -h           显示帮助"
    exit 0
}

method_name() {
    case $1 in
        3) echo "ImDedup+zstd" ;;
        10) echo "Compass" ;;
        *) echo "Unknown" ;;
    esac
}

list_experiments() {
    echo "============================================================"
    echo "  可用实验配置"
    echo "============================================================"
    printf "%-4s %-22s %-16s %s\n" "编号" "名称" "METHOD" "说明"
    echo "------------------------------------------------------------"
    for exp in "${EXPERIMENTS[@]}"; do
        IFS='|' read -r id name desc <<< "$exp"
        local mname
        mname=$(method_name "$id")
        printf "%-4s %-22s %-16s %s\n" "$id" "$name" "$mname" "$desc"
    done
    echo "============================================================"
}

run_single() {
    local id="$1"
    local name="$2"
    local desc="$3"

    local out_dir="${RESULTS_DIR}/${name}"
    local restore_dir="${RESTORE_DIR}/${name}"

    echo ""
    echo "============================================================"
    echo "  实验 #${id}: ${name}"
    echo "  ${desc}"
    echo "  METHOD=${id}"
    echo "  压缩策略: ${COMPRESS_MODE:-auto}"
    echo "============================================================"

    # 编译 (已剥离为独立脚本 build.sh: 自动探测 ITEM_TABLE_MAX_MEMORY,
    # 传入 METHOD= 时自动 clean 后全量重编。需要每个实验用各自 METHOD
    # 独立编译时取消注释)
    # echo "[1/4] 编译 (METHOD=${id})..."
    # "${SCRIPT_DIR}/build.sh" METHOD="${id}"

    # 压缩 + 统计: 委托给独立压缩脚本 run_compress.sh (其他实验亦可直接调用)
    # 该脚本会: 清空并重建输出目录 -> 压缩 (日志: compress.log) -> 打印统计框图
    local compress_args=(-d "${INPUT_DIR}" -o "${out_dir}")
    if [ -n "${COMPRESS_MODE}" ]; then
        compress_args+=(-m "${COMPRESS_MODE}")
    fi
    "${COMPRESS_SCRIPT}" "${compress_args[@]}"

    # 恢复 (已剥离为独立脚本 run_restore.sh: 默认批量恢复, 加 -B 为
    # bench_restore 时延基准。其他实验亦可直接调用; 取消注释以启用)
    # "${SCRIPT_DIR}/run_restore.sh" -d "${out_dir}" -o "${restore_dir}"

    echo ""
}

# ==================== 主逻辑 ====================

LIST_ONLY=0
RUN_IDS=""

while getopts "d:lo:r:e:hm:" opt; do
    case $opt in
        d) INPUT_DIR="$OPTARG" ;;
        o) RESULTS_DIR="$OPTARG" ;;
        r) RESTORE_DIR="$OPTARG" ;;
        l) LIST_ONLY=1 ;;
        e) RUN_IDS="$OPTARG" ;;
        m) COMPRESS_MODE="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done

# cd 到项目根目录 (脚本位于 exp_scripts/, 相对路径均按项目根解析)
cd "$(dirname "$0")/.."

# 校验压缩策略取值 (与二进制 parse_compress_mode 一致)
case "${COMPRESS_MODE}" in
    ""|auto|dct|pixel) ;;
    *)
        echo "错误: 无效的压缩策略 '${COMPRESS_MODE}' (可选: auto|dct|pixel)"
        exit 1
        ;;
esac

# 检查依赖
for cmd in make gcc; do
    if ! command -v "$cmd" &> /dev/null; then
        echo "错误: 缺少依赖命令 '$cmd'"
        exit 1
    fi
done

# 检查独立压缩脚本
if [ ! -x "${COMPRESS_SCRIPT}" ]; then
    echo "错误: 找不到可执行的压缩脚本: ${COMPRESS_SCRIPT}"
    exit 1
fi

if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 输入目录不存在: ${INPUT_DIR}"
    exit 1
fi

echo "输入目录: ${INPUT_DIR}"
echo "结果目录: ${RESULTS_DIR}/"
echo ""

if [ "${LIST_ONLY}" = 1 ]; then
    list_experiments
    exit 0
fi

mkdir -p "${RESULTS_DIR}"

# 运行实验
for exp in "${EXPERIMENTS[@]}"; do
    IFS='|' read -r id name desc <<< "$exp"

    # 如果指定了实验编号, 只运行指定的
    if [ -n "${RUN_IDS}" ]; then
        if ! echo ",${RUN_IDS}," | grep -q ",${id},"; then
            continue
        fi
    fi

    run_single "$id" "$name" "$desc"
done

echo ""
echo "============================================================"
echo "  所有实验完成! 结果在 ${RESULTS_DIR}/ 目录下"
echo "============================================================"

# 汇总对比表
echo ""
echo "  汇总对比:"
echo ""
printf "  %-22s %-8s %-8s %-12s %-12s %-10s\n" "实验" "总图" "base" "整体压缩率" "非base压缩率" "CMP数"
echo "  --------------------------------------------------------------------------"

for exp in "${EXPERIMENTS[@]}"; do
    IFS='|' read -r id name desc <<< "$exp"
    out_dir="${RESULTS_DIR}/${name}"

    if [ -n "${RUN_IDS}" ]; then
        if ! echo ",${RUN_IDS}," | grep -q ",${id},"; then
            continue
        fi
    fi

    compress_log="${out_dir}/compress.log"
    if [ -f "${compress_log}" ]; then
        total=$(grep '总图片数:' "${compress_log}" | sed -n 's/.*总图片数:\s*\([0-9]*\).*/\1/p')
        base=$(grep '总图片数:' "${compress_log}" | sed -n 's/.*base:\s*\([0-9]*\),.*/\1/p')
        overall=$(grep '整体压缩率:' "${compress_log}" | grep -oP '整体压缩率:\s*\K[0-9.]+' || echo "?")
        nb_ratio=$(grep '非base压缩率:' "${compress_log}" | grep -oP '非base压缩率:\s*\K[0-9.]+' || echo "?")
        cmp_count=$(find "${out_dir}" -name "*.cmp" | wc -l)
        printf "  %-22s %-8s %-8s %-12s %-12s %-10s\n" \
               "${name}" "${total:-?}" "${base:-?}" "${overall}%" "${nb_ratio}%" "${cmp_count}"
    fi
done

echo ""
