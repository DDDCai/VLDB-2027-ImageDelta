#!/bin/bash
#
# dlpr_abs_delta 实验: dlpr (DLPR) 恢复像素绝对差量分布
#   逐质量等级 (recompress 运行时 -q, 整轮只编译一次) x 逐数据集
#   (compress (dlpr) -> dlpr_abs_delta.py 统计)
#
# 每轮 (每个质量等级 x 每个数据集) 对同一份压缩产物完整产出四类统计:
#   compress_results   压缩实验日志 (exp_results/<时间>+dlpr.txt 拷贝)
#   abs_delta_results  重编码前像素 |Δ| 分布 + 重编码前 PSNR (dlpr_abs_delta.py:
#                      JPEG 重编码前的内存还原像素, 不落盘恢复 jpg, 不掺重编码损失)
#   restore_results    bench 恢复时延箱线图统计 (恢复 jpg 落盘)
#   iqa_results        恢复 jpg vs 原图 iqa (端到端口径, 与 realworld/dlpr.sh 同口径)
# -q 为 iqa 方法: psnr|ssim|alex|vgg|squeeze|diff (逗号分隔可两个, 必须);
# 质量等级填脚本顶部 QUALITIES 数组 (0=ll 无损, 1-5=nll tau=q), 逐档全跑
#   - 要测 PSNR 有两种口径: (a) 端到端 (恢复 jpg vs 原图, 含 JPEG 重编码
#     二次损失, iqa 为灰度口径) 用 realworld/dlpr.sh -q psnr; (b) 重编码
#     前纯重建口径由本实验输出 (summary 的 psnr_rgb/psnr_y, 定义同
#     iqa_psnr.c: MAX=255, mse=0 按 100 dB 封顶; psnr_y 与 iqa 灰度口径
#     同域可对照, 差异即重编码二次损失)
#   - 差量在 YCbCr 域统计 (口径与 abs_delta/mlic.sh、bench_abs_delta 完全
#     同源, 三方法的 y_/all_ 可直接对照): 主口径为亮度 Y 平面 (y_), 另有
#     Cb/Cr 与 Y+Cb+Cr 合并 (all_) 三段
#   - 误差界核验: DLPR_nll 保证 RGB 域 |err| <= tau, YCbCr 三行系数绝对值
#     和均为 1, 三平面 |Δ| 理论上同样 <= tau (定点舍入可 +1), summary 的
#     max 可直接核验; q=0 (DLPR_ll) 应全零差, 作 sanity check
#
# 与 abs_delta/mlic.sh 的区别:
#   - 方法为 DLPR (Deep Lossy Plus Residual Coding, TPAMI'24, 学习型
#     无损/近无损重压缩, 独立子项目 recompress/), 质量等级 -q 直接映射
#     DLPR 变体与近无损参数 tau (method_dlpr_quality_map):
#       q = 0     -> DLPR_ll  (纯无损, tau=0, 逐像素精确还原)
#       q = 1..5  -> DLPR_nll (近无损, tau = q, 误差界 |err|<=tau)
#     运行时 -q 传入, 无需重编, 整个实验只编译一次
#   - 统计由 dlpr_abs_delta.py 完成: 直接 import 恢复端同一份 dlpr_helper,
#     走同一个 DLPR 模型与同一套 unpack_payload/decompress_chunk/patch2img
#     解码路径与同一 (x_lossy + res).clamp(0,255) -> uint8 像素转换, 只是
#     省掉 JPEG 编码与落盘, 因此统计口径与恢复端内存像素逐位一致
#   - DLPR 残差编码逐 COT 步进行, 压缩与解码均显著慢于 MLIC; compress/
#     restore/ 的上一轮产物可直接覆盖: 已有 .dlpr 且文件头 (variant,tau)
#     与本轮质量一致时复用, 否则自动清空重压; compress 目录非空但无
#     .dlpr (其他方法的产物, 如 .mlic/cmp) 时拒绝清空, 防误删
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+dlpr.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/abs_delta/dlpr.sh [-q <质量|IQA方法>[,...]] [-d <数据集名>[,<数据集名>...]] [-f]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#   例: -q psnr  (每档自动产出 压缩/abs_delta/恢复/iqa 四类统计)
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部, 均为 data/make_tiny_dataset.py 构建的
# 小数据集):
#   mix             ${HOME}/data/tiny_datasets/mix
#   seed-data-edit  ${HOME}/data/tiny_datasets/seed-data-edit
#   imagepulsev2    ${HOME}/data/tiny_datasets/imagepulsev2
# 默认 (不传 -d): all; 也可直接给存在的目录路径 (数据集名取 basename)
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                          dlpr 压缩输出 (.dlpr, 递归保留数据集
#                                               子目录结构; 上一轮产物可覆盖: 与本轮
#                                               质量一致则复用, 否则清空重压, -f 强制)
#   <数据集>/dlpr/compress_results/q<质量>/      压缩实验日志 (run.log + exp_results 最新统计)
#   <数据集>/restore/                           bench 恢复输出 (每轮清空重建, 仅当轮 iqa 消费)
#   <数据集>/dlpr/restore_results/q<质量>.txt    bench 恢复时延箱线图 summary
#   <数据集>/dlpr/iqa_results/<方法>/q<质量>.txt iqa 评估输出 (每方法一份)
#   <数据集>/dlpr/abs_delta_results/q<质量>/
#     summary.txt    |Δ| 分布统计 (Y/Cb/Cr/Y+Cb+Cr 四段像素级 + 按图三段箱线图
#                    + PSNR (rgb/y), key=value)
#     per_image.csv  逐图明细 (rel,w,h,pixels,mean/max/P99 x Y/Cb/Cr/全平面, 非零率)
#     hist.csv       |Δ| 直方图 (abs_diff,count_y,count_cb,count_cr,count_all, 0..255 全行)
#     analyze.log    统计脚本完整输出
#   (results 统计结果之上套一层方法目录 dlpr/, 后续其他方法并列放
#     <数据集>/<方法>/ 下, 互不覆盖; 无 restore/ 目录 —— 不落盘恢复 jpg)
#
# 环境变量:
#   EXP_DIR               结果根目录 (默认: 当前工作目录)
#   AI_PYTHON             统计脚本使用的 Python (默认取 recompress/Makefile 的
#                         AI_PYTHON, 需带 torch/numpy/Pillow)
#   CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡 (与 realworld/dlpr.sh 一致)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress/run.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] dlpr_abs_delta 流水线步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/compress/run.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 依次测试的质量等级 (数组): 0=DLPR_ll 无损, 1-5=DLPR_nll (tau=q)
#   iqa 模式 (-q 给方法名) 逐档测试本数组; 统计模式 (-q 给数字) 的默认值
QUALITIES=(2 1)
FORCE_COMPRESS=0                      # 1 = 强制重跑压缩 (-f, 清空 <数据集>/compress)

RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_recompress"
RECOMPRESS_MAKEFILE="${PROJECT_ROOT}/recompress/Makefile"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"
ANALYZER="${SCRIPT_DIR}/dlpr_abs_delta.py"
MODELS_DIR="${PROJECT_ROOT}/recompress/models/DLPR"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/tiny_datasets/mix"
    [seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
    [imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
)

# iqa "含 base" 口径用的数据集总图片数 (传给 iqa.sh 的 -b): iqa.sh 按
# base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=1015
    [imagepulsev2]=1000
    [mix]=1000
)

# 统计脚本的 Python: 与 recompress 恢复端保持同一个解释器 (默认读 Makefile 的
# AI_PYTHON, 可用环境变量覆盖); 需带 torch/numpy/Pillow (DLPR 还需 torchac/
# compressai, 由统计脚本 import 时校验)
AI_PYTHON="${AI_PYTHON:-$(sed -n 's/^AI_PYTHON[[:space:]]*?*=[[:space:]]*//p' \
                            "${RECOMPRESS_MAKEFILE}" 2>/dev/null | head -n 1)}"
AI_PYTHON="${AI_PYTHON:-python3}"

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]] [-f]"
    echo "选项:"
    echo "  -q <iqa方法>  必须: psnr|ssim|alex|vgg|squeeze|diff, 逗号分隔可两个"
    echo "                (每方法各跑一次 iqa); 质量等级填脚本顶部 QUALITIES"
    echo "                数组 (当前: ${QUALITIES[*]})"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "                也可直接给存在的目录路径 (数据集名取 basename)"
    echo "  -f            强制重跑压缩 (默认复用已有 <数据集>/compress 下的 .dlpr)"
    echo "  -h            显示帮助"
    echo "说明: 方法固定 DLPR, 质量等级为运行时参数 (无需重编); 每轮对每个"
    echo "      数据集执行 compress -> abs_delta 统计 (重编码前 |Δ| 分布 + 重编码"
    echo "      前 PSNR) -> restore (bench 时延) -> iqa (端到端口径), 四类统计一次跑全"
    echo "环境变量:"
    echo "  EXP_DIR               结果根目录 (默认: 当前工作目录)"
    echo "  AI_PYTHON             统计脚本 Python (默认: recompress/Makefile 的 AI_PYTHON)"
    echo "  CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡"
    exit 0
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
#   $1 文件名 glob  $2 目标目录  $3 运行前创建的 marker 文件
#   $4 数据集路径   $5 质量等级
# 选择: 并行多个实验实例共享 exp_results, 文件名时间戳最新的未必是自己
# 的 (别的实例刚创建、报告还没写完的空文件也会中选) —— 在 mtime 晚于
# marker 的候选里按文件名从新到旧, 取第一份 "报告完整 (含实验结束行)
# 且 输入路径/质量等级 与本轮一致" 的统计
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

# 递归统计目录下 .dlpr 个数 (子目录全覆盖; 目录缺失/无文件时为 0)
count_dlpr() {
    { find "$1" -type f -name '*.dlpr' 2>/dev/null || true; } | wc -l
}

# 判断 compress 目录已有 .dlpr 是否为本轮质量的产物: 头部 (variant,tau) 与
# -q 映射一致 (method_dlpr_quality_map: q=0 -> ll=1/tau=0; q>=1 -> nll=2/tau=q)
# 返回 0 = 可复用; 无文件或不一致返回 1 (由调用方清空重压)
compress_quality_match() {
    local dir="$1" qual="$2" f variant tau ev et
    f="$(find "${dir}" -type f -name '*.dlpr' -print -quit 2>/dev/null)"
    [ -z "${f}" ] && return 1
    if [ "${qual}" -eq 0 ]; then ev=1; et=0; else ev=2; et="${qual}"; fi
    read -r _ _ _ _ variant tau < <(od -An -tu1 -N 6 "${f}" 2>/dev/null)
    [ "${variant:-x}" = "${ev}" ] && [ "${tau:-x}" = "${et}" ]
}

# 从 summary 取 key=value 的值 ($1 文件, $2 键)
kv() {
    sed -n "s/^$2=//p" "$1" | head -n 1
}

# 打印单个数据集的差量分布结果框图 (解析 summary.txt)
print_abs_delta_stats() {
    local sum="$1"
    local ok total mean median p99 maxv zero img_q1 img_med img_q3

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

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -q: iqa 方法 (必须), 逗号分隔可两个; 质量等级取配置区 QUALITIES 数组
IQA_METHODS=()
if [ -z "${QUALITIES_RAW:-}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q): psnr|ssim|alex|vgg|squeeze|diff"
    exit 1
fi
IFS=',' read -r -a IQA_METHODS <<< "${QUALITIES_RAW}"
for m in "${IQA_METHODS[@]}"; do
    case "${m}" in
        psnr|ssim|alex|vgg|squeeze|diff) ;;
        *)
            echo "错误: 未知 iqa 方法 '${m}' (支持: psnr|ssim|alex|vgg|squeeze|diff);"
            echo "      质量等级不通过 -q 传, 填在脚本顶部 QUALITIES 数组 (当前: ${QUALITIES[*]})"
            exit 1 ;;
    esac
done

# 解析 -d: 逗号分隔展开为数组; 空或 "all" = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
fi

# 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充):
# 注册表命中 → 用注册路径; 未命中但 -d 给的是存在的目录 → 直接按该目录跑
# (数据集名取目录 basename, 便于对未注册数据集/临时子集做统计)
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
SELECTED_DATASETS=("${SELECTED_DATASETS_NORM[@]}")   # 保持 -d 原始顺序

# 统计脚本与 Python 解释器检查
if [ ! -f "${ANALYZER}" ]; then
    echo "错误: 统计脚本缺失: ${ANALYZER}"
    exit 1
fi
if ! "${AI_PYTHON}" -c 'import torch, numpy, PIL' > /dev/null 2>&1; then
    echo "错误: AI_PYTHON 不可用或缺少依赖 (需 torch/numpy/Pillow): ${AI_PYTHON}"
    echo "      可用环境变量覆盖, 例如 AI_PYTHON=/path/to/python $0 ..."
    exit 1
fi

# DLPR 模型 checkpoint 检查: 按本轮质量等级所需的变体逐个确认
# (q=0 -> ckp_ll; q>=1 -> ckp_nll; 统计脚本加载失败的信息较深, 这里前置暴露)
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

# GPU 自动选卡: 本机为多用户共享, 各卡占用与可见卡数随时变化, 写死卡号不可靠
# —— 未显式指定 CUDA_VISIBLE_DEVICES 时自动选择当前空闲显存最多的卡;
# 压缩与统计两阶段共用该卡 (DLPR 浮点一致性要求, 同 realworld/dlpr.sh)
GPU_FREE_HINT=""
if [ -z "${CUDA_VISIBLE_DEVICES:-}" ]; then
    if command -v nvidia-smi > /dev/null 2>&1; then
        # 取 index 与 memory.free, awk 一趟算出最大空闲卡 (避免管道给 head 触发 SIGPIPE)
        _gpu_pick="$(nvidia-smi --query-gpu=index,memory.free \
                        --format=csv,noheader,nounits 2>/dev/null \
                     | awk -F', *' 'NR == 1 || $2 + 0 > best { best = $2 + 0; idx = $1 }
                                    END { if (NR > 0) printf "%s %d", idx, best }' || true)"
        if [ -n "${_gpu_pick}" ]; then
            _gpu_idx="${_gpu_pick%% *}"
            _gpu_free="${_gpu_pick##* }"
            export CUDA_VISIBLE_DEVICES="${_gpu_idx}"
            GPU_FREE_HINT="${_gpu_free} MiB 空闲"
            # DLPR 1080p 推理峰值约 4 GiB (res_prior/上下文张量), 留一倍余量
            if [ "${_gpu_free}" -lt 8192 ]; then
                echo "警告: 自动选择的 GPU ${_gpu_idx} 仅 ${_gpu_free} MiB 空闲, 可能 OOM" >&2
            fi
        fi
    else
        echo "警告: 未找到 nvidia-smi, 无法自动选择 GPU" >&2
    fi
fi

echo "iqa 方法: ${IQA_METHODS[*]}"
echo "质量等级: ${QUALITIES[*]} (dlpr -q: 0=ll 无损, 1-5=nll tau=q)"
echo "产出:     compress_results + abs_delta_results + restore_results + iqa_results"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "统计脚本: ${ANALYZER}"
echo "Python:   ${AI_PYTHON}"
echo "GPU:      CUDA_VISIBLE_DEVICES=${CUDA_VISIBLE_DEVICES:-<未设置>}${GPU_FREE_HINT:+ (${GPU_FREE_HINT})}"

# ---- [1/3] 编译: 质量等级为运行时参数, 整个实验只编译一次 ----
echo ""
echo "[1/3] 编译 (recompress + bench_restore_recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_recompress
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: bench_restore_recompress 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi
if [ ! -x "${RC_BIN}" ]; then
    echo "错误: recompress 编译产物缺失: ${RC_BIN}"
    exit 1
fi

# ---- 外层: 质量等级循环 (运行时 -q, 再跑所有数据集) ----
for qual in "${QUALITIES[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  质量等级: q=${qual}"
    echo "############################################################"

    # ---- 内层: 数据集循环 (compress -> abs_delta 统计, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 压缩输出落 <数据集>/compress (不按质量分级以省空间,
        # -f 时每轮运行前清空重建); results 统计结果之上套方法目录 dlpr/
        # (与其他方法结果并列, 互不覆盖), 内部按质量等级分一级
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/dlpr/compress_results/q${qual}"
        RESTORE_OUT="${DS_DIR}/restore"
        RESTORE_RESULTS="${DS_DIR}/dlpr/restore_results"
        IQA_RESULTS="${DS_DIR}/dlpr/iqa_results"
        RESULTS="${DS_DIR}/dlpr/abs_delta_results/q${qual}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" \
                 "${RESTORE_OUT}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
        mkdir -p "${RESULTS}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # ---- [2/3] 压缩: 上一轮 compress/restore 产物可直接覆盖 —— 已有
        # .dlpr 且 (variant,tau) 与本轮质量一致时复用, 否则清空重压 ----
        n_dlpr="$(count_dlpr "${COMPRESS_OUT}")"
        if [ "${FORCE_COMPRESS}" -ne 1 ] && [ "${n_dlpr}" -gt 0 ] \
                && compress_quality_match "${COMPRESS_OUT}" "${qual}"; then
            echo "[compress] ${ds} (质量: ${qual}) 复用已有 ${n_dlpr} 个 .dlpr (强制重跑用 -f)"
        else
            if [ "${FORCE_COMPRESS}" -eq 1 ]; then note=" [强制重跑]"; else note=" [覆盖上一轮产物]"; fi
            # 防误删: 目录里没有任何 .dlpr/.jpg 却非空 = 其他方法的压缩产物
            # (如 mlic 的 .mlic / compass 的 cmp), 不属于可覆盖的"上一轮 dlpr
            # 产物" (.jpg 为反压缩回退保留的原 JPEG, 是 dlpr 自己的产物)
            n_fb="$(find "${COMPRESS_OUT}" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) 2>/dev/null | wc -l)"
            if [ "${n_dlpr}" -eq 0 ] && [ "${n_fb}" -eq 0 ] && [ -n "$(ls -A "${COMPRESS_OUT}" 2>/dev/null)" ]; then
                echo "错误: ${COMPRESS_OUT} 非空但没有 .dlpr (疑似其他方法的压缩产物)。"
                echo "      dlpr 的上一轮产物可自动覆盖, 但不会静默清掉其他实验的产物;"
                echo "      请先移走该目录内容, 或用 EXP_DIR=<其他目录> 存放 dlpr 结果。"
                exit 1
            fi
            echo "[compress] ${ds} (质量: ${qual})${note}"
            rm -rf "${COMPRESS_OUT}"
            mkdir -p "${COMPRESS_OUT}"
            stats_marker="$(mktemp)"
            if ! "${RC_BIN}" -m dlpr -q "${qual}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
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
            echo "  压缩完成: ${n_dlpr} 个 .dlpr + ${n_fb} 个回退原 JPEG (统计: ${COMPRESS_RESULTS})"
        fi

        # ---- [3/3a] abs_delta 统计: 逐 .dlpr 解压出 JPEG 重编码前的 RGB 像素,
        # 与原图 (按 rel 递归解析) 逐像素比较 |Δ|; 恢复失败/比较失败以非 0
        # 退出, set -e 直接终止流水线 ----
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

        # ---- [3/3b] bench 恢复 (时延统计; -q 与压缩一致, 模型加载不进样本),
        # 恢复 jpg 落盘供 iqa (每轮清空重建) ----
        echo "[restore/bench] ${ds} (质量: ${qual})"
        rm -rf "${RESTORE_OUT}"
        mkdir -p "${RESTORE_OUT}"
        "${BENCH_BIN}" -m dlpr_restore -q "${qual}" \
            -d "${COMPRESS_OUT}" \
            -o "${RESTORE_OUT}" \
            -s "${RESTORE_RESULTS}/q${qual}.txt"

        # ---- [3/3c] iqa: 恢复输出 vs 原始数据集, 每个方法各跑一次;
        # -b 传数据集总图片数, iqa.sh 据此算 base 图数 (未登记不传) ----
        iqa_b=()
        if [ -n "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
            iqa_b=(-b "${DATASET_TOTAL_IMGS[$ds]}")
        fi
        for im in "${IQA_METHODS[@]}"; do
            echo "[iqa/${im}] ${ds} (质量: ${qual})"
            "${EXP_SCRIPTS}/iqa.sh" -i "${RESTORE_OUT}" -o "${DS_PATH}" -m "${im}" \
                ${iqa_b[@]+"${iqa_b[@]}"} > "${IQA_RESULTS}/${im}/q${qual}.txt" 2>&1
            echo "  结果: ${IQA_RESULTS}/${im}/q${qual}.txt"
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/"
echo "  (compress/q<档>/ restore/ dlpr/{compress_results,abs_delta_results,restore_results,iqa_results})"
echo "============================================================"
