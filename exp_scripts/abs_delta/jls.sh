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
#   - 恢复统一口径 "解码出像素": 回退 .jls (文件内为原 JPEG 字节) 也必须
#     解码成像素 —— bench 对其做完整 JPEG 解码并实测时延, 计入 [含 base]
#     与 [仅 fallback] 归因段 (不再按 0ms 计)
#   - iqa 可选 (-q <iqa方法>[,<iqa方法>], 仅 psnr|ssim): 指定后同一次解码
#     内联完成三件事 —— 每解码一个 .jls 得到还原像素, 立刻 (1) 统计与原图
#     的像素差量绝对值 |Δ| 分布, (2) 在解码还原像素 Y 平面 vs 原图解码
#     Y 平面上直接计算 iqa (iqa 工具同款实现: JPEG 灰度解码输出即 Y 平面,
#     免去重编码/落盘/再解码), (3) 采样恢复时延 (止于得到像素, 不含原图
#     解码/统计/iqa, 无重编码与落盘); 不指定则 |Δ| 分布 + 恢复时延实验
#   - 旧流程 (已废弃): 指定 -q 时先重编码 jpg 落盘 (-o) -> 全部解码完成后
#     iqa.sh 对落盘 jpg 评分 (含重编码二次损失); 新流程单次解码同时产出
#     |Δ| 统计 + 时延 + iqa, 三者口径全部止于重编码前像素
#
# NEAR 在配置区 NEAR_LOSSLESS 数组中逐个给出 (如 9 4 19), 每个 NEAR 对
# 所有数据集重压 + 重统计; 其中 NEAR=9 与 compass pixel 模式
# DELTA_QUANT_DIV=10 的单像素差量损失上界 [0,9] (diff 阶段除, restore
# 阶段乘回, 截断残差) 对齐, 两者 |Δ| 分布可直接比较
#
# 用法:
#   exp_scripts/abs_delta/jls.sh [-q <iqa方法>[,<iqa方法>]] \
#                                [-d <数据集名>[,<数据集名>...]] [-k] [-j <并发数>]
#   -q 可选, 仅 psnr|ssim (alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级
#   直评流程不兼容); 指定后同一次解码额外输出恢复时延统计 (得到像素为止)
#   与逐方法 iqa —— 一次运行产出 compress_results / restore_results /
#   iqa_results / abs_delta_results 四份结果
#   -k 跳过压缩, 复用 <数据集>/jls/compress 下已有压缩产物 (重跑统计用)
#   -j 并发 worker 数 (默认 1 = 原串行): compress 与 bench 均按文件清单
#   分片 symlink 树后多进程并行, 结束后由 merge_bench.py 精确合并统计
#   (JPEG-LS 逐图独立无引用链, 分片不影响结果; |Δ| 分布与 iqa 分值为
#   确定性统计, 分位口径与单实例逐位一致, 仅 CSV 存储精度带来 1e-3 级
#   显示差; 恢复时延为并发环境实测, 多 worker 争抢可能使分位数偏高,
#   需绝对干净的时延口径时用 -j 1 或 -j 1 -k 复用产物重跑统计;
#   -j 1 退化为原串行为, 不依赖 python3)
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
#   <数据集>/jls/compress_results/near<near>/   压缩实验日志 (自 exp_results 拷贝)
#   <数据集>/jls/restore_results/near<near>/summary.txt  bench 恢复时延统计
#                                           (始终产出; 含 base / 不含 base /
#                                           仅 fallback 三段, 全部止于得到
#                                           解码像素, 无重编码与落盘,
#                                           无恢复 jpg; 回退 .jls 也做完整
#                                           JPEG 解码并计时)
#   <数据集>/jls/iqa_results/near<near>/<方法>/summary.txt  iqa 评估输出
#                                           (仅 -q; bench 内联直评,
#                                           格式与 iqa.sh 汇总一致)
#   <数据集>/jls/abs_delta_results/near<near>/
#     summary.txt     |Δ| 分布统计: 计数 + 像素级 (Y 平面 / 全平面) 分位数
#                     + 按图箱线图 (mean/max/P99 各一组) (key=value)
#     per_image.csv   逐图明细 (rel,depth,pixels,mean/max/p99/非零率;
#                     depth 恒 0 —— JPEG-LS 逐图独立, 无引用链)
#     hist.csv        |Δ| 直方图 (abs_diff,count_y,count_all, 0..255 全行,
#                     供画分布图)
#   (results 统计结果之上套一层方法目录 jls/, 与 compass / pxdedup 等
#    其他方法并列, 互不覆盖; 内部按 NEAR 分一级, 互不覆盖; 无 restore/
#    目录 —— 不落盘恢复 jpg; restore_results/ 始终产生, iqa_results/ 仅在
#    -q 指定 iqa 时产生)

set -euo pipefail

# 任一子步骤失败时显式报错 (避免 set -e 下静默退出):
# compress 的 stderr 被重定向进 run.log, 错误详情需查看该日志;
# bench (含内联 iqa) 失败的错误详情见其 stderr 输出
trap 'rc=$?; echo ""; echo "[错误] jls.sh (abs_delta) 步骤失败 (exit=${rc}, 脚本第 ${LINENO} 行附近), 流水线终止" >&2; echo "  提示: 若失败发生在 compress 步骤, 错误详情见 <数据集>/jls/compress 下的 run.log" >&2' ERR

# 脚本位于 exp_scripts/abs_delta/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# 项目根 (recompress 子项目与 bench 二进制所在, 相对路径以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================

NEAR_LOSSLESS=(2 3 4 5)             # 依次测试的 JPEG-LS NEAR 参数
                              # (0 = 无损, >0 = 近无损容差, 运行时参数)

IQA_METHOD=""                         # -q iqa 方法原始输入 (可选, 逗号分隔)
IQA_METHODS=()                        # 解析后的 iqa 方法数组 psnr|ssim|alex|vgg|squeeze|diff

# 并发 worker 数: compress 与 bench 按 (NEAR, 数据集) 内文件清单分片并行
# (默认 1 = 原串行; -j 覆盖; 上限 99 = split 数字后缀位宽)
WORKERS="${WORKERS:-1}"

# 二进制与文件路径
RC_BIN="${PROJECT_ROOT}/recompress/bin/recompress"        # 压缩端二进制
BENCH_BIN="${PROJECT_ROOT}/bin/bench_abs_delta_jpegls"    # 统计端二进制 (-q 时兼内联 iqa/时延)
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
# 一致识别路线不再需要); bench -r 的恢复时延统计分 [含 base] (JPLS 实测
# + 回退文件 JPEG 解码到像素实测) / [不含 base] (仅 JPLS) / [仅 fallback]
# (仅回退文件) 三段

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
# 并行分片时各 worker 各写一份 (启动已按 1s 错开, 文件名秒级时间戳互不冲突),
# 全部拷贝; 串行 (-j 1) 时与原行为一致 (至多一份)
copy_newest_stats() {
    local pattern="$1" dest_dir="$2" marker="$3" f n=0
    if [ ! -d "${EXP_REPORT_DIR}" ]; then
        echo "  警告: 未找到 exp_results 目录 (${EXP_REPORT_DIR})"
        return 0
    fi
    while IFS= read -r f; do
        [ -z "${f}" ] && continue
        cp "${f}" "${dest_dir}/"
        n=$((n + 1))
    done < <(find "${EXP_REPORT_DIR}" -maxdepth 1 -name "${pattern}" -newer "${marker}" 2>/dev/null | sort)
    if [ "${n}" -eq 0 ]; then
        echo "  警告: 未找到本次运行的 exp_results 统计文件 (${pattern})"
    fi
}

# 构建分片 symlink 树 (python3 逐行 os.symlink, 零 fork; 万级文件秒级
# 完成 —— bash 循环内 ln/dirname 每行 fork 两次, 24 分片启动期长达 20+ 分钟)
#   $1 chunk 清单  $2 链接树根目录  $3 源根目录 (链接指向)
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

# 并行分片的多份 exp_stats 统计合并为一份全局报告 (单份时原样保留)
#   $1 统计目录  $2 输入路径显示  $3 输出路径显示  $4 文件名 glob
# 分片报告只含本分片计数, 由 merge_recompress_stats.py 求和/重算成
# 全局报告 (以最晚分片时间戳命名, 分片散件删除)
merge_compress_stats() {
    local dest="$1" in_disp="$2" out_disp="$3" pattern="$4"
    local files merged latest n
    shopt -s nullglob
    files=( "${dest}"/${pattern} )
    shopt -u nullglob
    n=${#files[@]}
    [ "${n}" -le 1 ] && return 0
    if ! command -v python3 >/dev/null 2>&1; then
        echo "  警告: 无 python3, ${n} 份分片统计未合并" >&2
        return 0
    fi
    latest="$(printf '%s\n' "${files[@]}" | sort | tail -1)"
    merged="${dest}/merged_$(basename "${latest}")"
    if python3 "${EXP_SCRIPTS}/abs_delta/merge_recompress_stats.py" \
            --input-dir "${in_disp}" --output-dir "${out_disp}" \
            --out "${merged}" "${files[@]}"; then
        rm -f "${files[@]}"
        mv "${merged}" "${latest}"
        echo "  统计报告已合并: $(basename "${latest}") (${n} 分片)"
    else
        rm -f "${merged}"
        echo "  警告: 分片统计合并失败, 保留 ${n} 份分片散件" >&2
    fi
}

usage() {
    echo "用法: $0 [-q <iqa方法>[,<iqa方法>]] [-d <数据集名>[,<数据集名>...]] [-k] [-j <并发数>]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim (可选, 仅此两种), 逗号分隔可多个;"
    echo "                none = 不跑 iqa;"
    echo "                指定后同一次解码 (bench) 内联完成: 每解码一个 .jls 得到"
    echo "                还原像素即统计 |Δ| 分布 + 直接计算 iqa; 恢复时延统计"
    echo "                (含 base / 不含 base / 仅 fallback, 均到像素) 始终输出,"
    echo "                回退 .jls 也做完整 JPEG 解码并计时, 不再 0ms;"
    echo "                不指定则 |Δ| 分布 + 恢复时延实验"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: ${DEFAULT_DATASETS[*]}),"
    echo "                all = 全部, 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -k            跳过压缩, 复用 <数据集>/jls/compress 已有产物"
    echo "  -j <N>        并发 worker 数 (默认: 1 = 原串行, 上限 99):"
    echo "                compress/bench 按文件清单分片并行, 结果由"
    echo "                merge_bench.py 精确合并; 大数据集建议 -j <核数/2>"
    echo "  -h            显示帮助"
    echo "说明: 方法固定 JPEG-LS (recompress -m jpegls), 差量损失阈值 NEAR ="
    echo "      ${NEAR_LOSSLESS[*]} (见脚本配置区 NEAR_LOSSLESS 数组, 0 = 无损,"
    echo "      >0 = 近无损容差, 运行时参数无需重编), 逐 NEAR 对每个数据集执行"
    echo "      compress -> bench_abs_delta_jpegls (重编码前解码还原像素 vs 原图"
    echo "      的 |Δ| 分布统计, 跳过重编码与落盘; 指定 -q 时同一次解码额外输出"
    echo "      恢复时延统计与逐方法 iqa, 均不落盘恢复 jpg);"
    echo "      结果输出到 EXP_DIR 下该数据集"
    echo "      专门目录 <数据集>/jls/, 内部按 near<n> 分级"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录), 各数据集专门目录建在其下"
    exit 0
}

# ==================== 主逻辑 ====================

SKIP_COMPRESS=false
while getopts "q:d:j:kh" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        j) WORKERS="$OPTARG" ;;
        k) SKIP_COMPRESS=true ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 并发数合法性: >=1 且 <= 99 (split 数字后缀位宽)
case "${WORKERS}" in
    ''|*[!0-9]*) echo "错误: -j 需要正整数, 收到 '${WORKERS}'" >&2; exit 1 ;;
esac
[ "${WORKERS}" -lt 1 ] && WORKERS=1
[ "${WORKERS}" -gt 99 ] && WORKERS=99

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"

# 解析 -q: 逗号分隔展开为数组 (可选; 非空时启用时延 + 内联 iqa);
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
echo "IQA 方法: $( [ ${#IQA_METHODS[@]} -gt 0 ] && echo "${IQA_METHODS[*]} (bench 内联像素级直评, 不落盘恢复图)" || echo 'none (-q none 或未指定, 不跑 iqa)' )"
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "并发:     compress/bench x${WORKERS} (1 = 串行)"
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

# [2/2] 外层 NEAR x 内层数据集: 压缩 -> |Δ|统计 (指定 -q 时 bench 同次
# 内联恢复时延采样与逐方法 iqa), 结果落数据集专门目录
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
        # 内部按 near<n> 分级互不覆盖; 无 restore/ 目录 (不落盘恢复 jpg)
        COMPRESS_OUT="${DS_DIR}/jls/compress"
        COMPRESS_RESULTS="${DS_DIR}/jls/compress_results/near${near}"
        RESULTS="${DS_DIR}/jls/abs_delta_results/near${near}"
        RESTORE_RESULTS="${DS_DIR}/jls/restore_results/near${near}"
        IQA_RESULTS="${DS_DIR}/jls/iqa_results/near${near}"
        mkdir -p "${COMPRESS_RESULTS}" "${RESULTS}" "${RESTORE_RESULTS}"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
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
            # exp_results/<时间>+jpegls.txt, 压缩后拷贝全部本次新写入
            # 的统计到 compress_results/near<n>/)
            echo "[compress] ${ds} (NEAR: ${near})"

            # 文件清单 (相对路径, 排序保证分片确定); 分片数 = min(WORKERS, 文件数)
            file_list="$(mktemp)"
            (cd "${DS_PATH}" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) > "${file_list}"
            total_files="$(wc -l < "${file_list}")"
            if [ "${total_files}" -eq 0 ]; then
                echo "错误: 数据集无文件: ${DS_PATH}" >&2
                rm -f "${file_list}"
                exit 1
            fi
            nwork="${WORKERS}"
            [ "${nwork}" -gt "${total_files}" ] && nwork="${total_files}"

            stats_marker="$(mktemp)"
            if [ "${nwork}" -eq 1 ]; then
                # 串行: 原行为 (整目录单实例, 日志 run.log)
                if ! "${RC_BIN}" -m jpegls -q "${near}" -i "${DS_PATH}" -o "${COMPRESS_OUT}" \
                        > "${COMPRESS_OUT}/run.log" 2>&1; then
                    echo "压缩失败! 日志尾部: ${COMPRESS_OUT}/run.log" >&2
                    tail -20 "${COMPRESS_OUT}/run.log" >&2
                    rm -f "${stats_marker}"
                    exit 1
                fi
            else
                # 分片并行: 相对路径清单切块, 逐片建 symlink 输入树
                # (recompress stat() 跟随符号链接), 多实例并行压缩。
                # 各分片文件集互不重叠, 输出直接写同一 compress/ 树
                # (已验证与单实例产物逐位一致) —— 逐文件归并需搬运
                # 数十万文件 (实测 ~230 文件/s, 单轮 10-40 分钟), 删除
                parts_root="$(mktemp -d /tmp/jls_parts.XXXXXX)"
                # r/ = 按行轮转分片, 各分片行数完全均衡 (按字节均分会被
                # 文件名长度差异拖出长尾)
                split -n "r/${nwork}" -d -a 2 "${file_list}" "${parts_root}/chunk."
                rm -f "${file_list}"
                pids=()
                launched=0
                for chunk in "${parts_root}"/chunk.*; do
                    tag="$(basename "${chunk}")"; tag="${tag#chunk.}"
                    in_dir="${parts_root}/in.${tag}"
                    mkdir -p "${in_dir}"
                    build_part_links "${chunk}" "${in_dir}" "${DS_PATH}"
                    # 各分片启动错开 1s: recompress 的 exp_stats 文件名精确
                    # 到秒, 同秒并行会同名互相覆盖
                    "${RC_BIN}" -m jpegls -q "${near}" -i "${in_dir}" -o "${COMPRESS_OUT}" \
                        > "${COMPRESS_OUT}/run_part${tag}.log" 2>&1 &
                    pids+=($!)
                    launched=$((launched + 1))
                    [ "${launched}" -lt "${nwork}" ] && sleep 1
                done
                fail=0
                for pid in "${pids[@]}"; do
                    wait "${pid}" || fail=1
                done
                if [ "${fail}" -ne 0 ]; then
                    echo "压缩失败! 分片日志:" >&2
                    for lg in "${COMPRESS_OUT}"/run_part*.log; do
                        [ -e "${lg}" ] || continue
                        echo "--- ${lg} (尾部)" >&2
                        tail -10 "${lg}" >&2
                    done
                    rm -rf "${parts_root}" "${stats_marker}"
                    exit 1
                fi
                rm -rf "${parts_root}"
            fi
            copy_newest_stats '*+jpegls.txt' "${COMPRESS_RESULTS}" "${stats_marker}"
            merge_compress_stats "${COMPRESS_RESULTS}" "${DS_PATH}" "${COMPRESS_OUT}" '*+jpegls.txt'
            rm -f "${stats_marker}"
            JLS_COUNT="$(find "${COMPRESS_OUT}" -name '*.jls' | wc -l)"
            if [ "${nwork}" -eq 1 ]; then
                echo "  压缩完成: ${JLS_COUNT} 个 .jls, 日志 ${COMPRESS_OUT}/run.log"
            else
                echo "  压缩完成: ${JLS_COUNT} 个 .jls (${nwork} 分片并发), 日志 ${COMPRESS_OUT}/run_part*.log"
            fi
        else
            # 复用已有压缩产物 (-k): 仅校验产物存在
            if ! find "${COMPRESS_OUT}" -name '*.jls' -print -quit 2>/dev/null | grep -q .; then
                echo "错误: -k 指定跳过压缩, 但缺少已有产物: ${COMPRESS_OUT}/*.jls"
                exit 1
            fi
            echo "[compress] 跳过 (-k), 复用 ${COMPRESS_OUT}"
        fi

        # [restore/abs_delta] bench_abs_delta_jpegls 逐 .jls 冷解码, 单次解码
        # 在重编码前解码还原像素上完成: |Δ| 分布统计 (始终) + 恢复时延采样
        # (得到像素为止) + 内联 iqa (仅 -q); 不进行 JPEG 重编码与落盘, 不产出
        # 恢复 jpg。解码失败以非 0 退出, set -e 直接终止流水线
        #
        # 参数:
        #   -r restore_results/near<n>/summary.txt  时延统计 (含 base / 不含
        #                                           base / 仅 fallback 三段;
        #                                           回退文件 JPEG 解码出像素
        #                                           并实测, 不再按 0ms)
        #   -t <数据集总图片数>  iqa 含 base 口径 (base = 总数 - JPLS 恢复数,
        #                        同旧流程 iqa.sh -b 语义; 仅 -q)
        #   -q <方法列表> -Q <输出模板>  逐方法 iqa 输出
        #                                iqa_results/near<n>/<方法>/summary.txt
        echo "[restore/abs_delta] ${ds} (NEAR: ${near})"

        # 数据集总图片数 (-q 时 iqa 含 base 口径; 并行合并也要)
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            N_TOTAL_IMGS="$(find "${DS_PATH}" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) | wc -l)"
        fi

        # .jls 清单分片; 分片数 = min(WORKERS, 产物数)
        jls_list="$(mktemp)"
        (cd "${COMPRESS_OUT}" && find . -name '*.jls' | sed 's|^\./||' | LC_ALL=C sort) > "${jls_list}"
        total_jls="$(wc -l < "${jls_list}")"
        nwork="${WORKERS}"
        [ "${nwork}" -gt "${total_jls}" ] && nwork="${total_jls}"
        [ "${nwork}" -lt 1 ] && nwork=1

        if [ "${nwork}" -eq 1 ]; then
            # 串行: 整目录单实例; -r 始终输出恢复时延 (含 base / 不含 base /
            # 仅 fallback), -t/-q/-Q 仅 -q 时传
            bench_or=(-r "${RESTORE_RESULTS}/summary.txt")
            if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                bench_or+=(-t "${N_TOTAL_IMGS}" \
                           -q "${IQA_CSV}" \
                           -Q "${IQA_RESULTS}/%s/summary.txt")
            fi
            (cd "${PROJECT_ROOT}" && "${BENCH_BIN}" \
                -d "${COMPRESS_OUT}" \
                -i "${DS_PATH}" \
                ${bench_or[@]+"${bench_or[@]}"} \
                -s "${RESULTS}/summary.txt" \
                -c "${RESULTS}/per_image.csv" \
                -g "${RESULTS}/hist.csv")
        else
            # 分片并行: .jls 清单切块建 symlink 树 (-d 端), -i 原图端不变;
            # 各分片独立产出 4 份结果 (-Q iqa 落分片目录, 弃用), 由
            # merge_bench.py 精确合并 (统计口径复刻 bench 的 C 实现:
            # 像素级从 256-bin 直方图重算, 按图/时延/iqa 从逐图明细
            # 重算, 分位逐位一致); 分片恒传 -r (供合并器取精确 JPLS 数)
            bench_root="$(mktemp -d /tmp/jls_bench.XXXXXX)"
            split -n "r/${nwork}" -d -a 2 "${jls_list}" "${bench_root}/chunk."
            rm -f "${jls_list}"
            mkdir -p "${RESTORE_RESULTS}"
            pids=()
            for chunk in "${bench_root}"/chunk.*; do
                tag="$(basename "${chunk}")"; tag="${tag#chunk.}"
                link_dir="${bench_root}/link.${tag}"
                out_dir="${RESULTS}/.parts/${tag}"
                mkdir -p "${link_dir}" "${out_dir}"
                build_part_links "${chunk}" "${link_dir}" "${COMPRESS_OUT}"
                part_or=(-r "${out_dir}/restore.txt")
                if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                    part_or+=(-t "${N_TOTAL_IMGS}" \
                              -q "${IQA_CSV}" \
                              -Q "${out_dir}/iqa_%s.txt")
                fi
                (cd "${PROJECT_ROOT}" && "${BENCH_BIN}" \
                    -d "${link_dir}" \
                    -i "${DS_PATH}" \
                    ${part_or[@]+"${part_or[@]}"} \
                    -s "${out_dir}/summary.txt" \
                    -c "${out_dir}/per_image.csv" \
                    -g "${out_dir}/hist.csv" \
                    > "${out_dir}/bench.log" 2>&1) &
                pids+=($!)
            done
            fail=0
            for pid in "${pids[@]}"; do
                wait "${pid}" || fail=1
            done
            if [ "${fail}" -ne 0 ]; then
                echo "bench 失败! 分片日志:" >&2
                for lg in "${RESULTS}"/.parts/*/bench.log; do
                    [ -e "${lg}" ] || continue
                    echo "--- ${lg} (尾部)" >&2
                    tail -10 "${lg}" >&2
                done
                rm -rf "${bench_root}" "${RESULTS}/.parts"
                exit 1
            fi
            merge_args=(--parts "${RESULTS}"/.parts/*/ \
                        --methods "${IQA_CSV:-none}" \
                        --near "${near}" \
                        --cmp-dir "${COMPRESS_OUT}" \
                        --orig-dir "${DS_PATH}" \
                        --out-summary "${RESULTS}/summary.txt" \
                        --out-restore "${RESTORE_RESULTS}/summary.txt" \
                        --out-csv "${RESULTS}/per_image.csv" \
                        --out-hist "${RESULTS}/hist.csv")
            if [ ${#IQA_METHODS[@]} -gt 0 ]; then
                merge_args+=(--total-imgs "${N_TOTAL_IMGS}" \
                             --iqa-tpl "${IQA_RESULTS}/%s/summary.txt")
            fi
            if ! python3 "${EXP_SCRIPTS}/abs_delta/merge_bench.py" \
                    "${merge_args[@]}"; then
                echo "错误: 分片结果合并失败 (merge_bench.py)" >&2
                rm -rf "${bench_root}" "${RESULTS}/.parts"
                exit 1
            fi
            rm -rf "${bench_root}" "${RESULTS}/.parts"
            echo "  (${nwork} 分片并发 bench 已合并)"
        fi

        echo "  结果: ${RESULTS}/summary.txt, per_image.csv, hist.csv"
        echo "  结果: ${RESTORE_RESULTS}/summary.txt" \
             "(恢复时延, 含 base / 不含 base / 仅 fallback, 均到像素)"
        if [ ${#IQA_METHODS[@]} -gt 0 ]; then
            for im in "${IQA_METHODS[@]}"; do
                echo "  结果: ${IQA_RESULTS}/${im}/summary.txt (iqa/${im}, 还原像素直评)"
            done
        fi
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 各数据集结果位于 ${EXP_DIR}/<数据集>/jls/"
echo "  (compress_results/ abs_delta_results/ restore_results/ 逐 near<n> 分级;"
echo "   指定 -q 时另有 iqa_results/)"
echo "============================================================"
