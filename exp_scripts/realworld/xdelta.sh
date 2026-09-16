#!/bin/bash
#
# xdelta 真实数据集综合表现实验流水线 (传统文件级差量压缩基线, 无损):
#   逐真实数据集 (compress -> restore (bench 单图时延统计) -> iqa), 每数据集各跑一遍
#
# 与 jxl.sh 的区别:
#   - 方法为 XDelta (文件级 VCDIFF 差量压缩, 独立子项目 xdelta/): 整份
#     JPEG 字节流为压缩单元, 不做任何解码, 特征用 ODESS (gear hash +
#     线性变换极值, 32 个) 索引投票选 base
#   - 压缩端只把"差量划算"的图写成 .cmp, 其余图回退保留原 JPEG (与
#     pxdedup 的 base 图同款); 因此
#       * bench 恢复只恢复 .cmp (一次一张, base 链只在内存解开), 回退保留
#         的原图不落盘, 以 -b 传入张数按 0ms 计入 [含 base] 口径
#       * iqa 的恢复目录只含 .cmp 恢复出的 jpg, base 图数由 iqa.sh 按
#         "-b 数据集总图片数 - 恢复图片数" 计
#   - 无变量维度 (特征数固定 32): 整个实验只编译一次; 编译期参数见配置区
#     (可用同名环境变量覆盖)
#   - xdelta 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+xdelta.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/realworld/xdelta.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                压缩输出 (.cmp + 回退保留的原图 jpg, 每轮重建)
#   <数据集>/restore/                 bench 恢复输出 (仅 .cmp 恢复出的 jpg, 供 iqa, 每轮重建)
#   <数据集>/xdelta/compress_results/ 压缩实验日志 (自 exp_results 拷贝的 *+xdelta.txt)
#   <数据集>/xdelta/restore_results/summary.txt  bench 单图恢复时延箱线图统计
#                                               (含 base / 不含 base 两段, 不生成 csv)
#   <数据集>/xdelta/iqa_results/<方法>/summary.txt  iqa 评估输出 (每个指定方法各一份)
#   (results 统计结果之上套一层方法目录 xdelta/, 与 compass / pxdedup / jxl
#    等其他方法并列, 互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的结果文件
trap 'rc=$?; echo ""; echo "[错误] xdelta.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 iqa 等输出被重定向的步骤, 错误详情见对应 <数据集>/xdelta/iqa_results 下的结果文件" >&2' ERR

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

IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 二进制与文件路径
XD_BIN="${PROJECT_ROOT}/xdelta/bin/xdelta"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_xdelta"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(tb seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [tb]="${HOME}/data/imdedup_plus/tb"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# iqa.sh 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计 (两节箱线图数据相同)
declare -A DATASET_TOTAL_IMGS=(
    [tb]=317812
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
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
    echo "用法: $0 -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须),"
    echo "                逗号分隔可提供两个, 每个方法各跑一次 iqa"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 XDelta (文件级差量压缩, 32 个 ODESS 特征, 无变量),"
    echo "      编译一次后对每个数据集执行 compress -> restore (bench 单图时延) -> iqa;"
    echo "      每个数据集的结果输出到 EXP_DIR 下该数据集专门的目录"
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

while getopts "q:d:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi

# 解析 -q: 逗号分隔展开为数组 (可 1-2 个, 每个方法各跑一次 iqa)
IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"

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
echo "IQA 方法: ${IQA_METHODS[*]}"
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

# ---- 数据集循环 (compress -> restore -> iqa, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 输出 (compress/restore) 落 <数据集>/ 下;
    # results 统计结果之上套方法目录 xdelta/ (与 compass 等其他方法结果并列)
    COMPRESS_OUT="${DS_DIR}/compress"
    RESTORE_OUT="${DS_DIR}/restore"
    COMPRESS_RESULTS="${DS_DIR}/xdelta/compress_results"
    RESTORE_RESULTS="${DS_DIR}/xdelta/restore_results"
    IQA_RESULTS="${DS_DIR}/xdelta/iqa_results"
    mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
             "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
    for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [1/3] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+xdelta.txt,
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

    # [2/3] 恢复: bench 法逐 .cmp 统计单图恢复时延 (一次只恢复一个文件,
    # base 链只在内存解开、不落盘; 恢复 jpg 供 iqa); -b 传回退保留原图的
    # 张数 (压缩端保留原 JPEG, 恢复时延计 0ms), 使 summary/控制台输出
    # [含 base] 与 [不含 base] (nonbase_ 前缀) 两段统计, 含 base 段与
    # recompress 类全量压缩方法口径一致 (不生成 csv)
    echo "[restore/bench] ${ds}"
    rm -rf "${RESTORE_OUT}"
    mkdir -p "${RESTORE_OUT}"
    base_imgs=0
    if base_imgs="$(parse_fallback_images "${COMPRESS_RESULTS}")"; then
        echo "  base 图: ${base_imgs} 张 (回退保留原图, 计 0ms)"
    else
        base_imgs=0
        echo "  警告: 未从 ${COMPRESS_RESULTS} 的压缩报告取到 base 图数," \
             "按 0 计 (summary 仅统计 .cmp)"
    fi
    bench_args=(-d "${COMPRESS_OUT}" -o "${RESTORE_OUT}"
                -s "${RESTORE_RESULTS}/summary.txt")
    if [ "${base_imgs}" -gt 0 ]; then
        bench_args+=(-b "${base_imgs}")
    fi
    "${BENCH_BIN}" "${bench_args[@]}"

    # [3/3] iqa: 恢复输出 vs 原始数据集, 每个指定方法各跑一次,
    # 结果落 <数据集>/xdelta/iqa_results/<方法>/summary.txt
    # -b 传数据集总图片数, iqa.sh 据此算 base 图数 (总图片数 - 恢复图片数);
    # 未登记总图片数的数据集不传 (iqa 默认不含 base 统计)
    iqa_b=()
    if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
        iqa_b=(-b "${DATASET_TOTAL_IMGS[$ds]}")
    fi
    for im in "${IQA_METHODS[@]}"; do
        echo "[iqa/${im}] ${ds}"
        "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${im}" \
            ${iqa_b[@]+"${iqa_b[@]}"} > "${IQA_RESULTS}/${im}/summary.txt" 2>&1
        echo "  结果: ${IQA_RESULTS}/${im}/summary.txt"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/xdelta/"
echo "  (compress/ restore/ xdelta/{compress_results,restore_results,iqa_results})"
echo "============================================================"
