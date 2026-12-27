#!/bin/bash
#
# Compass 单向 (hash_mode=0) vs max-8 (hash_mode=1) 对照实验:
#   压缩 / 质量 / 时延统计; 两个维度均用数组配置, 对组合逐一编译运行:
#     COMPASS_HASH_MODES=(0 1)       0=Compass 单向, 1=max-8
#     SIMD_CHOICES=(avx512 avx2 ssse3) 全局 SIMD 最高等级
#   本脚本自包含 (由 abs_delta/compass.sh 拷贝并适配, 不调用其他 compass 脚本)
#
# 恢复口径 (统一 "restore = 解码出像素", 与 abs_delta/jxl_base.sh 一致):
#   - 每张图实测 "从该文件得到像素所需时间": cmp 冷恢复止于得到还原像素,
#     不做 JPEG 重编码/落盘;
#   - 回退/保留为原 JPEG 的 base 图 (压缩端未产生 cmp, 保留在原数据集)
#     也必须解码成像素: bench 从原 JPEG 解码出像素并计时 (不再按 0ms 计),
#     计入 [含 base] 与 [仅 base] 归因段;
#   - 时延统计始终产出 (restore_results), 三段: [含 base] 全体实测 /
#     [不含 base] 仅 cmp / [仅 base] 仅保留原图 JPEG 解码。
#
# 与 realworld/compass.sh 的区别:
#   - 压缩策略固定 pixel (纯像素模式: 匹配成功一律 SIGNED_QUANT 像素差量,
#     即使满足无损条件也不走 DCT_SUB)
#   - 恢复阶段不使用 run_restore.sh (时延 bench), 而是调用 bin/bench_abs_delta:
#     逐 cmp 恢复, 在重编码之前的内存还原像素上 (解压差量 -> base像素+diff
#     -> 还原像素) 完成全部统计 —— 不再进行 JPEG 重编码与落盘 (重压缩会
#     造成像素二次损失, |Δ| 统计与 iqa 都必须在重编码前像素上做)
#   - iqa 可选 (-q <iqa方法>[,<iqa方法>], 仅 psnr|ssim): 指定后同一次恢复
#     内联完成三件事 —— 每解码一个 cmp 得到还原像素, 立刻 (1) 统计与原图
#     的像素差量绝对值 |Δ| 分布, (2) 在还原像素 Y 平面 vs 原图解码 Y 平面
#     上直接计算 iqa (iqa 工具同款实现: JPEG 灰度解码输出即 Y 平面, 免去
#     重编码/落盘/再解码), (3) 采样恢复时延 (止于得到像素); DCT_SUB 无损
#     路径的 iqa 按无损常量精确计入; 不指定 -q 则仅 |Δ| 分布 + 时延实验
#   - 旧流程 (已废弃, 输出备份于 restore_with_reencode/): 先全部解码 ->
#     重编码 jpg 落盘 (-o) -> 单独跑恢复 bench (时延含编码与落盘) -> 全部
#     恢复完成后 iqa.sh 对落盘 jpg 评分 (含重压缩二次损失); 新流程单次
#     恢复同时产出 |Δ| 统计 + 时延 + iqa, 三者口径全部止于像素
#
# 用法:
#   exp_scripts/max8/compass.sh [-s <avx512|avx2|ssse3|scalar>] \
#                               [-q <iqa方法>[,<iqa方法>]] \
#                               [-d <数据集名>[,<数据集名>...]]
#   -s 可选: 全局 SIMD 最高等级 (编译期 SIMD_LEVEL; 默认 avx512 = 3)
#   -q 可选, 仅 psnr|ssim (alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级
#   直评流程不兼容); 指定后同一次恢复额外输出逐方法 iqa。恢复时延统计
#   (含 base / 不含 base / 仅 base, 均止于像素) 始终产出, 一次运行产出
#   compress_results / restore_results / abs_delta_results (指定 -q 时另有
#   iqa_results)
#   结果根目录 EXP_DIR 默认为本脚本所在目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   mix             ${HOME}/data/syn_oi/mix
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   tiny-imagepulsev2  ${HOME}/data/tiny_datasets/imagepulsev2   (1000 张)
#   openimages_validate  ${HOME}/data/openimages_validate      (41620 张)
# 默认 (不传 -d): mix,seed-data-edit,imagepulsev2
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为最上层目录, <mode>_<simd> 为组合目录):
#   <数据集>/compress/                            压缩输出 (各组合共用, 每轮清空重建)
#   <数据集>/<mode>_<simd>/compass/compress_results/q<量化>/   压缩实验日志
#   <数据集>/<mode>_<simd>/compass/restore_results/q<量化>/
#     summary.txt     恢复时延箱线图统计 (三段: 含 base / 不含 base /
#                     仅 base; 全部止于得到像素, 无重编码与落盘)
#     bench_samples.csv 逐样本明细 (cmp,depth,rep,ms; 含保留原图解码行)
#   <数据集>/<mode>_<simd>/compass/iqa_results/q<量化>/<方法>/summary.txt
#                                                 iqa 评估输出 (仅 -q)
#   <数据集>/<mode>_<simd>/compass/abs_delta_results/q<量化>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行, 供画分布图)
#   (results 统计结果位于 <数据集>/<mode>_<simd>/compass/ 下; 压缩输出
#    放在 <数据集>/compress/ 并在组合之间覆盖; 无 restore/ 落盘 jpg 目录)
#   (量化 = QUANT_DIVS 数组内容, 默认 10)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志;
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的 summary.txt
trap 'rc=$?; echo ""; echo "[错误] compass.sh (max8) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/<mode>_<simd>/compass/compress_results 下的 compress.log; 若发生在 iqa 步骤, 见对应 iqa_results 下的 summary.txt" >&2' ERR

# 脚本位于 exp_scripts/max8/, 同级实验脚本在 exp_scripts/ 下
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIVS=(10)                       # 依次测试的量化系数 (编译期宏, 每轮全量重编)
COMPRESS_MODE="auto"                 # 压缩策略

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 手动配置实验组合维度 (对下面的数组做笛卡尔积, 每个组合单独编译):
#   COMPASS_HASH_MODES: 0=Compass 单向 (4 角选起点/方向 + tie 丢弃)
#                       1=max-8 (八方向 hash 取最大, 不做 tie 丢弃)
#   SIMD_CHOICES:       全局 SIMD 最高等级 (编译期 SIMD_LEVEL):
#                       avx512 (=3) / avx2 (=2) / ssse3 (=1) / scalar (=0, 调试)
# 结果目录: <EXP_DIR>/<数据集>/<mode_tag>_<simd>/compass/...
#   mode_tag = compass (hash_mode=0) 或 max8 (hash_mode=1)
# 压缩输出统一放 <EXP_DIR>/<数据集>/compress/ (每轮清空覆盖)
COMPASS_HASH_MODES=(0 1)
SIMD_CHOICES=(avx512 avx2 ssse3)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 tiny-imagepulsev2 openimages_validate)
DEFAULT_DATASETS=(mix seed-data-edit imagepulsev2)   # 不传 -d 时的默认三个
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tiny-imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
    [openimages_validate]="${HOME}/data/openimages_validate"
)

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# iqa.sh 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计 (两节箱线图数据相同)
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
    [tiny-imagepulsev2]=1000
    [openimages_validate]=41620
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
    echo "用法: $0 [-m <0|1>[,<0|1>]] [-s <avx512|avx2|ssse3|scalar>[,...]] [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -m <列表>     COMPASS_HASH_MODES 覆写: 0=Compass 单向, 1=max-8 (默认: ${COMPASS_HASH_MODES[*]})"
    echo "  -s <列表>     SIMD_CHOICES 覆写: avx512 / avx2 / ssse3 / scalar (默认: ${SIMD_CHOICES[*]})"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 仅此两种), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                指定后同一次恢复 (bench) 内联完成: 每解码一个 cmp 得到"
    echo "                还原像素即统计 |Δ| 分布 + 直接计算 iqa + 采样恢复时延"
    echo "                (得到像素为止), 不再 JPEG 重编码与落盘恢复 jpg;"
    echo "                不指定则仅 |Δ| 分布 + 恢复时延实验"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "                all = 全部, 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 按 COMPASS_HASH_MODES x SIMD_CHOICES 的组合逐个重编并运行:"
    echo "      DELTA_QUANT_DIV = ${QUANT_DIVS[*]}; 每个组合执行 compress -> bench_abs_delta"
    echo "      (重编码前还原像素 vs 原图的 |Δ| 分布统计, 跳过重编码与落盘)。"
    echo "      保护口径: 恢复时延始终输出 (含 base / 不含 base / 仅 base);"
    echo "      指定 -q 时同一次恢复额外输出逐方法 iqa。"
    echo "      结果输出到 EXP_DIR/<数据集>/<mode>_<simd>/compass/, 压缩输出在 EXP_DIR/<数据集>/compress/"
    echo "环境变量:"
    echo "  EXP_DIR            结果根目录 (默认: 本脚本所在目录)"
    exit 0
}

# ==================== 主逻辑 ====================

HASH_MODES_RAW=""
SIMD_CHOICES_RAW=""
while getopts "q:d:m:s:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        m) HASH_MODES_RAW="$OPTARG" ;;
        s) SIMD_CHOICES_RAW="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认本脚本目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-${SCRIPT_DIR}}")"

# -m / -s 可临时覆写配置区数组 (逗号分隔)
if [ -n "${HASH_MODES_RAW}" ]; then
    IFS=',' read -r -a COMPASS_HASH_MODES <<< "${HASH_MODES_RAW}"
fi
if [ -n "${SIMD_CHOICES_RAW}" ]; then
    IFS=',' read -r -a SIMD_CHOICES <<< "${SIMD_CHOICES_RAW}"
fi
if [ ${#COMPASS_HASH_MODES[@]} -eq 0 ] || [ ${#SIMD_CHOICES[@]} -eq 0 ]; then
    echo "错误: COMPASS_HASH_MODES / SIMD_CHOICES 不能为空" >&2
    exit 1
fi
for hm in "${COMPASS_HASH_MODES[@]}"; do
    case "${hm}" in
        0|1) ;;
        *) echo "错误: 无效的 hash 模式 '${hm}' (可选: 0=Compass单向, 1=max-8)" >&2; exit 1 ;;
    esac
done
for sc in "${SIMD_CHOICES[@]}"; do
    case "${sc}" in
        avx512|avx2|ssse3|scalar) ;;
        *) echo "错误: 无效的 SIMD 等级 '${sc}' (可选: avx512|avx2|ssse3|scalar)" >&2; exit 1 ;;
    esac
done

# 解析 -q: 逗号分隔展开为数组 (可选; 非空时启用时延 + 内联 iqa);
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
echo "压缩策略: ${COMPRESS_MODE}"
echo "hash 模式组合: ${COMPASS_HASH_MODES[*]} (0=Compass单向, 1=max-8)"
echo "SIMD 等级组合: ${SIMD_CHOICES[*]}"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (bench 内联像素级直评, 不落盘恢复图)" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# 项目根 (bench_abs_delta 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ---- 外层: hash 模式 x SIMD 等级组合循环 (每个组合单独编译) ----
for hm in "${COMPASS_HASH_MODES[@]}"; do
    if [ "${hm}" = "0" ]; then HASH_TAG="compass"; else HASH_TAG="max8"; fi
    for simd_choice in "${SIMD_CHOICES[@]}"; do
        case "${simd_choice}" in
            avx512) SIMD_LEVEL_NUM=3 ;;
            avx2)   SIMD_LEVEL_NUM=2 ;;
            ssse3)  SIMD_LEVEL_NUM=1 ;;
            scalar) SIMD_LEVEL_NUM=0 ;;
        esac
        COMBO_TAG="${HASH_TAG}_${simd_choice}"
        BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 "COMPASS_HASH_MODE=${hm}" "SIMD_LEVEL=${SIMD_LEVEL_NUM}")
        BENCH_BUILD_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 "COMPASS_HASH_MODE=${hm}" "SIMD_LEVEL=${SIMD_LEVEL_NUM}")
        echo ""
        echo "############################################################"
        echo "#  组合: hash_mode=${hm} (${HASH_TAG}), SIMD_LEVEL=${SIMD_LEVEL_NUM} (${simd_choice})"
        echo "############################################################"

        for qdiv in "${QUANT_DIVS[@]}"; do
            echo ""
            echo "------------------------------------------------------------"
            echo "  量化系数: DELTA_QUANT_DIV=${qdiv}"
            echo "------------------------------------------------------------"

            # [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
            # 换组合/量化系数必须全量重编才能生效)
            echo "[1/2] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, COMPASS_HASH_MODE=${hm}, SIMD_LEVEL=${SIMD_LEVEL_NUM}, DELTA_QUANT_DIV=${qdiv})..."
            "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
            # 恢复/统计阶段已按要求注释 (不需要测试恢复); 需要时取消下方注释:
            # "${EXP_SCRIPTS}/build.sh" -t bench_abs_delta "${BENCH_BUILD_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
            # if [ ! -x "${PROJECT_ROOT}/bin/bench_abs_delta" ]; then
            #     echo "错误: bench_abs_delta 编译产物缺失: ${PROJECT_ROOT}/bin/bench_abs_delta"
            #     exit 1
            # fi

            # ---- 内层: 数据集循环 (compress -> restore/abs_delta -> iqa, 结果落组合/数据集专门目录) ----
            for ds in "${SELECTED_DATASETS[@]}"; do
                DS_PATH="${DATASET_PATH_ABS[$ds]}"
                DS_DIR="${EXP_DIR}/${ds}"
                RESULT_DIR="${DS_DIR}/${COMBO_TAG}"

        # 顶层目录以 <EXP_DIR>/<数据集> 为最上层:
        #   压缩输出统一放 <EXP_DIR>/<数据集>/compress/ (每轮清空覆盖上次);
        #   各组合统计落 <EXP_DIR>/<数据集>/<mode>_<simd>/compass/...
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${RESULT_DIR}/compass/compress_results/q${qdiv}"
        # 恢复相关目录/变量 (恢复部分已注释; 需要恢复时一并取消注释)
        # RESULTS="${RESULT_DIR}/compass/abs_delta_results/q${qdiv}"
        # RESTORE_RESULTS="${RESULT_DIR}/compass/restore_results/q${qdiv}"
        # IQA_RESULTS="${RESULT_DIR}/compass/iqa_results/q${qdiv}"
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}"
        # if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        #     for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
        # fi

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # [2/2] 压缩: 输入即数据集本身, 策略固定 pixel (EXP_STATS_DIR 把
        # 压缩实验日志重定向到 <数据集>/<mode>_<simd>/compass/compress_results/q<量化>/)
        echo "[compress] ${ds} (模式: ${COMPRESS_MODE}, 量化: ${qdiv})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}"

#         # [3/3] 恢复 + 统计 + 时延 + iqa: bench_abs_delta 逐 cmp 冷恢复,
#         # 单次恢复在重编码前内存还原像素上完成: |Δ| 分布统计 (始终) +
#         # 恢复时延采样 (始终, 止于得到像素) + 内联 iqa (仅 -q, DCT_SUB
#         # 无损路径按无损常量精确计入); 不进行 JPEG 重编码与落盘。
#         #
#         # 恢复统一口径 "解码出像素": bench 按 <压缩输出>/base_images.txt
#         # 定位未进入输出、保留为原 JPEG 的图, 逐张从原图解码出像素并计时
#         # —— 其恢复时间计入统计, 不再按 0ms 处理。
#         #
#         # -q 附加参数:
#         #   -t <数据集总图片数>  iqa 含 base 口径 (base = 总数 - 恢复数,
#         #                        同旧流程 iqa.sh -b 语义; 未登记不传)
#         #   -q <方法列表> -Q <输出模板>  逐方法 iqa 输出
#         #                                iqa_results/q<量化>/<方法>/summary.txt
#         echo "[restore/abs_delta] ${ds} (量化: ${qdiv})"
#         bench_or=(-r "${RESTORE_RESULTS}/summary.txt" \
#                   -C "${RESTORE_RESULTS}/bench_samples.csv")
#         if [ ${#IQA_METHODS[@]} -gt 0 ]; then
#             bench_or+=(-q "${IQA_CSV}" \
#                        -Q "${IQA_RESULTS}/%s/summary.txt")
#             if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
#                 bench_or+=(-t "${DATASET_TOTAL_IMGS[$ds]}")
#             fi
#         fi
#         (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta \
#             -d "${COMPRESS_OUT}" \
#             -i "${DS_PATH}" \
#             ${bench_or[@]+"${bench_or[@]}"} \
#             -s "${RESULTS}/summary.txt" \
#             -c "${RESULTS}/per_image.csv" \
#             -g "${RESULTS}/hist.csv")
#         echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
#                 echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv" \
#                      "(恢复时延, 含 base / 不含 base / 仅 base, 均到像素)"
#                 if [ ${#IQA_METHODS[@]} -gt 0 ]; then
#                     for im in "${IQA_METHODS[@]}"; do
#                         echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im}, 还原像素直评)"
#                     done
#                 fi
            done
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各组合结果位于 ${EXP_DIR}/<数据集>/<mode>_<simd>/"
echo "  目录示例: ${EXP_DIR}/mix/compass_avx512/... , ${EXP_DIR}/mix/max8_ssse3/..."
echo "  压缩输出: ${EXP_DIR}/<数据集>/compress/ (每轮清空覆盖, 不保留)"
echo "  (compress_results 已产出; 恢复/abs_delta/restore/iqa 步骤已注释, 未运行)"
echo "  (如需恢复统计, 取消脚本中 [3/3] 恢复部分及 bench_abs_delta 编译的注释)"
echo "============================================================"
