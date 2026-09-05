#!/bin/bash
#
# 图像去重实验脚本 - 对不同 METHOD 进行批量实验
#
# 用法:
#   ./run_experiment.sh                    # 运行所有默认实验
#   ./run_experiment.sh -d <输入目录>      # 指定输入目录
#   ./run_experiment.sh -o <输出目录>      # 指定实验结果输出目录
#   ./run_experiment.sh -r <恢复目录>      # 指定恢复结果目录
#   ./run_experiment.sh -l                 # 只列出实验配置, 不运行
#   ./run_experiment.sh -e <实验编号>      # 只运行指定编号的实验 (逗号分隔, 如 0,2,4)
#   ./run_experiment.sh -m <策略>          # 压缩策略 auto|dct|pixel (默认: auto)
#
# 实验结果默认保存在 test/output/<实验名>/ 目录下

set -euo pipefail

# ==================== 配置区 ====================

INPUT_DIR="test/input/"
RESULTS_DIR="test/output/"
RESTORE_DIR="test/restore/"

# 压缩策略 (auto|dct|pixel), 透传给二进制的 -m 选项; 空 = 二进制默认 (动态选择)。
# 仅对 Compass 的双路径分派生效 (见 docs/adaptive_method.md §7.8)。
COMPRESS_MODE=""

BIN="./bin/image_dedup"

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

# 检测机器物理内存, 分配 70% 作为 ITEM_TABLE_MAX_MEMORY (单位: 字节)
# 优先读 /proc/meminfo (Linux), 失败时回退到 64 GiB
detect_item_table_max_memory() {
    # /proc/meminfo 的 MemTotal 单位是 kB (1 kB = 1024 字节)
    local mem_kb
    mem_kb=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || true)

    local max_bytes
    if [ -n "${mem_kb}" ] && [ "${mem_kb}" -gt 0 ] 2>/dev/null; then
        # 取 70% 机器内存, 再减去 5 GiB 安全余量 (结果单位: 字节)
        max_bytes=$(( mem_kb * 1024 * 70 / 100 - 5 * 1024 * 1024 * 1024 ))
    else
        # 读不到内存信息时回退默认 64 GiB (单位: 字节)
        max_bytes=$(( 64 * 1024 * 1024 * 1024 ))
    fi

    # 下限保护: 防止小内存机器减出 0 或负数
    if [ "${max_bytes}" -lt $(( 1024 * 1024 * 1024 )) ]; then
        max_bytes=$(( 1024 * 1024 * 1024 ))
    fi

    echo "${max_bytes}"
}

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

    # 编译
    # echo "[1/4] 编译..."
    # make clean > /dev/null 2>&1
    # local item_table_max_memory
    # item_table_max_memory=$(detect_item_table_max_memory)
    # echo "      ITEM_TABLE_MAX_MEMORY=${item_table_max_memory} bytes (机器内存的 70%)"
    # make METHOD="${id}" \
    #      ITEM_TABLE_MAX_MEMORY="${item_table_max_memory}" 2>&1 | tail -1

    # 清理并准备输出目录
    rm -rf "${out_dir}"
    mkdir -p "${out_dir}"

    # 压缩 (线程数已在编译期由 COMPASS_NTHREADS 宏固定, 见 Makefile)
    echo "[2/4] 压缩..."
    local compress_log="${out_dir}/compress.log"
    local compress_cmd=("${BIN}" -c "${INPUT_DIR}" "${out_dir}")
    if [ -n "${COMPRESS_MODE}" ]; then
        compress_cmd+=(-m "${COMPRESS_MODE}")
    fi
    time "${compress_cmd[@]}" > "${compress_log}" 2>&1

    # 恢复
    echo "[3/4] 恢复..."
    rm -rf "${restore_dir}"
    mkdir -p "${restore_dir}"
    local restore_log="${restore_dir}/restore.log"
    "${BIN}" -r "${out_dir}" "${restore_dir}" > "${restore_log}" 2>&1
    echo "      日志: ${restore_log}"

    # 统计
    echo "[4/4] 统计..."
    local total_images base_images nonbase_images
    local orig_total output_total overall_ratio nonbase_ratio

    local info_line
    info_line=$(grep '总图片数:' "${compress_log}" || true)
    total_images=$(echo "${info_line}" | sed -n 's/.*总图片数:\s*\([0-9]*\).*/\1/p')
    base_images=$(echo "${info_line}" | sed -n 's/.*base:\s*\([0-9]*\),.*/\1/p')
    nonbase_images=$(echo "${info_line}" | sed -n 's/.*非base:\s*\([0-9]*\).*/\1/p')
    total_images=${total_images:-?}
    base_images=${base_images:-?}
    nonbase_images=${nonbase_images:-?}

    orig_total=$(grep '原始总大小:' "${compress_log}" | grep -oP '原始总大小:\s*\K[0-9.]+' || echo "?")
    output_total=$(grep '输出总大小:' "${compress_log}" | grep -oP '输出总大小:\s*\K[0-9.]+' || echo "?")
    overall_ratio=$(grep '整体压缩率:' "${compress_log}" | grep -oP '整体压缩率:\s*\K[0-9.]+' || echo "?")
    nonbase_ratio=$(grep '非base压缩率:' "${compress_log}" | grep -oP '非base压缩率:\s*\K[0-9.]+' || echo "?")

    local cmp_count
    cmp_count=$(find "${out_dir}" -name "*.cmp" | wc -l)

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ 总图片数:     ${total_images} (base: ${base_images}, 非base: ${nonbase_images})"
    echo "  │ 原始总大小:   ${orig_total:-?} MB"
    echo "  │ 输出总大小:   ${output_total:-?} MB"
    echo "  │ 整体压缩率:   ${overall_ratio:-?}%  (输出/原始, 均含base图)"
    echo "  │ 非base压缩率: ${nonbase_ratio:-?}%  (非base输出/非base原始, 均不含base图)"
    echo "  │ CMP文件数:    ${cmp_count}"
    echo "  └───────────────────────────────────────────────┘"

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

cd "$(dirname "$0")"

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
