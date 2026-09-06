#!/bin/bash
#
# chain_len 完整实验流水线: 测试差量链最大层数 (CHAIN_MAX_DEPTH) 的影响
#   逐链条长度 (build -> compress (auto) -> restore/bench (单图时延统计)
#              -> restore/batch (批量恢复整体耗时) -> iqa)
#
# 与 compress_mode.sh 的区别:
#   - 变量维度由压缩策略换为 CHAIN_MAX_DEPTH: 编译期宏, 每轮全量重编
#   - 压缩策略固定 auto
#   - 每轮压缩后恢复两次: bench_restore (单图时延箱线图) 与批量恢复
#     (image_dedup -r, 整体耗时); 两者只是恢复过程不一样、结果一致,
#     故 iqa 只对 bench 恢复输出评估一次
#
# 用法:
#   exp_scripts/chain_len/chain_len.sh -q <iqa方法> [-i <数据集目录>]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 目录布局 (均位于 EXP_DIR 下):
#   output/chain_len/<数据集>/        压缩输出 (cmp + base 原图, 每轮运行时重建)
#   restore/chain_len/<数据集>/       bench 恢复输出 (恢复 jpg, 供 iqa, 每轮运行时重建)
#   restore_batch/chain_len/<数据集>/ 批量恢复输出 (仅供耗时统计, 每轮运行时重建)
#   compress_results/d<深度>/<数据集>/  压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   restore_results/d<深度>/<数据集>.txt       bench 恢复时延箱线图统计 summary (不生成 csv)
#   restore_results/d<深度>/<数据集>_batch_time.txt  批量恢复整体耗时
#   iqa_results/d<深度>/<数据集>.txt           iqa 评估输出
#   (深度 = CHAIN_DEPTHS 数组内容, 默认 2..7; 数据集 = 输入目录 basename)

set -euo pipefail

# 脚本位于 exp_scripts/chain_len/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/mix"   # 自恰的完整数据集 (原图 + 派生图同在一棵目录树)
CHAIN_DEPTHS=(2 3 4 5 6 7)            # 依次测试的差量链最大层数 (编译期宏)
COMPRESS_MODE="auto"                  # 压缩策略 (固定 auto)
IQA_METHOD=""                         # iqa 方法 psnr|ssim|alex|vgg|squeeze|diff (用户指定)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH    差量链最大层数 (链条长度), 每轮由 CHAIN_DEPTHS 逐个替换
#   NUM_FEATURES=16    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回)
BUILD_FIXED_ARGS=(METHOD=10 NUM_FEATURES=16 DELTA_QUANT_DIV=10)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 -q <iqa方法> [-i <数据集目录>]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须)"
    echo "  -i <目录>     自恰的完整数据集目录 (默认: \${HOME}/data/syn_oi/mix,"
    echo "                原图与派生图同在一棵目录树内, 直接作为压缩输入)"
    echo "  -h            显示帮助"
    echo "说明: 对 CHAIN_MAX_DEPTH = 2/3/4/5/6/7 各执行一遍完整流水线"
    echo "      (链条长度集合见脚本配置区 CHAIN_DEPTHS 数组, 压缩策略固定 auto);"
    echo "      每轮压缩后恢复两次 (bench 单图时延 + 批量整体耗时),"
    echo "      两次恢复结果一致, iqa 只评一次"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), compress_results /"
    echo "                restore_results / iqa_results (内按链条深度分目录) /"
    echo "                output / restore / restore_batch 等均建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "q:i:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        i) INPUT_DIR="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
INPUT_DIR="$(abspath "${INPUT_DIR}")"
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi
if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: 数据集目录不存在: ${INPUT_DIR}"
    exit 1
fi

# 数据集名 (输出目录层级用): 取输入目录 basename
DS_NAME="$(basename "${INPUT_DIR}")"

# 共享目录: 压缩/恢复输出为中间产物, 每轮 (每深度) 运行时重建
COMPRESS_OUT="${EXP_DIR}/output/chain_len"
RESTORE_OUT="${EXP_DIR}/restore/chain_len"
RESTORE_BATCH_OUT="${EXP_DIR}/restore_batch/chain_len"
# 结果根: 内部按链条深度 (d2/d3/...) 再分一级, 不同深度结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"
RESTORE_RESULTS_ROOT="${EXP_DIR}/restore_results"
IQA_RESULTS_ROOT="${EXP_DIR}/iqa_results"

mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" "${RESTORE_BATCH_OUT}" \
         "${COMPRESS_RESULTS_ROOT}" "${RESTORE_RESULTS_ROOT}" "${IQA_RESULTS_ROOT}"

echo "链条长度: ${CHAIN_DEPTHS[*]}"
echo "压缩策略: ${COMPRESS_MODE}"
echo "IQA 方法: ${IQA_METHOD}"
echo "数据集:   ${INPUT_DIR} (名: ${DS_NAME})"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 链条长度循环 (每个深度全量重编后完整跑一遍流水线) ----
for depth in "${CHAIN_DEPTHS[@]}"; do
    COMPRESS_RESULTS="${COMPRESS_RESULTS_ROOT}/d${depth}"
    RESTORE_RESULTS="${RESTORE_RESULTS_ROOT}/d${depth}"
    IQA_RESULTS="${IQA_RESULTS_ROOT}/d${depth}"
    mkdir -p "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"

    echo ""
    echo "############################################################"
    echo "#  链条长度: CHAIN_MAX_DEPTH=${depth}"
    echo "############################################################"

    # [1/5] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
    # 换深度必须全量重编才能生效), 并保持 bench_restore 二进制一致
    echo "[1/5] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=${depth}, NUM_FEATURES=16, DELTA_QUANT_DIV=10)..."
    "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" CHAIN_MAX_DEPTH="${depth}"
    # 补编 bench_restore: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带删除
    # 上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编 bench_restore.o 并链接
    "${EXP_SCRIPTS}/build.sh" -t bench_restore CHAIN_MAX_DEPTH="${depth}" NUM_FEATURES=16 DELTA_QUANT_DIV=10

    # [2/5] 压缩: 输入即自恰数据集本身 (EXP_STATS_DIR 把压缩实验日志重定向到
    # compress_results/d<深度>/<数据集>/)
    echo "[2/5] [compress] ${DS_NAME} (策略: ${COMPRESS_MODE})"
    EXP_STATS_DIR="${COMPRESS_RESULTS}/${DS_NAME}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${INPUT_DIR}" \
        -o "${COMPRESS_OUT}/${DS_NAME}" -m "${COMPRESS_MODE}"

    # [3/5] 恢复一: bench 法统计单图恢复时延 (不生成 csv, summary 输出到 restore_results/d<深度>/)
    echo "[3/5] [restore/bench] ${DS_NAME}"
    "${EXP_SCRIPTS}/run_restore.sh" -B \
        -d "${COMPRESS_OUT}/${DS_NAME}" \
        -o "${RESTORE_OUT}/${DS_NAME}" \
        -s "${RESTORE_RESULTS}/${DS_NAME}.txt"

    # [4/5] 恢复二: 批量恢复 (image_dedup -r) 测整体耗时, 耗时落
    # restore_results/d<深度>/<数据集>_batch_time.txt
    # (文件内两段 real/user/sys: 第一段 = 恢复进程本身, 第二段 = run_restore.sh 整体)
    echo "[4/5] [restore/batch] ${DS_NAME}"
    BATCH_TIME_FILE="${RESTORE_RESULTS}/${DS_NAME}_batch_time.txt"
    {
        echo "# 批量恢复耗时 (CHAIN_MAX_DEPTH=${depth}, 数据集: ${DS_NAME})" >&2
        echo "# 第一段 real/user/sys = image_dedup -r 恢复进程本身, 第二段 = run_restore.sh 整体 (含统计)" >&2
        time "${EXP_SCRIPTS}/run_restore.sh" -d "${COMPRESS_OUT}/${DS_NAME}" \
            -o "${RESTORE_BATCH_OUT}/${DS_NAME}"
    } 2> "${BATCH_TIME_FILE}"
    echo "  耗时: ${BATCH_TIME_FILE}"

    # [5/5] iqa: bench 恢复输出 vs 原始数据集 (输入目录本身), 结果落
    # iqa_results/d<深度>/<数据集>.txt (批量恢复输出内容与之相同, 只评一次)
    echo "[5/5] [iqa] ${DS_NAME} (方法: ${IQA_METHOD})"
    "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}/${DS_NAME}" -o "${INPUT_DIR}" -m "${IQA_METHOD}" \
        > "${IQA_RESULTS}/${DS_NAME}.txt" 2>&1
    echo "  结果: ${IQA_RESULTS}/${DS_NAME}.txt"
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
echo "============================================================"
