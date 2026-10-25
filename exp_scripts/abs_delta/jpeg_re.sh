#!/bin/bash
#
# abs_delta 实验: JPEG 重压缩基线 (recompress naive, DCT 域重新量化)
#   逐真实数据集 (recompress -> restore/abs_delta bench -> iqa),
#   每个质量下降幅度各跑一遍。
#
# 方法说明:
#   - recompress -m naive: 估计原图质量 Q, 令 Q' = clamp(Q - drop, 1, 100-drop),
#     在 DCT 域按新量化表重新量化后熵编码 (不解码到像素, 不做 IDCT/FDCT)
#   - 输出目录本身就是最终 jpg; 恢复 = 把这些 jpg 解码出像素。恢复统一
#     口径 = 解码出像素, 单遍 bench 内完成: bench_abs_delta_jpeg 逐张实测
#     "读文件 + JPEG 解码到像素" 的时延 (压缩端回退保留的原图也一并实测,
#     它们同样是恢复目标), 同一次解码在计时之后与原图同口径解码像素逐像素
#     比较 |Δ|, 统计误差分布 —— 与 compass.sh / jls.sh 的单遍 abs_delta
#     模式一致, 不额外多解码一遍; 不重编码、不落盘
#   - |Δ| 分布输出与 compass.sh / jxl_base.sh 同格式的
#     abs_delta_results/q<drop>/{summary.txt,per_image.csv,hist.csv};
#     回退保留原图与原始文件逐字节一致, |Δ| 恒 0, 按全零差量纳入分布
#     (张数记 fallback_count, 逐图 csv 的 is_fallback 列可排除)
#   - 多个 iqa 方法一次传入: psnr/ssim 共用同一次灰度解码 (iqa.sh 内部
#     合并), 不再逐方法重复解码全部图片
#   - IQA 再按文件清单分片并行 (IQA_SHARDS, 上限 4): 各分片 symlink 输入树
#     并行打分, 由 merge_iqa_scores.py 合并逐图分值, 最后由 iqa.sh -S 仅做
#     统计 (不再解码); 与 jls.sh 的 bench 分片 + merge 方式一致
#   - 压缩端回退 (Q <= drop / 重压缩未变小 / 解码失败) 的图会原样保留为 jpg,
#     iqa 用 -B 按"恢复图与原图逐位一致"识别为 base, 打分时跳过, 按无损计入
#     "含 base" 口径; 成功重压缩的图是逐位不同的有损结果, 正常参与打分
#
# 与 jxl.sh 的区别:
#   - 方法为 naive (JPEG 重压缩), 有变量: QUALITY_DROPS 数组逐个质量下降幅度
#     循环, 每个 drop 压缩一遍后立刻 restore/abs_delta bench + iqa
#   - 恢复产物就是 jpg 本身, 单遍 bench 在同一次解码内完成时延采样与 |Δ|
#     统计 (无解压/差量, 不额外多解码一遍; 原图解码与比较在计时之后, 不进入
#     时延口径)
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+naive.txt, 压缩完成后拷贝最新一份
#   - 编译只做一次 (naive 的 drop 是运行时参数, 不是编译期宏)
#
# 用法:
#   exp_scripts/abs_delta/jpeg_re.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 只重跑 restore/abs_delta bench (不重复 re-jpeg 重压缩, 产物已存在时):
#   exp_scripts/abs_delta/jpeg_re.sh -k -q none -d mix
#   (-k 复用 <数据集>/jpeg-re/recompressed/ 下已有重压缩产物, 只重跑
#    时延 + |Δ| 单遍 bench / 可选 iqa; 不传 -q none 则同时重跑 iqa)
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/jpeg-re/recompressed/                 重压缩输出 (每轮按 drop 重建,
#                                                  仅保留最后一轮图像, 供 bench/iqa;
#                                                  -k 时直接复用, 不重建)
#   <数据集>/jpeg-re/compress_results/q<drop>/     压缩实验日志
#     <时间>+naive.txt                              (自 exp_results 拷贝的统计报告)
#     run.log                                       (recompress stdout/stderr)
#   <数据集>/jpeg-re/restore_results/q<drop>/
#     summary.txt                                  恢复时延箱线图统计 (jpg 解码到像素)
#     bench_samples.csv                            逐样本明细 (jpg,rep,ms)
#   <数据集>/jpeg-re/abs_delta_results/q<drop>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,pixels,mean/max/p99/非零率,is_fallback)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行,
#                     供画分布图)
#   <数据集>/jpeg-re/iqa_results/q<drop>/<方法>/summary.txt  iqa 评估输出
#   (results 统计结果之上套一层方法目录 jpeg-re/, 与 compass / jxl 等并列互不覆盖)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# iqa 的输出被重定向进结果文件, 错误详情需查看对应 iqa_results 下的结果文件
trap 'rc=$?; echo ""; echo "[错误] jpeg_re.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 iqa 等输出被重定向的步骤, 错误详情见对应 <数据集>/jpeg-re/iqa_results 下的结果文件" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 质量下降幅度数组 (recompress -m naive -q <drop>): 逐个循环, 每个 drop 一次
# 全量重压缩 + iqa; Q' = clamp(Q - drop, 1, 100-drop)
QUALITY_DROPS=(10)

IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff
IQA_SHARDS="${IQA_SHARDS:-4}"         # IQA 分片并行数 (上限 4; 1 = 串行)
SKIP_COMPRESS=false                   # -k: 跳过 re-jpeg 重压缩, 复用已有产物

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_abs_delta_jpeg"   # 单遍: 时延 + |Δ| 分布
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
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

# 按相对路径清单建 symlink 输入树 (供 IQA 分片; 与 jls.sh 同款)
#   $1 相对路径清单  $2 分片输入目录  $3 源目录
build_part_links() {
    python3 - "$1" "$2" "$3" <<'PYEOF'
import os, sys
chunk, in_dir, src = sys.argv[1], sys.argv[2], sys.argv[3]
with open(chunk) as f:
    for line in f:
        rel = line.rstrip("\n")
        if not rel:
            continue
        dst = os.path.join(in_dir, rel)
        parent = os.path.dirname(dst)
        if parent:
            os.makedirs(parent, exist_ok=True)
        os.symlink(os.path.join(src, rel), dst)
PYEOF
}

# IQA 分片并行: iqa.sh -D 各分片只打分, merge_iqa_scores.py 合并分值,
# 再由 iqa.sh -S 做统计 (不再解码)。返回 0=成功, 1=失败, 2=无需分片。
#   $1 原始数据集目录  $2 重压缩输出目录  $3 iqa_results 根目录
run_iqa_sharded() {
    local ds_path="$1" work_out="$2" iqa_results="$3"
    local list total nshard root chunk tag link_dir score log
    local pids=() scores=() logs=()
    local t0 t1 wall_s

    list="$(mktemp)"
    (cd "${work_out}" && find . -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) \
        | sed 's|^\./||' | LC_ALL=C sort) > "${list}"
    total="$(wc -l < "${list}")"
    if [ "${total}" -lt 2 ]; then
        rm -f "${list}"
        return 2
    fi
    nshard="${IQA_SHARDS}"
    [ "${nshard}" -gt "${total}" ] && nshard="${total}"
    if [ "${nshard}" -le 1 ]; then
        rm -f "${list}"
        return 2
    fi

    root="$(mktemp -d /tmp/jpeg_re_iqa.XXXXXX)"
    split -n "r/${nshard}" -d -a 2 "${list}" "${root}/chunk."
    rm -f "${list}"

    t0="$(date +%s%N 2>/dev/null || echo 0)"
    for chunk in "${root}"/chunk.*; do
        tag="$(basename "${chunk}")"; tag="${tag#chunk.}"
        link_dir="${root}/in.${tag}"
        mkdir -p "${link_dir}"
        build_part_links "${chunk}" "${link_dir}" "${work_out}"
        score="${root}/part${tag}.scores"
        log="${root}/part${tag}.log"
        "${EXP_SCRIPTS}/iqa.sh" -D "${score}" \
            -i "${link_dir}" -o "${ds_path}" -m "${IQA_CSV}" -B \
            > /dev/null 2> "${log}" &
        pids+=($!)
        scores+=("${score}")
        logs+=("${log}")
    done

    local fail=0 pid
    for pid in "${pids[@]}"; do
        wait "${pid}" || fail=1
    done
    t1="$(date +%s%N 2>/dev/null || echo 0)"
    wall_s="$(awk -v a="${t0}" -v b="${t1}" \
        'BEGIN { if (a <= 0 || b <= 0 || b < a) print ""; else printf "%.2f", (b - a) / 1e9 }')"
    if [ "${fail}" -ne 0 ]; then
        echo "IQA 分片失败! 分片日志:" >&2
        for log in "${logs[@]}"; do
            [ -e "${log}" ] || continue
            echo "--- ${log} (尾部)" >&2
            tail -10 "${log}" >&2
        done
        rm -rf "${root}"
        return 1
    fi

    local merged="${root}/merged"
    if ! python3 "${EXP_SCRIPTS}/abs_delta/merge_iqa_scores.py" \
            --parts "${scores[@]}" --methods "${IQA_CSV}" \
            --out-dir "${merged}" --base-mode 1; then
        echo "IQA 分值合并失败" >&2
        rm -rf "${root}"
        return 1
    fi

    local im
    for im in "${IQA_METHODS[@]}"; do
        IQA_WALL_S="${wall_s}" \
            "${EXP_SCRIPTS}/iqa.sh" -i "${work_out}" -o "${ds_path}" -m "${im}" \
                -B -S "${merged}/${im}.scores" -Q "${iqa_results}/${im}/summary.txt"
    done
    rm -rf "${root}"
    return 0
}

# 拷贝本次运行新写入的 exp_results 统计文件到结果目录
#   $1 文件名 glob (如 '*+naive.txt')  $2 目标目录  $3 运行前创建的 marker 文件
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

usage() {
    echo "用法: $0 -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须),"
    echo "                逗号分隔可多个; psnr/ssim 一次解码同时计算;"
    echo "                none = 不跑 iqa (只做压缩 + 恢复时延/|Δ| 分布)"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -k            跳过 re-jpeg 重压缩, 复用 <数据集>/jpeg-re/recompressed"
    echo "                已有产物 (只重跑 restore/abs_delta bench / iqa)"
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG 重压缩 (recompress naive, DCT 域重新量化),"
    echo "      质量下降幅度 ${QUALITY_DROPS[*]} 逐个循环; 每轮 compress 后跑"
    echo "      一次 bench_abs_delta_jpeg (输出 jpg 全部解码到像素并计时, 含回退"
    echo "      保留原图; 同次解码在计时之后统计与原图的 |Δ| 分布, 与 compass"
    echo "      同格式), 最后做 iqa"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    echo "  IQA_SHARDS    IQA 分片并行数 (默认: 4, 上限 4; 1 = 串行)"
    exit 0
}

# ==================== 主逻辑 ====================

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
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi

# 解析 -q: 逗号分隔展开为数组 (去重; psnr/ssim 可在一次解码中同时计算);
# none = 显式不跑 iqa
if [ "${IQA_METHOD}" = "none" ]; then
    IQA_METHODS=()
else
    IFS=',' read -r -a _RAW_IQA_METHODS <<< "${IQA_METHOD}"
    IQA_METHODS=()
    for im in "${_RAW_IQA_METHODS[@]}"; do
        im="${im// /}"
        [ -z "${im}" ] && continue
        case "${im}" in
            psnr|ssim|alex|vgg|squeeze|diff) ;;
            none)
                echo "错误: -q none 不能与其他 iqa 方法混用"
                exit 1
                ;;
            *)
                echo "错误: 未知 IQA 方法 '${im}' (可选: psnr|ssim|alex|vgg|squeeze|diff; none = 不跑 iqa)"
                exit 1
                ;;
        esac
        _dup=0
        for _x in ${IQA_METHODS[@]+"${IQA_METHODS[@]}"}; do
            [ "${_x}" = "${im}" ] && _dup=1
        done
        [ "${_dup}" = 1 ] && continue
        IQA_METHODS+=("${im}")
    done
    if [ ${#IQA_METHODS[@]} -eq 0 ]; then
        echo "错误: -q 未指定有效方法"
        exit 1
    fi
fi
IQA_CSV="$(IFS=,; echo "${IQA_METHODS[*]}")"

# 分片并行只用于 C 打分方法 (psnr/ssim); LPIPS/diff 走原串行路径
IQA_C_ONLY=1
if [ ${#IQA_METHODS[@]} -gt 0 ]; then
    for im in "${IQA_METHODS[@]}"; do
        case "${im}" in
            psnr|ssim) ;;
            *) IQA_C_ONLY=0 ;;
        esac
    done
fi

# IQA_SHARDS: 上限 4 (超出按 4 执行并警告)
case "${IQA_SHARDS}" in
    ''|*[!0-9]*)
        echo "错误: IQA_SHARDS 需要正整数, 收到 '${IQA_SHARDS}'"
        exit 1
        ;;
esac
if [ "${IQA_SHARDS}" -lt 1 ]; then
    IQA_SHARDS=1
fi
if [ "${IQA_SHARDS}" -gt 4 ]; then
    echo "警告: IQA_SHARDS 上限为 4, 按 4 执行"
    IQA_SHARDS=4
fi

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${DATASET_NAMES[@]}")
fi

# 校验质量下降幅度 (recompress.sh 的 naive 要求正整数)
if [ ${#QUALITY_DROPS[@]} -eq 0 ]; then
    echo "错误: QUALITY_DROPS 不能为空"
    exit 1
fi
for q in "${QUALITY_DROPS[@]}"; do
    case "${q}" in
        ''|*[!0-9]*)
            echo "错误: 质量下降幅度必须为正整数: '${q}'"
            exit 1
            ;;
    esac
    if [ "${q}" -lt 1 ]; then
        echo "错误: 质量下降幅度必须 >= 1: ${q}"
        exit 1
    fi
done

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
declare -A DATASET_PATH_ABS=()
for ds in "${SELECTED_DATASETS[@]}"; do
    if [ -z "${DATASET_PATHS[$ds]:-}" ]; then
        echo "错误: 未知数据集 '${ds}' (可选: ${DATASET_NAMES[*]} 或 all)"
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

echo "方法:     JPEG 重压缩 (recompress naive: DCT 域重新量化)"
echo "质量下降: ${QUALITY_DROPS[*]} (逐个循环)"
echo "恢复口径: 重压缩输出 jpg 全部解码到像素并计时 (含回退保留原图)"
echo "误差分布: 输出 jpg vs 原图 逐像素 |Δ| (Y 平面 / 全平面, 含回退原图 |Δ|=0)"
echo "压缩:     $( [ "${SKIP_COMPRESS}" = true ] && echo '跳过 (-k, 复用已有产物)' || echo 'recompress -m naive (DCT 域重新量化)' )"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (重压缩输出直接评估)" || echo 'none (-q none, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"

# ---- 编译: recompress (naive 的 drop 是运行时参数, 只编译一次) +
#      恢复/|Δ| 单遍 bench (逐 jpg 解码到像素并计时, 同次解码统计误差) ----
echo ""
echo "[build] 编译 (recompress + bench_abs_delta_jpeg)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
if [ ! -x "${RC_BIN}" ]; then
    echo "错误: 编译产物缺失: ${RC_BIN}"
    exit 1
fi
make_quiet -C "${PROJECT_ROOT}" bench_abs_delta_jpeg
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi
# 分片并行前统一预编译 iqa C 工具, 避免多个 worker 同时触发编译
if [ ${#IQA_METHODS[@]} -gt 0 ] && [ "${IQA_C_ONLY}" = 1 ] && \
   [ "${IQA_SHARDS}" -gt 1 ]; then
    echo "[build] 编译 iqa (分片并行前预编译)..."
    "${EXP_SCRIPTS}/iqa.sh" -K > /dev/null
fi

# ---- 质量下降幅度 x 数据集 双层循环 (压缩 -> restore/abs_delta bench -> iqa) ----
for DROP in "${QUALITY_DROPS[@]}"; do
    QDIR="q${DROP}"
    echo ""
    echo "############################################################"
    echo "#  质量下降幅度 drop=${DROP} (Q' = clamp(Q-${DROP}, 1, 100-${DROP}))"
    echo "############################################################"

    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 重压缩输出落 <数据集>/jpeg-re/recompressed/
        # (每轮重建; -k 时保留并复用, 供 restore/abs_delta bench 与 iqa);
        # results 之上套 jpeg-re/ 且按 drop 分一级 q<drop>/, 与 compass / jxl
        # 等并列互不覆盖
        WORK_OUT="${DS_DIR}/jpeg-re/recompressed"
        COMPRESS_RESULTS="${DS_DIR}/jpeg-re/compress_results/${QDIR}"
        RESTORE_RESULTS="${DS_DIR}/jpeg-re/restore_results/${QDIR}"
        AD_RESULTS="${DS_DIR}/jpeg-re/abs_delta_results/${QDIR}"
        IQA_RESULTS="${DS_DIR}/jpeg-re/iqa_results/${QDIR}"
        if [ "${SKIP_COMPRESS}" = true ]; then
            # 复用已有重压缩产物 (-k): 只校验产物存在, 不删除/不重建目录
            if ! find "${WORK_OUT}" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) \
                    -print -quit 2>/dev/null | grep -q .; then
                echo "错误: -k 指定跳过重压缩, 但缺少已有产物: ${WORK_OUT}/*.jpg" >&2
                exit 1
            fi
        else
            rm -rf "${WORK_OUT}"
        fi
        mkdir -p "${WORK_OUT}" "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" \
            "${AD_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH}) | drop=${DROP}"
        echo "------------------------------------------------------------"

        # [1/3] 重压缩: naive 直接输出 jpg (成功重压缩 + 回退保留原图);
        # 统计写 exp_results/<时间>+naive.txt, 完成后拷贝最新一份到结果目录。
        # -k 时整段跳过, 直接复用 WORK_OUT 下已有产物 (只重跑 bench/统计/iqa)
        if [ "${SKIP_COMPRESS}" = true ]; then
            echo "[recompress] 跳过 (-k), 复用 ${WORK_OUT}"
            echo "  请确认该产物由 drop=${DROP} 生成 (脚本不校验产物对应的 drop)"
        else
            echo "[recompress] ${ds} (naive, drop=${DROP})"
            stats_marker="$(mktemp)"
            if ! "${RC_BIN}" -m naive -q "${DROP}" \
                    -i "${DS_PATH}" -o "${WORK_OUT}" \
                    > "${WORK_OUT}/run.log" 2>&1; then
                echo "重压缩失败! 日志尾部: ${WORK_OUT}/run.log" >&2
                tail -20 "${WORK_OUT}/run.log" >&2
                rm -f "${stats_marker}"
                exit 1
            fi
            copy_newest_stats '*+naive.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
            rm -f "${stats_marker}"
            cp "${WORK_OUT}/run.log" "${COMPRESS_RESULTS}/run.log"
        fi

        # [2/3] 恢复 + |Δ| 统计 + 时延: 重压缩输出本身就是最终 jpg, 恢复 =
        # 解码出像素。单遍 bench 逐张实测 "读文件 + JPEG 解码到像素" 的时延
        # (压缩端回退保留的原图也在输出目录中, 一并实测, 全部图片都要解码),
        # 同一次解码在计时之后与原始数据集同名 jpg 的 raw YCbCr 解码像素
        # (色度不上采样, 与压缩端/iqa ground truth 同源) 逐像素比较 |Δ| ——
        # 与 compass.sh / jls.sh 的单遍 abs_delta 流程一致, 不额外多解码一遍,
        # 不重编码/不落盘。
        # |Δ| 输出与 compass.sh / jxl_base.sh 同格式 (summary / per_image /
        # hist), 供误差分布图与分位数对比; 回退保留原图与原始文件逐字节
        # 一致, |Δ| 恒 0, 按全零差量纳入分布 (张数记 fallback_count,
        # per_image.csv 的 is_fallback 列可排除)。
        echo "[restore/abs_delta] ${ds} (drop=${DROP})"
        "${BENCH_BIN}" -d "${WORK_OUT}" -i "${DS_PATH}" \
            -r "${RESTORE_RESULTS}/summary.txt" \
            -C "${RESTORE_RESULTS}/bench_samples.csv" \
            -s "${AD_RESULTS}/summary.txt" \
            -c "${AD_RESULTS}/per_image.csv" \
            -g "${AD_RESULTS}/hist.csv"
        echo "  结果: ${AD_RESULTS}/summary.txt, per_image.csv, hist.csv" \
             "(输出 jpg vs 原图, 逐像素 |Δ|)"
        echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv" \
             "(恢复时延, jpg 解码到像素)"

        # [3/3] iqa: 重压缩输出 vs 原始数据集; psnr/ssim 一次解码同时计算;
        # -B 把逐位一致的回退原图识别为 base (成功重压缩的图逐位不同,
        # 正常参与打分)。
        # psnr/ssim 且 IQA_SHARDS>1 时按文件清单分片 (最多 4 片) 并行打分,
        # 再由 merge_iqa_scores.py 合并逐图分值, iqa.sh -S 只做统计。
        # -q none: 整段跳过, 只保留压缩 + 恢复 bench + |Δ| 分布结果。
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            _iqa_mode="串行"
            if [ "${IQA_C_ONLY}" = 1 ] && [ "${IQA_SHARDS}" -gt 1 ]; then
                _iqa_mode="${IQA_SHARDS} 分片"
            fi
            echo "[iqa] ${ds} (drop=${DROP}, 方法: ${IQA_METHODS[*]}, ${_iqa_mode})"
            iqa_rc=2
            if [ "${IQA_C_ONLY}" = 1 ] && [ "${IQA_SHARDS}" -gt 1 ]; then
                if run_iqa_sharded "${DS_PATH}" "${WORK_OUT}" "${IQA_RESULTS}"; then
                    iqa_rc=0
                else
                    iqa_rc=$?
                fi
            fi
            if [ "${iqa_rc}" -eq 2 ]; then
                # 串行/混合方法: 单次调用 iqa.sh (内部多方法仍共享一次解码)
                "${EXP_SCRIPTS}/iqa.sh" -i "${WORK_OUT}" -o "${DS_PATH}" -m "${IQA_CSV}" \
                    -B -Q "${IQA_RESULTS}/%s/summary.txt"
            elif [ "${iqa_rc}" -ne 0 ]; then
                echo "IQA 分片并行失败" >&2
                exit 1
            fi
            if [ "${iqa_rc}" -eq 0 ] || [ ${#IQA_METHODS[@]} -eq 1 ]; then
                for im in "${IQA_METHODS[@]}"; do
                    echo "  结果: ${IQA_RESULTS}/${im}/summary.txt"
                done
            fi
        fi
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jpeg-re/"
echo "  (recompressed/ compress_results/q<drop>/ restore_results/q<drop>/"
echo "   abs_delta_results/q<drop>/ iqa_results/q<drop>/<方法>/)"
echo "  质量下降幅度: ${QUALITY_DROPS[*]}"
echo "============================================================"
