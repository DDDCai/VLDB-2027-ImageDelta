#!/bin/bash
#
# dlpr_png_abs_delta 实验: dlpr (DLPR) —— PNG 数据集版
#   逐质量等级 (recompress 运行时 -q) x 逐数据集:
#   compress (--png) -> dlpr_abs_delta.py 统计 -> bench restore+IQA 合并
#
# 与 abs_delta/dlpr.sh (JPEG 版) 的区别:
#   - 面向 PNG 数据集: 压缩走 recompress --png (只读 .png, libpng 解码为
#     RGB 后直送 DLPR 模型; 模型输入本就是 RGB, 压缩码流/恢复协议不变)
#   - 恢复与 IQA 合并进同一个 bench (bench_restore_recompress -g): 恢复端
#     免编码 raw 模式, 解出 RGB 后不再 JPEG 编码、不落盘 jpg, 立刻与原图
#     逐图计算 IQA。每图 restore 时延只包括读取 .dlpr + 解码
#   - psnr|ssim 在灰度口径 (libjpeg 同款定点 RGB→Y, 两侧同转换) 直接链入
#     iqa/ 实现; alex|vgg|squeeze 经持久 Python 子进程 iqa_lpips_helper.py
#   - 反压缩回退保留的是原 PNG; bench 按无损满分计入 IQA (csv 带
#     passthrough 标记); 无 restore/ 目录 —— 不落盘恢复图
#   - abs_delta 统计与 JPEG 版同口径: 重编码前内存还原像素 vs 原图,
#     YCbCr 域差量 (y_ 主口径), PSNR (rgb/y) 核验误差界
#     (q=0 DLPR_ll 应全零差, 作 sanity check)
#
# 用法:
#   exp_scripts/abs_delta/dlpr-png.sh [-q <IQA方法>[,...]] [-d <数据集名|目录>[,...]] [-f]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   imagepulsev2-png  /mnt/data2/dc/compass/tiny_datasets/imagepulsev2_png
# 默认 (不传 -d): all; 也可直接给存在的目录路径 (数据集名取 basename)
#
# 目录布局 (均位于 EXP_DIR 下):
#   <数据集>/compress/                           .dlpr + 回退 .png (递归保留子目录)
#   <数据集>/dlpr/compress_results/q<质量>/       压缩实验日志
#   <数据集>/dlpr/restore_results/q<质量>.txt     恢复时延箱线图 (读文件+解码)
#   <数据集>/dlpr/iqa_results/<方法>/q<质量>.txt  iqa summary (每方法一份)
#   <数据集>/dlpr/iqa_results/<方法>/q<质量>.csv  iqa 逐图分值 (rel,passthrough,值)
#   <数据集>/dlpr/abs_delta_results/q<质量>/      summary/per_image/hist/analyze
#
# 环境变量:
#   EXP_DIR               结果根目录 (默认: 当前工作目录)
#   AI_PYTHON             统计脚本 Python (默认取 recompress/Makefile, 需
#                         torch/numpy/Pillow)
#   IQA_PYTHON            LPIPS 类指标 Python (默认同 AI_PYTHON, 需
#                         torch/torchvision/lpips)
#   CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡

set -euo pipefail

trap 'rc=$?; echo ""; echo "[错误] dlpr_png_abs_delta 流水线步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/compress/run.log" >&2' ERR

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 依次测试的质量等级: 0=DLPR_ll 无损, 1-5=DLPR_nll (tau=q)
QUALITIES=(1 2 3 4 5 0)
FORCE_COMPRESS=0                      # 1 = 强制重跑压缩 (-f)

RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_recompress"
RECOMPRESS_MAKEFILE="${PROJECT_ROOT}/recompress/Makefile"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"
ANALYZER="${SCRIPT_DIR}/dlpr_abs_delta.py"
MODELS_DIR="${PROJECT_ROOT}/recompress/models/DLPR"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(imagepulsev2-png)
declare -A DATASET_PATHS=(
    [imagepulsev2-png]="/mnt/data2/dc/compass/tiny_datasets/imagepulsev2_png"
)

# 统计脚本 Python (默认读 recompress/Makefile 的 AI_PYTHON)
AI_PYTHON="${AI_PYTHON:-$(sed -n 's/^AI_PYTHON[[:space:]]*?*=[[:space:]]*//p' \
                            "${RECOMPRESS_MAKEFILE}" 2>/dev/null | head -n 1)}"
AI_PYTHON="${AI_PYTHON:-python3}"
# LPIPS 类 IQA 指标解释器 (默认与统计脚本一致)
export IQA_PYTHON="${IQA_PYTHON:-${AI_PYTHON}}"

# ==================== 函数定义 ====================

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]] [-f]"
    echo "选项:"
    echo "  -q <iqa方法>  必须: psnr|ssim|alex|vgg|squeeze, 逗号分隔可多个"
    echo "                质量等级填脚本顶部 QUALITIES 数组 (当前: ${QUALITIES[*]})"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "                也可直接给存在的目录路径 (数据集名取 basename)"
    echo "  -f            强制重跑压缩 (默认复用已有 .dlpr)"
    echo "  -h            显示帮助"
    echo "说明: DLPR PNG 模式 (--png) 压缩; 恢复+IQA 合并进 bench (不落盘"
    echo "      恢复 jpg, 时延 = 读文件+解码); 每轮每数据集执行 compress ->"
    echo "      abs_delta 统计 -> bench(restore 时延 + iqa)"
    echo "环境变量:"
    echo "  EXP_DIR / AI_PYTHON / IQA_PYTHON / CUDA_VISIBLE_DEVICES"
    exit 0
}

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
#   $1 文件名 glob  $2 目标目录  $3 marker 文件  $4 数据集路径  $5 质量等级
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" ds_path="$4" qual="$5" f newest=""
    if [ ! -d "${EXP_RESULTS_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_RESULTS_DIR})"
        return 0
    fi
    while IFS= read -r f; do
        if grep -q "实验结束" "${f}" 2>/dev/null \
                && grep -Fq "${ds_path}" "${f}" 2>/dev/null \
                && grep -Eq "^质量等级: +${qual} *$" "${f}" 2>/dev/null; then
            newest="${f}"
            break
        fi
    done < <(find "${EXP_RESULTS_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort -r)
    if [ -n "${newest}" ]; then
        cp "${newest}" "${dest_dir}/"
    else
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern}, 数据集=${ds_path}, q=${qual})"
    fi
}

count_dlpr() {
    { find "$1" -type f -name '*.dlpr' 2>/dev/null || true; } | wc -l
}

# 反压缩回退保留的原 PNG 个数 (不计时延样本, IQA 按无损满分计入)
count_png() {
    { find "$1" -type f -name '*.png' 2>/dev/null || true; } | wc -l
}

# 判断 compress 目录已有 .dlpr 是否为本轮质量的产物 (头部 variant,tau)
compress_quality_match() {
    local dir="$1" qual="$2" f variant tau ev et
    f="$(find "${dir}" -type f -name '*.dlpr' -print -quit 2>/dev/null)"
    [ -z "${f}" ] && return 1
    if [ "${qual}" -eq 0 ]; then ev=1; et=0; else ev=2; et="${qual}"; fi
    read -r _ _ _ _ variant tau < <(od -An -tu1 -N 6 "${f}" 2>/dev/null)
    [ "${variant:-x}" = "${ev}" ] && [ "${tau:-x}" = "${et}" ]
}

kv() {
    sed -n "s/^$2=//p" "$1" | head -n 1
}

print_abs_delta_stats() {
    local sum="$1"
    local ok total mean median p99 maxv zero img_q1 img_med img_q3 psnr_rgb psnr_y

    ok="$(kv "${sum}" compare_ok)"
    total="$(kv "${sum}" dlpr_total)"
    mean="$(kv "${sum}" all_mean)"
    median="$(kv "${sum}" all_median)"
    p99="$(kv "${sum}" all_p99)"
    maxv="$(kv "${sum}" all_max)"
    zero="$(kv "${sum}" all_zero_ratio)"
    psnr_rgb="$(kv "${sum}" psnr_rgb)"
    psnr_y="$(kv "${sum}" psnr_y)"
    img_q1="$(kv "${sum}" img_mean_q1)"
    img_med="$(kv "${sum}" img_mean_median)"
    img_q3="$(kv "${sum}" img_mean_q3)"

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ 比较成功:        ${ok:-?}/${total:-?} (dlpr 图)"
    echo "  │ |Δ| YCbCr 均值:  ${mean:-?}  (中位 ${median:-?}, P99 ${p99:-?}, 最大 ${maxv:-?})"
    echo "  │ 零差占比:        ${zero:-?}"
    echo "  │ PSNR (重编码前):  RGB ${psnr_rgb:-?} dB / Y ${psnr_y:-?} dB"
    echo "  │ 按图 mean|Δ|:    中位 ${img_med:-?} (Q1 ${img_q1:-?}, Q3 ${img_q3:-?})"
    echo "  └───────────────────────────────────────────────┘"
    echo ""
}

# ==================== 主逻辑 ====================

SELECTED_RAW=""
while getopts "q:d:fh" opt; do
    case $opt in
        q) QUALITIES_RAW="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        f) FORCE_COMPRESS=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -q: iqa 方法 (必须), 逗号分隔可多个
IQA_METHODS=()
if [ -z "${QUALITIES_RAW:-}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q): psnr|ssim|alex|vgg|squeeze"
    exit 1
fi
IFS=',' read -r -a IQA_METHODS <<< "${QUALITIES_RAW}"
for m in "${IQA_METHODS[@]}"; do
    case "${m}" in
        psnr|ssim|alex|vgg|squeeze) ;;
        *)
            echo "错误: 未知 iqa 方法 '${m}' (支持: psnr|ssim|alex|vgg|squeeze);"
            echo "      质量等级不通过 -q 传, 填在脚本顶部 QUALITIES 数组 (当前: ${QUALITIES[*]})"
            exit 1 ;;
    esac
done
IQA_JOINED="$(IFS=,; echo "${IQA_METHODS[*]}")"

# 解析 -d: 逗号分隔展开为数组; 空或 "all" = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
fi

# 校验数据集名称与路径 (注册表命中 → 注册路径; 否则给存在的目录按直属目录跑)
declare -A DATASET_PATH_ABS=()
SELECTED_DATASETS_NORM=()
for ds in "${SELECTED_DATASETS[@]}"; do
    if [ -n "${DATASET_PATHS[$ds]:-}" ]; then
        ds_name="${ds}"
        ds_path="$(abspath "${DATASET_PATHS[$ds]}")"
    elif [ -d "${ds}" ]; then
        ds_path="$(abspath "${ds}")"
        ds_name="$(basename "${ds_path}")"
        echo "说明: 数据集 '${ds}' 未注册, 按直属目录使用: ${ds_path} (名称: ${ds_name})"
    else
        echo "错误: 未知数据集 '${ds}' (可选: ${ALL_DATASET_NAMES[*]} 或 all,"
        echo "      也可直接给存在的目录路径)"
        exit 1
    fi
    if [ ! -d "${ds_path}" ]; then
        echo "错误: 数据集目录不存在: ${ds_path} (${ds})"
        exit 1
    fi
    DATASET_PATH_ABS[$ds_name]="${ds_path}"
    SELECTED_DATASETS_NORM+=("${ds_name}")
done
SELECTED_DATASETS=("${SELECTED_DATASETS_NORM[@]}")

# 统计脚本与 Python 解释器检查
if [ ! -f "${ANALYZER}" ]; then
    echo "错误: 统计脚本缺失: ${ANALYZER}"
    exit 1
fi
if ! "${AI_PYTHON}" -c 'import torch, numpy, PIL' > /dev/null 2>&1; then
    echo "错误: AI_PYTHON 不可用或缺少依赖 (需 torch/numpy/Pillow): ${AI_PYTHON}"
    exit 1
fi
# LPIPS 类指标需要 IQA_PYTHON 带 torch/torchvision/lpips (按需校验)
for m in "${IQA_METHODS[@]}"; do
    case "${m}" in
        alex|vgg|squeeze)
            if ! "${IQA_PYTHON}" -c 'import torch, torchvision, lpips' > /dev/null 2>&1; then
                echo "错误: IQA_PYTHON 不可用或缺少依赖 (需 torch/torchvision/lpips): ${IQA_PYTHON}"
                echo "      指标 '${m}' 需要 LPIPS; 可用环境变量 IQA_PYTHON 指定解释器"
                exit 1
            fi
            ;;
    esac
done

# DLPR 模型 checkpoint 检查 (q=0 -> ckp_ll; q>=1 -> ckp_nll)
declare -A NEED_VARIANT=()
for q in "${QUALITIES[@]}"; do
    if [ "${q}" -eq 0 ]; then NEED_VARIANT[ckp_ll]=1; else NEED_VARIANT[ckp_nll]=1; fi
done
for sub in "${!NEED_VARIANT[@]}"; do
    if [ ! -f "${MODELS_DIR}/${sub}/ckp.tar" ]; then
        echo "错误: DLPR checkpoint 缺失: ${MODELS_DIR}/${sub}/ckp.tar"
        exit 1
    fi
done

mkdir -p "${EXP_DIR}"

# GPU 自动选卡: 未显式指定 CUDA_VISIBLE_DEVICES 时选空闲显存最多的卡
# (压缩/统计/bench 三阶段共用, DLPR 浮点一致性要求)
GPU_FREE_HINT=""
if [ -z "${CUDA_VISIBLE_DEVICES:-}" ]; then
    if command -v nvidia-smi > /dev/null 2>&1; then
        _gpu_pick="$(nvidia-smi --query-gpu=index,memory.free \
                        --format=csv,noheader,nounits 2>/dev/null \
                     | awk -F', *' 'NR == 1 || $2 + 0 > best { best = $2 + 0; idx = $1 }
                                    END { if (NR > 0) printf "%s %d", idx, best }' || true)"
        if [ -n "${_gpu_pick}" ]; then
            _gpu_idx="${_gpu_pick%% *}"
            _gpu_free="${_gpu_pick##* }"
            export CUDA_VISIBLE_DEVICES="${_gpu_idx}"
            GPU_FREE_HINT="${_gpu_free} MiB 空闲"
            if [ "${_gpu_free}" -lt 8192 ]; then
                echo "警告: 自动选择的 GPU ${_gpu_idx} 仅 ${_gpu_free} MiB 空闲, 可能 OOM" >&2
            fi
        fi
    else
        echo "警告: 未找到 nvidia-smi, 无法自动选择 GPU" >&2
    fi
fi

echo "iqa 方法: ${IQA_METHODS[*]} (bench 内置, restore+IQA 合并)"
echo "质量等级: ${QUALITIES[*]} (dlpr -q: 0=ll 无损, 1-5=nll tau=q)"
echo "数据集:   ${SELECTED_DATASETS[*]} (PNG 模式)"
echo "结果根:   ${EXP_DIR}"
echo "Python:   ${AI_PYTHON} (iqa lpips: ${IQA_PYTHON})"
echo "GPU:      CUDA_VISIBLE_DEVICES=${CUDA_VISIBLE_DEVICES:-<未设置>}${GPU_FREE_HINT:+ (${GPU_FREE_HINT})}"

# ---- [1/3] 编译: 质量等级为运行时参数, 整个实验只编译一次 ----
echo ""
echo "[1/3] 编译 (recompress + bench_restore_recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_recompress
if [ ! -x "${BENCH_BIN}" ] || [ ! -x "${RC_BIN}" ]; then
    echo "错误: 编译产物缺失 (${RC_BIN} / ${BENCH_BIN})"
    exit 1
fi

# ---- 外层: 质量等级循环 ----
for qual in "${QUALITIES[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  质量等级: q=${qual}"
    echo "############################################################"

    # ---- 内层: 数据集循环 ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 压缩输出落 <数据集>/compress; 统计套方法目录 dlpr/;
        # 无 restore/ 目录 —— 合并 bench 不落盘恢复图
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/dlpr/compress_results/q${qual}"
        RESTORE_RESULTS="${DS_DIR}/dlpr/restore_results"
        IQA_RESULTS="${DS_DIR}/dlpr/iqa_results"
        RESULTS="${DS_DIR}/dlpr/abs_delta_results/q${qual}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" \
                 "${RESTORE_RESULTS}" "${IQA_RESULTS}" "${RESULTS}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # ---- [2/3] 压缩 (PNG 模式): 已有 .dlpr 且 (variant,tau) 与本轮
        # 质量一致时复用, 否则清空重压 ----
        n_dlpr="$(count_dlpr "${COMPRESS_OUT}")"
        if [ "${FORCE_COMPRESS}" -ne 1 ] && [ "${n_dlpr}" -gt 0 ] \
                && compress_quality_match "${COMPRESS_OUT}" "${qual}"; then
            echo "[compress] ${ds} (质量: ${qual}) 复用已有 ${n_dlpr} 个 .dlpr (强制重跑用 -f)"
        else
            if [ "${FORCE_COMPRESS}" -eq 1 ]; then note=" [强制重跑]"
            elif [ "${n_dlpr}" -gt 0 ]; then note=" [质量不一致, 覆盖上一轮产物]"
            else note=""; fi
            # 防误删: 目录里没有任何 .dlpr/.png 却非空 = 其他方法的压缩产物
            # (.png 为反压缩回退保留的原 PNG, 是 dlpr 自己的产物)
            n_fb="$(find "${COMPRESS_OUT}" -type f -name '*.png' 2>/dev/null | wc -l)"
            if [ "${n_dlpr}" -eq 0 ] && [ "${n_fb}" -eq 0 ] && [ -n "$(ls -A "${COMPRESS_OUT}" 2>/dev/null)" ]; then
                echo "错误: ${COMPRESS_OUT} 非空但没有 .dlpr (疑似其他方法的压缩产物)。"
                echo "      请先移走该目录内容, 或用 EXP_DIR=<其他目录> 存放 dlpr 结果。"
                exit 1
            fi
            echo "[compress] ${ds} (质量: ${qual})${note} [PNG 模式]"
            rm -rf "${COMPRESS_OUT}"
            mkdir -p "${COMPRESS_OUT}"
            stats_marker="$(mktemp)"
            if ! "${RC_BIN}" --png -m dlpr -q "${qual}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
                    > "${COMPRESS_OUT}/run.log" 2>&1; then
                echo "压缩失败! 日志尾部 (${COMPRESS_OUT}/run.log):" >&2
                tail -20 "${COMPRESS_OUT}/run.log" >&2
                rm -f "${stats_marker}"
                exit 1
            fi
            copy_newest_stats '*+dlpr.txt' "${COMPRESS_RESULTS}" "${stats_marker}" \
                "${DS_PATH}" "${qual}"
            rm -f "${stats_marker}"
            n_dlpr="$(count_dlpr "${COMPRESS_OUT}")"
            n_fb="$(count_png "${COMPRESS_OUT}")"
            echo "  压缩完成: ${n_dlpr} 个 .dlpr + ${n_fb} 个回退原 PNG (统计: ${COMPRESS_RESULTS})"
        fi

        # ---- [3/3a] abs_delta 统计: 逐 .dlpr 解压出与恢复端逐位一致的
        # RGB 像素, 与原图 (rel 递归解析, 后缀回退含 .png) 逐像素比较 |Δ| ----
        echo "[abs_delta] ${ds} (质量: ${qual})"
        "${AI_PYTHON}" "${ANALYZER}" \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            -q "${qual}" \
            -s "${RESULTS}/summary.txt" \
            -c "${RESULTS}/per_image.csv" \
            -g "${RESULTS}/hist.csv" \
            2>&1 | tee "${RESULTS}/analyze.log"

        print_abs_delta_stats "${RESULTS}/summary.txt"
        echo "  结果: ${RESULTS}/{summary.txt,per_image.csv,hist.csv,analyze.log}"

        # ---- [3/3b] bench restore+IQA 合并: 免编码 raw 模式 (解出 RGB 不
        # 再 JPEG 编码、不落盘), 恢复时延 = 读 .dlpr + 解码; IQA 直接在
        # 还原像素上逐图计算 (原图按魔数识别 PNG/JPEG), 回退原 PNG 按无损
        # 满分计入 (passthrough 标记, 不计时延样本) ----
        echo "[restore+iqa] ${ds} (质量: ${qual}, 指标: ${IQA_JOINED})"
        IQA_PREFIX="${IQA_RESULTS}/q${qual}"
        "${BENCH_BIN}" -m dlpr_restore -q "${qual}" \
            -d "${COMPRESS_OUT}" \
            -i "${DS_PATH}" \
            -g "${IQA_JOINED}" \
            -s "${RESTORE_RESULTS}/q${qual}.txt" \
            -I "${IQA_PREFIX}" \
            -C "${IQA_PREFIX}"

        # iqa 输出按方法归档: <方法>/q<质量>.txt (summary) + .csv (逐图)
        for im in "${IQA_METHODS[@]}"; do
            mkdir -p "${IQA_RESULTS}/${im}"
            mv "${IQA_PREFIX}_${im}.txt" "${IQA_RESULTS}/${im}/q${qual}.txt"
            mv "${IQA_PREFIX}_${im}.csv" "${IQA_RESULTS}/${im}/q${qual}.csv"
            echo "  结果: ${IQA_RESULTS}/${im}/q${qual}.{txt,csv}"
        done
        echo "  时延: ${RESTORE_RESULTS}/q${qual}.txt"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/ dlpr/{compress_results,abs_delta_results,restore_results,iqa_results})"
echo "============================================================"
