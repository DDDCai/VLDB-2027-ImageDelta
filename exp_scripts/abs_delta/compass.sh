#!/bin/bash
#
# abs_delta 实验: compass pixel 模式的恢复像素绝对差量分布
#   逐量化系数 (build) x 逐数据集 (compress (-m pixel) -> bench_abs_delta)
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
#   exp_scripts/abs_delta/compass.sh [-q <iqa方法>[,<iqa方法>]] \
#                                    [-d <数据集名>[,<数据集名>...]]
#   -q 可选, 仅 psnr|ssim (alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级
#   直评流程不兼容); 指定后同一次恢复额外输出逐方法 iqa。恢复时延统计
#   (含 base / 不含 base / 仅 base, 均止于像素) 始终产出, 一次运行产出
#   compress_results / restore_results / abs_delta_results (指定 -q 时另有
#   iqa_results)
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   mix             ${HOME}/data/syn_oi/mix
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   openimages_validate  ${HOME}/data/openimages_validate   (41620 张, 无冗余原始图)
#   tiny-imagepulsev2  ${HOME}/data/tiny_datasets/imagepulsev2   (1000 张)
#   real_editing    ${HOME}/data/seed-data-edit/real_editing   (103220 张)
#   tiny-mix              ${HOME}/data/tiny_datasets/mix            (1000 张)
#   tiny-seed-data-edit   ${HOME}/data/tiny_datasets/seed-data-edit (1015 张)
# 默认 (不传 -d): mix,seed-data-edit,imagepulsev2
# 三个 tiny-* 与 abs_delta/xfeat.sh 的数据集注册表一一对应, 便于两种检测器在同一
# 批小数据集上直接出对照表 (xfeat.sh 产出在 <数据集>/localfeat/ 下, 互不覆盖)
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                            压缩输出 (cmp 文件, 每轮运行前清空重建)
#   <数据集>/compass/compress_results/q<量化>/    压缩实验日志 (经 EXP_STATS_DIR 从 exp_results 重定向)
#   <数据集>/compass/restore_results/q<量化>/
#     summary.txt     恢复时延箱线图统计 (三段: 含 base / 不含 base /
#                     仅 base; 全部止于得到像素, 无重编码与落盘)
#     bench_samples.csv 逐样本明细 (cmp,depth,rep,ms; 含保留原图解码行)
#   <数据集>/compass/iqa_results/q<量化>/<方法>/summary.txt  iqa 评估输出
#                                                 (仅 -q; bench 内联直评,
#                                                 格式与 iqa.sh 汇总一致)
#   <数据集>/compass/abs_delta_results/q<量化>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行, 供画分布图)
#   (results 统计结果之上套一层方法目录 compass/, 后续其他方法的结果并列
#    放 <数据集>/<方法>/ 下, 互不覆盖; restore_results/ 始终产生,
#    iqa_results/ 仅在 -q 指定 iqa 时产生; 无 restore/ 目录 —— 不落盘恢复 jpg)
#   (量化 = QUANT_DIVS 数组内容, 默认 10)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志;
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的 summary.txt
trap 'rc=$?; echo ""; echo "[错误] compass.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/compass/compress_results 下的 compress.log; 若发生在 iqa 步骤, 见对应 <数据集>/compass/iqa_results 下的 summary.txt" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIVS=(10)                       # 依次测试的量化系数 (编译期宏, 每轮全量重编)
COMPRESS_MODE="auto"                 # 压缩策略

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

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
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 openimages_validate tiny-imagepulsev2 real_editing tiny-mix tiny-seed-data-edit)
DEFAULT_DATASETS=(mix seed-data-edit imagepulsev2)   # 不传 -d 时的默认三个
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [openimages_validate]="${HOME}/data/openimages_validate"
    [tiny-imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
    [real_editing]="${HOME}/data/seed-data-edit/real_editing"
    [tiny-mix]="${HOME}/data/tiny_datasets/mix"
    [tiny-seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
)

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# iqa.sh 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计 (两节箱线图数据相同)
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
    [openimages_validate]=41620
    [tiny-imagepulsev2]=1000
    [real_editing]=103220
    [tiny-mix]=1000
    [tiny-seed-data-edit]=1015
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
    echo "选项:"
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
    echo "说明: compass 方法固定 pixel 模式 (匹配成功一律 SIGNED_QUANT), 对量化系数"
    echo "      DELTA_QUANT_DIV = ${QUANT_DIVS[*]} (见脚本配置区 QUANT_DIVS 数组)"
    echo "      逐个全量重编, 每轮对每个数据集执行 compress (-m pixel) ->"
    echo "      bench_abs_delta (重编码前还原像素 vs 原图的 |Δ| 分布统计,"
    echo "      跳过重编码与落盘)。恢复统一口径 = 解码出像素: 恢复时延始终输出"
    echo "      (含 base / 不含 base / 仅 base), 回退保留为原 JPEG 的图也从原图"
    echo "      解码出像素并计入; 指定 -q 时同一次恢复额外输出逐方法 iqa。"
    echo "      结果输出到 EXP_DIR 下该数据集专门目录 <数据集>/compass/"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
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
echo "压缩策略: ${COMPRESS_MODE} (固定: compass 纯像素模式)"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (bench 内联像素级直评, 不落盘恢复图)" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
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

    # ---- 内层: 数据集循环 (compress -> restore/abs_delta -> iqa, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 压缩输出落 <数据集>/compress (不按量化分级以
        # 省空间, 每轮运行前清空上一轮产物); results 统计结果之上套方法
        # 目录 compass/ (其他方法的结果并列放 <数据集>/<方法>/ 下互不覆盖),
        # 内部按量化系数分一级, 互不覆盖; 无 restore/ 目录 (不落盘恢复 jpg)
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/compass/compress_results/q${qdiv}"
        RESULTS="${DS_DIR}/compass/abs_delta_results/q${qdiv}"
        RESTORE_RESULTS="${DS_DIR}/compass/restore_results/q${qdiv}"
        IQA_RESULTS="${DS_DIR}/compass/iqa_results/q${qdiv}"
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}" \
                 "${RESTORE_RESULTS}"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
        fi

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # [2/3] 压缩: 输入即数据集本身, 策略固定 pixel (EXP_STATS_DIR 把
        # 压缩实验日志重定向到 <数据集>/compass/compress_results/q<量化>/)
        echo "[compress] ${ds} (模式: ${COMPRESS_MODE}, 量化: ${qdiv})"
        EXP_STATS_DIR="${COMPRESS_RESULTS}" \
            "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" -m "${COMPRESS_MODE}"

        # [3/3] 恢复 + 统计 + 时延 + iqa: bench_abs_delta 逐 cmp 冷恢复,
        # 单次恢复在重编码前内存还原像素上完成: |Δ| 分布统计 (始终) +
        # 恢复时延采样 (始终, 止于得到像素) + 内联 iqa (仅 -q, DCT_SUB
        # 无损路径按无损常量精确计入); 不进行 JPEG 重编码与落盘。
        #
        # 恢复统一口径 "解码出像素": bench 按 <压缩输出>/base_images.txt
        # 定位未进入输出、保留为原 JPEG 的图, 逐张从原图解码出像素并计时
        # —— 其恢复时间计入统计, 不再按 0ms 处理。
        #
        # -q 附加参数:
        #   -t <数据集总图片数>  iqa 含 base 口径 (base = 总数 - 恢复数,
        #                        同旧流程 iqa.sh -b 语义; 未登记不传)
        #   -q <方法列表> -Q <输出模板>  逐方法 iqa 输出
        #                                iqa_results/q<量化>/<方法>/summary.txt
        echo "[restore/abs_delta] ${ds} (量化: ${qdiv})"
        bench_or=(-r "${RESTORE_RESULTS}/summary.txt" \
                  -C "${RESTORE_RESULTS}/bench_samples.csv")
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            bench_or+=(-q "${IQA_CSV}" \
                       -Q "${IQA_RESULTS}/%s/summary.txt")
            if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
                bench_or+=(-t "${DATASET_TOTAL_IMGS[$ds]}")
            fi
        fi
        (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            ${bench_or[@]+"${bench_or[@]}"} \
            -s "${RESULTS}/summary.txt" \
            -c "${RESULTS}/per_image.csv" \
            -g "${RESULTS}/hist.csv")
        echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
        echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv" \
             "(恢复时延, 含 base / 不含 base / 仅 base, 均到像素)"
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
echo "  (compress/ compass/{compress_results,abs_delta_results,restore_results};"
echo "   指定 -q 时另有 compass/iqa_results)"
echo "============================================================"
