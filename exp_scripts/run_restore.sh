#!/bin/bash
#
# 独立恢复脚本 - 支持两种运行模式
#
# 1) 批量恢复 (默认): 调用 bin/image_dedup -r 递归恢复 cmp 目录/单个 cmp:
#      exp_scripts/run_restore.sh -d <cmp目录|单个.cmp> -o <恢复输出目录>
# 2) bench_restore (单图恢复时延基准, 箱线图统计):
#      exp_scripts/run_restore.sh -B -d <cmp目录|单个.cmp> -o <恢复输出目录> \
#          [-c <csv>] [-s <summary>] [-n <每图重复>] [-w <预热遍数>]
#
# 从 run_experiment.sh 的恢复逻辑剥离而来, 供各实验脚本复用。
# 运行时自动 cd 到项目根目录, 相对路径均按项目根解析。

set -euo pipefail

# 脚本所在目录 (exp_scripts/), 用于定位同级脚本
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ==================== 配置区 ====================

INPUT=""                    # -d: cmp 数据集目录 (递归) 或单个 .cmp
OUT_DIR=""                  # -o: 恢复输出目录
BENCH=0                     # 1 = bench_restore 模式
RESTORE_BIN="./bin/image_dedup"
BENCH_BIN="./bin/bench_restore"

# bench 模式选项
CSV=""                      # 逐样本明细 csv (默认: <输出>/bench_samples.csv)
SUMMARY=""                  # 箱线图统计 summary (默认: <输出>/bench_summary.txt)
REPS=""                     # 每图重复次数 (默认: 1)
WARM=""                     # 预热遍数, 0 关闭 (默认: 1)

# ==================== 函数定义 ====================

usage() {
    echo "用法:"
    echo "  批量恢复 (默认):"
    echo "    $0 -d <cmp目录|单个.cmp> -o <恢复输出目录>"
    echo "  bench_restore (单图恢复时延基准):"
    echo "    $0 -B -d <cmp目录|单个.cmp> -o <恢复输出目录> [-c <csv>] [-s <summary>] [-n <每图重复>] [-w <预热遍数>]"
    echo "选项:"
    echo "  -d <路径>     输入: cmp 数据集目录 (递归收集 .cmp) 或单个 .cmp 文件 (必须)"
    echo "  -o <目录>     恢复输出目录 (必须)"
    echo "  -B            bench_restore 模式 (默认: 批量恢复模式)"
    echo "  -c <csv>      [bench] 逐样本明细 CSV (默认: 不生成)"
    echo "  -s <summary>  [bench] 箱线图统计 summary (默认: 不生成)"
    echo "  -n <次数>     [bench] 每张图重复恢复次数 (默认: 1)"
    echo "  -w <遍数>     [bench] 预热遍数 (默认: 0 不预热)"
    echo "  -h            显示帮助"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:o:Bc:s:n:w:h" opt; do
    case $opt in
        d) INPUT="$OPTARG" ;;
        o) OUT_DIR="$OPTARG" ;;
        B) BENCH=1 ;;
        c) CSV="$OPTARG" ;;
        s) SUMMARY="$OPTARG" ;;
        n) REPS="$OPTARG" ;;
        w) WARM="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 脚本位于 exp_scripts/, cd 到项目根目录 (相对路径按项目根解析)
cd "$(dirname "$0")/.."

# ---- 公共参数校验 ----
if [ -z "${INPUT}" ] || [ -z "${OUT_DIR}" ]; then
    echo "错误: 必须通过 -d 指定输入 (-d), -o 指定恢复输出目录 (-o)"
    exit 1
fi

if [ "${BENCH}" = 1 ]; then
    # ==================== bench_restore 模式 ====================
    if [ ! -e "${INPUT}" ]; then
        echo "错误: 输入不存在: ${INPUT}"
        exit 1
    fi

    # 二进制缺失时自动编译 (build.sh -t bench_restore)
    if [ ! -x "${BENCH_BIN}" ]; then
        echo "未找到 ${BENCH_BIN}, 自动编译 bench_restore..."
        "${SCRIPT_DIR}/build.sh" -t bench_restore
    fi

    # 与批量恢复一致: 清空重建输出目录。bench 统计虽不依赖输出目录
    # (时延来自进程内计时, 输出文件为覆盖写), 但流水线中该目录会被
    # iqa 使用, 残留的旧恢复图会被误评分
    rm -rf "${OUT_DIR}"
    mkdir -p "${OUT_DIR}"

    BENCH_CMD=("${BENCH_BIN}" -d "${INPUT}" -o "${OUT_DIR}")
    if [ -n "${CSV}" ]; then BENCH_CMD+=(-c "${CSV}"); fi
    if [ -n "${SUMMARY}" ]; then BENCH_CMD+=(-s "${SUMMARY}"); fi
    if [ -n "${REPS}" ]; then BENCH_CMD+=(-n "${REPS}"); fi
    if [ -n "${WARM}" ]; then BENCH_CMD+=(-w "${WARM}"); fi

    echo "模式: bench_restore (单图恢复时延基准)"
    echo "输入: ${INPUT}"
    echo "输出: ${OUT_DIR}"
    echo "[bench] 运行..."
    time "${BENCH_CMD[@]}"

    if [ -n "${CSV}" ]; then echo "明细 CSV:     ${CSV}"; fi
    if [ -n "${SUMMARY}" ]; then echo "统计 summary: ${SUMMARY}"; fi
else
    # ==================== 批量恢复模式 ====================
    if [ ! -x "${RESTORE_BIN}" ]; then
        echo "错误: 恢复二进制不存在或不可执行: ${RESTORE_BIN} (请先 exp_scripts/build.sh 编译)"
        exit 1
    fi
    if [ ! -e "${INPUT}" ]; then
        echo "错误: 输入不存在: ${INPUT}"
        exit 1
    fi

    # 清理并准备输出目录 (保证从干净状态开始)
    rm -rf "${OUT_DIR}"
    mkdir -p "${OUT_DIR}"

    RESTORE_LOG="${OUT_DIR}/restore.log"
    echo "模式: 批量恢复"
    echo "输入: ${INPUT}"
    echo "输出: ${OUT_DIR}"
    echo "[1/2] 恢复... (日志: ${RESTORE_LOG})"
    time "${RESTORE_BIN}" -r "${INPUT}" "${OUT_DIR}" > "${RESTORE_LOG}" 2>&1

    echo "[2/2] 统计..."
    cmp_count=$(find "${INPUT}" -name '*.cmp' 2>/dev/null | wc -l)
    jpg_count=$(find "${OUT_DIR}" -name '*.jpg' | wc -l)

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ CMP 输入数:   ${cmp_count}"
    echo "  │ 恢复 JPG 数:  ${jpg_count}"
    echo "  └───────────────────────────────────────────────┘"
    echo ""
    echo "日志: ${RESTORE_LOG}"
fi
