#!/bin/bash
#
# abs_delta 实验: compass jls-base 变体 (--base-codec jpegls)
#   jxl_base.sh 的同构版: 逐个量化系数循环跑 (QUANT_DIVS), 压缩开启 --base-codec jpegls
#
# 与 jxl_base.sh 的区别 (统计口径完全一致: 被压缩过的图都是非base):
#   - 压缩开启 --base-codec jpegls: base 图 (无差量) 以 JPEG-LS 近无损
#     压缩落盘 .jls (误差界 Near=DELTA_QUANT_DIV-1), 反压缩放弃图保留
#     原图 (留在输入目录, 计入 base), 输出目录自包含
#   - .jls 是有损 base (与 .jxl 无损不同): 其 |Δ| 不为 0, 由
#     bench_abs_delta -l 三平面冷解码后与 .cmp 同池计入非base 分布
#     ( depth=第 1 层); cmp 链根为 .jls 时恢复端自动先解码 base
#   - 单次恢复内联完成三件事 (bin/bench_abs_delta -l, 跳过重编码与落盘):
#     每解码一个条目 (cmp 或 .jls) 得到还原像素, 立刻 (1) 统计与原图的
#     像素差量绝对值 |Δ| 分布, (2) 在还原像素 Y 平面 vs 原图解码 Y 平面
#     上直接计算 iqa (iqa 工具同款实现), (3) 采样恢复时延 (止于得到像素,
#     不含原图解码/统计/iqa, 无重编码与落盘); 时延 summary 统一口径
#     "解码出像素", 四段:
#       [含 base]    全体 = cmp + jls + 保留原图, 全部实测;
#       [不含 base]  非base = cmp + jls 全部实测 (nonbase_ 前缀);
#       [仅 base]    仅反压缩放弃、保留为原 JPEG 的图从原图解码出像素并
#                    计时 (base_ 前缀; 恢复时间计入统计, 不再按 0ms);
#       [仅 jls]     仅 .jls base 的解码恢复时延 (jls_ 前缀, 归因段)
#     保留原图优先按 <压缩输出>/base_images.txt 定位, 无清单时按 -b
#     (compress.log 的 Base图片数) 做输出差集。
#   - 旧流程 (已废弃): bench_restore -l 重编码落盘恢复 jpg (时延含编码
#     与落盘) -> iqa.sh 对落盘 jpg 评分 (含二次损失)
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
#   <数据集>/jls-base/compress_results/q<系数>/         压缩实验日志 (EXP_STATS_DIR 重定向)
#   <数据集>/jls-base/abs_delta_results/q<系数>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value;
#                     含 .jls 有损 base 同池实测, jls_total 键记录张数)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率;
#                     .jls 行 depth=1)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行,
#                     供画分布图; 含 .jls 条目)
#   <数据集>/jls-base/restore_results/q<系数>/
#     summary.txt       恢复时延箱线图统计 (含 base / 不含 base / 仅 base /
#                       仅 jls 四段; 全部止于得到像素, 无重编码与落盘,
#                       无恢复 jpg)
#     bench_samples.csv 逐样本明细 (cmp,depth,rep,ms; 含保留原图解码行)
#   <数据集>/jls-base/iqa_results/q<系数>/<方法>/summary.txt  iqa 评估输出 (仅 -q;
#                       bench 内联直评, 格式与 iqa.sh 汇总一致)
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

QUANT_DIVS=(2)                       # 量化系数数组 (逐个循环实验: 每个 DIV
                                      # 全量重编后跑全部数据集), 例: (10 20 40)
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

# 固定编译参数 (透传给 build.sh 的 make 变量; BUILD_FIXED_ARGS /
# BENCH_BUILD_ARGS 在主循环内按当前遍历的量化系数 QUANT_DIV 展开):
#   METHOD=10          compass, 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV    选择性差量: 量化系数 (编译期宏, 逐个取自 QUANT_DIVS)
# bench 目标清单 (补编 + 产物存在性检查)
BENCH_TARGETS=(bench_abs_delta)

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
    echo "      CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV={${QUANT_DIVS[*]}} 逐个循环"
    echo "      对每个数据集执行 compress (-m ${COMPRESS_MODE} --base-codec jpegls) ->"
    echo "      bench_abs_delta -l (单次解码内联: |Δ| 分布统计, .cmp + .jls 有损"
    echo "      base 同池非base 口径 + 恢复时延采样 (统一止于像素: 含 base/不含"
    echo "      base/仅 base/仅 jls 四段; 反压缩放弃、保留为原 JPEG 的图也从"
    echo "      原图解码出像素并计时) + 内联 iqa; 跳过重编码与落盘, 不产出恢复 jpg)"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 仅此两种), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                指定后同一次解码 (bench) 内联完成 |Δ| 统计 + iqa;"
    echo "                不指定则仅 |Δ| 分布 + 恢复时延实验"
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

# 解析 -q: 逗号分隔展开为数组 (可选; 非空时启用内联 iqa);
# bench 内联直评仅支持 psnr|ssim; none = 显式关闭 iqa
if [ "${IQA_METHOD}" = "none" ]; then
    IQA_METHODS=()
elif [ -n "${IQA_METHOD}" ]; then
    IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"
    for im in "${IQA_METHODS[@]}"; do
        case "${im}" in
            psnr|ssim) ;;
            none)
                echo "错误: -q none 不能与其他 iqa 方法混用"
                exit 1
                ;;
            *)
                echo "错误: 不支持的 iqa 方法 '${im}' (bench 内联直评仅支持 psnr|ssim;"
                echo "      alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级直评流程不兼容;"
                echo "      none = 不跑 iqa)"
                exit 1
                ;;
        esac
    done
fi
IQA_CSV="$(IFS=','; echo "${IQA_METHODS[*]}")"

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
echo "编译参数: METHOD=10, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV={${QUANT_DIVS[*]}} (逐个循环)"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]}" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# 项目根 (bench_abs_delta 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ---- 量化系数 x 数据集 双层循环: DELTA_QUANT_DIV 是编译期宏, 每个 DIV
#      全量重编一次 (METHOD= 触发 build.sh clean) 后再跑全部数据集;
#      量化发生在 compress 的 diff 阶段, 换系数必须重新压缩 ----
for QUANT_DIV in "${QUANT_DIVS[@]}"; do

    BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=${QUANT_DIV})
    # bench 目标补编参数: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带
    # 删除上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编
    # bench_abs_delta.o 并链接 (参数与 BUILD_FIXED_ARGS 保持一致, 不扰动编译戳)
    BENCH_BUILD_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=${QUANT_DIV})

    # ---- [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
    #      若编译参数与上次不同必须全量重编才能生效) ----
    echo ""
    echo "############################################################"
    echo "#  [DIV=${QUANT_DIV}] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV})"
    echo "############################################################"
    echo "[build] image_dedup + bench_abs_delta..."
    "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}"
    # 补编 bench 目标 (见 BENCH_BUILD_ARGS 注释)
    for t in "${BENCH_TARGETS[@]}"; do
        "${EXP_SCRIPTS}/build.sh" -t "${t}" "${BENCH_BUILD_ARGS[@]}"
        if [ ! -x "${PROJECT_ROOT}/bin/${t}" ]; then
            echo "错误: ${t} 编译产物缺失: ${PROJECT_ROOT}/bin/${t}"
            exit 1
        fi
    done

    # ---- [2/2] 数据集循环 (compress -> bench_abs_delta -l 单次内联
    #      |Δ|+时延+iqa, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 压缩输出落 <数据集>/compress (运行前清空上一轮
        # 产物); results 统计结果之上套变体目录 jls-base/ (与 compass/,
        # jxl-base/ 并列互不覆盖), 内部按量化系数分一级 (q${QUANT_DIV}); 无
        # restore/ 目录 (不落盘恢复 jpg)
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/jls-base/compress_results/q${QUANT_DIV}"
        RESULTS="${DS_DIR}/jls-base/abs_delta_results/q${QUANT_DIV}"
        RESTORE_RESULTS="${DS_DIR}/jls-base/restore_results/q${QUANT_DIV}"
        IQA_RESULTS="${DS_DIR}/jls-base/iqa_results/q${QUANT_DIV}"
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}" \
                 "${RESTORE_RESULTS}"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
        fi

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH}) | 量化系数 DELTA_QUANT_DIV=${QUANT_DIV}"
        echo "------------------------------------------------------------"

        # [压缩] 输入即数据集本身, 策略 auto + --base-codec jpegls
        # (run_compress.sh 的 -l; EXP_STATS_DIR 把压缩实验日志重定向到
        # <数据集>/jls-base/compress_results/q${QUANT_DIV}/)
        echo "[compress] ${ds} (模式: ${COMPRESS_MODE} --base-codec jpegls, 量化: ${QUANT_DIV})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" \
            -m "${COMPRESS_MODE}" -l

        # [恢复/统计/时延/iqa] bench_abs_delta -l 单次解码内联完成 (跳过重编码
        # 与落盘, 不产出恢复 jpg):
        #   - |Δ| 分布: .cmp 恢复 + .jls 有损 base 冷解码, 同池非base 口径
        #   - 恢复时延 (统一 "解码出像素"): cmp 止于还原像素, .jls 止于
        #     三平面解码像素; summary 四段 (含 base / 不含 base / 仅 base
        #     归因 / 仅 jls 归因); bench 按 base_images.txt 定位反压缩放弃、
        #     保留为原 JPEG 的图, 逐张从原图解码出像素并计时 (不再按 0ms);
        #     bench_samples.csv 逐样本明细 (cmp,depth,rep,ms)
        #   - 内联 iqa (仅 -q): 还原像素 Y 平面 vs 原图解码 Y 平面, -t 传数据集
        #     总图片数 (base = 总数 - 恢复数, 同旧流程 iqa.sh -b 语义)
        # 恢复失败以非 0 退出, set -e 直接终止流水线
        echo "[restore/abs_delta] ${ds} (量化: ${QUANT_DIV})"
        mkdir -p "${RESTORE_RESULTS}"
        bench_or=()
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            bench_or=(-q "${IQA_CSV}" \
                      -Q "${IQA_RESULTS}/%s/summary.txt" \
                      -t "${DATASET_TOTAL_IMGS[$ds]:-0}")
        fi
        (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta -l \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            -r "${RESTORE_RESULTS}/summary.txt" \
            -C "${RESTORE_RESULTS}/bench_samples.csv" \
            ${bench_or[@]+"${bench_or[@]}"} \
            -s "${RESULTS}/summary.txt" \
            -c "${RESULTS}/per_image.csv" \
            -g "${RESULTS}/hist.csv")
        echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
        echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv (恢复时延, 得到像素为止)"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            for im in "${IQA_METHODS[@]}"; do
                echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im}, 还原像素直评)"
            done
        fi
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/ jls-base/{compress_results,abs_delta_results,restore_results"
echo "   $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo ',iqa_results' )},"
echo "   内部按量化系数分一级 q<系数>/, 本轮跑过: ${QUANT_DIVS[*]})"
echo "============================================================"
