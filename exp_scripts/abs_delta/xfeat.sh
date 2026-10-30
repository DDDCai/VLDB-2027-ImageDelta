#!/bin/bash
#
# abs_delta 实验: 局部特征基线 (XFeat/SIFT + 向量索引) 的恢复像素绝对差量分布
#   逐量化系数 (build) x 逐数据集 (compress -> bench_abs_delta)
#
# 与 abs_delta/compass.sh 的关系:
#   - 流程完全对齐 (同 build/compress/bench_abs_delta/输出布局), 只是把检测器
#     换成 METHOD=11 (localfeat): decode 解三平面 -> feature pipe 调 worker
#     在线提特征 -> search pipe 调 worker 检索 + 位移投票 -> 差量/压缩/恢复
#     仍然复用 compass 的全链路, 产物格式与 compass 相同;
#   - 因此本脚本产出的 reduction / |Δ| / iqa / 恢复时延与 compass 的
#     同名指标可以直接并排比较 (差异只来自检测器);
#   - 额外产出 localfeat_stats.txt: worker 侧提取/检索耗时与索引规模,
#     用于报告"检测成本"这一列 (compass 的检测成本内联在 feature pipe)。
#
# 检测器配置 (运行时参数, 换提取器/索引不需要重编):
#   -e <提取器列表>  逗号分隔, 可选 xfeat|sift (默认见配置区 LF_EXTRACTORS)
#   -i <索引列表>    逗号分隔, 可选 exact|hnsw (默认见配置区 LF_INDEXES;
#                    exact 是"无近似损失"的参照, 全量必须用 hnsw)
#   -v <票数>        接受匹配的最小票数 (默认 4)
#   -g <设备>        特征提取设备 auto|cpu|cuda|cuda:N (默认 auto; 仅影响耗时,
#                    不改变结果口径 —— 不同设备的浮点差异可能让个别匹配翻转)
#   -D <0|1>         D4 (旋转/翻转) 枚举开关 (默认 1)。开启后检索先试恒等朝向,
#                    失败再枚举其余 7 个朝向 (先 3 个纯旋转, 再 4 个带水平翻转),
#                    命中即停。XFeat 每个朝向要重跑一次前向 (成本计入检索耗时),
#                    SIFT 描述子旋转不变, 枚举几乎免费。
#   -T <px>          平移一致性容差覆盖 (默认按提取器取表: xfeat=10, sift=4)
#   两个列表逐个执行 (提取器外层 x 索引内层), 每个组合单独出结果:
#   <数据集>/localfeat/<提取器>/<索引>/...
#   其余参数见配置区 LF_* 变量。
#
# 线程数 (CPU 机器必读):
#   worker 的 XFeat 前向是 compute-bound, torch 默认按核数开线程池 (64 核机器上
#   torch=32、cv2=64), 实测并发 18x 而墙钟早已饱和 —— 结果是 compress 阶段把
#   整台机器占满。脚本默认把线程池压到 LF_THREADS=12: 实测 compress 平均 CPU
#   8/10/12/16 线程分别为 431%/521%/584%/755% (不限 1483%), 而墙钟从 8 线程起
#   就不再下降, 12 与 compass 的 compress (528%) 同一量级并留出余量。
#   该限制只改墙钟与 CPU 占用, 实测同批 30 张的 base/非base 判定与产物一致:
#     LF_THREADS=8  exp_scripts/abs_delta/xfeat.sh ...   # 更省 CPU (与 compass 齐平)
#     LF_THREADS=0  exp_scripts/abs_delta/xfeat.sh ...   # 回到不限线程的旧口径
#
# 数据集 (默认三个 tiny_dataset; 全量用 -d mix,seed-data-edit,imagepulsev2):
#   tiny-mix              ${HOME}/data/tiny_datasets/mix            (1000 张)
#   tiny-seed-data-edit   ${HOME}/data/tiny_datasets/seed-data-edit (1015 张)
#   tiny-imagepulsev2     ${HOME}/data/tiny_datasets/imagepulsev2   (1000 张)
#   mix                   ${HOME}/data/syn_oi/mix                   (285133 张)
#   seed-data-edit        ${HOME}/data/seed-data-edit               (204408 张)
#   imagepulsev2          ${HOME}/data/imagepulsev2                 (226118 张)
#   与 compass.sh 的注册表同名同路径, 两种检测器的结果可直接并排。
#
# 规模提醒 (实测单图成本外推):
#   - 全量必须配 -i hnsw: exact 单次查询约 8 s (9.1M 向量), 全量不可行;
#   - XFeat 约 30 ms/图 (V100) 或 200 ms/图 (CPU); SIFT 为 CPU 实现, 约 190 ms/图;
#   - D4 开启时, 未发生几何变换的图 (约一半) 只走恒等朝向, 不额外付费;
#     需要枚举的图平均多跑 3~4 个朝向, XFeat 每个朝向约一次前向
#     (再加一次原文件解码), 平摊下来约 +1.5~2x 检测成本; SIFT 的旋转朝向
#     零成本, 但镜像朝向要重算描述子 (~135 ms/图, 约 22% 的图会走到),
#     平摊约 +1x 检测成本;
#   - 端到端单数据集: XFeat+hnsw+GPU 约 4~6 h (D4 开启约 8~10 h);
#     SIFT 单数据集提取本身约 15 h。
#   脚本在选中全量数据集时会把上述提醒打印出来 (不阻塞执行)。
#
# 用法:
#   exp_scripts/abs_delta/xfeat.sh [-q <iqa方法>[,<iqa方法>]] \
#                                  [-d <数据集名>[,<数据集名>...]] \
#                                  [-e <提取器列表>] [-i <索引列表>] [-v <票数>] \
#                                  [-m auto|dct|pixel] [-Q <量化系数>] \
#                                  [-g auto|cpu|cuda[:N]] [-D 0|1] [-T <容差px>]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/compress/                            压缩输出 (cmp 文件, 每轮运行前清空重建)
#   <数据集>/localfeat/<提取器>/<索引>/           每个检测器组合一套结果 (互不覆盖)
#     compress_results/q<量化>/                 压缩实验日志 (经 EXP_STATS_DIR 重定向)
#                                               + localfeat_stats.txt (worker 侧检测耗时)
#     restore_results/q<量化>/
#       summary.txt / bench_samples.csv         恢复时延 (三段: 含 base / 不含 base / 仅 base)
#     abs_delta_results/q<量化>/
#       summary.txt / per_image.csv / hist.csv  |Δ| 分布统计
#     iqa_results/q<量化>/<方法>/summary.txt    (仅 -q)
#   默认单组合时的实际路径形如 <数据集>/localfeat/xfeat/exact/...

set -euo pipefail

trap 'rc=$?; echo ""; echo "[错误] xfeat.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/localfeat/compress_results 下的 compress.log 与 /tmp/localfeat_worker.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

QUANT_DIVS=(10)                       # 依次测试的量化系数 (编译期宏, 每轮全量重编)
COMPRESS_MODE="auto"                 # 压缩策略 auto|dct|pixel

# 局部特征检测器 (运行时参数, 透传给二进制)
# 两个数组逐个执行: 外层提取器 x 内层索引, 每个组合单独出结果目录。
# 换提取器/索引都不需要重编 (维度由 worker 回传, C 侧不感知)。
LF_EXTRACTORS=(xfeat sift)                # 依次测试的提取器: xfeat sift
LF_INDEXES=(hnsw)                   # 依次测试的向量索引: exact hnsw
LF_TOPK=32                           # 每图关键点数 (与 compass 的 NUM_FEATURES 对齐)
LF_K=10                              # 每描述子近邻数
LF_VERIFY_TOP=10                     # 进入几何投票的候选图数
LF_RATIO=0.95                        # ratio test 阈值
LF_MIN_VOTES=4                       # 接受匹配的最小票数
LF_D4=1                              # D4 (旋转/翻转) 枚举: 1=开 (恒等朝向失败才枚举,
                                     # 命中即停), 0=旧口径 (只认平移, 旋转集必失)
LF_TOL_OVERRIDE=""                   # -T: 统一容差覆盖 (空 = 按提取器取下面的表)
LF_TOL_DEFAULT=4                     # 未登记的提取器用这个
declare -A LF_TOL_BY_EXTRACTOR=(     # 平移一致性容差 (px)
    # XFeat 关键点在 1/8 分辨率热图上取 argmax, 坐标有 ±3~4px 抖动; 裁剪变体的
    # 内容只是平移, 但容差 4px 会把票全筛掉 (实测 tol=4 只有 3/40 能过,
    # tol=8 有 19/40)。对齐精度由 C 侧 SAD 精化兜底, 容差只做接受门限。
    [xfeat]=10
    # SIFT 关键点亚像素精度, 4px 足够; 放宽反而引入误匹配
    [sift]=4
)
LF_DEVICE="auto"                     # 特征提取设备: auto|cpu|cuda|cuda:0 (SIFT 忽略)
                                     # auto = 有 GPU 用 GPU; cpu 用于无卡机器/复现 CPU 成本
# worker 线程上限 (torch / cv2)。CPU 满载的主因是 XFeat 前向: torch 默认按核数
# 开线程池 (64 核机器上 torch=32、cv2=64), 实测并发 18x 而墙钟收益早已饱和,
# 结果 compress 阶段独占机器、影响同机其它实验。
# 走环境变量传给 worker (C 侧 fork/exec 继承 environ), 0 或空 = 不限制 (旧口径)。
# 取值依据 (30 张实测, compress 阶段平均 CPU): 8 线程 431% / 10 线程 521% /
# 12 线程 584% / 16 线程 755% / 不限 1483%; 墙钟在 8 线程之后就不再下降,
# 即线程数只买 CPU 占用不买速度。12 线程 = 比 compass 的 compress (528%)
# 略高、留出余量的一档。可用同名环境变量覆盖: LF_THREADS=8 xfeat.sh ...
LF_THREADS="${LF_THREADS:-12}"

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim

# 固定编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=11          localfeat (局部特征基线), 触发 build.sh 自动 clean
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (与 compass.sh 保持一致)
#   NUM_FEATURES=32    编译期特征槽数 (localfeat 不用于匹配, 仅保持与 compass
#                      同一份编译契约, 便于产物/索引口径对齐)
BUILD_FIXED_ARGS=(METHOD=11 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2 tiny-imagepulsev2 tiny-mix tiny-seed-data-edit)
# 默认仍取 tiny 三个: 基线实验先在小规模上定口径, 全量由 -d 显式指定
# (与 compass.sh 默认全量不同, 避免误触发几十小时的运行)。
DEFAULT_DATASETS=(tiny-mix tiny-seed-data-edit tiny-imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/syn_oi/mix"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [tiny-imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
    [tiny-mix]="${HOME}/data/tiny_datasets/mix"
    [tiny-seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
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
    echo "          [-e <提取器列表>] [-i <索引列表>] [-v <票数>] [-m auto|dct|pixel]"
    echo "          [-g auto|cpu|cuda[:N]]"
    echo "          [-Q <量化系数>]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 逗号分隔), none = 不跑 iqa"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}), all = 全部:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -e <列表>     提取器, 逗号分隔 (默认 ${LF_EXTRACTORS[*]}): xfeat|sift; 换 SIFT 不需要重编"
    echo "  -i <列表>     向量索引, 逗号分隔 (默认 ${LF_INDEXES[*]}): exact|hnsw"
    echo "                两个列表逐一组合执行, 结果分目录 <数据集>/localfeat/<提取器>/<索引>/"
    echo "  -v <票数>     接受匹配的最小票数 (默认 ${LF_MIN_VOTES})"
    echo "  -m <策略>     压缩策略 auto|dct|pixel (默认 ${COMPRESS_MODE})"
    echo "  -Q <系数>     DELTA_QUANT_DIV (默认 ${QUANT_DIVS[*]}, 逗号分隔可多个)"
    echo "  -g <设备>     特征提取设备 auto|cpu|cuda|cuda:N (默认 ${LF_DEVICE})"
    echo "  -D <0|1>      D4 (旋转/翻转) 枚举开关 (默认 ${LF_D4}; 恒等朝向失败才枚举)"
    echo "  -T <px>       平移一致性容差覆盖 (默认按提取器: xfeat=${LF_TOL_BY_EXTRACTOR[xfeat]}, sift=${LF_TOL_BY_EXTRACTOR[sift]})"
    echo "  -h            显示帮助"
    echo "说明: 检测器 = 局部特征 (XFeat/SIFT) + 向量检索 + 位移中位数投票 + D4 枚举;"
    echo "      D4 开启时旋转变体也参与匹配 (XFeat 每朝向重跑一次前向, 成本计入检索),"
    echo "      差量/压缩/恢复复用 compass 全链路, 指标可与 compass 并排比较。"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录)"
    echo "  LF_PYTHON     worker 解释器 (默认: <项目根>/localfeat/.venv/bin/python)"
    echo "  LF_THREADS    worker 的 torch/cv2 线程上限 (默认 ${LF_THREADS}; 0 = 不限);"
    echo "                只改墙钟与 CPU 占用, 实测匹配结果不变"
    exit 0
}

# 预检: worker 运行环境必须齐备, 否则 compress 会退化成"全部当 base"的假结果
preflight_localfeat() {
    local py="${LF_PYTHON:-${PROJECT_ROOT}/localfeat/.venv/bin/python}"
    local worker="${PROJECT_ROOT}/localfeat/worker.py"
    local weights="${PROJECT_ROOT}/localfeat/third_party/accelerated_features/weights/xfeat.pt"

    [ -x "${py}" ] || { echo "错误: worker 解释器不可执行: ${py}" >&2; echo "      先按 README 建 localfeat/.venv, 或设 LF_PYTHON=<python>" >&2; exit 1; }
    [ -f "${worker}" ] || { echo "错误: worker 脚本缺失: ${worker}" >&2; exit 1; }
    if ! "${py}" -c "import numpy, cv2" 2>/dev/null; then
        echo "错误: ${py} 缺少依赖 (numpy/cv2)" >&2; exit 1
    fi
    for ex in "${LF_EXTRACTORS[@]}"; do
        if [ "${ex}" = "xfeat" ]; then
            [ -f "${weights}" ] || { echo "错误: XFeat 权重缺失: ${weights}" >&2; exit 1; }
            if ! "${py}" -c "import torch" 2>/dev/null; then
                echo "错误: 提取器 xfeat 需要 torch: ${py}" >&2; exit 1
            fi
        fi
    done
    for ix in "${LF_INDEXES[@]}"; do
        if [ "${ix}" = "hnsw" ] && ! "${py}" -c "import faiss" 2>/dev/null; then
            echo "错误: --lf-index hnsw 需要 faiss: ${py} -m pip install faiss-cpu" >&2; exit 1
        fi
    done
    echo "[preflight] worker 环境就绪: ${py} (提取器: ${LF_EXTRACTORS[*]}; 索引: ${LF_INDEXES[*]})"
}

# 数据集图片真值 (iqa 含 base 口径的分母; 只数 jpg/jpeg, 与管道扫描口径一致)
# 必须带 -L: ${HOME}/data 下的数据集根目录是符号链接 (如 mix -> /mnt/data2/...),
# find 默认不跟随起始点上的符号链接, 会一律数出 0 (进而让 -t 传 0、规模提醒失效)。
count_dataset_images() {
    find -L "$1" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) 2>/dev/null | wc -l
}

# 规模提醒: 选中全量数据集时把已知的不可行组合明确喊出来 (不阻塞执行,
# 便于在 tmux 里先看到再决定是否 Ctrl-C)
warn_scale() {
    local big=0 ds
    for ds in "${SELECTED_DATASETS[@]}"; do
        [ "${DATASET_TOTAL_IMGS[$ds]:-0}" -gt 50000 ] && big=1
    done
    [ "${big}" -eq 1 ] || return 0

    echo ""
    echo "============================================================"
    echo "  [规模提醒] 本次包含全量数据集, 按实测单图成本预估:"
    local ix ex
    for ix in "${LF_INDEXES[@]}"; do
        if [ "${ix}" = "exact" ]; then
            echo "    ! exact 索引: 9.1M 向量时单次查询约 8 s (全量不可行) -> 请改用 -i hnsw"
        fi
    done
    for ex in "${LF_EXTRACTORS[@]}"; do
        if [ "${ex}" = "sift" ]; then
            echo "    ! SIFT 为 CPU 实现 (~190 ms/图): 单数据集提取约 15 h"
        fi
    done
    if [ "${LF_D4}" = "1" ]; then
        echo "    ! D4 已开启: XFeat 每个未命中朝向都要重跑前向, 全量约 +1.5~2x 提取成本"
    fi
    echo "    · XFeat (GPU ~30 ms/图) + hnsw: 单数据集约 4~6 h (D4 约 8~10 h), 三个约 15 h"
    echo "    · 全量会触发 item_table LRU 逐出与 reload, 吞吐低于 tiny"
    echo "============================================================"
    echo ""
}

# 该提取器的平移一致性容差 (px): -T 覆盖 > 分提取器表 > 默认
lf_tol_of() {
    if [ -n "${LF_TOL_OVERRIDE}" ]; then
        printf '%s\n' "${LF_TOL_OVERRIDE}"
        return
    fi
    printf '%s\n' "${LF_TOL_BY_EXTRACTOR[$1]:-${LF_TOL_DEFAULT}}"
}

# ==================== 主逻辑 ====================

while getopts "q:d:e:i:v:m:Q:g:T:D:h" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        e) LF_EXTRACTORS=() ; IFS=',' read -r -a LF_EXTRACTORS <<< "$OPTARG" ;;
        i) LF_INDEXES=() ; IFS=',' read -r -a LF_INDEXES <<< "$OPTARG" ;;
        v) LF_MIN_VOTES="$OPTARG" ;;
        m) COMPRESS_MODE="$OPTARG" ;;
        Q) QUANT_DIVS=() ; IFS=',' read -r -a QUANT_DIVS <<< "$OPTARG" ;;
        g) LF_DEVICE="$OPTARG" ;;
        T) LF_TOL_OVERRIDE="$OPTARG" ;;
        D) LF_D4="$OPTARG" ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 校验检测器参数 (两个列表逐项校验, 空列表直接报错)
[ ${#LF_EXTRACTORS[@]} -gt 0 ] || { echo "错误: 提取器列表为空 (-e)"; exit 1; }
[ ${#LF_INDEXES[@]} -gt 0 ]    || { echo "错误: 索引列表为空 (-i)"; exit 1; }
for ex in "${LF_EXTRACTORS[@]}"; do
    case "${ex}" in xfeat|sift) ;; *) echo "错误: 未知提取器 '${ex}' (可选: xfeat|sift)"; exit 1 ;; esac
done
for ix in "${LF_INDEXES[@]}"; do
    case "${ix}" in exact|hnsw) ;; *) echo "错误: 未知索引 '${ix}' (可选: exact|hnsw)"; exit 1 ;; esac
done
case "${COMPRESS_MODE}" in auto|dct|pixel) ;; *) echo "错误: 未知压缩策略 '${COMPRESS_MODE}' (可选: auto|dct|pixel)"; exit 1 ;; esac
case "${LF_DEVICE}" in auto|cpu|cuda|cuda:[0-9]*) ;; *) echo "错误: 未知设备 '${LF_DEVICE}' (可选: auto|cpu|cuda|cuda:N)"; exit 1 ;; esac
case "${LF_D4}" in 0|1) ;; *) echo "错误: -D 只接受 0|1 (D4 枚举开关)"; exit 1 ;; esac

# 解析 -q: 逗号分隔展开为数组; none = 显式关闭
if [ "${IQA_METHOD}" = "none" ]; then
    IQA_METHODS=()
elif [ -n "${IQA_METHOD}" ]; then
    IFS=',' read -r -a IQA_METHODS <<< "${IQA_METHOD}"
    for im in "${IQA_METHODS[@]}"; do
        case "${im}" in
            psnr|ssim) ;;
            none) echo "错误: -q none 不能与其他 iqa 方法混用"; exit 1 ;;
            *) echo "错误: 不支持的 iqa 方法 '${im}' (仅 psnr|ssim; none = 不跑)"; exit 1 ;;
        esac
    done
fi
IQA_CSV="$(IFS=','; echo "${IQA_METHODS[*]}")"

# 解析 -d
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
elif [ "${SELECTED_RAW:-}" = "all" ]; then
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
else
    SELECTED_DATASETS=("${DEFAULT_DATASETS[@]}")
fi

declare -A DATASET_PATH_ABS=()
declare -A DATASET_TOTAL_IMGS=()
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
    DATASET_TOTAL_IMGS[$ds]="$(count_dataset_images "${ds_path}")"
done

mkdir -p "${EXP_DIR}"

warn_scale

echo "提取器:   ${LF_EXTRACTORS[*]} (topk=${LF_TOPK}, k=${LF_K}, min_votes=${LF_MIN_VOTES})"
echo "向量索引: ${LF_INDEXES[*]}"
echo "D4 枚举:  ${LF_D4} (1=旋转/翻转 8 朝向, 恒等失败才枚举; 0=只认平移)"
for ex in "${LF_EXTRACTORS[@]}"; do
    echo "容差:     ${ex} -> tol=$(lf_tol_of "${ex}") px"
done
echo "提取设备: ${LF_DEVICE}"
echo "线程上限: $( [ "${LF_THREADS}" != "0" ] && echo "${LF_THREADS} (worker 的 torch/cv2 线程池)" || echo '不限' )"
echo "量化系数: ${QUANT_DIVS[*]}"
echo "压缩策略: ${COMPRESS_MODE}"
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (bench 内联像素级直评)" || echo 'none' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
echo "组合数:   $(( ${#LF_EXTRACTORS[@]} * ${#LF_INDEXES[@]} )) (提取器 x 索引)"

# 线程上限透传给 worker: C 侧用 fork + execl 启动, 子进程继承 environ。
# 同时覆盖 BLAS 侧变量, 让 numpy 不做隐式多线程 —— 成本口径才只由 LF_THREADS 决定。
if [ -n "${LF_THREADS}" ] && [ "${LF_THREADS}" != "0" ]; then
    export LF_THREADS
    export OMP_NUM_THREADS="${LF_THREADS}"
    export MKL_NUM_THREADS="${LF_THREADS}"
    export OPENBLAS_NUM_THREADS="${LF_THREADS}"
    export NUMEXPR_NUM_THREADS="${LF_THREADS}"
fi

preflight_localfeat

# ---- 外层: 量化系数循环 ----
for qdiv in "${QUANT_DIVS[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  量化系数: DELTA_QUANT_DIV=${qdiv}"
    echo "############################################################"

    # [1/3] 编译: METHOD= 触发 build.sh 自动 clean (宏变化必须全量重编)
    echo "[1/3] 编译 (METHOD=11 localfeat, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${qdiv})..."
    "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
    # 补编 bench_abs_delta: 必须显式带 METHOD=11 (config.mk 默认是 10) 并用 -n
    # 关闭自动 clean —— 否则会用 METHOD=10 重编全部对象, 把刚编好的
    # localfeat 二进制冲掉, 后续 compress 实际跑的是 compass。
    "${EXP_SCRIPTS}/build.sh" -n -t bench_abs_delta METHOD=11 \
        CHAIN_MAX_DEPTH=8 NUM_FEATURES=32 DELTA_QUANT_DIV="${qdiv}"
    if [ ! -x "${PROJECT_ROOT}/bin/bench_abs_delta" ]; then
        echo "错误: bench_abs_delta 编译产物缺失: ${PROJECT_ROOT}/bin/bench_abs_delta"
        exit 1
    fi

    # ---- 检测器组合循环: 提取器 (外) x 索引 (内), 均为运行时参数, 无需重编 ----
    for lf_ex in "${LF_EXTRACTORS[@]}"; do
        for lf_ix in "${LF_INDEXES[@]}"; do
            lf_tol="$(lf_tol_of "${lf_ex}")"
            LF_ARGS=(--lf-extractor "${lf_ex}" --lf-index "${lf_ix}"
                     --lf-topk "${LF_TOPK}" --lf-k "${LF_K}" --lf-verify-top "${LF_VERIFY_TOP}"
                     --lf-ratio "${LF_RATIO}" --lf-min-votes "${LF_MIN_VOTES}" --lf-tol "${lf_tol}"
                     --lf-d4 "${LF_D4}" --lf-device "${LF_DEVICE}")

            echo ""
            echo "============================================================"
            echo "  检测器: ${lf_ex} + ${lf_ix} (tol=${lf_tol}px, d4=${LF_D4})"
            echo "============================================================"

            # ---- 数据集循环 ----
            for ds in "${SELECTED_DATASETS[@]}"; do
                DS_PATH="${DATASET_PATH_ABS[$ds]}"
                DS_DIR="${EXP_DIR}/${ds}"
                METHOD_DIR="${DS_DIR}/localfeat/${lf_ex}/${lf_ix}"

                COMPRESS_OUT="${DS_DIR}/compress"
                COMPRESS_RESULTS="${METHOD_DIR}/compress_results/q${qdiv}"
                RESULTS="${METHOD_DIR}/abs_delta_results/q${qdiv}"
                RESTORE_RESULTS="${METHOD_DIR}/restore_results/q${qdiv}"
                IQA_RESULTS="${METHOD_DIR}/iqa_results/q${qdiv}"
                rm -rf "${COMPRESS_OUT}"
                mkdir -p "${COMPRESS_OUT}" "${COMPRESS_RESULTS}" "${RESULTS}" "${RESTORE_RESULTS}"
                if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                    for im in "${IQA_METHODS[@]}"; do mkdir -p "${IQA_RESULTS}/${im}"; done
                fi

                echo ""
                echo "------------------------------------------------------------"
                echo "  数据集: ${ds} (${DS_PATH}, ${DATASET_TOTAL_IMGS[$ds]} 张)"
                echo "  检测器: ${lf_ex} + ${lf_ix}"
                echo "------------------------------------------------------------"

                # [2/3] 压缩: 检测器参数经 `--` 透传给二进制
                echo "[compress] ${ds} (${lf_ex}/${lf_ix}, device=${LF_DEVICE}, 模式: ${COMPRESS_MODE}, 量化: ${qdiv})"
                EXP_STATS_DIR="${COMPRESS_RESULTS}" \
                    "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" \
                    -m "${COMPRESS_MODE}" -- "${LF_ARGS[@]}"

                # worker 侧检测开销单独留档 (提取/检索耗时、索引规模、RSS)
                if grep -q "局部特征检测开销" "${COMPRESS_OUT}/compress.log" 2>/dev/null; then
                    sed -n '/--- 局部特征检测开销/,/worker RSS/p' \
                        "${COMPRESS_OUT}/compress.log" > "${COMPRESS_RESULTS}/localfeat_stats.txt"
                    echo "  结果: ${COMPRESS_RESULTS}/localfeat_stats.txt (检测开销)"
                fi

                # [3/3] 恢复 + |Δ| 统计 + 时延 + iqa (bench_abs_delta, 与 compass.sh 同款)
                echo "[restore/abs_delta] ${ds} (量化: ${qdiv})"
                bench_or=(-r "${RESTORE_RESULTS}/summary.txt" \
                          -C "${RESTORE_RESULTS}/bench_samples.csv")
                if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                    bench_or+=(-q "${IQA_CSV}" -Q "${IQA_RESULTS}/%s/summary.txt")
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
                echo "  结果: ${RESTORE_RESULTS}/summary.txt, bench_samples.csv (恢复时延)"
                if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                    for im in "${IQA_METHODS[@]}"; do
                        echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im})"
                    done
                fi
            done
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/localfeat/<提取器>/<索引>/"
echo "  (compress_results, abs_delta_results, restore_results;"
echo "   指定 -q 时另有 iqa_results)"
echo "  与 compass 对比: 同名指标直接并排 (差异只来自检测器)"
echo "  本次组合: $(for ex in "${LF_EXTRACTORS[@]}"; do for ix in "${LF_INDEXES[@]}"; do printf '%s+%s ' "$ex" "$ix"; done; done)"
echo "============================================================"
