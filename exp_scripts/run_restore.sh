#!/bin/bash
#
# 独立恢复脚本 - 支持两种运行模式
#
# 1) 批量恢复 (默认): 调用 bin/image_dedup -r 递归恢复 cmp 目录/单个 cmp:
#      exp_scripts/run_restore.sh -d <cmp目录|单个.cmp> -o <恢复输出目录>
# 2) bench_restore (单图恢复时延基准, 箱线图统计):
#      exp_scripts/run_restore.sh -B -d <cmp目录|单个.cmp> -o <恢复输出目录> \
#          [-c <csv>] [-s <summary>] [-n <每图重复>] [-w <预热遍数>] \
#          [-b <base图数|auto>] [-j]
#
# bench 统计两段口径 (summary 同文件两段):
#   [含 base]   样本 = 被压缩 cmp 的单图恢复时延 + 仅作 base 的未压缩图
#               (无差量、不产生 cmp, 恢复时延计 0ms), 即完整数据集口径,
#               与 recompress 类方法 (全部图片都压缩) 对比时口径一致;
#   [不含 base] 仅被压缩 cmp 的单图恢复时延 (旧口径, 键名加 nonbase_ 前缀)。
# base 图数默认 auto: 从 <输入>/compress.log (run_compress.sh 产物) 的
# "总图片数: T (base: B, 非base: M)" 行解析; 解析不到按 0 计 (只有 run_compress.sh
# 的压缩输出目录才有该日志, 单文件输入/手工构造的数据集无日志时退化为旧口径)。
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
BASE_IMGS=""                # 仅作 base 的未压缩图张数: 空|auto = 自动解析, 或显式数字
JXL_MODE=0                  # -j: jxl-base 模式 (同时收集并实测 .jxl base 解码恢复)

# ==================== 函数定义 ====================

# 从 <压缩输出>/compress.log (run_compress.sh 产物) 解析 base 图数
# (仅作 base 的未压缩图数): 依次尝试详细报告行 "Base图片数: N"、
# stdout 行 "总图片数: T (base: N, 非base: M)"、兜底 "未压缩图片数: N"。
# 成功回显数字 (无 base 段的老日志视为失败), 失败返回非 0。
# $1: bench 输入 (cmp 目录, 单文件输入下无日志)
parse_base_images() {
    local log="$1/compress.log"
    [ -f "${log}" ] || return 1
    local n=""
    n=$(sed -n 's/^Base图片数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${log}" | tail -n 1)
    if [ -z "${n}" ]; then
        # 锚定 "(base:" 而非 "base:" (避免贪婪匹配到 "非base:" 的数字)
        n=$(sed -n 's/^总图片数:.*(base:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${log}" | tail -n 1)
    fi
    if [ -z "${n}" ]; then
        n=$(sed -n 's/^未压缩图片数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${log}" | tail -n 1)
    fi
    [ -n "${n}" ] || return 1
    printf '%s' "${n}"
}

usage() {
    echo "用法:"
    echo "  批量恢复 (默认):"
    echo "    $0 -d <cmp目录|单个.cmp> -o <恢复输出目录>"
    echo "  bench_restore (单图恢复时延基准):"
    echo "    $0 -B -d <cmp目录|单个.cmp> -o <恢复输出目录> [-c <csv>] [-s <summary>] [-n <每图重复>] [-w <预热遍数>] [-b <base图数|auto>]"
    echo "选项:"
    echo "  -d <路径>     输入: cmp 数据集目录 (递归收集 .cmp) 或单个 .cmp 文件 (必须)"
    echo "  -o <目录>     恢复输出目录 (必须)"
    echo "  -B            bench_restore 模式 (默认: 批量恢复模式)"
    echo "  -c <csv>      [bench] 逐样本明细 CSV (默认: 不生成)"
    echo "  -s <summary>  [bench] 箱线图统计 summary (默认: 不生成)"
    echo "  -n <次数>     [bench] 每张图重复恢复次数 (默认: 1)"
    echo "  -w <遍数>     [bench] 预热遍数 (默认: 0 不预热)"
    echo "  -b <张数>     [bench] 仅作 base 的未压缩图张数 (恢复时延计 0ms, 计入"
    echo "                summary 含 base 段; 每张按 -n 重复数计样本)。"
    echo "                默认 auto: 从 <输入>/compress.log 解析, 解析不到按 0 计;"
    echo "                显式给数字则覆盖, -b 0 关闭 (仅统计 cmp)"
    echo "  -j            [bench] jxl-base 模式: 同时收集并实测 .jxl base 的解码"
    echo "                恢复时延 (读文件+JXL解码+落盘)。口径与默认模式同构:"
    echo "                含 base = 全体 (cmp+jxl 实测 + 回退jpg 计 0ms, -b 即"
    echo "                回退张数, auto 解析通常为 0); 不含 base = 非base"
    echo "                (cmp+jxl 全实测); 另附仅 jxl 段供代价归因"
    echo "  -h            显示帮助"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:o:Bc:s:n:w:b:jh" opt; do
    case $opt in
        d) INPUT="$OPTARG" ;;
        o) OUT_DIR="$OPTARG" ;;
        B) BENCH=1 ;;
        c) CSV="$OPTARG" ;;
        s) SUMMARY="$OPTARG" ;;
        n) REPS="$OPTARG" ;;
        w) WARM="$OPTARG" ;;
        b) BASE_IMGS="$OPTARG" ;;
        j) JXL_MODE=1 ;;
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

    # base 图数 (0ms 样本, 仅计入含 base 口径): 默认 auto 从
    # <输入>/compress.log 解析; -b <N> 显式覆盖, -b 0 关闭 (仅统计实测)。
    # -j (jxl-base 模式) 下含义 = 回退保留原图张数 (JXL 编码失败回退,
    # 即压缩日志的 Base图片数, 通常为 0); cmp + jxl 均为实测样本
    BASE_N=0
    BASE_SRC=""
    if [ -z "${BASE_IMGS}" ] || [ "${BASE_IMGS}" = "auto" ]; then
        if BASE_N="$(parse_base_images "${INPUT}")"; then
            BASE_SRC="auto (<输入>/compress.log)"
        else
            BASE_N=0
            BASE_SRC="auto: 未取到 <输入>/compress.log 的 base 图数, 按 0 计"
        fi
    else
        BASE_N="${BASE_IMGS}"
        BASE_SRC="指定 (-b ${BASE_IMGS})"
    fi
    case "${BASE_N}" in
        ''|*[!0-9]*)
            echo "错误: base 图数必须为非负整数 (或 auto): ${BASE_IMGS}"
            exit 1
            ;;
    esac

    BENCH_CMD=("${BENCH_BIN}" -d "${INPUT}" -o "${OUT_DIR}")
    if [ -n "${CSV}" ]; then BENCH_CMD+=(-c "${CSV}"); fi
    if [ -n "${SUMMARY}" ]; then BENCH_CMD+=(-s "${SUMMARY}"); fi
    if [ -n "${REPS}" ]; then BENCH_CMD+=(-n "${REPS}"); fi
    if [ -n "${WARM}" ]; then BENCH_CMD+=(-w "${WARM}"); fi
    if [ "${JXL_MODE}" = 1 ]; then BENCH_CMD+=(-j); fi
    if [ "${BASE_N}" -gt 0 ]; then BENCH_CMD+=(-b "${BASE_N}"); fi

    echo "模式: bench_restore (单图恢复时延基准)$( [ "${JXL_MODE}" = 1 ] && echo ' [jxl-base 模式]' )"
    echo "输入: ${INPUT}"
    echo "输出: ${OUT_DIR}"
    echo "base 图: ${BASE_N} 张 (仅作 base 的未压缩图, 计 0ms; 来源: ${BASE_SRC})"
    echo "[bench] 运行..."
    time "${BENCH_CMD[@]}"

    if [ -n "${CSV}" ]; then echo "明细 CSV:     ${CSV}"; fi
    if [ -n "${SUMMARY}" ]; then echo "统计 summary: ${SUMMARY} (含 base / 不含 base 两段)"; fi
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
    jxl_count=$(find "${INPUT}" -name '*.jxl' 2>/dev/null | wc -l)
    jpg_count=$(find "${OUT_DIR}" -name '*.jpg' | wc -l)

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ CMP 输入数:   ${cmp_count}"
    echo "  │ JXL 输入数:   ${jxl_count}"
    echo "  │ 恢复 JPG 数:  ${jpg_count}"
    echo "  └───────────────────────────────────────────────┘"
    echo ""
    echo "日志: ${RESTORE_LOG}"
fi
