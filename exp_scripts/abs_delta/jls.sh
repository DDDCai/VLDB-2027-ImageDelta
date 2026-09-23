#!/bin/bash
#
# abs_delta 实验 (JPEG-LS): JPEG-LS 恢复像素绝对差量分布
#   逐 NEAR x 逐数据集 (recompress -m jpegls -> bench_abs_delta_jpegls)
#
# 与 abs_delta/compass.sh / pxdedup.sh 的区别:
#   - 压缩端为独立子项目 recompress 的 JPEG-LS 方法 (JPEG -> raw YCbCr
#     三平面, 各平面独立 JPEG-LS 编码, CharLS 实现), 压缩命令的 -q 参数
#     即 JPEG-LS NEAR 参数 (允许的最大像素绝对误差, 即差量损失阈值):
#     0 = 完全无损, >0 = 近无损; NEAR 是运行时参数, 整个实验只编译一次,
#     取值直接在配置区 NEAR_LOSSLESS 数组中给出 (非本脚本的命令行参数;
#     本脚本 -q 的语义是 iqa 方法, 与 realworld/jls.sh 一致)
#   - 恢复像素误差由 JPEG-LS 标准保证 |Δ| <= NEAR (编码输入像素域), 但
#     分布形状 (误差在 [0,NEAR] 上的落点) 仍需实测 —— 与 compass/pxdedup
#     的 |Δ| 分布同口径比较: 逐 .jls 三平面解码还原像素 (原 JPEG head
#     重编码之前) vs 原图 raw YCbCr 解码像素, 统计 |Δ| 分布
#   - 压缩产物与结果全部收在方法目录 <数据集>/jls/ 下 (主项目的
#     <数据集>/compress 是主项目 cmp 格式, 二者会互相覆盖)
#   - 恢复端调用 bin/bench_abs_delta_jpegls: 逐 .jls 冷解码, 跳过重编码
#     与落盘 (统计完成即结束, 不产出恢复 jpg), 大幅加速实验; 压缩端未
#     减小而回退保留原 JPEG 字节的 .jls 恢复与原图逐位一致, 按全零差量
#     纳入分布 (张数见 summary 的 fallback_count)
#   - iqa 可选 (-q <iqa方法>[,<iqa方法>], 语义与 realworld/jls.sh 相同):
#     指定后 bench_abs_delta_jpegls 以 -o 额外落盘恢复 jpg 并以 -r 输出
#     恢复时延统计 (含 base / 不含 base 两段口径) —— 同一次解码同时产出
#     |Δ| 统计 + 恢复 jpg + 时延, 不再单独跑恢复 bench; 恢复 jpg 仅落
#     盘被压缩 (JPLS) 图, 回退文件 (内容即原 JPEG 字节, 恢复 = 直接使用
#     原文件) 不落盘透传; 不指定则纯 |Δ| 分布实验, 不落盘恢复 jpg
#
# NEAR 在配置区 NEAR_LOSSLESS 数组中逐个给出 (如 9 4 19), 每个 NEAR 对
# 所有数据集重压 + 重统计; 其中 NEAR=9 与 compass pixel 模式
# DELTA_QUANT_DIV=10 的单像素差量损失上界 [0,9] (diff 阶段除, restore
# 阶段乘回, 截断残差) 对齐, 两者 |Δ| 分布可直接比较
#
# 用法:
#   exp_scripts/abs_delta/jls.sh [-q <iqa方法>[,<iqa方法>]] \
#                                [-d <数据集名>[,<数据集名>...]] [-k]
#   -q 可选, 指定后 bench 额外落盘恢复 jpg (同一次解码) 并输出恢复
#   时延统计, 随后逐方法 iqa —— 一次运行产出 compress_results /
#   restore_results / iqa_results / abs_delta_results 四份结果
#   -k 跳过压缩, 复用 <数据集>/jls/compress 下已有压缩产物 (重跑统计用)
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
#   <数据集>/jls/compress/                  压缩输出 (.jls, 逐 NEAR 轮清空重建)
#   <数据集>/jls/restore/                   bench 落盘的恢复 jpg (仅 -q 时;
#                                           同一次解码的重编码产物, 供 iqa;
#                                           仅被压缩 JPLS 图 —— 回退文件不
#                                           落盘, 逐 NEAR 轮清空重建)
#   <数据集>/jls/compress_results/near<near>/   压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/jls/restore_results/near<near>/summary.txt  bench 恢复时延统计
#                                           (仅 -q; 含 base / 不含 base 两段,
#                                           口径与 bench_restore_pxdedup 一致)
#   <数据集>/jls/iqa_results/near<near>/<方法>/summary.txt  iqa 评估输出 (仅 -q)
#   <数据集>/jls/abs_delta_results/near<near>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率;
#                     depth 恒 0 —— JPEG-LS 逐图独立, 无引用链)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行,
#                     供画分布图)
#   (results 统计结果之上套一层方法目录 jls/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖; 内部按 NEAR 分一级, 互不覆盖; restore/
#    目录仅在 -q 指定 iqa 时产生)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 run.log, 错误详情需查看该日志;
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的 summary.txt
trap 'rc=$?; echo ""; echo "[错误] jls.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/jls/compress 下的 run.log; 若发生在 iqa 步骤, 见对应 <数据集>/jls/iqa_results 下的 summary.txt" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# 项目根 (recompress 子项目与 bench 二进制所在, 相对路径以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

NEAR_LOSSLESS=(1 2 3 4 5 9)             # 依次测试的 JPEG-LS NEAR 参数
                              # (0 = 无损, >0 = 近无损容差, 运行时参数)

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"        # 压缩端二进制
BENCH_BIN="${PROJECT_ROOT}/bin/bench_abs_delta_jpegls"    # 统计端二进制 (-q 时兼恢复落盘)
# recompress 统计报告 (exp_stats) 固定写在项目根 exp_results/ 下, 压缩后
# 拷贝最新一份 (recompress 不支持 EXP_STATS_DIR 重定向)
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

# iqa "含 base" 口径: bench 的恢复目录只含被压缩 (JPLS) 图 —— 回退文件
# (压缩端未减小/灰度/解码失败, 保留原 JPEG 字节、未真正压缩) 不落盘
# (恢复 = 直接使用原文件, 透传写盘是纯拷贝, 白白耗时) —— base 图数可由
# 总图片数 - 恢复图片数 反推, iqa.sh 用 -b 给出总图片数即可, base 按无损
# 计入 "含 base" 口径 (恢复目录打分本身即 "不含 base" 口径, 原 -B 逐位
# 一致识别路线不再需要); bench -r 的恢复时延统计同口径分 [含 base]
# (实测 + 回退 0ms) / [不含 base] (仅实测) 两段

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
#   $1 文件名 glob (如 '*+jpegls.txt')  $2 目标目录  $3 运行前创建的 marker 文件
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" newest
    if [ ! -d "${EXP_REPORT_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_REPORT_DIR})"
        return 0
    fi
    newest="$(find "${EXP_REPORT_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort | tail -1)"
    if [ -n "${newest}" ]; then
        cp "${newest}" "${dest_dir}/"
    else
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern})"
    fi
}

usage() {
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]] [-k]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (可选),"
    echo "                逗号分隔可多个; 指定后每个 (NEAR, 数据集) 组合的"
    echo "                bench 以 -o 额外落盘恢复 jpg (同一次解码, 仅被压缩"
    echo "                图, 回退文件不落盘) 并以 -r 输出恢复时延统计 (含"
    echo "                base / 不含 base 两段), 随后每个方法各跑一次 iqa"
    echo "                (-b 数据集总图片数反推 base, base 按无损计入)"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "                all = 全部, 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -k            跳过压缩, 复用 <数据集>/jls/compress 已有产物"
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG-LS (recompress -m jpegls), 差量损失阈值 NEAR ="
    echo "      ${NEAR_LOSSLESS[*]} (见脚本配置区 NEAR_LOSSLESS 数组, 0 = 无损,"
    echo "      >0 = 近无损容差, 运行时参数无需重编), 逐 NEAR 对每个数据集执行"
    echo "      compress -> bench_abs_delta_jpegls (重编码前解码还原像素 vs 原图"
    echo "      的 |Δ| 分布统计; 指定 -q 时同一次解码额外落盘恢复 jpg 供"
    echo "      iqa (仅被压缩图, 回退文件不落盘), 不再单独跑恢复 bench);"
    echo "      结果输出到 EXP_DIR 下该数据集"
    echo "      专门目录 <数据集>/jls/, 内部按 near<n> 分级"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

SKIP_COMPRESS=false
while getopts "q:d:kh" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        k) SKIP_COMPRESS=true ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -q: 逗号分隔展开为数组 (可选; 非空时启用 restore -> iqa)
if [ -n "${IQA_METHOD}" ]; then
    IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"
fi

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

echo "方法:     JPEG-LS (recompress -m jpegls, YCbCr 三平面独立编码)"
echo "NEAR:     ${NEAR_LOSSLESS[*]} (0 = 无损, >0 = 近无损容差)"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]}" || echo '未指定 (-q 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "压缩:     $( [ "${SKIP_COMPRESS}" = true ] && echo '跳过 (-k, 复用已有产物)' || echo 'recompress -m jpegls' )"

# [1/2] 编译: recompress 子项目 + 统计 bench (NEAR 为运行时参数, 只编译一次;
# recompress clean 与 realworld/jls.sh 同款, 保证对象与当前源码一致)
echo ""
echo "[1/2] 编译 (recompress + bench_abs_delta_jpegls)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_abs_delta_jpegls
if [ ! -x "${RC_BIN}" ]; then
    echo "错误: recompress 二进制缺失: ${RC_BIN}"
    exit 1
fi
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: bench_abs_delta_jpegls 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi

# [2/2] 外层 NEAR x 内层数据集: 压缩 -> |Δ|统计 (指定 -q 时 bench 以
# -o 兼落盘恢复 jpg, 随后逐方法 iqa), 结果落数据集专门目录
for near in "${NEAR_LOSSLESS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  差量损失阈值: NEAR=${near} $([ "${near}" = 0 ] && echo '(无损)')"
    echo "############################################################"

    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 方法目录: 压缩产物、压缩日志与统计结果都并列放 <数据集>/jls/ 下
        # (与主项目 compass 的 <数据集>/compress 分开, 两种格式互不覆盖),
        # 内部按 near<n> 分级互不覆盖
        COMPRESS_OUT="${DS_DIR}/jls/compress"
        COMPRESS_RESULTS="${DS_DIR}/jls/compress_results/near${near}"
        RESULTS="${DS_DIR}/jls/abs_delta_results/near${near}"
        RESTORE_OUT="${DS_DIR}/jls/restore"
        RESTORE_RESULTS="${DS_DIR}/jls/restore_results/near${near}"
        IQA_RESULTS="${DS_DIR}/jls/iqa_results/near${near}"
        mkdir -p "${COMPRESS_RESULTS}" "${RESULTS}"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            mkdir -p "${RESTORE_RESULTS}"
            for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
        fi

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        if [ "${SKIP_COMPRESS}" = false ]; then
            # 清空重建压缩输出 (上一轮残留的 .jls 会混入统计)
            rm -rf "${COMPRESS_OUT}"
            mkdir -p "${COMPRESS_OUT}"

            # [compress] recompress 命令的 -q 参数即 NEAR (统计写
            # exp_results/<时间>+jpegls.txt, 压缩后拷贝最新一份到
            # compress_results/near<n>/)
            echo "[compress] ${ds} (NEAR: ${near})"
            stats_marker="$(mktemp)"
            if ! "${RC_BIN}" -m jpegls -q "${near}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
                    > "${COMPRESS_OUT}/run.log" 2>&1; then
                echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/run.log" >&2
                tail -20 "${COMPRESS_OUT}/run.log" >&2
                rm -f "${stats_marker}"
                exit 1
            fi
            copy_newest_stats '*+jpegls.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
            rm -f "${stats_marker}"
            JLS_COUNT="$(find "${COMPRESS_OUT}" -name '*.jls' | wc -l)"
            echo "  压缩完成: ${JLS_COUNT} 个 .jls, 日志 ${COMPRESS_OUT}/run.log"
        else
            # 复用已有压缩产物 (-k): 仅校验产物存在
            if ! find "${COMPRESS_OUT}" -name '*.jls' -print -quit 2>/dev/null | grep -q .; then
                echo "错误: -k 指定跳过压缩, 但缺少已有产物: ${COMPRESS_OUT}/*.jls"
                exit 1
            fi
            echo "[compress] 跳过 (-k), 复用 ${COMPRESS_OUT}"
        fi

        # [restore/abs_delta] bench_abs_delta_jpegls 逐 .jls 冷解码, 统计
        # 重编码前解码还原像素 vs 原图的 |Δ| 分布; 指定 -q 时以 -o 让
        # bench 用同一次解码重编码落盘恢复 jpg (仅被压缩 JPLS 图, 回退
        # 文件不落盘, 供 iqa)、以 -r 输出恢复时延统计 (含 base / 不含
        # base 两段口径, 免去单独的恢复 bench —— |Δ| 统计口径仍取重编
        # 码之前解码像素, 不受落盘影响); 解码/落盘失败以非 0 退出,
        # set -e 直接终止流水线
        echo "[restore/abs_delta] ${ds} (NEAR: ${near})"
        bench_or=()
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            rm -rf "${RESTORE_OUT}"
            mkdir -p "${RESTORE_OUT}"
            bench_or=(-o "${RESTORE_OUT}" -r "${RESTORE_RESULTS}/summary.txt")
        fi
        (cd "${PROJECT_ROOT}" && "${BENCH_BIN}" \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            ${bench_or[@]+"${bench_or[@]}"} \
            -s "${RESULTS}/summary.txt" \
            -c "${RESULTS}/per_image.csv" \
            -g "${RESULTS}/hist.csv")
        echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"

        # [iqa] 仅 -q 指定时执行: 恢复 jpg (bench 落盘, 仅被压缩 JPLS 图)
        # vs 原始数据集, 每个指定方法各跑一次; -b 数据集总图片数: base
        # 图数 = 总图片数 - 恢复图片数 (回退文件不在恢复目录), base 按
        # 无损计入 "含 base" 口径, 恢复目录打分本身即 "不含 base" 口径
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            N_TOTAL_IMGS="$(find "${DS_PATH}" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) | wc -l)"
            for im in "${IQA_METHODS[@]}"; do
                echo "[iqa/${im}] ${ds} (NEAR: ${near})"
                "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${im}" \
                    -b "${N_TOTAL_IMGS}" > "${IQA_RESULTS}/${im}/summary.txt" 2>&1
                echo "  结果: ${IQA_RESULTS}/${im}/summary.txt"
            done
        fi
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jls/"
echo "  (compress_results/ abs_delta_results/ 逐 near<n> 分级;"
echo "   指定 -q 时另有 restore/ restore_results/ iqa_results/)"
echo "============================================================"
