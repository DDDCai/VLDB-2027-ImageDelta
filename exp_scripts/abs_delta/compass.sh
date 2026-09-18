#!/bin/bash
#
# abs_delta 实验: compass pixel 模式的恢复像素绝对差量分布
#   逐量化系数 (build) x 逐数据集 (compress (-m pixel) -> bench_abs_delta)
#
# 与 realworld/compass.sh 的区别:
#   - 压缩策略固定 pixel (纯像素模式: 匹配成功一律 SIGNED_QUANT 像素差量,
#     即使满足无损条件也不走 DCT_SUB)
#   - 恢复阶段不使用 run_restore.sh (时延 bench), 而是调用 bin/bench_abs_delta:
#     逐 cmp 恢复, 在重编码之前的内存还原像素上 (解压差量 -> base像素+diff
#     -> 还原像素) 统计与原图像的像素差量绝对值 |Δ| 分布 —— 重压缩会造成
#     像素二次损失, 统计绝不能在重编码后的图上做; bench 恢复时直接跳过
#     重编码与落盘 (统计完成即结束, 不产出恢复 jpg), 大幅加速实验
#   - 不跑 iqa
#
# 用法:
#   exp_scripts/abs_delta/compass.sh [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   mix             ${HOME}/data/syn_oi/mix
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   tb              ${HOME}/data/imdedup_plus/tb
# 默认 (不传 -d): mix,seed-data-edit,imagepulsev2
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                            压缩输出 (cmp 文件, 每轮运行前清空重建)
#   <数据集>/compass/compress_results/q<量化>/    压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   <数据集>/compass/abs_delta_results/q<量化>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行, 供画分布图)
#   (results 统计结果之上套一层方法目录 compass/, 后续其他方法的结果并列
#    放 <数据集>/<方法>/ 下, 互不覆盖; 无 restore/ 目录 —— 不落盘恢复 jpg)
#   (量化 = QUANT_DIVS 数组内容, 默认 10)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] compass.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/compass/compress_results 下的 compress.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIVS=(10)                       # 依次测试的量化系数 (编译期宏, 每轮全量重编)
COMPRESS_MODE="pixel"                 # 压缩策略 (固定: 纯像素模式)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应), 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV    选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回),
#                      每轮由 QUANT_DIVS 逐个替换
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32)
# bench 目标补编参数: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带
# 删除上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编
# bench_abs_delta.o 并链接 (参数与 BUILD_FIXED_ARGS 保持一致, 不扰动编译戳)
BENCH_BUILD_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 tb)
DEFAULT_DATASETS=(mix seed-data-edit imagepulsev2)   # 不传 -d 时的默认三个
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tb]="${HOME}/data/imdedup_plus/tb"
)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "                all = 全部, 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: compass 方法固定 pixel 模式 (匹配成功一律 SIGNED_QUANT), 对量化系数"
    echo "      DELTA_QUANT_DIV = ${QUANT_DIVS[*]} (见脚本配置区 QUANT_DIVS 数组)"
    echo "      逐个全量重编, 每轮对每个数据集执行 compress (-m pixel) ->"
    echo "      bench_abs_delta (重编码前还原像素 vs 原图的 |Δ| 分布统计,"
    echo "      跳过重编码与落盘); 结果输出到 EXP_DIR 下该数据集专门目录"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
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

# 解析 -d: 逗号分隔展开为数组; 空 = 默认三个, "all" = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
elif [ "${SELECTED_RAW:-}" = "all" ]; then
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
else
    SELECTED_DATASETS=("${DEFAULT_DATASETS[@]}")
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

echo "量化系数: ${QUANT_DIVS[*]}"
echo "压缩策略: ${COMPRESS_MODE} (固定: compass 纯像素模式)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# 项目根 (bench_abs_delta 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ---- 外层: 量化系数循环 (每个量化系数全量重编, 再跑所有数据集) ----
for qdiv in "${QUANT_DIVS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  量化系数: DELTA_QUANT_DIV=${qdiv}"
    echo "############################################################"

    # [1/3] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
    # 换量化系数必须全量重编才能生效)
    echo "[1/3] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${qdiv})..."
    "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
    # 补编 bench_abs_delta (见 BENCH_BUILD_ARGS 注释)
    "${EXP_SCRIPTS}/build.sh" -t bench_abs_delta "${BENCH_BUILD_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
    if [ ! -x "${PROJECT_ROOT}/bin/bench_abs_delta" ]; then
        echo "错误: bench_abs_delta 编译产物缺失: ${PROJECT_ROOT}/bin/bench_abs_delta"
        exit 1
    fi

    # ---- 内层: 数据集循环 (compress -> restore/abs_delta, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 压缩输出落 <数据集>/compress (不按量化分级以
        # 省空间, 每轮运行前清空上一轮产物); results 统计结果之上套方法
        # 目录 compass/ (其他方法的结果并列放 <数据集>/<方法>/ 下互不覆盖),
        # 内部按量化系数分一级, 互不覆盖
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/compass/compress_results/q${qdiv}"
        RESULTS="${DS_DIR}/compass/abs_delta_results/q${qdiv}"
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # [2/3] 压缩: 输入即数据集本身, 策略固定 pixel (EXP_STATS_DIR 把
        # 压缩实验日志重定向到 <数据集>/compass/compress_results/q<量化>/)
        echo "[compress] ${ds} (模式: ${COMPRESS_MODE}, 量化: ${qdiv})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}"

        # [3/3] 恢复 + 统计: bench_abs_delta 逐 cmp 冷恢复, 统计重编码前
        # 内存还原像素 vs 原图的 |Δ| 分布 (跳过重编码与落盘, 不产出恢复 jpg;
        # 恢复失败以非 0 退出, set -e 直接终止流水线)
        echo "[restore/abs_delta] ${ds} (量化: ${qdiv})"
        (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            -s "${RESULTS}/summary.txt" \
            -c "${RESULTS}/per_image.csv" \
            -g "${RESULTS}/hist.csv")
        echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/ compass/{compress_results,abs_delta_results})"
echo "============================================================"
