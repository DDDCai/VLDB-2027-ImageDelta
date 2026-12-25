#!/bin/bash
#
# abs_delta 实验: compass jxl-base 变体 (--jxl-base)
#   compass.sh 的单遍简化版: 固定量化系数跑一遍, 压缩开启 --jxl-base
#
# 与 compass.sh 的区别:
#   - 单遍执行: 量化系数固定 DELTA_QUANT_DIV=10, 无逐量化循环
#   - 压缩策略 dct (仅无损条件满足走 DCT_SUB, 否则视为未匹配按 base 保留)
#   - 压缩开启 --jxl-base: base 图 (无差量) 与反压缩放弃图被 JPEG-XL
#     无损重压缩落盘 .jxl, 输出目录自包含 (不再依赖输入目录保留原图)
#   - 统计口径: 被压缩的图 (cmp 与 jxl) 一律计入非base, 只有保留原图
#     的才计入 base (base_images.txt 为空 = 全部图均在输出中)
#   - 单次恢复内联完成三件事 (bin/bench_restore_jxl, 跳过重编码与落盘):
#     每恢复一个条目立刻采样时延, |Δ| 只对 .cmp 统计, iqa 覆盖全体:
#       .cmp  冷恢复得到还原像素 (止于像素, 无重编码与落盘), 统计与原图
#             的 |Δ| 分布并计算 iqa (仅 -q);
#       .jxl  JXL 解码出整张图的像素 (RGB8, 全分辨率), 时延一直计到全部
#             像素产出为止; 不做 JPEG 重建/编码, 不落盘; iqa 不计算像素
#             (DCT 域无损, 一定无损), 但按无损完美值计入 iqa 统计;
#     时延统一口径: 每张图都实测 "从该文件得到像素所需时间":
#       [含 base]    全体 = cmp + jxl + 未进入输出、保留原图的 JPEG,
#                    全部实测 (-b 从 compress.log 的总图片数行 (base: N)
#                    解析, 通常为 0; 保留原图从原 JPG 解码出像素并计时);
#       [不含 base]  仅 cmp + jxl 实测 (nonbase_ 前缀);
#       [仅 base]    仅保留原图 JPEG 解码到像素 (base_ 前缀, 归因段);
#       [仅 jxl]     仅 .jxl 解码到像素 (jxl_ 前缀, 归因段)
#     注: .jxl 回退文件 (内容为原 JPEG 字节) 同样属实测样本,
#     已解码出像素并计时, 不按 0ms/base 处理。
#   - iqa: .cmp 实际计算还原像素, .jxl 按无损完美值计入; 未进入输出的
#     base 图 (通常为 0) 亦按无损常量计入含 base 口径
#   - 旧流程 (已废弃): bench_restore -j 重编码落盘恢复 jpg (时延含编码
#     与落盘) -> iqa.sh 对落盘 jpg 评分 (含二次损失); 以及 .jxl 仅解码
#     还原 JPEG 字节、不含像素解码的旧时延口径
#   - 压缩吞吐代价直接读 compress.log: 总耗时 (time 输出) 与 exp 报告的
#     各 pipe 耗时 (compress 阶段含 JXL 编码), 与默认模式同参数对照
#
# 用法:
#   exp_scripts/abs_delta/jxl_base_dct.sh [-q <iqa方法>[,<iqa方法>]] \
#                                     [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, 顺序即执行顺序; 默认 = 三个全部):
#   mix             ${HOME}/data/syn_oi/mix
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                              压缩输出 (cmp + jxl, 运行前清空重建)
#   <数据集>/jxl_base_dct/compress_results/q10/         压缩实验日志 (EXP_STATS_DIR 重定向)
#   <数据集>/jxl_base_dct/abs_delta_results/q10/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行, 供画分布图)
#   <数据集>/jxl_base_dct/restore_results/q10/
#     summary.txt       恢复时延箱线图统计 (含 base/不含 base/仅 base/
#                       仅 jxl 四段; 全部止于得到像素; 无重编码与落盘)
#     bench_samples.csv 逐样本明细 (cmp,depth,rep,ms; 含 .jxl 与保留原图行)
#   <数据集>/jxl_base_dct/iqa_results/q10/<方法>/summary.txt  iqa 评估输出 (仅 -q;
#                       .cmp 内联直评, .jxl 按无损完美值计入, 格式与
#                       iqa.sh 汇总一致)
#   (results 统计结果之上套一层变体目录 jxl_base_dct/, 与 compass/ 的结果并列互不覆盖)
#
# 编译参数 (与 compass.sh 一致, 仅量化固定):
#   METHOD=10           compass (旋转/翻转自适应)
#   CHAIN_MAX_DEPTH=8   差量链最大层数 (链条长度)
#   NUM_FEATURES=32     每张图提取的特征个数
#   DELTA_QUANT_DIV=10  选择性差量量化系数 (diff 阶段除, restore 阶段乘回)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] jxl_base_dct.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/jxl_base_dct/compress_results 下的 compress.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIV=10                          # 量化系数 (固定单遍)
COMPRESS_MODE="dct"                   # 压缩策略

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 bench 的 -t:
# iqa 样本 = cmp 实测 + jxl 按无损完美值计入; base 图数 =
# 总图片数 - 恢复图片数 (= 未进入输出、保留原图的 base 图, 通常为 0),
# 按无损常量计入 (与 abs_delta/compass.sh 的注册表一致)
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
)

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass, 同时触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV=10 选择性差量: 量化系数 (固定)
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)
# bench 目标补编参数: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带
# 删除上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编
# bench_restore_jxl.o 并链接 (参数与 BUILD_FIXED_ARGS 保持一致, 不扰动编译戳)
BENCH_BUILD_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV=10)
# bench 目标清单 (补编 + 产物存在性检查)
BENCH_TARGETS=(bench_restore_jxl)

# 数据集注册表: 名称 -> 路径 (顺序即执行顺序)
DATASET_NAMES=(mix seed-data-edit imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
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
    echo "说明: compass jxl-base 变体 (--jxl-base), 单遍执行:"
    echo "      方法 METHOD=10 (Compass), 压缩策略 ${COMPRESS_MODE},"
    echo "      CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV}"
    echo "      对每个数据集执行 compress (-m ${COMPRESS_MODE} --jxl-base) ->"
    echo "      bench_restore_jxl (单次恢复内联: .cmp 的 |Δ| 分布统计 + iqa,"
    echo "      .jxl 解码出整图像素并采样时延, 同时按无损完美值计入 iqa;"
    echo "      保留原图 JPG 也解码出像素并计时; 时延含 base/不含 base/"
    echo "      仅 base/仅 jxl 四段; 跳过重编码与落盘, 不产出恢复 jpg)"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 仅此两种), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                指定后同一次恢复 (bench) 内联完成 |Δ| 统计 + iqa +"
    echo "                恢复时延采样 (iqa: .cmp 计算, .jxl 无损按完美值计入);"
    echo "                不指定则仅 |Δ| 分布实验"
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

# 解析 -d: 逗号分隔展开为数组; 空 = 默认三个 (按注册表顺序)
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

echo "压缩策略: ${COMPRESS_MODE} + --jxl-base (base/放弃图退化 JXL)"
echo "编译参数: METHOD=10, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV}"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]}" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# 项目根 (bench_restore_jxl 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ---- [1/2] 编译: 传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
#      若编译参数与上次不同必须全量重编才能生效) ----
echo ""
echo "############################################################"
echo "#  编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${QUANT_DIV})"
echo "############################################################"
echo "[build] image_dedup + bench_restore_jxl..."
"${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}"
# 补编 bench 目标 (见 BENCH_BUILD_ARGS 注释)
for t in "${BENCH_TARGETS[@]}"; do
    "${EXP_SCRIPTS}/build.sh" -t "${t}" "${BENCH_BUILD_ARGS[@]}"
    if [ ! -x "${PROJECT_ROOT}/bin/${t}" ]; then
        echo "错误: ${t} 编译产物缺失: ${PROJECT_ROOT}/bin/${t}"
        exit 1
    fi
done

# ---- [2/2] 数据集循环 (compress -> bench_restore_jxl 单次内联
#      cmp 的 |Δ|+时延+iqa 与 jxl 的像素解码时延, 结果落数据集专门目录) ----
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 各数据集专门目录: 压缩输出落 <数据集>/compress (运行前清空上一轮
    # 产物); results 统计结果之上套变体目录 jxl_base_dct/ (与 compass/ 并列
    # 互不覆盖), 内部按量化系数分一级 (固定 q10); 无 restore/ 目录
    # (不落盘恢复 jpg)
    COMPRESS_OUT="${DS_DIR}/compress"
    COMPRESS_RESULTS="${DS_DIR}/jxl_base_dct/compress_results/q${QUANT_DIV}"
    RESULTS="${DS_DIR}/jxl_base_dct/abs_delta_results/q${QUANT_DIV}"
    RESTORE_RESULTS="${DS_DIR}/jxl_base_dct/restore_results/q${QUANT_DIV}"
    IQA_RESULTS="${DS_DIR}/jxl_base_dct/iqa_results/q${QUANT_DIV}"
    rm -rf "${COMPRESS_OUT}"
    mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        mkdir -p "${RESTORE_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
    fi

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    # [压缩] 输入即数据集本身, 策略 dct + --jxl-base (run_compress.sh
    # 的 -j; EXP_STATS_DIR 把压缩实验日志重定向到
    # <数据集>/jxl_base_dct/compress_results/q10/)
    echo "[compress] ${ds} (模式: ${COMPRESS_MODE} --jxl-base, 量化: ${QUANT_DIV})"
    EXP_STATS_DIR="${COMPRESS_RESULTS}" \
        "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" \
        -m "${COMPRESS_MODE}" -j

    # [恢复/统计/时延/iqa] bench_restore_jxl 单次恢复内联完成 (跳过重编码
    # 与落盘, 不产出恢复 jpg):
    #   - .jxl: JXL 解码出整张图的像素 (RGB8, 全分辨率), 时延止于全部像素
    #     产出; 不做 JPEG 重建/编码, 不落盘; iqa 不计算像素, 按无损完美值计入
    #   - .cmp: 逐图冷恢复得到还原像素, |Δ| 分布 vs 原图; 内联 iqa (仅 -q)
    #     实际计算 cmp 还原像素 Y 平面
    #   - 恢复时延: summary 统一 "到像素" 口径 (含 base / 不含 base /
    #     仅 base / 仅 jxl), -b 从 compress.log 的总图片数行 (base: N) 解析
    #     (未进入输出、保留原图的 base 数, 通常为 0); bench 优先读
    #     compress/base_images.txt 权威清单定位这些图 (无清单才按 -b
    #     做输出差集), 逐张 JPEG 解码出像素并计时 (不再 0ms);
    #     bench_samples.csv 逐样本 (cmp,depth,rep,ms)
    #   - iqa 含 base 口径: -t 传数据集总图片数, base = 总数 - 恢复数
    #     (= 未进入输出的 base 图, 通常为 0), 按无损常量计入;
    #     .jxl 已计入主样本池
    # 恢复失败以非 0 退出, set -e 直接终止流水线
    echo "[restore/abs_delta] ${ds} (量化: ${QUANT_DIV})"
    mkdir -p "${RESTORE_RESULTS}"
    bench_or=()
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        bench_or=(-q "${IQA_CSV}" \
                  -Q "${IQA_RESULTS}/%s/summary.txt" \
                  -t "${DATASET_TOTAL_IMGS[$ds]:-0}")
    fi
    (cd "${PROJECT_ROOT}" && ./bin/bench_restore_jxl \
        -d "${COMPRESS_OUT}" \
        -i "${DS_PATH}" \
        -b "$(grep -oP '^总图片数:.*\(base:\s*\K[0-9]+' "${COMPRESS_OUT}/compress.log" 2>/dev/null || echo 0)" \
        -r "${RESTORE_RESULTS}/summary.txt" \
        -C "${RESTORE_RESULTS}/bench_samples.csv" \
        ${bench_or[@]+"${bench_or[@]}"} \
        -s "${RESULTS}/summary.txt" \
        -c "${RESULTS}/per_image.csv" \
        -g "${RESULTS}/hist.csv")
    echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv (仅 cmp |Δ|)"
    echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv (cmp 到像素 / jxl 到整图解码)"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        for im in "${IQA_METHODS[@]}"; do
            echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im}, cmp 直评 + jxl 无损计入)"
        done
    fi
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/ jxl_base_dct/{compress_results,abs_delta_results,restore_results"
echo "   $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo ',iqa_results' )})"
echo "============================================================"
