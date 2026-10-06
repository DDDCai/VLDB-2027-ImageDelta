#!/bin/bash
#
# abs_delta 实验: compass jls-base 变体 (--base-codec jpegls)
#   jxl_base.sh 的同构版: 固定量化系数跑一遍, 压缩开启 --base-codec jpegls
#
# 与 jxl_base.sh 的区别 (统计口径完全一致: 被压缩过的图都是非base):
#   - 压缩开启 --base-codec jpegls: base 图 (无差量) 以 JPEG-LS 近无损
#     压缩落盘 .jls (误差界 Near=DELTA_QUANT_DIV-1), 反压缩放弃图保留
#     原图 (留在输入目录, 计入 base), 输出目录自包含
#   - .jls 是有损 base (与 .jxl 无损不同): 其 |Δ| 不为 0, 由
#     bench_abs_delta -l 三平面冷解码后与 .cmp 同池计入非base 分布
#     ( depth=第 1 层); cmp 链根为 .jls 时恢复端自动先解码 base
#   - 恢复时延用 bin/bench_restore -l: 同时收集并实测 .jls base 的解码
#     恢复时延 (读文件+CharLS解码+重编码落盘), 口径与 jxl 模式同构的三段:
#       [含 base]    全体 = cmp + jls 实测样本 + 回退jpg (计 0ms, -b 从
#                    compress.log 的 Base图片数 解析, 即放弃保留原图数);
#       [不含 base]  非base = cmp + jls 全部实测 (nonbase_ 前缀);
#       [仅 jls]     仅 .jls base 的解码恢复时延 (jls_ 前缀, 归因段)
#   - iqa (-q 可选): 恢复 jpg 由 bench_restore -l 落盘 (cmp + jls 全部
#     实测, jls 恢复图为近无损有损图正常打分), iqa.sh 以 -b 数据集总
#     图片数反推 base (放弃保留原图, 通常为 0) 按无损计入含 base 口径
#   - 压缩吞吐代价直接读 compress.log: 总耗时 (time 输出) 与 exp 报告的
#     各 pipe 耗时 (compress 阶段无 base 二次编码, KJLS 位流在 diff 阶段
#     已产出), 与 jxl-base 同参数对照
#
# 用法:
#   exp_scripts/abs_delta/jls_base.sh [-q <iqa方法>[,<iqa方法>]] \
#                                     [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, 顺序即执行顺序; 默认 = 全部):
#   mix                   ${HOME}/data/syn_oi/mix
#   seed-data-edit        ${HOME}/data/seed-data-edit
#   imagepulsev2          ${HOME}/data/imagepulsev2
#   tiny-mix              ${HOME}/data/tiny_datasets/mix            (1000 张)
#   tiny-imagepulsev2     ${HOME}/data/tiny_datasets/imagepulsev2   (1000 张)
#   tiny-seed-data-edit   ${HOME}/data/tiny_datasets/seed-data-edit (1015 张)
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                              压缩输出 (cmp + jls, 运行前清空重建)
#   <数据集>/jls-base/compress_results/q10/         压缩实验日志 (EXP_STATS_DIR 重定向)
#   <数据集>/jls-base/abs_delta_results/q10/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value;
#                     含 .jls 有损 base 同池实测, jls_total 键记录张数)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率;
#                     .jls 行 depth=1)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行,
#                     供画分布图; 含 .jls 条目)
#   <数据集>/jls-base/restore/                      bench_restore 落盘的恢复 jpg
#                                                   (时延口径含恢复落盘, 运行前清空)
#   <数据集>/jls-base/restore_results/q10/
#     summary.txt       恢复时延箱线图统计 (含 base/不含 base/仅 jls 三段)
#     bench_samples.csv 逐样本明细 (rel,depth,rep,ms)
#   <数据集>/jls-base/iqa_results/q10/<方法>/summary.txt  iqa 评估输出 (仅 -q)
#   (results 统计结果之上套一层变体目录 jls-base/, 与 compass//jxl-base/ 的
#    结果并列互不覆盖)
#
# 编译参数 (与 compass.sh 一致, 仅量化固定):
#   METHOD=10           compass (旋转/翻转自适应)
#   CHAIN_MAX_DEPTH=8   差量链最大层数 (链条长度)
#   NUM_FEATURES=32     每张图提取的特征个数
#   DELTA_QUANT_DIV=10  选择性差量量化系数 (diff 阶段除, restore 阶段乘回)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] jls_base.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/jls-base/compress_results 下的 compress.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIV=10                          # 量化系数 (固定单遍)
COMPRESS_MODE="auto"                  # 压缩策略

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# jls-base 模式下恢复图 = cmp + jls 恢复图 (全部实测), base 图数 =
# 总图片数 - 恢复图片数 = 反压缩放弃保留原图张数 (通常为 0), 按无损计入
# (与 abs_delta/jxl_base.sh 的注册表一致)
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
    [tiny-mix]=1000
    [tiny-imagepulsev2]=1000
    [tiny-seed-data-edit]=1015
)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass, 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (固定)
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)
# bench 目标补编参数: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带
# 删除上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编
# bench_abs_delta.o 并链接 (参数与 BUILD_FIXED_ARGS 保持一致, 不扰动编译戳)
BENCH_BUILD_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)
# bench 目标清单 (补编 + 产物存在性检查)
BENCH_TARGETS=(bench_abs_delta bench_restore)

# 数据集注册表: 名称 -> 路径 (顺序即执行顺序)
DATASET_NAMES=(mix seed-data-edit imagepulsev2 tiny-mix tiny-imagepulsev2 tiny-seed-data-edit)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tiny-mix]="${HOME}/data/tiny_datasets/mix"
    [tiny-imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
    [tiny-seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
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
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]]"
    echo "说明: compass jls-base 变体 (--base-codec jpegls), 单遍执行:"
    echo "      方法 METHOD=10 (Compass), 压缩策略 ${COMPRESS_MODE},"
    echo "      CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV}"
    echo "      对每个数据集执行 compress (-m ${COMPRESS_MODE} --base-codec jpegls) ->"
    echo "      bench_abs_delta -l (|Δ| 分布统计, .cmp + .jls 有损 base 同池"
    echo "      非base 口径) -> bench_restore -l (恢复时延口径与 jxl 模式同构:"
    echo "      含 base=全体 / 不含 base=非base(cmp+jls), 另附仅 jls 归因段);"
    echo "      指定 -q 时 bench_restore 落盘的恢复 jpg (cmp+jls) 供逐方法 iqa"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (可选),"
    echo "                逗号分隔可多个; 指定后每个数据集逐方法各跑一次 iqa"
    echo "                (iqa.sh -b 总图片数, base=放弃保留原图 按无损计入含 base 口径)"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (顺序即执行顺序;"
    echo "                默认: ${DATASET_NAMES[*]}), 可选:"
    for ds in "${DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "d:q:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        q) IQA_METHOD="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 解析 -q: 逗号分隔展开为数组 (可选; 非空时启用 iqa)
if [ -n "${IQA_METHOD}" ]; then
    IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"
fi

# 解析 -d: 逗号分隔展开为数组; 空 = 默认全部 (按注册表顺序)
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${DATASET_NAMES[@]}")
fi

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
declare -A DATASET_PATH_ABS=()
for ds in "${SELECTED_DATASETS[@]}"; do
    if [ -z "${DATASET_PATHS[$ds]:-}" ]; then
        echo "错误: 未知数据集 '${ds}' (可选: ${DATASET_NAMES[*]})"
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

echo "压缩策略: ${COMPRESS_MODE} + --base-codec jpegls (base 图近无损 .jls, 放弃图保留原图)"
echo "编译参数: METHOD=10, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV}"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]}" || echo '未指定 (-q 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# 项目根 (bench_abs_delta 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ---- [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
#      若编译参数与上次不同必须全量重编才能生效) ----
echo ""
echo "############################################################"
echo "#  编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV})"
echo "############################################################"
echo "[build] image_dedup + bench_abs_delta + bench_restore..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}"
# 补编 bench 目标 (见 BENCH_BUILD_ARGS 注释)
for t in "${BENCH_TARGETS[@]}"; do
    "${EXP_SCRIPTS}/build.sh" -t "${t}" "${BENCH_BUILD_ARGS[@]}"
    if [ ! -x "${PROJECT_ROOT}/bin/${t}" ]; then
        echo "错误: ${t} 编译产物缺失: ${PROJECT_ROOT}/bin/${t}"
        exit 1
    fi
done

# ---- [2/2] 数据集循环 (compress -> abs_delta -> restore/iqa, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 压缩输出落 <数据集>/compress (运行前清空上一轮
    # 产物); results 统计结果之上套变体目录 jls-base/ (与 compass/,
    # jxl-base/ 并列互不覆盖), 内部按量化系数分一级 (固定 q10)
    COMPRESS_OUT="${DS_DIR}/compress"
    COMPRESS_RESULTS="${DS_DIR}/jls-base/compress_results/q${QUANT_DIV}"
    RESULTS="${DS_DIR}/jls-base/abs_delta_results/q${QUANT_DIV}"
    RESTORE_OUT="${DS_DIR}/jls-base/restore"
    RESTORE_RESULTS="${DS_DIR}/jls-base/restore_results/q${QUANT_DIV}"
    IQA_RESULTS="${DS_DIR}/jls-base/iqa_results/q${QUANT_DIV}"
    rm -rf "${COMPRESS_OUT}"
    mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
    fi

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [压缩] 输入即数据集本身, 策略 auto + --base-codec jpegls
    # (run_compress.sh 的 -l; EXP_STATS_DIR 把压缩实验日志重定向到
    # <数据集>/jls-base/compress_results/q10/)
    echo "[compress] ${ds} (模式: ${COMPRESS_MODE} --base-codec jpegls, 量化: ${QUANT_DIV})"
    EXP_STATS_DIR="${COMPRESS_RESULTS}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" \
        -m "${COMPRESS_MODE}" -l

    # [恢复/统计] bench_abs_delta -l 逐 cmp 冷恢复 + .jls 有损 base 冷解码,
    # 统计重编码前内存还原像素 vs 原图的 |Δ| 分布 (.cmp 与 .jls 同池非base
    # 口径); 恢复失败以非 0 退出, set -e 直接终止流水线
    echo "[restore/abs_delta] ${ds} (量化: ${QUANT_DIV})"
    (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta -l \
        -d "${COMPRESS_OUT}" \
        -i "${DS_PATH}" \
        -s "${RESULTS}/summary.txt" \
        -c "${RESULTS}/per_image.csv" \
        -g "${RESULTS}/hist.csv")
    echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"

    # [恢复时延] bench_restore -l 逐条目 (cmp + jls) 冷恢复并计时,
    #   恢复 jpg 落 <数据集>/jls-base/restore/ (运行前清空):
    #   含 base 口径 = 全体 (cmp+jls 实测 + 回退jpg 计 0ms, -b 从
    #   compress.log 解析 Base图片数 = 放弃保留原图数, 通常为 0);
    #   不含 base 口径 = 非base (cmp+jls 全实测);
    #   另附仅 jls 段供 JPEG-LS 代价归因。
    #   恢复 jpg 同时供 -q 指定的 iqa (jls 恢复图为近无损有损图, 正常打分)
    echo "[restore/bench] ${ds} (jls 模式三段口径)"
    rm -rf "${RESTORE_OUT}"
    mkdir -p "${RESTORE_OUT}" "${RESTORE_RESULTS}"
    (cd "${PROJECT_ROOT}" && ./bin/bench_restore \
        -d "${COMPRESS_OUT}" \
        -o "${RESTORE_OUT}" \
        -l \
        -b "$(grep -oP '^Base图片数:\s*\K[0-9]+' "${COMPRESS_OUT}/compress.log" 2>/dev/null || echo 0)" \
        -c "${RESTORE_RESULTS}/bench_samples.csv" \
        -s "${RESTORE_RESULTS}/summary.txt")
    echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv"

    # [iqa] 仅 -q 指定时执行: 恢复 jpg (cmp + jls, bench_restore 落盘)
    # vs 原始数据集, 每个指定方法各跑一次; -b 传数据集总图片数, iqa.sh
    # 据此反推 base 图数 (= 放弃保留原图张数, 按无损计入含 base 口径)
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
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
    fi
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/ jls-base/{compress_results,abs_delta_results,restore_results"
echo "   $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo ',iqa_results' )})"
echo "============================================================"
