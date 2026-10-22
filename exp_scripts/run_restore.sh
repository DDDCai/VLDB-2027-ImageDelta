#!/bin/bash
#
# 独立恢复脚本 - 支持两种运行模式
#
# 1) 批量恢复 (默认): 调用 bin/image_dedup -r 递归恢复 cmp 目录/单个 cmp:
#      exp_scripts/run_restore.sh -d <cmp目录|单个.cmp> -o <恢复输出目录>
# 2) bench_restore (单图恢复时延基准, 箱线图统计):
#      exp_scripts/run_restore.sh -B -d <cmp目录|单个.cmp> [-o <恢复输出目录>] \
#          [-i <原图数据集目录>] [-c <csv>] [-s <summary>] \
#          [-n <每图重复>] [-w <预热遍数>] [-b <base图数|auto>] [-j]
#      -B 下 -o 可省略: 省略即不重编码/不落盘, 恢复止于像素 (imdedup 等
#      无损方法的实验口径); 需要恢复 jpg 供 iqa 时再给 -o。
#
# 恢复统一口径 "解码出像素": imdedup 的 cmp 恢复产物是 DCT; 省略 -o 时
# bench 在 IDCT 出像素后即结束 (不重编码 JPEG、不落盘), 给 -o 时保持常规
# 恢复语义 (恢复 jpg 供 iqa)。仅作 base 的未压缩图给出 -i 后逐张从原
# JPEG 解码出像素并计时, 计入 [含 base] 与 [仅 base] (不再按 0ms 计)。
#
# 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样不一致
# 等), 压缩端对同一批图同样跳过 (不计入数据集); bench 对这些 base 原图
# 只告警并从统计中跳过, 不判为流水线失败 (summary 的 fail 字段仍如实记录);
# 仅当给了 -i 却一张 base 都解不出时才以非 0 退出。
#
# bench 统计三段口径 (summary 同文件三段):
#   [含 base]   样本 = 被压缩 cmp 解码到像素的时延 + 仅作 base 的未压缩图
#               从原 JPEG 解码到像素的时延 (-i 时实测; 未给 -i 按 0ms 占位),
#               即完整数据集口径;
#   [不含 base] 仅被压缩 cmp 的单图恢复时延 (键名加 nonbase_ 前缀);
#   [仅 base]   仅保留原图 JPEG 解码到像素 (键名加 base_ 前缀, 归因段)。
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
ORIG_DIR=""                 # -i: 原图数据集目录 (bench 定位 base 并解码计时)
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
    echo "    $0 -B -d <cmp目录|单个.cmp> [-o <恢复输出目录>] [-i <原图目录>] [-c <csv>] [-s <summary>] [-n <每图重复>] [-w <预热遍数>] [-b <base图数|auto>]"
    echo "选项:"
    echo "  -d <路径>     输入: cmp 数据集目录 (递归收集 .cmp) 或单个 .cmp 文件 (必须)"
    echo "  -o <目录>     恢复输出目录 (批量恢复必须; -B 可省略 = 不落盘, 止于像素)"
    echo "  -i <目录>     [bench] 原图数据集目录: 定位仅作 base 的未压缩图并逐张"
    echo "                JPEG 解码出像素计时 (未给时 base 仍按 0ms 占位)"
    echo "  -B            bench_restore 模式 (默认: 批量恢复模式)"
    echo "  -c <csv>      [bench] 逐样本明细 CSV (默认: 不生成)"
    echo "  -s <summary>  [bench] 箱线图统计 summary (默认: 不生成)"
    echo "  -n <次数>     [bench] 每张图重复恢复次数 (默认: 1)"
    echo "  -w <遍数>     [bench] 预热遍数 (默认: 0 不预热)"
    echo "  -b <张数>     [bench] 仅作 base 的未压缩图张数: 给 -i 时逐张解码出"
    echo "                像素并计时 (无 base_images.txt 时亦作差集定位与校验);"
    echo "                未给 -i 时按 0ms 占位计入含 base 段。"
    echo "                默认 auto: 从 <输入>/compress.log 解析, 解析不到按 0 计;"
    echo "                显式给数字则覆盖, -b 0 关闭 (仅统计 cmp)"
    echo "  -j            [bench] jxl-base 模式: 同时收集并实测 .jxl base 的解码"
    echo "                恢复时延 (读文件+JXL解码+落盘)。口径与默认模式同构:"
    echo "                含 base = 全体 (cmp+jxl + 保留原图, 全部实测),"
    echo "                不含 base = 非base (cmp+jxl), 另附仅 base 与仅 jxl 段"
    echo "  -h            显示帮助"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:o:i:Bc:s:n:w:b:jh" opt; do
    case $opt in
        d) INPUT="$OPTARG" ;;
        o) OUT_DIR="$OPTARG" ;;
        i) ORIG_DIR="$OPTARG" ;;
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
# -B 模式可省略 -o (不重编码/不落盘, 恢复止于像素); 批量恢复必须给 -o
if [ -z "${INPUT}" ] || { [ "${BENCH}" = 0 ] && [ -z "${OUT_DIR}" ]; } ||
   { [ "${BENCH}" = 1 ] && [ "${JXL_MODE}" = 1 ] && [ -z "${OUT_DIR}" ]; }; then
    echo "错误: -d 指定输入 (-d) 必须; 批量恢复与 -B -j 需 -o 指定恢复输出目录"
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

    # 清空重建输出目录 (仅落盘模式): bench 统计不依赖输出目录, 但流水线中
    # 该目录会被 iqa 使用, 残留的旧恢复图会被误评分
    if [ -n "${OUT_DIR}" ]; then
        rm -rf "${OUT_DIR}"
        mkdir -p "${OUT_DIR}"
    fi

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

    BENCH_CMD=("${BENCH_BIN}" -d "${INPUT}")
    if [ -n "${OUT_DIR}" ]; then BENCH_CMD+=(-o "${OUT_DIR}"); fi
    if [ -n "${ORIG_DIR}" ]; then BENCH_CMD+=(-i "${ORIG_DIR}"); fi
    if [ -n "${CSV}" ]; then BENCH_CMD+=(-c "${CSV}"); fi
    if [ -n "${SUMMARY}" ]; then BENCH_CMD+=(-s "${SUMMARY}"); fi
    if [ -n "${REPS}" ]; then BENCH_CMD+=(-n "${REPS}"); fi
    if [ -n "${WARM}" ]; then BENCH_CMD+=(-w "${WARM}"); fi
    if [ "${JXL_MODE}" = 1 ]; then BENCH_CMD+=(-j); fi
    if [ "${BASE_N}" -gt 0 ]; then BENCH_CMD+=(-b "${BASE_N}"); fi

    echo "模式: bench_restore (单图恢复时延基准)$( [ "${JXL_MODE}" = 1 ] && echo ' [jxl-base 模式]' )"
    echo "输入: ${INPUT}"
    if [ -n "${OUT_DIR}" ]; then
        echo "输出: ${OUT_DIR}"
    else
        echo "输出: (不落盘, 恢复止于像素)"
    fi
    if [ -n "${ORIG_DIR}" ]; then
        echo "base 图: ${BASE_N} 张 (仅作 base 的未压缩图, 从原 JPEG 解码出像素并计时; 来源: ${BASE_SRC})"
    else
        echo "base 图: ${BASE_N} 张 (仅作 base 的未压缩图, 未给 -i 时按 0ms 占位; 来源: ${BASE_SRC})"
    fi
    echo "[bench] 运行..."
    time "${BENCH_CMD[@]}"

    if [ -n "${CSV}" ]; then echo "明细 CSV:     ${CSV}"; fi
    if [ -n "${SUMMARY}" ]; then echo "统计 summary: ${SUMMARY} (含 base / 不含 base / 仅 base 三段)"; fi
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
