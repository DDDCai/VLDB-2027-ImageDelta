#!/bin/bash
#
# abs_delta 实验 (PXDedup): PXDedup 恢复像素绝对差量分布
#   逐数据集 (pxdedup -c -> bench_abs_delta_pxdedup)
#
# 与 abs_delta/compass.sh 的区别:
#   - 压缩端为独立子项目 pxdedup (像素块级指纹去重, 输出 PXDD 格式 .cmp +
#     回退保留的原图 jpg + fp_index_{Y,Cb,Cr}.dat), 没有需要逐轮全量重编的
#     编译期量化参数 (块指纹量化系数 PXDEDUP_QUANT_DIV 固定为 5), 故无外层
#     量化循环, 编译一次后直接逐数据集执行
#   - 压缩产物与结果全部收在方法目录 <数据集>/pxdedup/ 下 (主项目的
#     <数据集>/compress 是主项目 cmp 格式, 二者会互相覆盖)
#   - 恢复端调用 bin/bench_abs_delta_pxdedup: 逐 cmp 冷恢复 (指纹索引常驻),
#     在重编码之前的内存还原像素上 (kept_jpeg 解码 + non-kept 源块回填
#     -> 还原像素) 完成全部统计 —— 不再进行 JPEG 重编码与落盘 (重压缩会
#     造成像素二次损失, |Δ| 统计与 iqa 都必须在重编码前像素上做)
#   - 恢复统一口径 "解码出像素": 回退保留为原 JPEG 的 base 图 (无 cmp)
#     同样必须解码成像素 —— bench 从压缩输出目录的保留原图逐张 JPEG 解码
#     并计时 (不再按 0ms 计), 计入 [含 base] 与 [仅 base] 归因段;
#     时延统计三段: [含 base] 全体实测 / [不含 base] 仅 cmp / [仅 base]
#   - iqa 可选 (-q <iqa方法>[,<iqa方法>], 仅 psnr|ssim): 指定后同一次恢复
#     内联完成三件事 —— 每解码一个 cmp 得到还原像素, 立刻 (1) 统计与原图
#     的像素差量绝对值 |Δ| 分布, (2) 在还原像素 Y 平面 vs 原图解码 Y 平面
#     上直接计算 iqa (iqa 工具同款实现: JPEG 灰度解码输出即 Y 平面, 免去
#     重编码/落盘/再解码), (3) 采样恢复时延 (止于得到像素); 不指定则
#     |Δ| 分布 + 恢复时延实验
#   - 旧流程 (已废弃, 输出备份于 restore_with_reencode/): 先全部解码 ->
#     重编码 jpg 落盘 -> 单独跑恢复 bench (时延含编码与落盘) -> 全部恢复
#     完成后 iqa.sh 对落盘 jpg 评分 (含重压缩二次损失); 新流程单次恢复
#     同时产出 |Δ| 统计 + 时延 + iqa, 三者口径全部止于像素
#
# 用法:
#   exp_scripts/abs_delta/pxdedup.sh [-q <iqa方法>[,<iqa方法>]] \
#                                    [-d <数据集名>[,<数据集名>...]] [-k]
#   -q 可选, 仅 psnr|ssim (alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级
#   直评流程不兼容); 指定后同一次恢复额外输出逐方法 iqa。恢复时延统计
#   (含 base / 不含 base / 仅 base, 均止于像素) 始终产出, 一次运行产出
#   compress_results / restore_results / abs_delta_results (指定 -q 时另有
#   iqa_results)
#   -k 跳过压缩, 复用 <数据集>/pxdedup/compress 下已有压缩产物 (重跑统计用)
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
#   <数据集>/pxdedup/compress/            pxdedup 压缩输出 (cmp + 保留 jpg +
#                                         指纹索引; 非 -k 时每轮清空重建)
#   <数据集>/pxdedup/compress_results/    压缩日志 (compress.log) 与 pxdedup
#                                         exp_results 统计报告 (含保留原图数)
#   <数据集>/pxdedup/restore_results/q5.txt  恢复时延统计 (始终产出; bench -r,
#                                         格式与 bench_restore_pxdedup 一致,
#                                         三段: 含 base / 不含 base / 仅 base,
#                                         均止于得到像素, 无落盘恢复 jpg)
#   <数据集>/pxdedup/iqa_results/<方法>/q5.txt  iqa 评估输出 (仅 -q; bench
#                                         内联直评, 格式与 iqa.sh 汇总一致)
#   <数据集>/pxdedup/abs_delta_results/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率;
#                     depth = 该 cmp 经指纹引用的其他文件数, 未知为 -1)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行)
#   (results 统计结果之上套一层方法目录 pxdedup/, 与其他方法的结果并列放
#    <数据集>/<方法>/ 下, 互不覆盖; 无 restore/ 目录 —— 不落盘恢复 jpg;
#    restore_results/ 始终产生, iqa_results/ 仅在 -q 指定 iqa 时产生)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] pxdedup.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/pxdedup/compress_results/compress.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# 项目根 (pxdedup 子项目与 bench 二进制所在, 相对路径以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

PXD_BIN="${PROJECT_ROOT}/pxdedup/bin/pxdedup"          # 压缩端二进制
BENCH_BIN="${PROJECT_ROOT}/bin/bench_abs_delta_pxdedup" # 统计端二进制
# pxdedup 统计报告 (exp_stats) 固定写在项目根 exp_results/ 下, 压缩后按
# 运行时间戳挑出本次运行产生的报告, 移入 <数据集>/pxdedup/compress_results/
EXP_REPORT_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 tb)
DEFAULT_DATASETS=(mix seed-data-edit imagepulsev2)   # 不传 -d 时的默认三个
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tb]="${HOME}/data/imdedup_plus/tb"
)

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 (仅 psnr|ssim)

# PXDedup 无编译期量化循环 (块指纹量化系数 PXDEDUP_QUANT_DIV 固定为 5),
# 恢复时延 / iqa 结果文件沿用量化命名 q5 (与旧流程输出结构一致)
QUANT_TAG="q5"

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 bench 的 -t:
# bench 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损
# 计); 未登记的数据集不传 -t, bench 默认 base 0 张 (两节箱线图数据相同)
declare -A DATASET_TOTAL_IMGS=(
    [tb]=317812
    [seed-data-edit]=204408
    [imagepulsev2]=226118
    [mix]=285133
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
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]] [-k]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 仅此两种), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                指定后同一次恢复 (bench) 内联完成: 每解码一个 cmp 得到"
    echo "                还原像素即统计 |Δ| 分布 + 直接计算 iqa; 恢复时延统计"
    echo "                (含 base / 不含 base / 仅 base, 均到像素) 始终输出,"
    echo "                保留原图 JPEG 也解码出像素并计时 (不再 0ms);"
    echo "                不指定则 |Δ| 分布 + 恢复时延实验"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "                all = 全部, 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -k            跳过压缩, 复用 <数据集>/pxdedup/compress 已有产物"
    echo "  -h            显示帮助"
    echo "说明: 编译 pxdedup 与 bench_abs_delta_pxdedup 后, 逐数据集执行"
    echo "      pxdedup -c 压缩 -> bench_abs_delta_pxdedup (重编码前还原像素 vs"
    echo "      原图的 |Δ| 分布统计, 跳过重编码与落盘; 恢复时延始终输出, 指定"
    echo "      -q 时额外输出逐方法 iqa, 均不落盘恢复 jpg); 结果输出"
    echo "      到 EXP_DIR 下该数据集专门目录 <数据集>/pxdedup/"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

SKIP_COMPRESS=false
while getopts "d:kq:h" opt; do
    case $opt in
        d) SELECTED_RAW="$OPTARG" ;;
        k) SKIP_COMPRESS=true ;;
        q) IQA_METHOD="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -q: 逗号分隔展开为数组; bench 内联直评仅支持 psnr|ssim;
# none = 显式关闭 iqa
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

echo "方法:     PXDedup (像素块级指纹去重, 块指纹量化系数固定 5, 见 pxdedup/pxdedup.h)"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (bench 内联像素级直评, 不落盘恢复图)" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "压缩:     $( [ "${SKIP_COMPRESS}" = true ] && echo '跳过 (-k, 复用已有产物)' || echo 'pxdedup -c' )"

# [1/2] 编译: pxdedup 对象 + 统计 bench (无编译期量化参数, 只需编一次)
echo ""
echo "[1/2] 编译 (pxdedup + bench_abs_delta_pxdedup)..."
"${EXP_SCRIPTS}/build.sh" -t bench_abs_delta_pxdedup
if [ ! -x "${PXD_BIN}" ]; then
    echo "错误: pxdedup 二进制缺失: ${PXD_BIN}"
    exit 1
fi
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: bench_abs_delta_pxdedup 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi

# [2/2] 逐数据集: 压缩 -> 恢复/统计 (结果落数据集专门目录)
for ds in "${SELECTED_DATASETS[@]}"; do
    DS_PATH="${DATASET_PATH_ABS[$ds]}"
    DS_DIR="${EXP_DIR}/${ds}"

    # 方法目录: 压缩产物、压缩日志与统计结果都并列放 <数据集>/pxdedup/ 下
    # (与主项目 compass 的 <数据集>/compress 分开, 两种 cmp 格式互不覆盖)
    COMPRESS_OUT="${DS_DIR}/pxdedup/compress"
    COMPRESS_RESULTS="${DS_DIR}/pxdedup/compress_results"
    RESULTS="${DS_DIR}/pxdedup/abs_delta_results"
    RESTORE_RESULTS="${DS_DIR}/pxdedup/restore_results"
    IQA_RESULTS="${DS_DIR}/pxdedup/iqa_results"
    mkdir -p "${COMPRESS_RESULTS}" "${RESULTS}" "${RESTORE_RESULTS}"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
    fi

    echo ""
    echo "------------------------------------------------------------"
    echo "  数据集: ${ds} (${DS_PATH})"
    echo "------------------------------------------------------------"

    if [ "${SKIP_COMPRESS}" = false ]; then
        # 清空重建压缩输出 (上一轮残留的 cmp/jpg 会混入统计)
        rm -rf "${COMPRESS_OUT}"
        mkdir -p "${COMPRESS_OUT}"

        echo "[compress] ${ds} (pxdedup -c)"
        # exp_stats 报告固定写 <项目根>/exp_results/, 用时间戳标记挑出本次报告
        PXD_MARKER="$(mktemp)"
        (cd "${PROJECT_ROOT}" && "${PXD_BIN}" -c "${DS_PATH}" "${COMPRESS_OUT}") \
            > "${COMPRESS_RESULTS}/compress.log" 2>&1

        NEW_REPORT=""
        if [ -d "${EXP_REPORT_DIR}" ]; then
            while IFS= read -r -d '' f; do
                mv -f "$f" "${COMPRESS_RESULTS}/"
                NEW_REPORT="${COMPRESS_RESULTS}/$(basename "$f")"
            done < <(find "${EXP_REPORT_DIR}" -maxdepth 1 -type f \
                          -name '*+pxdedup.txt' -newer "${PXD_MARKER}" -print0)
        fi
        rm -f "${PXD_MARKER}"

        if [ ! -f "${COMPRESS_OUT}/fp_index_Y.dat" ]; then
            echo "错误: 压缩产物缺少指纹索引: ${COMPRESS_OUT}/fp_index_Y.dat"
            exit 1
        fi
        CMP_COUNT="$(find "${COMPRESS_OUT}" -name '*.cmp' | wc -l)"
        echo "  压缩完成: ${CMP_COUNT} 个 cmp, 日志 ${COMPRESS_RESULTS}/compress.log"
        # 压缩报告关键行 (总图片数/生成 cmp 数/保留原图数/压缩率)
        if [ -n "${NEW_REPORT}" ]; then
            grep -E '总图片数|生成 \.cmp 数|保留原 JPEG 数|整体压缩率' \
                 "${NEW_REPORT}" | sed 's/^/  /' || true
        fi
    else
        # 复用已有压缩产物 (-k): 仅校验指纹索引与 cmp 存在
        if [ ! -f "${COMPRESS_OUT}/fp_index_Y.dat" ]; then
            echo "错误: -k 指定跳过压缩, 但缺少已有产物: ${COMPRESS_OUT}/fp_index_Y.dat"
            exit 1
        fi
        echo "[compress] 跳过 (-k), 复用 ${COMPRESS_OUT}"
    fi

    # [restore/abs_delta] bench_abs_delta_pxdedup 逐 cmp 冷恢复, 单次恢复
    # 在重编码前内存还原像素上完成: |Δ| 分布统计 (始终) + 恢复时延采样
    # (始终, 止于得到像素) + 内联 iqa (仅 -q); 不进行 JPEG 重编码与落盘,
    # 不产出恢复 jpg。恢复失败以非 0 退出, set -e 直接终止流水线
    #
    # 恢复统一口径 "解码出像素": 保留原图 (回退 base, 压缩输出目录内的
    # jpg) 也逐张 JPEG 解码出像素并计时, 计入 [含 base] 与 [仅 base]。
    #
    # 参数:
    #   -r restore_results/q5.txt  时延统计 (三段: 含 base / 不含 base / 仅 base)
    #   -b <保留原 JPEG 数>        压缩报告读出的 base 张数 (仅作清单校验)
    #   -t <数据集总图片数>        iqa 含 base 口径 (base = 总数 - 恢复数,
    #                              同旧流程 iqa.sh -b 语义; 仅 -q)
    #   -q <方法列表> -Q <输出模板>  逐方法 iqa 输出 iqa_results/<方法>/q5.txt
    echo "[restore/abs_delta] ${ds}"
    # base 图数: 压缩报告的 "保留原 JPEG 数" (压缩后取本次报告, -k 取
    # compress_results 下最新一份); 缺失时 bench 仍可按输出目录 jpg 发现,
    # 仅跳过一致性校验
    pxd_report="${NEW_REPORT:-}"
    if [ -z "${pxd_report}" ]; then
        pxd_report="$(find "${COMPRESS_RESULTS}" -maxdepth 1 -type f \
                          -name '*+pxdedup.txt' 2>/dev/null | sort | tail -1)"
    fi
    base_imgs=""
    if [ -n "${pxd_report}" ] && [ -f "${pxd_report}" ]; then
        base_imgs="$(sed -n 's/^保留原 JPEG 数:[[:space:]]*\([0-9]\{1,\}\).*/\1/p' \
                         "${pxd_report}" | head -1)"
    fi
    bench_q=(-r "${RESTORE_RESULTS}/${QUANT_TAG}.txt")
    if [ -n "${base_imgs}" ]; then
        bench_q+=(-b "${base_imgs}")
    else
        echo "  警告: 压缩报告缺少 '保留原 JPEG 数', base 张数由 bench 按 jpg 发现"
    fi
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        bench_q+=(-q "${IQA_CSV}" \
                  -Q "${IQA_RESULTS}/%s/${QUANT_TAG}.txt")
        if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
            bench_q+=(-t "${DATASET_TOTAL_IMGS[$ds]}")
        fi
    fi
    (cd "${PROJECT_ROOT}" && "${BENCH_BIN}" \
        -d "${COMPRESS_OUT}" \
        -i "${DS_PATH}" \
        ${bench_q[@]+"${bench_q[@]}"} \
        -s "${RESULTS}/summary.txt" \
        -c "${RESULTS}/per_image.csv" \
        -g "${RESULTS}/hist.csv")
    echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
    echo "  结果: ${RESTORE_RESULTS}/${QUANT_TAG}.txt" \
         "(恢复时延, 含 base / 不含 base / 仅 base, 均到像素)"
    if [ ${#IQA_METHODS[@]} -gt 0 ]; then
        for im in "${IQA_METHODS[@]}"; do
            echo "  结果: ${IQA_RESULTS}/${im}/${QUANT_TAG}.txt (iqa/${im}, 还原像素直评)"
        done
    fi
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/pxdedup/"
echo "  (compress/ compress_results/ restore_results/ abs_delta_results;"
echo "   指定 -q 时另有 iqa_results/)"
echo "============================================================"
