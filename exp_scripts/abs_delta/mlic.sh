#!/bin/bash
#
# mlic_abs_delta 实验: mlic (MLIC++) 恢复像素绝对差量分布
#   逐质量等级 (recompress 运行时 -q, 整轮只编译一次) x 逐数据集:
#   compress (mlic) -> mlic_abs_delta.py 统计 -> bench restore+IQA 合并
#
# 与 realworld/mlic.sh 的区别:
#   - restore+IQA 合并进同一个 bench (bench_restore_recompress -g): 恢复端
#     免编码 raw 模式, 解出 RGB 后不再 JPEG 编码、不落盘 jpg, 立刻与原图
#     逐图计算 IQA。每图 restore 时延只包括读取 .mlic + 解码 (恢复端传统
#     流水线还会做一次 JPEG 编码, 会造成像素二次损失, 本实验全流程不重编码)
#   - 差量在 YCbCr 域统计: 两侧 RGB 都先按 libjpeg 编码器的 RGB→YCbCr 转换
#     (jccolor.c 定点表, 与 jpeg_encode_from_rgb 同源) 转成 YCbCr 再逐平面
#     比较, 主口径为亮度 Y 平面 (y_, 与 compass 的 y_ 同义), 另有 Cb/Cr 与
#     Y+Cb+Cr 合并 (all_) 三段
#   - 统计由 mlic_abs_delta.py 完成: 直接 import 恢复端同一份 mlic_helper,
#     走同一个 MLIC++ 模型与同一条 clamp(0,1)*255 -> uint8 像素转换, 只是
#     省掉 JPEG 编码与落盘, 因此统计口径与恢复端内存像素逐位一致
#   - psnr|ssim 在灰度口径 (libjpeg 同款定点 RGB→Y, 两侧同转换) 直接链入
#     iqa/ 实现; alex|vgg|squeeze 经持久 Python 子进程 iqa_lpips_helper.py
#   - 子目录递归: .mlic 按相对路径递归解析原图 (<原图根>/<rel 去扩展名>.jpg),
#     imagepulsev2 的分类子目录 / seed-data-edit 的多级目录全部覆盖。
#     (abs_delta/compass.sh 走的 bench_abs_delta 单文件入口会把 rel 退化成
#      basename, 子目录里的样本原图解析失败被静默跳过 —— 本脚本修正该瑕疵)
#   - 压缩产物按质量复用 (MLIC++ 压缩很贵): <数据集>/compress 下已有 .mlic
#     且头部 model_q 与本轮质量一致时直接统计/恢复, 改 QUALITIES 后自动清空
#     重压 (避免统计/恢复与压缩质量错配); 需要重跑压缩用 -f (会先清空重建)
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+mlic.txt, 压缩完成后拷贝最新一份
#
# 用法:
#   exp_scripts/abs_delta/mlic.sh [-q <iqa方法>[,...]] [-d <数据集名>[,<数据集名>...]] [-f]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 质量等级不经命令行传, 填在脚本顶部 QUALITIES 数组 (1-6), 逐档全跑
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部, 均为 data/make_tiny_dataset.py 构建的
# 小数据集):
#   mix             ${HOME}/data/tiny_datasets/mix
#   seed-data-edit  ${HOME}/data/tiny_datasets/seed-data-edit
#   imagepulsev2    ${HOME}/data/tiny_datasets/imagepulsev2
# 默认 (不传 -d): all; 也可直接给存在的目录路径 (数据集名取 basename)
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                          mlic 压缩输出 (.mlic, 递归保留数据集子目录
#                                               结构; -f 时每轮运行前清空重建)
#   <数据集>/mlic/compress_results/q<质量>/      压缩实验日志 (run.log + exp_results 最新统计)
#   <数据集>/mlic/restore_results/q<质量>.txt    bench 恢复时延箱线图 (读文件+解码)
#   <数据集>/mlic/iqa_results/<方法>/q<质量>.txt iqa summary (每方法一份)
#   <数据集>/mlic/iqa_results/<方法>/q<质量>.csv iqa 逐图分值 (rel,passthrough,值)
#   <数据集>/mlic/abs_delta_results/q<质量>/
#     summary.txt    |Δ| 分布统计 (Y/Cb/Cr/Y+Cb+Cr 四段像素级 + 按图三段箱线图, key=value)
#     per_image.csv  逐图明细 (rel,w,h,pixels,mean/max/P99 x Y/Cb/Cr/全平面, 非零率)
#     hist.csv       |Δ| 直方图 (abs_diff,count_y,count_cb,count_cr,count_all, 0..255 全行)
#     analyze.log    统计脚本完整输出
#   (results 统计结果之上套一层方法目录 mlic/, 后续其他方法并列放
#     <数据集>/<方法>/ 下, 互不覆盖; 无 restore/ 目录 —— 不落盘恢复 jpg)
#
# 环境变量:
#   EXP_DIR               结果根目录 (默认: 当前工作目录)
#   AI_PYTHON             统计脚本使用的 Python (默认取 recompress/Makefile 的
#                         AI_PYTHON, 需带 torch/numpy/Pillow)
#   IQA_PYTHON            LPIPS 类指标 Python (默认同 AI_PYTHON, 需
#                         torch/torchvision/lpips)
#   CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡 (与 realworld/mlic.sh 一致)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 compress/run.log, 错误详情需查看该日志
trap 'rc=$?; echo ""; echo "[错误] mlic_abs_delta 流水线步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/compress/run.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

QUALITIES=(1 6)                         # 依次测试的模型质量等级 (运行时 -q, 1-6)
FORCE_COMPRESS=0                      # 1 = 强制重跑压缩 (-f, 清空 <数据集>/compress)

RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_recompress"
RECOMPRESS_MAKEFILE="${PROJECT_ROOT}/recompress/Makefile"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"
ANALYZER="${SCRIPT_DIR}/mlic_abs_delta.py"

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/tiny_datasets/mix"
    [seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
    [imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
)

# 统计脚本的 Python: 与 recompress 恢复端保持同一个解释器 (默认读 Makefile 的
# AI_PYTHON, 可用环境变量覆盖); 需带 torch/numpy/Pillow
AI_PYTHON="${AI_PYTHON:-$(sed -n 's/^AI_PYTHON[[:space:]]*?*=[[:space:]]*//p' \
                            "${RECOMPRESS_MAKEFILE}" 2>/dev/null | head -n 1)}"
AI_PYTHON="${AI_PYTHON:-python3}"
# LPIPS 类 IQA 指标解释器 (默认与统计脚本一致)
export IQA_PYTHON="${IQA_PYTHON:-${AI_PYTHON}}"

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
    echo "  -q <iqa方法>  必须: psnr|ssim|alex|vgg|squeeze, 逗号分隔可多个"
    echo "                (bench 内置, 每方法各出一份 summary+csv); 质量等级"
    echo "                填脚本顶部 QUALITIES 数组 (当前: ${QUALITIES[*]})"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "                也可直接给存在的目录路径 (数据集名取 basename)"
    echo "  -f            强制重跑压缩 (默认复用已有且质量一致的 .mlic)"
    echo "  -h            显示帮助"
    echo "说明: 方法固定 MLIC++, 对质量等级 q (运行时参数, 无需重编) 逐个测试;"
    echo "      每轮对每个数据集执行 compress (mlic) -> 差量分布统计 (重编码前"
    echo "      内存还原像素 vs 原图 |Δ|, 原图按 .mlic 相对路径递归解析) ->"
    echo "      bench restore+IQA 合并 (免编码 raw 模式: 时延 = 读 .mlic + 解码,"
    echo "      不含 JPEG 编码/落盘; 还原像素上立刻 iqa), 不产出恢复 jpg"
    echo "环境变量:"
    echo "  EXP_DIR               结果根目录 (默认: 当前工作目录)"
    echo "  AI_PYTHON             统计脚本 Python (默认: recompress/Makefile 的 AI_PYTHON)"
    echo "  IQA_PYTHON            LPIPS 类指标 Python (默认同 AI_PYTHON)"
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

# 递归统计目录下 .mlic 个数 (子目录全覆盖; 目录缺失/无文件时为 0)
count_mlic() {
    { find "$1" -type f -name '*.mlic' 2>/dev/null || true; } | wc -l
}

# 判断 compress 目录已有 .mlic 是否为本轮质量的产物: 头部 model_q (第 5 字节)
# 与本轮质量一致才可复用 (质量不一致的 .mlic 会统计全跳过 / 恢复端解出垃圾)
# 返回 0 = 可复用; 无文件或不一致返回 1 (由调用方清空重压)
compress_quality_match() {
    local dir="$1" qual="$2" f model_q
    f="$(find "${dir}" -type f -name '*.mlic' -print -quit 2>/dev/null)"
    [ -z "${f}" ] && return 1
    read -r _ _ _ _ model_q < <(od -An -tu1 -N 5 "${f}" 2>/dev/null)
    [ "${model_q:-x}" = "${qual}" ]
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
    total="$(kv "${sum}" mlic_total)"
    mean="$(kv "${sum}" all_mean)"
    median="$(kv "${sum}" all_median)"
    p99="$(kv "${sum}" all_p99)"
    maxv="$(kv "${sum}" all_max)"
    zero="$(kv "${sum}" all_zero_ratio)"
    img_q1="$(kv "${sum}" img_mean_q1)"
    img_med="$(kv "${sum}" img_mean_median)"
    img_q3="$(kv "${sum}" img_mean_q3)"

    echo ""
    echo "  ┌───────────────────────────────────────────────┐"
    echo "  │ 比较成功:        ${ok:-?}/${total:-?} (mlic 图)"
    echo "  │ |Δ| YCbCr 均值:  ${mean:-?}  (中位 ${median:-?}, P99 ${p99:-?}, 最大 ${maxv:-?})"
    echo "  │ 零差占比:        ${zero:-?}"
    echo "  │ 按图 mean|Δ|:    中位 ${img_med:-?} (Q1 ${img_q1:-?}, Q3 ${img_q3:-?})"
    echo "  └───────────────────────────────────────────────┘"
    echo ""
}

# ==================== 主逻辑 ====================

SELECTED_RAW=""
IQA_METHODS_RAW=""
while getopts "q:d:fh" opt; do
    case $opt in
        q) IQA_METHODS_RAW="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        f) FORCE_COMPRESS=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 校验质量等级数组 (质量不经命令行传, 填在脚本顶部 QUALITIES 数组)
for q in "${QUALITIES[@]}"; do
    if ! [[ "${q}" =~ ^[1-6]$ ]]; then
        echo "错误: 质量等级必须是 1-6 的整数: ${q}"
        exit 1
    fi
done

# 解析 -q: iqa 方法 (必须), 逗号分隔可多个; 质量等级取配置区 QUALITIES 数组
IQA_METHODS=()
if [ -z "${IQA_METHODS_RAW:-}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q): psnr|ssim|alex|vgg|squeeze"
    exit 1
fi
IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHODS_RAW}"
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

mkdir -p "${EXP_DIR}"

# GPU 自动选卡: 本机为多用户共享, 各卡占用与可见卡数随时变化, 写死卡号不可靠
# —— 未显式指定 CUDA_VISIBLE_DEVICES 时自动选择当前空闲显存最多的卡
# (压缩/统计/bench 三阶段共用)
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
            # MLIC++ 1080p 推理峰值约 2 GiB, 留一倍余量
            if [ "${_gpu_free}" -lt 4096 ]; then
                echo "警告: 自动选择的 GPU ${_gpu_idx} 仅 ${_gpu_free} MiB 空闲, 可能 OOM" >&2
            fi
        fi
    else
        echo "警告: 未找到 nvidia-smi, 无法自动选择 GPU" >&2
    fi
fi

echo "质量等级: ${QUALITIES[*]} (mlic 质量等级 1-6, 脚本顶部 QUALITIES 数组)"
echo "iqa 方法: ${IQA_METHODS[*]} (bench 内置, restore+IQA 合并)"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "统计脚本: ${ANALYZER}"
echo "Python:   ${AI_PYTHON} (iqa lpips: ${IQA_PYTHON})"
echo "GPU:      CUDA_VISIBLE_DEVICES=${CUDA_VISIBLE_DEVICES:-<未设置>}${GPU_FREE_HINT:+ (${GPU_FREE_HINT})}"

# ---- [1/3] 编译: 质量等级为运行时参数, 整个实验只编译一次 ----
echo ""
echo "[1/3] 编译 (recompress + bench_restore_recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_recompress
if [ ! -x "${RC_BIN}" ] || [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: 编译产物缺失 (${RC_BIN} / ${BENCH_BIN})"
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
        # 每轮运行前清空重建); results 统计结果之上套方法目录 mlic/
        # (与其他方法结果并列, 互不覆盖), 内部按质量等级分一级;
        # 无 restore/ 目录 —— 合并 bench 不落盘恢复图
        COMPRESS_OUT="${DS_DIR}/compress"
        COMPRESS_RESULTS="${DS_DIR}/mlic/compress_results/q${qual}"
        RESTORE_RESULTS="${DS_DIR}/mlic/restore_results"
        IQA_RESULTS="${DS_DIR}/mlic/iqa_results"
        RESULTS="${DS_DIR}/mlic/abs_delta_results/q${qual}"
        mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" \
                 "${RESTORE_RESULTS}" "${IQA_RESULTS}" "${RESULTS}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # ---- [2/3] 压缩 (默认复用: MLIC++ 压缩很贵, 已有 .mlic 且头部
        # model_q 与本轮质量一致时不重跑; 质量不一致清空重压, 避免统计/
        # 恢复与压缩质量错配) ----
        n_mlic="$(count_mlic "${COMPRESS_OUT}")"
        if [ "${FORCE_COMPRESS}" -ne 1 ] && [ "${n_mlic}" -gt 0 ] \
                && compress_quality_match "${COMPRESS_OUT}" "${qual}"; then
            echo "[compress] ${ds} (质量: ${qual}) 复用已有 ${n_mlic} 个 .mlic (强制重跑用 -f)"
        else
            if [ "${FORCE_COMPRESS}" -eq 1 ]; then note=" [强制重跑]"
            elif [ "${n_mlic}" -gt 0 ]; then note=" [质量不一致, 覆盖上一轮产物]"
            else note=""; fi
            echo "[compress] ${ds} (质量: ${qual})${note}"
            rm -rf "${COMPRESS_OUT}"
            mkdir -p "${COMPRESS_OUT}"
            stats_marker="$(mktemp)"
            if ! "${RC_BIN}" -m mlic -q "${qual}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
                    > "${COMPRESS_OUT}/run.log" 2>&1; then
                echo "压缩失败! 日志尾部 (${COMPRESS_OUT}/run.log):" >&2
                tail -20 "${COMPRESS_OUT}/run.log" >&2
                rm -f "${stats_marker}"
                exit 1
            fi
            copy_newest_stats '*+mlic.txt' "${COMPRESS_RESULTS}" "${stats_marker}" \
                "${DS_PATH}" "${qual}"
            rm -f "${stats_marker}"
            n_mlic="$(count_mlic "${COMPRESS_OUT}")"
            echo "  压缩完成: ${n_mlic} 个 .mlic (统计: ${COMPRESS_RESULTS})"
        fi

        # ---- [3/3a] 差量分布统计: 逐 .mlic 解压出 JPEG 重编码前的 RGB 像素,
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

        # ---- [3/3b] bench restore+IQA 合并: 免编码 raw 模式 (解出 RGB 不
        # 再 JPEG 编码、不落盘), 恢复时延 = 读 .mlic + 解码 (模型加载不进
        # 样本); IQA 直接在还原像素上逐图计算 (原图按魔数识别 PNG/JPEG),
        # 回退透传图 (= 原图) 按无损满分计入 (passthrough 标记, 不计时延样本) ----
        echo "[restore+iqa] ${ds} (质量: ${qual}, 指标: ${IQA_JOINED})"
        IQA_PREFIX="${IQA_RESULTS}/q${qual}"
        "${BENCH_BIN}" -m mlic_restore -q "${qual}" \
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
echo "  (compress/ mlic/{compress_results,abs_delta_results,restore_results,iqa_results})"
echo "============================================================"
