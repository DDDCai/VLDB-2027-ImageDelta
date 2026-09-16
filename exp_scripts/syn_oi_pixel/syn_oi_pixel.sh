#!/bin/bash
#
# syn_oi (pixel) 压缩实验流水线: 逐方法 x 逐趟 (rot/fixed) x 逐数据集,
# 只跑压缩 (不做 restore / iqa)
#
# 数据集布局 (INPUT_DIR 下, 1 个原图池 + 32 个 target 数据集):
#   openimages_validation_high/   原图池 (base 原图, 压缩时充当去重参照)
#   <q>_<crop>/                   16 个组合 (rot 趟: 随机旋转+翻转),
#   <q>_<crop>_fixed/             对应 16 个组合 (fixed 趟: 无随机旋转/翻转)
#   q ∈ {0,5,10,20} 质量下降;  crop ∈ {1-32,1-16,1-8,1-4} 裁剪比例
#
# 运行方式 (逐 target 数据集):
#   每个 target 运行前整体移入原图池 (compress 输入 = 原图池, 递归扫描: 池内
#   原图先处理, target 图随后匹配), 压缩结束立即移出还原; 脚本注册 EXIT trap
#   兜底: 中途失败 / Ctrl-C 也会把 target 移出原图池。
#
# 用法:
#   exp_scripts/syn_oi_pixel/syn_oi_pixel.sh [-i <数据集根目录>]
#       [-d <数据集名>[,<数据集名>...]] [-P <趟>[,<趟>...]] [-M <方法>[,<方法>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 方法 (METHODS 数组, 见配置区):
#   compass  METHOD=10, 压缩策略 auto, NUM_FEATURES=32, CHAIN_MAX_DEPTH=8,
#            DELTA_QUANT_DIV=10 (主项目编译, 换方法全量重编一次)
#   pxdedup  独立子项目 pxdedup/ (自建 make), 无压缩策略/特征参数,
#            量化系数 PXDEDUP_QUANT_DIV 取 pxdedup/pxdedup.h 当前值
#
# 目录布局 (均位于 EXP_DIR 下, 按方法/趟/数据集分目录, 互不覆盖):
#   output/syn_oi_pixel/                            压缩输出 (中间产物, 全部数据集
#                                                   共用一份, 每次运行前清空重建)
#   compress_results/<方法>/<rot|fixed>/<数据集>/    压缩实验报告 + console.log:
#     compass: <时间>+compass+<策略>.txt    (经 EXP_STATS_DIR 重定向)
#     pxdedup: <时间>+pxdedup.txt           (pxdedup 统计固定写 <项目根>/exp_results,
#                                            压缩完成后拷贝最新一份到结果目录)
#     console.log                          本轮终端输出留档 (统计框图/摘要)

set -euo pipefail

# 脚本位于 exp_scripts/syn_oi_pixel/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

INPUT_DIR="${HOME}/data/syn_oi/pixel"          # 数据集根目录 (其下含原图池与 32 个 target)
POOL_NAME="openimages_validation_high"        # 原图池目录名 (target 运行时移入其中)

# 16 个基础数据集组合: q = 质量下降, crop = 裁剪比例 (顺序即执行顺序)
Q_DELTAS=(0 5 10 20)
CROPS=("1-32" "1-16" "1-8" "1-4")

# 两趟生成方式: (趟标签, 数据集名后缀); rot = 随机旋转+翻转, fixed = 无随机旋转/翻转
PASSES=(rot fixed)
declare -A PASS_SUFFIX=(
    [rot]=""
    [fixed]="_fixed"
)

METHODS=(compass pxdedup)                 # 依次执行的方法
COMPRESS_MODE="auto"                      # 压缩策略 (-m, 仅 compass 使用)

# compass 编译参数 (透传给 build.sh 的 make 变量, METHOD 由 build_for_method 指定):
#   NUM_FEATURES=32    每张图提取的特征个数
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   DELTA_QUANT_DIV=10 选择性差量量化系数
BUILD_COMMON_ARGS=(NUM_FEATURES=32 CHAIN_MAX_DEPTH=8 DELTA_QUANT_DIV=10)

# pxdedup 子项目路径 (统计报告固定写 <项目根>/exp_results/<时间>+pxdedup.txt)
PXD_DIR="${PROJECT_ROOT}/pxdedup"
PXD_BIN="${PXD_DIR}/bin/pxdedup"
PXD_HEADER="${PXD_DIR}/pxdedup.h"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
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

# 拷贝本次运行新写入的 exp_results 统计文件到结果目录 (pxdedup 不支持 EXP_STATS_DIR)
#   $1 文件名 glob (如 '*+pxdedup.txt')  $2 目标目录  $3 运行前创建的 marker 文件
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" newest
    if [ ! -d "${EXP_RESULTS_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_RESULTS_DIR})" >&2
        return 0
    fi
    newest="$(find "${EXP_RESULTS_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort | tail -1)"
    if [ -n "${newest}" ]; then
        cp "${newest}" "${dest_dir}/"
        echo "  报告: ${dest_dir}/$(basename "${newest}")"
    else
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern})" >&2
    fi
}

usage() {
    echo "用法: $0 [-i <数据集根目录>] [-d <数据集名>[,<数据集名>...]]"
    echo "       [-P <趟>[,<趟>...]] [-M <方法>[,<方法>...]]"
    echo "选项:"
    echo "  -i <目录>     数据集根目录 (默认: \${HOME}/data/syn_oi/pixel, 其下含原图池"
    echo "                ${POOL_NAME} 与 32 个 target 数据集)"
    echo "  -d <名称>     基础数据集名 (16 个 q_crop 组合, 逗号分隔可多个; 默认: all),"
    echo "                每个名字在每趟下各对应一个 target (rot 趟 = <名称>," 
    echo "                fixed 趟 = <名称>_fixed):"
    echo "                ${BASE_DATASETS[*]}"
    echo "  -P <趟>       生成趟, 逗号分隔可多个 (默认: all = 两趟都跑), 可选:"
    echo "                ${PASSES[*]}"
    echo "  -M <方法>     方法名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    echo "                ${METHODS[*]}"
    echo "  -h            显示帮助"
    echo "说明: 每个方法编译一次, 再对每个趟 x 每个 target 执行一次压缩:"
    echo "      先把 target 移入原图池 (压缩输入 = 原图池), 压缩后移出还原,"
    echo "      只统计压缩, 不做恢复与 iqa"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 压缩输出为中间产物"
    echo "                (output, 全部数据集共用, 每次运行前清空重建), 实验报告"
    echo "                按 方法/趟/数据集 分目录 (compress_results) 保留"
    exit 0
}

# 按方法编译 (compass: 主项目全量重编; pxdedup: 子项目 make)
build_for_method() {
    case "$1" in
        compass)  # METHOD=10 Compass (旋转/翻转自适应)
            echo "[build] compass (METHOD=10, NUM_FEATURES=32, CHAIN_MAX_DEPTH=8, DELTA_QUANT_DIV=10)..."
            "${EXP_SCRIPTS}/build.sh" METHOD=10 "${BUILD_COMMON_ARGS[@]}" ;;
        pxdedup)  # 独立子项目, 无 METHOD 等主项目宏
            local qdiv
            qdiv="$(grep -oP '^#define\s+PXDEDUP_QUANT_DIV\s+\K[0-9]+' "${PXD_HEADER}" | head -1 || true)"
            echo "[build] pxdedup 子项目 (PXDEDUP_QUANT_DIV=${qdiv:-?})..."
            make_quiet -C "${PXD_DIR}" clean
            make_quiet -C "${PXD_DIR}" DEBUG_PRINTF=0 ;;
        *)
            echo "错误: 未知方法 '$1' (可选: ${METHODS[*]})" >&2
            exit 1 ;;
    esac
}

# 当前已移入原图池的 target 名 (空 = 未移入; 供 EXIT trap 兜底还原)
TARGET_MOVED=""

# 上轮异常退出 (如 SIGKILL) 遗留: target 仍在原图池里, 先移出还原
recover_leftover() {
    local name="$1"
    if [ ! -d "${INPUT_DIR}/${name}" ] && [ -d "${POOL_DIR}/${name}" ]; then
        echo "警告: 检测到上次运行遗留: ${POOL_DIR}/${name}, 先移出还原"
        mv "${POOL_DIR}/${name}" "${INPUT_DIR}/"
    fi
}

# 把 target 文件夹移入原图池 (compress 输入即原图池)
move_target_in() {
    local name="$1"
    local src="${INPUT_DIR}/${name}"
    local dst="${POOL_DIR}/${name}"

    if [ ! -d "${src}" ]; then
        echo "错误: target 数据集目录不存在: ${src}" >&2
        exit 1
    fi
    if [ -e "${dst}" ]; then
        echo "错误: 原图池内已存在同名目录: ${dst}" >&2
        echo "      请先手动移回: mv \"${dst}\" \"${INPUT_DIR}/\"" >&2
        exit 1
    fi

    mv "${src}" "${POOL_DIR}/"
    TARGET_MOVED="${name}"
}

# 把 target 文件夹移出原图池 (还原到 INPUT_DIR 下)
move_target_out() {
    if [ -z "${TARGET_MOVED}" ]; then
        return 0
    fi
    local moved="${POOL_DIR}/${TARGET_MOVED}"
    if [ -d "${moved}" ]; then
        mv "${moved}" "${INPUT_DIR}/"
    fi
    TARGET_MOVED=""
}

# EXIT trap: 无论正常结束还是中途失败, 都保证 target 不在原图池里过夜
cleanup_on_exit() {
    if [ -n "${TARGET_MOVED}" ]; then
        echo ""
        echo "[清理] 退出前把 '${TARGET_MOVED}' 移出原图池..."
        move_target_out
    fi
}
trap cleanup_on_exit EXIT
trap 'exit 130' INT TERM HUP

# 统计目录下实验报告 (*.txt) 个数, 用于确认本轮确实产出了新报告
count_reports() {
    find "$1" -maxdepth 1 -name '*.txt' -type f 2>/dev/null | wc -l
}

# 编译后的压缩: 输入 = 原图池, 报告落 ${res_dir}
#   compass: run_compress.sh (EXP_STATS_DIR 重定向报告)
#   pxdedup: 子项目二进制 (无 -m; 报告自 exp_results 拷贝)
compress_for_method() {
    local method="$1" res_dir="$2"
    local n_before n_after

    n_before="$(count_reports "${res_dir}")"

    if [ "${method}" = "compass" ]; then
        # run_compress.sh 会先清空输出目录; 终端统计框图与耗时经 tee 留档
        EXP_STATS_DIR="${res_dir}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${POOL_DIR}" \
            -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}" \
            2>&1 | tee "${res_dir}/console.log"
    else
        # pxdedup 不做清空, 统计也只在运行结束后拷贝 (需先建 marker 用于定位新报告)
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}"
        local marker
        marker="$(mktemp)"
        if ! "${PXD_BIN}" -c "${POOL_DIR}" "${COMPRESS_OUT}" \
                2>&1 | tee "${res_dir}/console.log"; then
            rm -f "${marker}"
            return 1
        fi
        copy_newest_stats '*+pxdedup.txt' "${res_dir}" "${marker}"
        rm -f "${marker}"
    fi

    n_after="$(count_reports "${res_dir}")"
    if [ "${n_after}" -le "${n_before}" ]; then
        echo "错误: 本轮未产出新的压缩实验报告: ${res_dir}" >&2
        return 1
    fi
}

# ==================== 主逻辑 ====================

# 16 个基础数据集名 (q_crop 组合)
BASE_DATASETS=()
for q in "${Q_DELTAS[@]}"; do
    for crop in "${CROPS[@]}"; do
        BASE_DATASETS+=("${q}_${crop}")
    done
done

TARGET_RAW=""
PASS_RAW=""
METHOD_RAW=""
while getopts "i:d:P:M:h" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        d) TARGET_RAW="$OPTARG" ;;
        P) PASS_RAW="$OPTARG" ;;
        M) METHOD_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
INPUT_DIR="$(abspath "${INPUT_DIR}")"
POOL_DIR="${INPUT_DIR}/${POOL_NAME}"

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部 16 个基础数据集
SELECTED_DATASETS=()
if [ -n "${TARGET_RAW}" ] && [ "${TARGET_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${TARGET_RAW}"
else
    SELECTED_DATASETS=("${BASE_DATASETS[@]}")
fi

# 解析 -P: 逗号分隔展开为数组, "all" 或空 = 两趟
SELECTED_PASSES=()
if [ -n "${PASS_RAW}" ] && [ "${PASS_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_PASSES <<< "${PASS_RAW}"
else
    SELECTED_PASSES=("${PASSES[@]}")
fi

# 解析 -M: 逗号分隔展开为数组, "all" 或空 = 全部方法
SELECTED_METHODS=()
if [ -n "${METHOD_RAW}" ] && [ "${METHOD_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_METHODS <<< "${METHOD_RAW}"
else
    SELECTED_METHODS=("${METHODS[@]}")
fi

# 校验原图池 (必须已存在, 否则 mv 会变成改名, 破坏数据集)
if [ ! -d "${POOL_DIR}" ]; then
    echo "错误: 原图池目录不存在: ${POOL_DIR} (可用 -i 指定数据集根目录)" >&2
    exit 1
fi

# 校验基础数据集名 / 趟 / 方法名, 并尽早检查各 target 目录 (避免长编译后才发现输入有问题)
for name in "${SELECTED_DATASETS[@]}"; do
    known=0
    for t in "${BASE_DATASETS[@]}"; do
        if [ "${t}" = "${name}" ]; then known=1; break; fi
    done
    if [ "${known}" -eq 0 ]; then
        echo "错误: 未知数据集 '${name}' (可选: ${BASE_DATASETS[*]} 或 all)" >&2
        exit 1
    fi
done
for pass in "${SELECTED_PASSES[@]}"; do
    if [ -z "${PASS_SUFFIX[$pass]+x}" ]; then
        echo "错误: 未知趟 '${pass}' (可选: ${PASSES[*]} 或 all)" >&2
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
for pass in "${SELECTED_PASSES[@]}"; do
    for name in "${SELECTED_DATASETS[@]}"; do
        ds="${name}${PASS_SUFFIX[$pass]}"
        recover_leftover "${ds}"
        if [ ! -d "${INPUT_DIR}/${ds}" ]; then
            echo "错误: target 数据集目录不存在: ${INPUT_DIR}/${ds}" >&2
            exit 1
        fi
    done
done

# 压缩输出: 中间产物不按数据集保留 (空间有限), 全部数据集共用一份,
# 每次运行前清空重建 (compass 由 run_compress.sh 清空, pxdedup 由本脚本清空)
COMPRESS_OUT="${EXP_DIR}/output/syn_oi_pixel"
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"

mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS_ROOT}"

echo "方法:     ${SELECTED_METHODS[*]}"
echo "趟:       ${SELECTED_PASSES[*]}"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "原图池:   ${POOL_DIR}"
echo "结果根:   ${EXP_DIR}"

# ---- 外层: 方法循环 (每个方法编译一次, 再跑全部 趟 x 数据集) ----
for method in "${SELECTED_METHODS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  方法: ${method}"
    echo "############################################################"

    # [1/2] 编译
    build_for_method "${method}"

    # ---- 中层: 趟循环 (rot: 无后缀, fixed: _fixed 后缀) ----
    for pass in "${SELECTED_PASSES[@]}"; do
        echo ""
        echo "============================================================"
        echo "  [${method}] 趟: ${pass} (后缀: '${PASS_SUFFIX[$pass]}')"
        echo "============================================================"

        # ---- 内层: 数据集循环 (移入原图池 -> compress -> 移出原图池) ----
        for name in "${SELECTED_DATASETS[@]}"; do
            ds="${name}${PASS_SUFFIX[$pass]}"
            RES_DIR="${COMPRESS_RESULTS_ROOT}/${method}/${pass}/${ds}"
            mkdir -p "${RES_DIR}"

            echo ""
            echo "------------------------------------------------------------"
            echo "  [${method}/${pass}] 数据集: ${ds}"
            echo "------------------------------------------------------------"

            # [2/2] 压缩: target 移入原图池后, 输入即原图池 (递归扫描,
            # 池内原图先处理, target 图随后匹配)
            move_target_in "${ds}"
            echo "[compress] ${ds} (输入: ${POOL_DIR})"
            compress_for_method "${method}" "${RES_DIR}"
            move_target_out
            echo "  结果: ${RES_DIR}/"
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 实验报告位于 ${COMPRESS_RESULTS_ROOT}/<方法>/<趟>/<数据集>/"
echo "============================================================"
