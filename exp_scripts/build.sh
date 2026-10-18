#!/bin/bash
#
# 独立编译脚本 - 按当前 config.mk 配置编译项目
#
# 从 run_experiment.sh 的编译逻辑剥离而来, 供各实验脚本复用:
#   exp_scripts/build.sh                     # 增量编译默认目标 all (二进制: bin/image_dedup)
#   exp_scripts/build.sh -c                  # 先 make clean 再全量编译
#   exp_scripts/build.sh -j <N>              # 并行任务数 (默认: nproc)
#   exp_scripts/build.sh -t <target>         # 指定 make 目标 (默认 all, 例如 bench_restore)
#   exp_scripts/build.sh -n                  # 不自动 clean (默认透传 METHOD= 时先 clean)
#   exp_scripts/build.sh -v                  # 实时显示完整编译输出 (默认静默)
#   exp_scripts/build.sh METHOD=3 [VAR=v ..] # 透传 make 变量 (METHOD= 会自动先 clean)
#
# 说明:
#   - 可调参数 (METHOD/NUM_FEATURES/...) 统一读自 config.mk, 调参只改配置文件;
#   - ITEM_TABLE_MAX_MEMORY 默认自动探测 (机器内存 70% - 5GiB, 下限 1GiB),
#     也可显式传入: exp_scripts/build.sh ITEM_TABLE_MAX_MEMORY=<字节数>;
#   - 宏变化自动生效: Makefile 的编译配置戳 (obj/.build_flags) 覆盖全部 -D 宏,
#     修改 config.mk 或命令行 VAR= 覆盖后都会自动检测并全量重编 (无需手动 clean)。
#     覆盖 METHOD= 时本脚本仍先 clean, 属冗余保险 (旧版戳不随命令行覆盖更新时的
#     历史遗留), 保留以兼容旧习惯。

set -euo pipefail

# ==================== 函数定义 ====================

usage() {
    echo "用法: $0 [-c] [-j <N>] [-t <target>] [VAR=value ...]"
    echo "选项:"
    echo "  -c            先 make clean 再编译"
    echo "  -j <N>        并行编译任务数 (默认: nproc)"
    echo "  -t <target>   make 目标 (默认: all, 可选 bench_restore 等)"
    echo "  -n            不自动 clean (默认透传 METHOD= 时会先 make clean)"
    echo "  -v            实时显示完整编译输出 (默认: 静默, 失败时才回显错误尾部)"
    echo "  -h            显示帮助"
    echo "其余参数原样透传给 make (如 METHOD=3 ITEM_TABLE_MAX_MEMORY=...)"
    exit 0
}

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

# ==================== 主逻辑 ====================

TARGET="all"
JOBS="$(nproc 2>/dev/null || echo 4)"
DO_CLEAN=0
NO_CLEAN=0
VERBOSE=0

while getopts "cj:nt:vh" opt; do
    case $opt in
        c) DO_CLEAN=1 ;;
        j) JOBS="$OPTARG" ;;
        n) NO_CLEAN=1 ;;
        t) TARGET="$OPTARG" ;;
        v) VERBOSE=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 脚本位于 exp_scripts/, 编译在项目根目录进行
cd "$(dirname "$0")/.."

# 依赖检查
for cmd in make gcc pkg-config; do
    if ! command -v "$cmd" &> /dev/null; then
        echo "错误: 缺少依赖命令 '$cmd'"
        exit 1
    fi
done

MAKE_ARGS=("$@")

# 透传 METHOD= 时自动 clean: make 不跟踪宏变化, 增量编译会沿用旧二进制
AUTO_CLEAN=0
for arg in "${MAKE_ARGS[@]}"; do
    case "$arg" in
        METHOD=*) AUTO_CLEAN=1 ;;
    esac
done

# ITEM_TABLE_MAX_MEMORY 未显式给出时自动探测
HAS_ITEM_TABLE=0
for arg in "${MAKE_ARGS[@]}"; do
    case "$arg" in
        ITEM_TABLE_MAX_MEMORY=*) HAS_ITEM_TABLE=1 ;;
    esac
done
if [ "${HAS_ITEM_TABLE}" -eq 0 ]; then
    item_table_max_memory=$(detect_item_table_max_memory)
    MAKE_ARGS+=("ITEM_TABLE_MAX_MEMORY=${item_table_max_memory}")
    echo "ITEM_TABLE_MAX_MEMORY=${item_table_max_memory} bytes (自动探测: 机器内存的 70% - 5GiB)"
fi

if [ "${DO_CLEAN}" -eq 1 ] || { [ "${AUTO_CLEAN}" -eq 1 ] && [ "${NO_CLEAN}" -eq 0 ]; }; then
    echo "[build] make clean"
    make clean > /dev/null
fi

# 默认静默编译: make 输出写入临时日志, 仅失败时回显最后 30 行; -v 实时全量输出
echo "[build] make -j${JOBS} ${TARGET} ${MAKE_ARGS[*]}"
if [ "${VERBOSE}" = 1 ]; then
    if ! make -j"${JOBS}" "${TARGET}" "${MAKE_ARGS[@]}"; then
        echo "[build] 编译失败 (目标: ${TARGET})" >&2
        exit 1
    fi
else
    MAKE_LOG="$(mktemp)"
    trap 'rm -f "${MAKE_LOG}"' EXIT
    if ! make -j"${JOBS}" "${TARGET}" "${MAKE_ARGS[@]}" > "${MAKE_LOG}" 2>&1; then
        echo "[build] 编译失败 (目标: ${TARGET}), 最后 30 行输出:" >&2
        tail -30 "${MAKE_LOG}" >&2
        exit 1
    fi
    rm -f "${MAKE_LOG}"
    trap - EXIT
fi

if [ "${DO_CLANGD:-0}" -eq 1 ]; then
    echo "[build] 重新生成 .clangd"
    make clangd > /dev/null
fi

echo "[build] 编译完成 (目标: ${TARGET})"
