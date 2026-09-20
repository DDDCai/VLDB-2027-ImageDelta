#!/bin/bash
#
# abs_level 实验: MLIC 压缩在 "恢复像素绝对误差 < Q" 约束下能达到的压缩率 (YCbCr 口径)
#
# 实验内容 (bench 程序: bin/bench_mlic_absq, 源码 bench/bench_mlic_absq.c):
#   逐原图 jpg 执行:
#     (1) 按压缩端同一路径解码出原图 RGB 像素 (pipe_decode 两阶段,
#         与 mlic 方法的模型输入同源);
#     (2) MLIC 压缩 (method_mlic_process, 与 recompress CLI 产物逐字节一致);
#     (3) 解压出 "重编码前" 的内存还原 RGB 像素 (method_mlic_restore_process,
#         与恢复端同源; 恢复端之后还会做一次 JPEG 编码造成二次损失,
#         所以判定必须在重编码之前做, 与 abs_delta 实验口径一致);
#     (4) 两侧 RGB 都按 JPEG 编码器的 RGB→YCbCr 转换 (libjpeg-turbo
#         jccolor.c 定点表, 与 jpeg_encode_from_rgb 同源) 转成 YCbCr,
#         再逐平面逐像素比较 |Δ| (色度全分辨率, 不做二次下采样);
#     (5) 判定 (-P 选口径, 默认 all): 该口径下全图最大绝对误差 max|Δ| 严格
#         小于 Q 才接受 (写 .mlic); 否则放弃本次压缩 (不落盘, 保留原 jpg)。
#         只要存在一个像素不满足即放弃。
#
# 目的: 考察 "要求压缩实现规定的绝对误差上界" 时可达的压缩率 ——
#   混合流压缩率 rate(Q) = (被接受图的 .mlic 大小和 + 被放弃图的原 jpg
#   大小和) / 全部原 jpg 大小和; 对比 mlic_only_rate (不做判定、全部硬压缩)
#   可以看出质量保证的代价, 对比 accept_only_rate 可看出被接受子集自身压得如何。
#
# 效率设计 (关键): 每图的四平面 max|Δ| 与阈值 Q、判定口径都无关 (压缩/解压
#   与 Q 无关), 而 MLIC 压缩+解压是全部开销所在。因此每个 (数据集, 模型质量)
#   只跑一次 bench, 把逐图 Y/Cb/Cr/all 四个 max|Δ| 与 .mlic 大小落成
#   per_image.csv; 之后任意 Q、任意 -P 口径的接受率/压缩率/子集全部由该 CSV
#   离线推导 (零 GPU 开销)。改 -Q 列表重跑本脚本会复用已有 per_image.csv,
#   只重算表格 (-f 可强制重测)。
#
# 用法:
#   exp_scripts/abs_level/mlic.sh [-Q <阈值>[,<阈值>...]] [-q <质量>[,<质量>...]]
#       [-d <数据集名>[,<数据集名>...]] [-P <y|cb|cr|all>]
#       [-n <每数据集条数上限>] [-f]
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部; 均为 tiny 数据集):
#   mix             ${HOME}/data/tiny_datasets/mix
#   seed-data-edit  ${HOME}/data/tiny_datasets/seed-data-edit
#   imagepulsev2    ${HOME}/data/tiny_datasets/imagepulsev2
# 默认 (不传 -d): all; 也可直接给存在的目录路径 (数据集名取 basename)
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为数据集专门目录):
#   <数据集>/mlic/q<质量>/
#     per_image.csv         逐图明细 (rel,w,h,orig_bytes,mlic_bytes,
#                           max_abs_y,max_abs_cb,max_abs_cr,max_abs_all);
#                           四个平面口径的 max|Δ| 均与 Q、-P 无关, 是离线
#                           推导任意 Q / 任意口径结果的唯一依据
#     run.log               bench 完整输出 (进度/失败样本/分阶段耗时)
#     bench_summary.txt     bench 自带汇总 (含本次运行的落盘阈值/口径)
#     run_meta.txt          测量参数快照 (数据集/质量/条数上限/口径/行数), 复用判定用
#     q_table.csv           逐 Q 结果表 (q,images,accept,reject,accept_ratio,
#                           orig_bytes,mixed_bytes,rate,compress_ratio,
#                           accept_only_rate,mlic_only_rate)
#     q_table.txt           同上的文本版 (含注释, 便于直接阅读)
#     accept_q<Q>/          该阈值下被接受的 .mlic 子集 (硬链接自 compress/,
#                           语义 = "被放弃的图在这里不存在")
#     compress/             落盘阈值 Qmax 下被接受的 .mlic (保留数据集相对子目录结构)
#
# 环境变量:
#   EXP_DIR               结果根目录 (默认: 当前工作目录)
#   CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡 (与 realworld/mlic.sh 一致)
#
# 说明:
#   - 差量口径为 YCbCr (与 abs_delta 实验一致): 两侧 RGB 都按 JPEG 编码器的
#     RGB→YCbCr 定点表 (libjpeg jccolor.c, 与 jpeg_encode_from_rgb 同源)
#     转成 YCbCr 再逐平面比较, 色度全分辨率; 像素取 "JPEG 重编码前" 的内存
#     还原像素 (恢复端以后的 JPEG 编码会造成二次损失, 不参与判定)
#   - -P 口径: y = 亮度 (同 compass 的 y_), cb/cr = 色度, all = 三平面合并
#     (默认, 任一平面任一像素越界即放弃, 最严)
#   - 判据严格小于: 判定口径下全图 max|Δ| < Q 才接受, 故 Q=1 表示要求
#     无任何差量, |Δ| ∈ [0,255]
#   - -P 只影响判定/落盘/表格口径, 不影响 per_image.csv (四平面都记录),
#     故选定一次测量后可随意换口径离线重算; 仅当换成更宽松口径以致
#     compress/ 缺文件时才会告警 (补跑用 -f)
#   - MLIC 压缩/解压为 GPU 推理, 吞吐受机器负载影响较大 (本机多用户共享,
#     实测单图耗时随他人任务波动数倍), 长跑建议放在空闲时段
#   - 失败样本 (解码失败/压缩失败/尺寸不匹配等) 从 per_image.csv 中剔除,
#     数量见 run.log 与 run_meta.txt 的 images_fail; 不影响其余样本的统计
#   - 长跑健壮性 (针对 MLIC 子进程偶发卡死/中断):
#       * bench 侧 MLIC 子进程 I/O 全部带 poll 超时 (环境变量
#         MLIC_IO_TIMEOUT_MS, 默认 600000 = 10 分钟): 超时/EOF/写失败会终止
#         该子进程并打日志, 下次调用自动重启, 该图计为 fail 而不是卡死整轮;
#         排查协议问题可加 MLIC_PROTO_DEBUG=1 打印请求/响应轨迹
#       * 断点续跑: 若 per_image.csv 未跑完 (被中断/被 kill), 重跑本脚本会自动
#         用 bench -r 续跑 (复用已完成的行与 compress/ 里的 .mlic), 不丢进度;
#         强制重头测用 -f

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出)
trap 'rc=$?; echo ""; echo "[错误] abs_level/mlic.sh 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 终止" >&2; echo "  提示: bench 详情见 <数据集>/mlic/q<质量>/run.log" >&2' ERR

# 脚本位于 exp_scripts/abs_level/
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP_SCRIPTS="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

QUALITIES=(6)                         # 模型质量等级 (运行时 -q, 1-6; 与压缩时一致)
FORCE_RERUN=0                         # 1 = 强制重跑 bench (-f, 忽略已有 per_image.csv)
LIMIT=0                               # >0 = 每个数据集只测前 N 张 (-n, 快速试跑)
PLANE="all"                           # 判定口径 (-P): y|cb|cr|all (默认三平面合并, 最严)

# 待考察的绝对误差上界列表 (逗号分隔或数组; -Q 可覆盖)。
# 列表可任意增删: 已有 per_image.csv 时改这里只重算表格, 不重跑 GPU。
# 判据为严格小于 (max|Δ| < Q), 末端的 96/128 用于观察曲线是否饱和到
# mlic_only_rate (全部硬压缩)。
DEFAULT_QLIST=(0 5 10 15 20 25 30 35 40 45 50 60 70 80 90 100)

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序)
ALL_DATASET_NAMES=(mix seed-data-edit imagepulsev2)
declare -A DATASET_PATHS=(
    [mix]="${HOME}/data/tiny_datasets/mix"
    [seed-data-edit]="${HOME}/data/tiny_datasets/seed-data-edit"
    [imagepulsev2]="${HOME}/data/tiny_datasets/imagepulsev2"
)

BENCH_BIN="${PROJECT_ROOT}/bin/bench_mlic_absq"
RECOMPRESS_MAKEFILE="${PROJECT_ROOT}/recompress/Makefile"

# per_image.csv 期望表头 (校验用: 列号与 plane_col 的映射必须与此一致)
CSV_HEADER="rel,w,h,orig_bytes,mlic_bytes,max_abs_y,max_abs_cb,max_abs_cr,max_abs_all"

# ==================== 函数定义 ====================

# 转绝对路径
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

usage() {
    echo "用法: $0 [-Q <阈值>[,<阈值>...]] [-q <质量>[,<质量>...]]"
    echo "          [-d <数据集名>[,<数据集名>...]] [-P <y|cb|cr|all>]"
    echo "          [-n <条数上限>] [-f]"
    echo "选项:"
    echo "  -Q <阈值>     绝对误差上界列表, 逗号分隔 (默认: ${DEFAULT_QLIST[*]})"
    echo "                判据: 判定口径下全图 max|Δ| < Q (严格小于) 才接受"
    echo "  -P <口径>     判定口径 (默认 ${PLANE}), YCbCr 平面:"
    echo "                y = 亮度 Y (同 compass 的 y_); cb/cr = 色度;"
    echo "                all = Y+Cb+Cr 三平面合并 (任一平面任一像素越界即放弃, 最严)"
    echo "                只影响判定/落盘/表格口径; per_image.csv 恒记录四平面, 可离线换口径"
    echo "  -q <质量>     模型质量等级 1-6, 逗号分隔可多个 (默认: ${QUALITIES[*]})"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "                也可直接给存在的目录路径 (数据集名取 basename)"
    echo "  -n <N>        每个数据集只测前 N 张 (快速试跑; 默认 0 = 全部)"
    echo "  -f            强制重跑 bench (默认复用已完成 per_image.csv; 未跑完会自动续跑)"
    echo "  -h            显示帮助"
    echo "说明: 差量口径为 YCbCr (两侧 RGB 按 libjpeg 编码器 jccolor.c 定点表转换,"
    echo "      与 abs_delta 实验同源), 像素为 'JPEG 重编码前' 的内存还原像素;"
    echo "      每个 (数据集, 质量) 只跑一次 bench (逐图 MLIC 压缩→解压→判定),"
    echo "      把四平面 max|Δ| 落成 per_image.csv; 任意 Q / 任意口径的接受率与"
    echo "      压缩率由该 CSV 离线推导 (零额外 GPU 开销), 并按阈值硬链接出子集"
    echo "环境变量:"
    echo "  EXP_DIR               结果根目录 (默认: 当前工作目录)"
    echo "  CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡"
    echo "  MLIC_IO_TIMEOUT_MS    MLIC 子进程响应超时 (默认 600000 = 10 分钟)"
    echo "  MLIC_PROTO_DEBUG=1    打印 MLIC 协议请求/响应轨迹 (排查卡死用)"
    echo "说明: 中断/被 kill 后重跑本脚本会断点续跑 (bench -r 复用已完成的图)"
    exit 0
}

# 判定口径 → per_image.csv 中该口径 max|Δ| 的列号 (1 基)
plane_col() {
    case "$1" in
        y)   echo 6 ;;    # max_abs_y
        cb)  echo 7 ;;    # max_abs_cb
        cr)  echo 8 ;;    # max_abs_cr
        all) echo 9 ;;    # max_abs_all
        *)   return 1 ;;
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

# 从 summary/meta 取 key=value 的值 ($1 文件, $2 键)
# 文件缺失时静默返回空串且返回码为 0 —— 否则 sed 的退出码 (2) 会在
# set -e + pipefail 下直接中断脚本 (断点续跑场景 meta 可能不存在)
kv() {
    if [ -f "$1" ]; then
        sed -n "s/^$2=//p" "$1" 2>/dev/null | head -n 1
    fi
    return 0
}

# 由 per_image.csv 逐 Q 推导结果表 (列 = 判定口径对应的 max|Δ| 列, 严格小于)
#   $1 per_image.csv  $2 结果 csv  $3 结果 txt  $4 口径  $5 口径列号  $6.. Q 列表
derive_q_table() {
    local csv="$1" out_csv="$2" out_txt="$3" plane="$4" col="$5"
    shift 5

    {
        echo "q,images,accept,reject,accept_ratio,orig_bytes,mixed_bytes,rate,compress_ratio,accept_only_rate,mlic_only_rate"
        for q in "$@"; do
            awk -F, -v q="${q}" -v col="${col}" '
                NR == 1            { next }          # 表头
                NF < 6             { next }          # 异常行 (部分写入)
                NF < col + 0       { next }          # 该口径列缺失
                {
                    n++
                    o += $4
                    m += $5
                    if ($col + 0 < q) { a++; ao += $4; am += $5 } else { ro += $4 }
                }
                END {
                    mixed = am + ro
                    crit  = (o > 0)     ? (mixed + 0.0) / o : 0
                    ratio = (mixed > 0) ? (o + 0.0) / mixed : 0
                    aor   = (ao > 0)    ? (am + 0.0) / ao : 0
                    mor   = (o > 0)     ? (m + 0.0) / o : 0
                    ar    = (n > 0)     ? (a + 0.0) / n : 0
                    printf "%d,%d,%d,%d,%.6f,%d,%d,%.8f,%.6f,%.8f,%.8f\n",
                           q, n, a, n - a, ar, o, mixed, crit, ratio, aor, mor
                }' "${csv}"
        done
    } > "${out_csv}"

    # 文本版 (含注释, 便于直接阅读)
    {
        echo "# MLIC 绝对误差上界 Q 下的压缩率 (abs_level 实验, YCbCr 口径)"
        echo "# 判据: 判定口径 max|Δ| < Q (严格小于) 接受 (.mlic 落盘), 否则放弃压缩"
        echo "# 判定口径: ${plane}   (per_image.csv 第 ${col} 列; 像素 = JPEG 重编码前内存还原像素)"
        echo "# 口径: rate = (接受的 .mlic + 放弃的原 jpg) / 原 jpg 总大小 (越小越好);"
        echo "#       mlic_only_rate = 不做判定全部硬压缩的参照值;"
        echo "#       accept_only_rate = 被接受子集自身的压缩率"
        printf '# %-6s %8s %8s %10s %12s %12s %12s\n' \
               "Q" "接受" "放弃" "接受率" "rate" "压缩比" "仅接受子集"
        awk -F, 'NR == 1 { next }
                 {
                     printf "  %-6s %8s %8s %10.4f %12.6f %12.4f %12.6f\n",
                            $1, $3, $4, $5, $8, $9, $10
                 }' "${out_csv}"
        echo ""
        echo "# mlic_only_rate (全部硬压缩, 参照): $(awk -F, 'NR==2{printf "%.6f", $11}' "${out_csv}")"
    } > "${out_txt}"
}

# 按阈值把被接受的 .mlic 硬链接成子集目录
#   $1 per_image.csv  $2 Q  $3 源目录(compress)  $4 目标目录(accept_q<Q>)  $5 口径列号
materialize_subset() {
    local csv="$1" q="$2" srcdir="$3" dstdir="$4" col="$5"
    local rel stem src dst expected linked

    rm -rf "${dstdir}"
    mkdir -p "${dstdir}"
    awk -F, -v q="${q}" -v col="${col}" \
        'NR > 1 && NF >= col + 0 && ($col + 0 < q) { print $1 }' "${csv}" |
    while IFS= read -r rel; do
        [ -n "${rel}" ] || continue
        stem="${rel%.*}"
        src="${srcdir}/${stem}.mlic"
        dst="${dstdir}/${stem}.mlic"
        [ -f "${src}" ] || continue
        mkdir -p "$(dirname "${dst}")"
        # 硬链接优先 (零拷贝), 跨文件系统时回退复制
        ln "${src}" "${dst}" 2>/dev/null || cp -f "${src}" "${dst}" 2>/dev/null || true
    done

    # 完整性核对: 应有条数 (由 per_image.csv 判定) vs 实际链接到的条数
    expected="$(awk -F, -v q="${q}" -v col="${col}" \
                'NR > 1 && NF >= col + 0 && ($col + 0 < q)' "${csv}" | wc -l)"
    linked="$(find "${dstdir}" -type f -name '*.mlic' | wc -l)"
    if [ "${linked}" -lt "${expected}" ]; then
        echo "  警告: Q=${q} (口径 ${PLANE}) 判定应有 ${expected} 个 .mlic," >&2
        echo "        但 compress/ 中缺 ${expected} - ${linked} 个" >&2
        echo "        (多半是上次落盘阈值更小或口径更严; 加 -f 重跑即可补全)" >&2
    fi
}

# ==================== 主逻辑 ====================

QLIST_RAW=""
SELECTED_RAW=""
QUALITIES_RAW=""
while getopts "Q:q:d:P:n:fh" opt; do
    case $opt in
        Q) QLIST_RAW="$OPTARG" ;;
        q) QUALITIES_RAW="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        P) PLANE="$OPTARG" ;;
        n) LIMIT="$OPTARG" ;;
        f) FORCE_RERUN=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 解析 -P: 判定口径 → per_image.csv 列号
PLANE_COL="$(plane_col "${PLANE}")" || {
    echo "错误: 未知判定口径 -P '${PLANE}' (可选: y|cb|cr|all)"
    exit 1
}

EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -Q: 逗号分隔展开为数组
QLIST=("${DEFAULT_QLIST[@]}")
if [ -n "${QLIST_RAW}" ]; then
    IFS=',' read -r -a QLIST <<< "${QLIST_RAW}"
fi
QMAX=0
for q in "${QLIST[@]}"; do
    if ! [[ "${q}" =~ ^[0-9]+$ ]] || [ "${q}" -gt 255 ]; then
        echo "错误: 阈值必须是 0-255 的整数: ${q}"
        exit 1
    fi
    [ "${q}" -gt "${QMAX}" ] && QMAX="${q}"
done
if [ "${#QLIST[@]}" -eq 0 ] || [ "${QMAX}" -lt 1 ]; then
    echo "错误: 阈值列表为空或全为 0 (Q=0 要求逐位无损, 无意义)"
    exit 1
fi

# 解析 -q
if [ -n "${QUALITIES_RAW}" ]; then
    IFS=',' read -r -a QUALITIES <<< "${QUALITIES_RAW}"
fi
for qual in "${QUALITIES[@]}"; do
    if ! [[ "${qual}" =~ ^[1-6]$ ]]; then
        echo "错误: 质量等级必须是 1-6 的整数: ${qual}"
        exit 1
    fi
done

# 解析 -d
SELECTED_DATASETS=()
if [ -n "${SELECTED_RAW}" ] && [ "${SELECTED_RAW}" != "all" ]; then
    IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
else
    SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
fi

# 校验数据集名称与路径, 解析为绝对路径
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

mkdir -p "${EXP_DIR}"

# GPU 自动选卡: 未显式指定时选空闲显存最多的卡 (与 realworld/mlic.sh 同款策略)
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
            if [ "${_gpu_free}" -lt 4096 ]; then
                echo "警告: 自动选择的 GPU ${_gpu_idx} 仅 ${_gpu_free} MiB 空闲, 可能 OOM" >&2
            fi
        fi
    else
        echo "警告: 未找到 nvidia-smi, 无法自动选择 GPU" >&2
    fi
fi

echo "阈值 Q 列表: ${QLIST[*]} (判据严格小于; 落盘阈值 Qmax=${QMAX} 决定 compress/ 的 .mlic)"
echo "判定口径:    ${PLANE} (YCbCr, per_image.csv 第 ${PLANE_COL} 列; 像素 = 重编码前内存还原像素)"
echo "模型质量:    ${QUALITIES[*]}"
echo "数据集:      ${SELECTED_DATASETS[*]}"
echo "结果根:      ${EXP_DIR}"
[ "${LIMIT}" -gt 0 ] && echo "条数上限:    每数据集前 ${LIMIT} 张 (-n)"
echo "GPU:         CUDA_VISIBLE_DEVICES=${CUDA_VISIBLE_DEVICES:-<未设置>}${GPU_FREE_HINT:+ (${GPU_FREE_HINT})}"

# ---- [1/2] 编译 ----
echo ""
echo "[1/2] 编译 (bench_mlic_absq)..."
make_quiet -C "${PROJECT_ROOT}" bench_mlic_absq
if [ ! -x "${BENCH_BIN}" ]; then
    echo "错误: bench 编译产物缺失: ${BENCH_BIN}"
    exit 1
fi
# 一致性自检: 二进制内应固化当前 recompress/Makefile 的 AI_PYTHON
AI_PYTHON_DEF="$(sed -n 's/^AI_PYTHON[[:space:]]*?*=[[:space:]]*//p' \
                    "${RECOMPRESS_MAKEFILE}" 2>/dev/null | head -n 1)"
if [ -n "${AI_PYTHON_DEF}" ] && command -v strings > /dev/null 2>&1; then
    if ! strings "${BENCH_BIN}" 2>/dev/null | grep -qF "${AI_PYTHON_DEF}"; then
        echo "警告: bench 内固化的 Python 与 recompress/Makefile 的 AI_PYTHON 不一致" >&2
        echo "      如需按新 AI_PYTHON 生效, 先执行: make -C ${PROJECT_ROOT}/recompress clean" >&2
    fi
fi
if [ -n "${AI_PYTHON_DEF}" ] && [ ! -x "${AI_PYTHON_DEF}" ]; then
    echo "错误: AI_PYTHON 不可执行 (MLIC 子进程依赖): ${AI_PYTHON_DEF}" >&2
    exit 1
fi

# ---- [2/2] 外层: 质量等级循环; 内层: 数据集循环 ----
for qual in "${QUALITIES[@]}"; do
    echo ""
    echo "############################################################"
    echo "#  模型质量: q=${qual}"
    echo "############################################################"

    for ds in "${SELECTED_DATASETS[@]}"; do
        DS_PATH="${DATASET_PATH_ABS[$ds]}"
        QDIR="${EXP_DIR}/${ds}/mlic/q${qual}"
        CSV="${QDIR}/per_image.csv"
        COMPRESS_OUT="${QDIR}/compress"
        RUN_LOG="${QDIR}/run.log"
        BENCH_SUMMARY="${QDIR}/bench_summary.txt"   # bench 自带汇总 (记录本次运行的 Q)
        META="${QDIR}/run_meta.txt"                 # 本脚本写的测量参数快照 (复用判定)
        mkdir -p "${QDIR}" "${COMPRESS_OUT}"

        echo ""
        echo "------------------------------------------------------------"
        echo "  数据集: ${ds} (${DS_PATH})"
        echo "------------------------------------------------------------"

        # ---- 复用 / 续跑判定 ----
        # per_image.csv 与 Q 无关 (逐图四平面 max|Δ| + 大小), 换 Q 无需重跑。
        #   meta 齐备且已跑完 (行数 = images_ok 且 ok + fail = total) → 直接复用;
        #   CSV 存在但未跑完 (被中断/被 kill, 可能连 meta 都没写成) → bench -r 续跑,
        #   逐行按 rel 匹配当前集合, 跨数据集/质量不会串 (目录已按数据集/质量隔离)
        need_run=1
        resume_run=0
        rows=0
        csv_head=""
        if [ -s "${CSV}" ]; then
            rows=$(($(wc -l < "${CSV}") - 1))
            csv_head="$(head -n 1 "${CSV}")"
        fi
        if [ "${FORCE_RERUN}" -eq 0 ] && [ "${rows}" -gt 0 ] && \
           [ "${csv_head}" = "${CSV_HEADER}" ]; then
            m_ds="$(kv "${META}" dataset)"
            m_q="$(kv "${META}" model_quality)"
            m_limit="$(kv "${META}" limit)"
            m_rows="$(kv "${META}" csv_rows)"
            m_ok="$(kv "${META}" images_ok)"
            m_fail="$(kv "${META}" images_fail)"
            m_total="$(kv "${META}" images_total)"
            if [ -n "${m_ds}" ] && \
               { [ "${m_ds}" != "${DS_PATH}" ] || [ "${m_q}" != "${qual}" ] || \
                 [ "${m_limit:-0}" != "${LIMIT}" ]; }; then
                echo "  提示: 已有 per_image.csv 的测量参数不同 (数据集/质量/条数上限)," >&2
                echo "        将按当前参数重测 (如需保留请自行备份该目录)" >&2
            elif [ -n "${m_rows}" ] && [ "${m_rows}" -eq "${rows}" ] && \
                 [ -n "${m_ok}" ] && [ "${rows}" -eq "${m_ok}" ] && \
                 { [ -z "${m_total}" ] || \
                   [ $((m_ok + m_fail)) -eq "${m_total}" ]; }; then
                need_run=0                          # 已完成, 直接复用
                # (images_total 缺失 = 旧版 meta, 按 csv_rows == images_ok 判完成)
            else
                need_run=1                          # 未完成 → 续跑
                resume_run=1
                [ -z "${m_ok}" ] && echo "  说明: 未找到 run_meta.txt (上次运行未跑完)," >&2
            fi
        elif [ "${FORCE_RERUN}" -eq 0 ] && [ "${rows}" -gt 0 ]; then
            echo "  提示: per_image.csv 表头与当前 bench 不符 (旧格式?), 将重测" >&2
        fi

        if [ "${need_run}" -eq 1 ]; then
            if [ "${resume_run}" -eq 1 ]; then
                echo "[bench] ${ds} (质量 ${qual}, 口径 ${PLANE}, 落盘阈值 Q=${QMAX})"
                echo "        检测到未跑完的 per_image.csv (${rows} 行) → 断点续跑"
            else
                echo "[bench] ${ds} (质量 ${qual}, 口径 ${PLANE}, 落盘阈值 Q=${QMAX},"
                echo "        逐图压缩→解压→YCbCr 逐平面 |Δ|)"
            fi
            echo "        MLIC 压缩+解压为 GPU 推理, 单图数秒 (受机器负载影响);"
            echo "        长跑日志: ${RUN_LOG}"
            bench_extra=()
            [ "${LIMIT}" -gt 0 ] && bench_extra+=(-n "${LIMIT}")
            if [ "${resume_run}" -eq 1 ]; then
                bench_extra+=(-r)            # 续跑: 复用已完成的图, 保留 compress/
            else
                rm -rf "${COMPRESS_OUT}"
            fi
            mkdir -p "${COMPRESS_OUT}"
            if ! "${BENCH_BIN}" \
                    -d "${DS_PATH}" \
                    -Q "${QMAX}" \
                    -P "${PLANE}" \
                    -q "${qual}" \
                    -o "${COMPRESS_OUT}" \
                    -c "${CSV}" \
                    -s "${BENCH_SUMMARY}" \
                    "${bench_extra[@]}" 2>&1 | tee "${RUN_LOG}"; then
                echo "bench 失败! 日志尾部 (${RUN_LOG}):" >&2
                tail -20 "${RUN_LOG}" >&2
                exit 1
            fi
            n_mlic="$(find "${COMPRESS_OUT}" -type f -name '*.mlic' | wc -l)"
            echo "  被接受: ${n_mlic} 个 .mlic (口径 ${PLANE}, 落盘阈值 Q=${QMAX})"
            # 测量参数快照: 下次运行据此判断能否复用 per_image.csv (全部取自实测文件)
            {
                echo "# abs_level/mlic.sh 测量参数快照 (复用判定用, 非统计结果)"
                echo "dataset=${DS_PATH}"
                echo "model_quality=${qual}"
                echo "limit=${LIMIT}"
                echo "plane_run=${PLANE}"
                echo "q_run=${QMAX}"
                echo "csv_rows=$(($(wc -l < "${CSV}") - 1))"
                echo "images_total=$(kv "${BENCH_SUMMARY}" images_total)"
                echo "images_ok=$(kv "${BENCH_SUMMARY}" images_ok)"
                echo "images_fail=$(kv "${BENCH_SUMMARY}" images_fail)"
                echo "resumed_rows=$(kv "${BENCH_SUMMARY}" resumed_rows)"
                echo "orig_total_bytes=$(kv "${BENCH_SUMMARY}" orig_total_bytes)"
                echo "mlic_files=${n_mlic}"
            } > "${META}"
        else
            echo "[bench] ${ds} (质量 ${qual}) 复用已有 per_image.csv (强制重测用 -f)"
            m_qrun="$(kv "${META}" q_run)"
            m_prun="$(kv "${META}" plane_run)"
            if [ -n "${m_qrun}" ] && [ "${QMAX}" -gt "${m_qrun}" ]; then
                echo "  提示: 本次最大阈值 ${QMAX} > 上次落盘阈值 ${m_qrun}," >&2
                echo "        compress/ 里可能缺少该阈值下才被接受的 .mlic;" >&2
                echo "        如需完整子集请加 -f 重跑" >&2
            fi
            if [ -n "${m_prun}" ] && [ "${m_prun}" != "${PLANE}" ]; then
                echo "  提示: 判定口径已从 ${m_prun} 改为 ${PLANE} (per_image.csv 含四平面,"
                echo "        无需重测; 仅子集可能缺文件时会另行告警)" >&2
            fi
        fi

        # 失败样本提示
        n_fail="$(kv "${META}" images_fail)"
        if [ -n "${n_fail}" ] && [ "${n_fail}" != "0" ]; then
            echo "  提示: 有 ${n_fail} 张图处理失败已剔除 (见 ${RUN_LOG})"
        fi

        # ---- 离线推导: 任意 Q 的接受率/压缩率 + 子集落盘 ----
        echo "[table] 由 per_image.csv 推导各阈值结果 (口径 ${PLANE}, 无需 GPU)..."
        derive_q_table "${CSV}" "${QDIR}/q_table.csv" "${QDIR}/q_table.txt" \
                       "${PLANE}" "${PLANE_COL}" "${QLIST[@]}"
        for q in "${QLIST[@]}"; do
            materialize_subset "${CSV}" "${q}" "${COMPRESS_OUT}" \
                               "${QDIR}/accept_q${q}" "${PLANE_COL}"
        done

        # ---- 控制台报告 ----
        n_img="$(kv "${META}" images_ok)"
        orig_bytes="$(kv "${META}" orig_total_bytes)"
        orig_bytes="${orig_bytes:-0}"
        echo ""
        echo "  图数 ${n_img:-?} (原 jpg $(awk -v b="${orig_bytes}" \
              'BEGIN{printf "%.1f MiB", b/1048576}')), 口径 ${PLANE} 各阈值结果:"
        sed -n '/^# 判据/,$p' "${QDIR}/q_table.txt" | sed 's/^/  /'
        echo ""
        echo "  结果: ${QDIR}/{per_image.csv,q_table.csv,q_table.txt,accept_q*/}"
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/mlic/q<质量>/"
echo "  判定口径: ${PLANE} (YCbCr; 改 -P 或 -Q 列表可离线重算, 无需重测)"
echo "  per_image.csv  逐图 Y/Cb/Cr/all 四平面 max|Δ| 与 .mlic 大小"
echo "  q_table.csv/txt 各阈值 Q 下的接受率与压缩率 (判据 max|Δ| < Q)"
echo "  accept_q<Q>/   该阈值下被接受的 .mlic 子集 (放弃的图不在其中)"
echo "  compress/      落盘阈值 Qmax 下被接受的 .mlic"
echo "============================================================"
