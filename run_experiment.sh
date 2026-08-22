#!/bin/bash
#
# 图像去重实验脚本 - 对不同 METHOD 进行批量实验
#
# 用法:
#   ./run_experiment.sh                    # 运行所有默认实验
#   ./run_experiment.sh -d <输入目录>      # 指定输入目录
#   ./run_experiment.sh -l                 # 只列出实验配置, 不运行
#   ./run_experiment.sh -e <实验编号>      # 只运行指定编号的实验 (逗号分隔, 如 0,2,4)
#
# 实验结果保存在 test/output/<实验名>/ 目录下

set -euo pipefail

# ==================== 配置区 ====================

INPUT_DIR="test/input/"
RESULTS_DIR="test/output/"
RESTORE_DIR="test/restore/"

BIN="./bin/image_dedup"

# 实验配置列表:
#   格式: "METHOD编号|名称|DEBUG_DIFF_VISUALIZE|说明"
# METHOD:
#   0 = METHOD_PIXEL_SUB         (像素减法 + zstd)
#   1 = METHOD_DCT_XOR           (DCT域XOR + zstd)
#   2 = METHOD_PIXEL_ENTROPY     (选择性像素-熵值 + zstd)
#   3 = METHOD_IMDEDUP           (DCT块去重 + zstd)
#   4 = METHOD_PIXEL_SUB_PNG     (像素减法 + PNG_pred+zstd)
#   9 = METHOD_ADAPTIVE          (自适应 DCT_SUB / SIGNED_QUANT)
#  10 = METHOD_COMPASS           (旋转/翻转自适应 + 特征投票变换检测)
EXPERIMENTS=(
    "0|PixelSub_zstd|0|像素减法 + zstd压缩"
    "1|DCTXOR_zstd|0|DCT域XOR + zstd压缩"
    "2|PixelEntropy_zstd|0|选择性像素(熵值判定) + zstd压缩"
    "3|ImDedup_zstd|0|DCT块去重 + zstd压缩"
    "4|PixelSub_PNGzstd|0|像素减法 + PNG_pred+zstd压缩"
    "5|PixelEntropy_JPEG|0|选择性像素(熵值判定) + JPEG差量"
    "6|PixelEntropy_QUANT|0|选择性像素(熵值判定) + QUANT差量"
    "7|PixelEntropy_SIGNED_QUANT|0|选择性像素(熵值判定) + SIGNED_QUANT差量"
    "8|DCTSub_zstd|0|DCT域减法差量 + zstd压缩"
    "9|Adaptive|0|自适应 DCT_SUB(无损) / SIGNED_QUANT"
    "10|Compass|0|旋转/翻转自适应(特征投票检测变换)"
)

# ==================== 函数定义 ====================

# 检测机器物理内存, 分配 60% 作为 ITEM_TABLE_MAX_MEMORY (单位: 字节)
# 优先读 /proc/meminfo (Linux), 失败时回退到 64 GiB
detect_item_table_max_memory() {
    # /proc/meminfo 的 MemTotal 单位是 kB (1 kB = 1024 字节)
    local mem_kb
    mem_kb=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || true)

    local max_bytes
    if [ -n "${mem_kb}" ] && [ "${mem_kb}" -gt 0 ] 2>/dev/null; then
        # 取 60% 机器内存, 再减去 5 GiB 安全余量 (结果单位: 字节)
        max_bytes=$(( mem_kb * 1024 * 60 / 100 - 5 * 1024 * 1024 * 1024 ))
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
    echo "  -l           只列出实验配置, 不运行"
    echo "  -e <编号>    只运行指定编号的实验 (逗号分隔, 如 0,2,4)"
    echo "  -h           显示帮助"
    exit 0
}

method_name() {
    case $1 in
        0) echo "PixelSub+zstd" ;;
        1) echo "DCTXOR+zstd" ;;
        2) echo "PixelEntropy+zstd" ;;
        3) echo "ImDedup+zstd" ;;
        4) echo "PixelSub+PNGzstd" ;;
        5) echo "DeltaJPEG+zstd" ;;
        6) echo "DeltaQuant+zstd" ;;
        7) echo "SignedQuant+zstd" ;;
        8) echo "DCTSub+zstd" ;;
        9) echo "Adaptive" ;;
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
        IFS='|' read -r id name dv desc <<< "$exp"
        local mname
        mname=$(method_name "$id")
        printf "%-4s %-22s %-16s %s\n" "$id" "$name" "$mname" "$desc"
    done
    echo "============================================================"
}

run_single() {
    local id="$1"
    local name="$2"
    local dv="$3"
    local desc="$4"

    local out_dir="${RESULTS_DIR}/${name}"
    local restore_dir="${RESTORE_DIR}/${name}"

    echo ""
    echo "============================================================"
    echo "  实验 #${id}: ${name}"
    echo "  ${desc}"
    echo "  METHOD=${id}  DEBUG_DIFF_VISUALIZE=${dv}"
    echo "============================================================"

    # 编译
    echo "[1/4] 编译..."
    make clean > /dev/null 2>&1
    local item_table_max_memory
    item_table_max_memory=$(detect_item_table_max_memory)
    echo "      ITEM_TABLE_MAX_MEMORY=${item_table_max_memory} bytes (机器内存的 60%)"
    make METHOD="${id}" DEBUG_DIFF_VISUALIZE="${dv}" \
         ITEM_TABLE_MAX_MEMORY="${item_table_max_memory}" 2>&1 | tail -1

    # 清理并准备输出目录
    rm -rf "${out_dir}" "${restore_dir}"
    mkdir -p "${out_dir}"

    # 压缩 (线程数已在编译期由 COMPASS_NTHREADS 宏固定, 见 Makefile)
    echo "[2/4] 压缩..."
    local compress_log="${out_dir}/compress.log"
    time "${BIN}" -c "${INPUT_DIR}" "${out_dir}" > "${compress_log}" 2>&1

    # 恢复
    # echo "[3/4] 恢复..."
    # mkdir -p "${restore_dir}"
    # local restore_log="${restore_dir}/restore.log"
    # "${BIN}" -r "${out_dir}" "${restore_dir}" > "${restore_log}" 2>&1
    # echo "      日志: ${restore_log}"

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

    if [ "${dv}" = "1" ]; then
        local vis_count
        vis_count=$(find "${out_dir}" -name "*.diff.jpg" | wc -l)
        echo "  差量可视化图: ${vis_count} 张 (在 ${out_dir}/ 下)"
    fi

    echo ""
}

# ==================== 主逻辑 ====================

LIST_ONLY=0
RUN_IDS=""

while getopts "d:le:h" opt; do
    case $opt in
        d) INPUT_DIR="$OPTARG" ;;
        l) LIST_ONLY=1 ;;
        e) RUN_IDS="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done

cd "$(dirname "$0")"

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
    IFS='|' read -r id name dv desc <<< "$exp"

    # 如果指定了实验编号, 只运行指定的
    if [ -n "${RUN_IDS}" ]; then
        if ! echo ",${RUN_IDS}," | grep -q ",${id},"; then
            continue
        fi
    fi

    run_single "$id" "$name" "$dv" "$desc"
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
    IFS='|' read -r id name dv desc <<< "$exp"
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
