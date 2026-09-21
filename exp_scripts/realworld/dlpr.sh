#!/bin/bash
#
# dlpr 真实数据集综合表现实验流水线:
#   逐质量等级 (编译一次, 运行时 -q) x 逐真实数据集
#   (compress -> restore (bench 时延统计) -> iqa)
#
# 与 mlic.sh 的区别:
#   - 方法为 DLPR (Deep Lossy Plus Residual Coding, TPAMI'24, 学习型
#     无损/近无损重压缩, 独立子项目 recompress/), 变量维度为 -q, 直接
#     对应 DLPR 本身的近无损参数 tau:
#       q = 0     -> DLPR_ll  (纯无损, tau=0, 逐像素精确还原)
#       q = 1..5  -> DLPR_nll (近无损, tau = q, 误差界 |err|<=tau)
#     运行时 -q 传入, 无需重编, 整个实验只编译一次
#   - DLPR 无损时 IQA 应接近上限 (恢复 JPEG 与原图仅差 JPEG 重编码
#     往返噪声); 压缩码流大于原图属正常 (无损 vs 原有损 JPEG)
#   - recompress 不支持 EXP_STATS_DIR 重定向, 压缩统计固定写
#     <项目根>/exp_results/<时间>+dlpr.txt, 压缩完成后拷贝最新一份
#   - bench 恢复 (bench_restore_recompress) 的 -q 必须与压缩时一致
#     (0=自动检测会把模型加载计入首个样本, 污染统计, 不采用)
#
# 用法:
#   exp_scripts/realworld/dlpr.sh -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部, 均为 data/make_tiny_dataset.py 构建的
# 小数据集):
#   seed-data-edit  ${HOME}/data/tiny_datasets/seed-data-edit
#   imagepulsev2    ${HOME}/data/tiny_datasets/imagepulsev2
#   mix             ${HOME}/data/tiny_datasets/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                  压缩输出 (.dlpr, 不按质量分级, 每轮运行前清空重建)
#   <数据集>/restore/                   bench 恢复输出 (恢复 jpg, 供 iqa, 不按质量分级, 每轮运行前清空重建)
#   <数据集>/dlpr/compress_results/q<质量>/  压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/dlpr/restore_results/q<质量>.txt  bench 恢复时延箱线图统计 summary (不生成 csv)
#   <数据集>/dlpr/iqa_results/<方法>/q<质量>.txt  iqa 评估输出 (每个指定方法各一份)
#   (results 统计结果之上套一层方法目录 dlpr/, 与 mlic / compass 等其他方法并列)

set -euo pipefail

# 脚本位于 exp_scripts/realworld/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

# 依次测试的质量等级 (运行时 -q): 0=DLPR_ll 无损; 1-5=DLPR_nll 近无损 tau=q
# 注意: DLPR 残差编码逐 COT 步进行, 单图耗时明显高于 MLIC, 全量 6 档
# 耗时很长, 按需增删
QUALITIES=(9)
IQA_METHOD=""                         # iqa 方法原始输入 (用户指定, 逗号分隔可两个)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"
BENCH_BIN="${PROJECT_ROOT}/bin/bench_restore_recompress"
EXP_RESULTS_DIR="${PROJECT_ROOT}/exp_results"

# AI 模型 (DLPR) Python 子进程使用的 GPU: 本机为多用户共享, 各卡占用与可见
# 卡数会随时变化, 写死卡号不可靠 —— 未显式指定 CUDA_VISIBLE_DEVICES 时自动选择
# 当前空闲显存最多的卡; 需要固定卡号时自行设置环境变量覆盖 (如 =0 或 =2,3)
# 注意: 压缩与恢复两阶段必须使用同一 GPU (浮点一致性要求, 与 MLIC 相同)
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

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
    [imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
    [mix]="${HOME}/data/tiny_datasets/mix"
)

# iqa "含 base" 口径用的数据集总图片数 (名称 -> 张数), 传给 iqa.sh 的 -b:
# iqa.sh 按 base 图数 = 总图片数 - 恢复图片数 计入 (base = 未压缩图, 按无损计);
# 未登记的数据集不传 -b, iqa 默认不含 base 统计 (两节箱线图数据相同)。
# 注意: 本脚本用 tiny_datasets (非完整数据集), 张数为对应 tiny 目录的原图数
declare -A DATASET_TOTAL_IMGS=(
    [seed-data-edit]=1015
    [imagepulsev2]=1000
    [mix]=1000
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

usage() {
    echo "用法: $0 -q <iqa方法>[,<iqa方法>] [-d <数据集名>[,<数据集名>...]]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|alex|vgg|squeeze|diff (必须),"
    echo "                逗号分隔可提供两个, 每个方法各跑一次 iqa"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -h            显示帮助"
    echo "说明: 方法固定 DLPR, 对质量等级 q ="
    echo "      ${QUALITIES[*]} (见脚本配置区 QUALITIES 数组) 逐个测试,"
    echo "      q=0 为 DLPR_ll 无损, q=1-5 为 DLPR_nll 近无损 (tau=q);"
    echo "      每轮对每个数据集执行 compress -> restore (bench) -> iqa;"
    echo "      每个数据集的结果输出到 EXP_DIR 下该数据集专门的目录"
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
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q)"
    exit 1
fi

# 解析 -q: 逗号分隔展开为数组 (可 1-2 个, 每个方法各跑一次 iqa)
IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"

# 解析 -d: 逗号分隔展开为数组, "all" 或空 = 全部
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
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

echo "质量等级: ${QUALITIES[*]} (dlpr -q: 0=ll 无损, 1-5=nll tau=q)"
echo "IQA 方法: ${IQA_METHODS[*]}"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "GPU:      CUDA_VISIBLE_DEVICES=${CUDA_VISIBLE_DEVICES:-<未设置>}${GPU_FREE_HINT:+ (${GPU_FREE_HINT})}"

# ---- 编译: recompress 质量等级为运行时参数, 整个实验只编译一次 ----
echo ""
echo "[1/3] 编译 (recompress + bench_restore_recompress)..."
make_quiet -C "${PROJECT_ROOT}/recompress" clean
make_quiet -C "${PROJECT_ROOT}/recompress"
make_quiet -C "${PROJECT_ROOT}" bench_restore_recompress

# ---- 外层: 质量等级循环 (运行时 -q, 再跑所有数据集) ----
for qual in "${QUALITIES[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  质量等级: q=${qual}"
    echo "############################################################"

    # ---- 内层: 数据集循环 (compress -> restore -> iqa, 结果落数据集专门目录) ----
    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        DS_DIR="${EXP_DIR}/${ds}"

        # 各数据集专门目录: 输出 (compress/restore) 落 <数据集>/ 下, 不按质量
        # 分级以省空间, 每轮运行前清空上一轮产物 (恢复图仅供当轮 iqa 消费,
        # iqa 结果已持久化为文本, 旧输出无保留价值); results 统计结果
        # (compress_results/restore_results/iqa_results) 之上套方法目录
        # dlpr/ (与 mlic / compass 等其他方法结果并列, 互不覆盖),
        # 内部按质量等级分一级, 互不覆盖
        COMPRESS_OUT="${DS_DIR}/compress"
        RESTORE_OUT="${DS_DIR}/restore"
        COMPRESS_RESULTS="${DS_DIR}/dlpr/compress_results/q${qual}"
        RESTORE_RESULTS="${DS_DIR}/dlpr/restore_results"
        IQA_RESULTS="${DS_DIR}/dlpr/iqa_results"
        rm -rf "${COMPRESS_OUT}" "${RESTORE_OUT}"
        mkdir -p "${COMPRESS_OUT}" "${RESTORE_OUT}" \
                 "${COMPRESS_RESULTS}" "${RESTORE_RESULTS}" "${IQA_RESULTS}"
        for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # [2/3] 压缩: 输入即数据集本身 (统计写 exp_results/<时间>+dlpr.txt,
        # 压缩后拷贝最新一份到 <数据集>/dlpr/compress_results/q<质量>/)
        echo "[compress] ${ds} (质量: ${qual})"
        stats_marker="$(mktemp)"
        if ! "${RC_BIN}" -m dlpr -q "${qual}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
                > "${COMPRESS_OUT}/run.log" 2>&1; then
            echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/run.log" >&2
            tail -20 "${COMPRESS_OUT}/run.log" >&2
            rm -f "${stats_marker}"
            exit 1
        fi
        copy_newest_stats '*+dlpr.txt' "${COMPRESS_RESULTS}" "${stats_marker}" \
            "${DS_PATH}" "${qual}"
        rm -f "${stats_marker}"

        # [3/3a] 恢复: bench 法统计时延 (-q 与压缩一致, 模型加载不进样本;
        # summary 输出到 <数据集>/dlpr/restore_results/q<质量>.txt)
        echo "[restore/bench] ${ds} (质量: ${qual})"
        "${BENCH_BIN}" -m dlpr_restore -q "${qual}" \
            -d "${COMPRESS_OUT}" \
            -o "${RESTORE_OUT}" \
            -s "${RESTORE_RESULTS}/q${qual}.txt"

        # [3/3b] iqa: 恢复输出 vs 原始数据集, 每个指定方法各跑一次,
        # 结果落 <数据集>/dlpr/iqa_results/<方法>/q<质量>.txt
        # -b 传数据集总图片数, iqa.sh 据此算 base 图数 (总图片数 - 恢复图片数);
        # 未登记总图片数的数据集不传 (iqa 默认不含 base 统计)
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
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/dlpr/"
echo "  (compress/ restore/ dlpr/{compress_results,restore_results,iqa_results})"
echo "============================================================"
