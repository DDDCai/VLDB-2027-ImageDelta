#!/bin/bash
#
# xdelta 真实数据集综合表现实验流水线 (传统文件级差量压缩基线, 无损):
#   逐真实数据集 (compress -> restore (bench 单图时延统计)), 每数据集各跑一遍
#
# 与 jxl.sh 的区别:
#   - 方法为 XDelta (文件级 VCDIFF 差量压缩, 独立子项目 xdelta/): 整份
#     JPEG 字节流为压缩单元, 不做任何解码, 特征用 ODESS (gear hash +
#     线性变换极值, 32 个) 索引投票选 base
#   - 压缩端只把"差量划算"的图写成 .cmp, 其余图回退保留原 JPEG (与
#     pxdedup 的 base 图同款); 因此
#       * bench 恢复只恢复 .cmp (一次一张, base 链只在内存解开); 恢复统一
#         口径 = 解码出像素: 还原出的 jpg 在内存直接解码为像素, 时延止于
#         像素产出; xdelta 为无损方法, **不落盘、不跑 iqa**
#       * 回退保留的原图 (压缩输出目录内的 jpg) 同样解码成像素并计时,
#         计入 [含 base] 与 [仅 base] 归因段 (不再按 0ms 计);
#         summary 三段: 含 base / 不含 base / 仅 base
#       * 少数原图是本项目解码器明确不支持的变体 (4 分量 CMYK/YCCK、Cb/Cr
#         采样不一致等), 无论它们是回退保留的原图还是 .cmp 差量项, 都按
#         "跳过计样本" 处理 (summary 的 fail 字段仍如实记录), 不计为流水线
#         失败: xdelta 恢复本身是字节级无损, 不受像素解码限制影响
#   - 无变量维度 (特征数固定 32): 整个实验只编译一次; 编译期参数见配置区
#     (可用同名环境变量覆盖)
#   - xdelta 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+xdelta.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/abs_delta/xdelta.sh [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (.cmp + 回退保留的原图 jpg, 每轮重建)
#   <数据集>/xdelta/compress_results/ 压缩实验日志 (自 exp_results 拷贝的 *+xdelta.txt)
#   <数据集>/xdelta/restore_results/summary.txt  bench 单图恢复时延箱线图统计
#                                               (含 base / 不含 base / 仅 base
#                                                三段; .cmp 还原 jpg 在内存解码
#                                                到像素, 保留原图 JPEG 解码到
#                                                像素, 均实测; 不落盘; 不生成 csv)
#   (results 统计结果之上套一层方法目录 xdelta/, 与 compass / pxdedup / jxl
#    等其他方法并列, 互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出)
trap 'rc=$?; echo ""; echo "[错误] xdelta.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2' ERR

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# ---- 编译期参数 (传给 xdelta/Makefile 与 bench_restore_xdelta, 同一组变量) ----
# 均可用同名环境变量覆盖, 例如: XDELTA_CHAIN_MAX_DEPTH=4 xdelta.sh -q psnr
XDELTA_MATCH_THRESHOLD="${XDELTA_MATCH_THRESHOLD:-2}"     # 命中特征数阈值 (32 个里至少几个)
XDELTA_FEATURE_BUCKET_MAX="${XDELTA_FEATURE_BUCKET_MAX:-64}"  # 特征索引单桶长度上限
XDELTA_CHAIN_MAX_DEPTH="${XDELTA_CHAIN_MAX_DEPTH:-8}"     # 差量链最大层数
XDELTA_BASE_CACHE_MAX="${XDELTA_BASE_CACHE_MAX:-2147483648}"  # base 字节缓存上限 (2 GiB)

# 二进制与文件路径
XD_BIN="${PROJECT_ROOT}/xdelta/bin/xdelta"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_xdelta"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# ==================== 函数定义 ====================

# 转绝对路径 (相对路径在本脚本先展开)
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

# 拷贝本次运行新写入的 exp_results 统计文件到结果目录
#   $1 文件名 glob (如 '*+xdelta.txt')  $2 目标目录  $3 运行前创建的 marker 文件
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" newest
    if [ ! -d "${EXP_RESULTS_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_RESULTS_DIR})"
        return 0
    fi
    newest="$(find "${EXP_RESULTS_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort | tail -1)"
    if [ -n "${newest}" ]; then
        cp "${newest}" "${dest_dir}/"
    else
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern})"
    fi
}

# 从压缩结果报告 (<COMPRESS_RESULTS>/*+xdelta.txt, exp_stats 产物) 解析
# 回退保留原图的张数: 优先 "回退保留原图数: N", 兜底 "总文件数: T" -
# "差量 .cmp 数: M"。取目录内最新一份报告 (即本次运行刚拷贝的那份;
# xdelta 的 stdout 只有两行摘要, 报告不落 compress.log)。成功回显数字,
# 失败返回非 0。
# $1: 压缩结果目录 (<数据集>/xdelta/compress_results/)
parse_fallback_images() {
    local dir="$1" report n total cmps
    report="$(ls -t "${dir}"/*+xdelta.txt 2>/dev/null | head -n 1 || true)"
    if [ -z "${report}" ]; then
        return 1
    fi
    n="$(sed -n 's/^回退保留原图数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
    if [ -z "${n}" ]; then
        total="$(sed -n 's/^总文件数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
        cmps="$(sed -n 's/^差量 \.cmp 数:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "${report}" | tail -n 1)"
        if [ -n "${total}" ] && [ -n "${cmps}" ] && [ "${total}" -ge "${cmps}" ]; then
            n=$((total - cmps))
        fi
    fi
    if [ -z "${n}" ]; then
        return 1
    fi
    printf '%s' "${n}"
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 XDelta (文件级差量压缩, 32 个 ODESS 特征, 无变量),"
    echo "      编译一次后对每个数据集执行 compress -> restore (bench 单图时延);"
    echo "      恢复统一口径 = 解码出像素: .cmp 还原 jpg 后在内存解码为像素并计时,"
    echo "      不落盘、不跑 iqa (无损方法); 回退保留的原图也从 JPEG 解码出像素"
    echo "      并计入 (含 base / 不含 base / 仅 base 三段); 每个数据集的结果输出"
    echo "      到 EXP_DIR 下该数据集专门的目录"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    echo "  XDELTA_MATCH_THRESHOLD / XDELTA_FEATURE_BUCKET_MAX /"
    echo "  XDELTA_CHAIN_MAX_DEPTH / XDELTA_BASE_CACHE_MAX"
    echo "                编译期参数覆盖 (当前: 阈值=${XDELTA_MATCH_THRESHOLD},"
    echo "                桶长=${XDELTA_FEATURE_BUCKET_MAX}, 链深=${XDELTA_CHAIN_MAX_DEPTH},"
    echo "                缓存=${XDELTA_BASE_CACHE_MAX} 字节)"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
fi

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
declare -A DATASET_PATH_ABS=()
for ds in "${SELECTED_DATASETS[@]}"; do
    if [ -z "${DATASET_PATHS[$ds]:-}" ]; then
        echo "错误: 未知数据集 '${ds}' (可选: ${ALL_DATASET_NAMES[*]} 或 all)"
        exit 1
    fi
    ds_path="$(abspath "${DATASET_PATHS[$ds]}")"
    if [ ! -d "${ds_path}" ]; then
        echo "错误: 数据集目录不存在: ${ds_path} (${ds})"
        exit 1
    fi
    DATASET_PATH_ABS[$ds]="${ds_path}"
done

mkdir -p "${EXP_DIR}"

echo "方法:     XDelta (文件级 VCDIFF 差量压缩, 32 个 ODESS 特征, 无损, 无变量)"
echo "编译参数: 阈值=${XDELTA_MATCH_THRESHOLD} 桶长=${XDELTA_FEATURE_BUCKET_MAX}" \
     "链深=${XDELTA_CHAIN_MAX_DEPTH} 缓存=${XDELTA_BASE_CACHE_MAX}B"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: xdelta (clean 全量重编, 保证编译参数生效; 子项目 Makefile 有
#      配置戳, 参数变化本会自动重编, clean 属保险) + bench_restore_xdelta ----
echo ""
echo "[build] 编译 (xdelta + bench_restore_xdelta)..."
make_quiet -C "${PROJECT_ROOT}/xdelta" clean
make_quiet -C "${PROJECT_ROOT}/xdelta" DEBUG_PRINTF=0 \
    XDELTA_MATCH_THRESHOLD="${XDELTA_MATCH_THRESHOLD}" \
    XDELTA_FEATURE_BUCKET_MAX="${XDELTA_FEATURE_BUCKET_MAX}" \
    XDELTA_CHAIN_MAX_DEPTH="${XDELTA_CHAIN_MAX_DEPTH}" \
    XDELTA_BASE_CACHE_MAX="${XDELTA_BASE_CACHE_MAX}"
make_quiet -C "${PROJECT_ROOT}" bench_restore_xdelta \
    XDELTA_MATCH_THRESHOLD="${XDELTA_MATCH_THRESHOLD}" \
    XDELTA_FEATURE_BUCKET_MAX="${XDELTA_FEATURE_BUCKET_MAX}" \
    XDELTA_CHAIN_MAX_DEPTH="${XDELTA_CHAIN_MAX_DEPTH}" \
    XDELTA_BASE_CACHE_MAX="${XDELTA_BASE_CACHE_MAX}"

# ---- 数据集循环 (compress -> restore, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 压缩输出落 <数据集>/compress; 恢复不落盘 (止于像素);
    # results 统计结果之上套方法目录 xdelta/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    COMPRESS_RESULTS="${DS_DIR}/xdelta/compress_results"
    RESTORE_RESULTS="${DS_DIR}/xdelta/restore_results"
    mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}"

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/2] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+xdelta.txt,
    # 压缩后拷贝最新一份到 <数据集>/xdelta/compress_results/);
    # 输出目录含 .cmp (差量项) 与回退保留的原图 jpg, 每轮运行前清空重建
    echo "[compress] ${ds}"
    rm -rf "${COMPRESS_OUT}"
    mkdir -p "${COMPRESS_OUT}"
    stats_marker="$(mktemp)"
    if ! "${XD_BIN}" -c "${DS_PATH}" "${COMPRESS_OUT}" \
            > "${COMPRESS_OUT}/compress.log" 2>&1; then
        echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/compress.log" >&2
        tail -20 "${COMPRESS_OUT}/compress.log" >&2
        rm -f "${stats_marker}"
        exit 1
    fi
    copy_newest_stats '*+xdelta.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
    rm -f "${stats_marker}"

    # [2/2] 恢复: bench 法 (-M 内存模式) 逐 .cmp 统计单图恢复时延 (一次只
    # 恢复一个文件, base 链只在内存解开)。统一口径 = 解码出像素: 还原出的
    # jpg 在内存直接解码为像素, 时延止于像素产出, **不写盘、不跑 iqa**
    # (xdelta 为无损方法)。回退保留的原图 (压缩输出目录内的 jpg) 同样
    # 解码出像素并计时, 计入 [含 base] 与 [仅 base] 归因段 (不再按 0ms)。
    # 4 分量 CMYK/YCCK 等解码器明确不支持的变体 (.cmp 还原项与原图) 跳过
    # 计样本, 不计为流水线失败 (恢复字节仍是无损的), 详见 bench 注释。
    # -b 传压缩报告的回退张数, 仅作 bench 实际清单的一致性校验。
    # summary 三段, 不生成 csv。
    echo "[restore/bench] ${ds}"
    base_imgs=0
    if base_imgs="$(parse_fallback_images "${COMPRESS_RESULTS}")"; then
        echo "  base 图: ${base_imgs} 张 (回退保留原图, 解码出像素并计时)"
    else
        base_imgs=0
        echo "  警告: 未从 ${COMPRESS_RESULTS} 的压缩报告取到 base 图数," \
             "由 bench 按压缩输出目录中的 jpg 发现"
    fi
    bench_args=(-M -d "${COMPRESS_OUT}" -s "${RESTORE_RESULTS}/summary.txt")
    if [ "${base_imgs}" -gt 0 ]; then
        bench_args+=(-b "${base_imgs}")
    fi
    "${BENCH_BIN}" "${bench_args[@]}"
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/xdelta/"
echo "  (compress/ xdelta/{compress_results,restore_results})"
echo "============================================================"
