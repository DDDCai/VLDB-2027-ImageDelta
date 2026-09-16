#!/bin/bash
#
# syn_oi (dct) 压缩实验流水线: 逐方法 x 逐数据集, 只跑压缩 (不做 restore / iqa)
#
# 数据集布局 (INPUT_DIR 下, 1 个 base 文件夹 + 16 个 target 数据集):
#   openimages_validation_low/    base 图 (原始未编辑图, 压缩时充当去重链的 base)
#   <q>_<edit>/                   target 图 (16 个测试数据集; q ∈ {0,5,10,20} 质量下降,
#                                 edit ∈ {reencode-none,corner,small,large} 编辑类型)
#
# 运行方式 (逐 target 数据集):
#   每个 target 运行前整体移入 base 文件夹 (compress 输入 = base 文件夹, 递归扫描
#   全部 jpg: base 图 mtime 老先入库, target 图随后匹配), 压缩结束立即移出还原;
#   脚本注册 EXIT trap 兜底: 中途失败 / Ctrl-C 也会把 target 移出 base 文件夹。
#
# 用法:
#   exp_scripts/syn_oi_dct/syn_oi_dct.sh [-i <数据集根目录>]
#       [-d <数据集名>[,<数据集名>...]] [-M <方法>[,<方法>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 方法 (METHODS 数组, 见配置区; 每换一个方法全量重编一次):
#   compass  METHOD=10, 压缩策略 auto, NUM_FEATURES=32, CHAIN_MAX_DEPTH=8, DELTA_QUANT_DIV=10
#   imdedup  METHOD=3  (DCT块去重 + zstd, 无损基线), 其余编译参数与 compass 对齐
#
# 目录布局 (均位于 EXP_DIR 下, 按方法/数据集分目录, 互不覆盖):
#   output/syn_oi_dct/                 压缩输出 (中间产物, 不按数据集保留: 全部数据集
#                                      共用一份, 由 run_compress.sh 每次运行前清空重建)
#   compress_results/<方法>/<数据集>/  压缩实验报告 (经 EXP_STATS_DIR 从 exp_results
#                                      重定向, 名如 <时间>+<方法>+<策略>.txt)
#   compress_results/<方法>/<数据集>/console.log
#                                      run_compress.sh 的统计框图与耗时 (终端输出留档)

set -euo pipefail

# 脚本位于 exp_scripts/syn_oi_dct/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/dct"       # 数据集根目录 (其下含 base 文件夹与 16 个 target)
BASE_NAME="openimages_validation_low"     # base 文件夹名 (target 运行时移入其中)

# 16 个 target 数据集 (顺序即执行顺序; -d 可从中挑选, 见 usage)
TARGETS=(
    "0_reencode-none"
    "0_corner"
    "0_small"
    "0_large"
    "5_reencode-none"
    "5_corner"
    "5_small"
    "5_large"
    "10_reencode-none"
    "10_corner"
    "10_small"
    "10_large"
    "20_reencode-none"
    "20_corner"
    "20_small"
    "20_large"
)

METHODS=(compass imdedup)                 # 依次执行的方法 (全量重编一次后跑全部 target)
COMPRESS_MODE="auto"                      # 压缩策略 (-m; compass 动态选择, imdedup 不区分)

# 共享编译参数 (透传给 build.sh 的 make 变量, METHOD 由 build_for_method 按方法指定):
#   NUM_FEATURES=32    每张图提取的特征个数
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   DELTA_QUANT_DIV=10 选择性差量量化系数 (imdedup 路径不使用, 为参数一致保留)
BUILD_COMMON_ARGS=(NUM_FEATURES=32 CHAIN_MAX_DEPTH=8 DELTA_QUANT_DIV=10)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-i <数据集根目录>] [-d <数据集名>[,<数据集名>...]] [-M <方法>[,<方法>...]]"
    echo "选项:"
    echo "  -i <目录>     数据集根目录 (默认: \${HOME}/data/syn_oi/dct, 其下含 base"
    echo "                文件夹 ${BASE_NAME} 与 16 个 target 数据集)"
    echo "  -d <名称>     target 数据集名, 逗号分隔可多个 (默认: all = 全部 16 个):"
    echo "                ${TARGETS[*]}"
    echo "  -M <方法>     方法名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    echo "                ${METHODS[*]}"
    echo "  -h            显示帮助"
    echo "说明: 每个方法全量重编一次, 再对每个 target 执行一次压缩:"
    echo "      先把 target 文件夹移入 base 文件夹, 压缩后移出还原, 只统计压缩,"
    echo "      不做恢复与 iqa"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 压缩输出为中间产物"
    echo "                (output, 全部数据集共用, 每次运行前清空重建), 实验报告"
    echo "                按 方法/数据集 分目录 (compress_results) 保留"
    exit 0
}

# 按方法全量重编 (build.sh 检测到 METHOD= 会自动 clean)
build_for_method() {
    case "$1" in
        compass)  # METHOD=10 Compass (旋转/翻转自适应)
            "${EXP_SCRIPTS}/build.sh" METHOD=10 "${BUILD_COMMON_ARGS[@]}" ;;
        imdedup)  # METHOD=3 IMDedup (DCT块去重 + zstd)
            "${EXP_SCRIPTS}/build.sh" METHOD=3 "${BUILD_COMMON_ARGS[@]}" ;;
        *)
            echo "错误: 未知方法 '$1' (可选: ${METHODS[*]})" >&2
            exit 1 ;;
    esac
}

# 当前已移入 base 文件夹的 target 名 (空 = 未移入; 供 EXIT trap 兜底还原)
TARGET_MOVED=""

# 把 target 文件夹移入 base 文件夹 (compress 输入即 base 文件夹)
move_target_in() {
    local name="$1"
    local src="${INPUT_DIR}/${name}"
    local dst="${BASE_DIR}/${name}"

    if [ ! -d "${src}" ]; then
        echo "错误: target 数据集目录不存在: ${src}" >&2
        exit 1
    fi
    if [ -e "${dst}" ]; then
        echo "错误: base 文件夹内已存在同名目录: ${dst}" >&2
        echo "      可能是上次异常退出 (如 SIGKILL) 的残留, 请先手动移回:" >&2
        echo "      mv \"${dst}\" \"${INPUT_DIR}/\"" >&2
        exit 1
    fi

    mv "${src}" "${BASE_DIR}/"
    TARGET_MOVED="${name}"
}

# 把 target 文件夹移出 base 文件夹 (还原到 INPUT_DIR 下)
move_target_out() {
    if [ -z "${TARGET_MOVED}" ]; then
        return 0
    fi
    local moved="${BASE_DIR}/${TARGET_MOVED}"
    if [ -d "${moved}" ]; then
        mv "${moved}" "${INPUT_DIR}/"
    fi
    TARGET_MOVED=""
}

# EXIT trap: 无论正常结束还是中途失败, 都保证 target 不在 base 文件夹里过夜
cleanup_on_exit() {
    if [ -n "${TARGET_MOVED}" ]; then
        echo ""
        echo "[清理] 退出前把 '${TARGET_MOVED}' 移出 base 文件夹..."
        move_target_out
    fi
}
trap cleanup_on_exit EXIT
trap 'exit 130' INT TERM HUP

# 统计目录下实验报告 (*.txt) 个数, 用于确认本轮确实产出了新报告
count_reports() {
    find "$1" -maxdepth 1 -name '*.txt' -type f 2>/dev/null | wc -l
}

# ==================== 主逻辑 ====================

TARGET_RAW=""
METHOD_RAW=""
while getopts "i:d:M:h" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        d) TARGET_RAW="$OPTARG" ;;
        M) METHOD_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
INPUT_DIR="$(abspath "${INPUT_DIR}")"
BASE_DIR="${INPUT_DIR}/${BASE_NAME}"

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部 16 个 target
SELECTED_TARGETS=()
if [ -n "${TARGET_RAW}" ] && [ "${TARGET_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_TARGETS <<< "${TARGET_RAW}"
else
    SELECTED_TARGETS=("${TARGETS[@]}")
fi

# 解析 -M: 逗号分隔展开为数组, "all" 或空 = 全部方法
SELECTED_METHODS=()
if [ -n "${METHOD_RAW}" ] && [ "${METHOD_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_METHODS <<< "${METHOD_RAW}"
else
    SELECTED_METHODS=("${METHODS[@]}")
fi

# 校验数据集名 / 方法名与路径 (尽早失败, 避免长编译后才发现输入有问题)
for name in "${SELECTED_TARGETS[@]}"; do
    known=0
    for t in "${TARGETS[@]}"; do
        if [ "${t}" = "${name}" ]; then known=1; break; fi
    done
    if [ "${known}" -eq 0 ]; then
        echo "错误: 未知数据集 '${name}' (可选: ${TARGETS[*]} 或 all)" >&2
        exit 1
    fi
    if [ ! -d "${INPUT_DIR}/${name}" ]; then
        echo "错误: target 数据集目录不存在: ${INPUT_DIR}/${name}" >&2
        exit 1
    fi
done
for method in "${SELECTED_METHODS[@]}"; do
    known=0
    for m in "${METHODS[@]}"; do
        if [ "${m}" = "${method}" ]; then known=1; break; fi
    done
    if [ "${known}" -eq 0 ]; then
        echo "错误: 未知方法 '${method}' (可选: ${METHODS[*]} 或 all)" >&2
        exit 1
    fi
done
if [ ! -d "${BASE_DIR}" ]; then
    echo "错误: base 文件夹不存在: ${BASE_DIR} (可用 -i 指定数据集根目录)" >&2
    exit 1
fi

# 压缩输出: 中间产物不按数据集保留 (空间有限), 全部数据集共用一份,
# 由 run_compress.sh 在每次运行前清空重建; 实验报告按 方法/数据集 分目录保留
COMPRESS_OUT="${EXP_DIR}/output/syn_oi_dct"
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"

mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS_ROOT}"

echo "方法:     ${SELECTED_METHODS[*]}"
echo "压缩策略: ${COMPRESS_MODE}"
echo "数据集:   ${SELECTED_TARGETS[*]}"
echo "base:     ${BASE_DIR}"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 方法循环 (每个方法全量重编一次, 再跑全部 target) ----
for method in "${SELECTED_METHODS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  方法: ${method}"
    echo "############################################################"

    # [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化, 换方法
    # 必须全量重编才能生效)
    echo "[1/2] 编译 (${method}, NUM_FEATURES=32, CHAIN_MAX_DEPTH=8, DELTA_QUANT_DIV=10)..."
    build_for_method "${method}"

    # ---- 内层: target 数据集循环 (移入 base -> compress -> 移出 base) ----
    for name in "${SELECTED_TARGETS[@]}"; do
        RES_DIR="${COMPRESS_RESULTS_ROOT}/${method}/${name}"
        mkdir -p "${RES_DIR}"

        echo ""
        echo "============================================================"
        echo "  [${method}] 数据集: ${name}"
        echo "============================================================"

        # [2/2] 压缩: target 移入 base 文件夹后, 输入即 base 文件夹 (递归扫描,
        # base 图 mtime 更老先入库当 base, target 图随后匹配)
        move_target_in "${name}"

        n_before="$(count_reports "${RES_DIR}")"
        echo "[compress] ${name} (输入: ${BASE_DIR}, 策略: ${COMPRESS_MODE})"
        # EXP_STATS_DIR 把压缩实验报告重定向到 compress_results/<方法>/<数据集>/;
        # 终端统计框图与耗时同时留档到 console.log (pipefail 保证失败能被 set -e 捕获)
        EXP_STATS_DIR="${RES_DIR}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${BASE_DIR}" \
            -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}" 2>&1 | tee "${RES_DIR}/console.log"

        n_after="$(count_reports "${RES_DIR}")"
        if [ "${n_after}" -le "${n_before}" ]; then
            echo "错误: 本轮未产出新的压缩实验报告: ${RES_DIR}" >&2
            exit 1
        fi

        move_target_out "${name}"
        echo "  报告: ${RES_DIR}/ (console.log + 实验报告 *.txt)"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 实验报告位于 ${COMPRESS_RESULTS_ROOT}/<方法>/<数据集>/"
echo "============================================================"
