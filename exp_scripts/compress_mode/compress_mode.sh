#!/bin/bash
#
# compress_mode 完整实验流水线:
#   build (compass) x 压缩策略 x 量化系数 x 数据集
#   (compress -> restore bench (时延止于像素 + 内联 iqa))
#
# 恢复口径 (与 abs_delta/compass.sh 完全一致, 用同一个 bin/bench_abs_delta):
#   - 恢复只统计 "从该文件得到像素所需时间": 逐 cmp 冷恢复, 止于重编码前的
#     内存还原像素 —— 不重编码 JPEG、不落盘恢复图 (不产出 restore/ 目录);
#   - iqa 在得到还原像素的当下内联计算 (还原像素 Y 平面 vs 原图解码 Y 平面,
#     与 bin/iqa 同一实现), 不经重编码/落盘/再解码, 二次压缩损失不进入 iqa
#     口径;
#   - DCT_SUB 产物 (dct 模式 / auto 的无损分支) 恢复端只重建 DCT 系数:
#     bench 以像素口径开 g_restore_decode_top_pixels, 恢复端继续 IDCT 出
#     三平面像素后才回调统计 —— 时延含 IDCT (真正止于得到像素), |Δ| 与 iqa
#     都在该真实像素上实测, 不按 "无损假设" 记常量;
#   - 回退保留为原 JPEG 的 base 图也从原图解码出像素并实测时延 (不再按 0ms
#     计), 计入 [含 base] 与 [仅 base] 归因段;
#   - 因 iqa 为像素级直评, 仅支持 psnr|ssim: alex/vgg/squeeze 需落盘恢复图 +
#     torch, diff 需恢复 jpg 与原图逐字节比对, 均与 "不落盘" 口径不兼容
#     (旧流程 "restore bench (含编码落盘) -> iqa.sh 对落盘 jpg 评分" 的
#     编码开销与二次损失不再进入统计)
#   - -q none: 关闭 iqa (bench 不传 -q/-Q/-t), 只产出 compress 统计与
#     恢复时延; 不产出 iqa_results
#   - -k: 跳过压缩 (不调用 run_compress.sh, 也不清空 output), 直接复用
#     ${EXP_DIR}/output/compress_mode 中已有产物跑恢复 bench (+ iqa)。
#     产物只有一份 (全部维度共用、每次压缩前清空), 故 -k 要求:
#     1) 只指定一个数据集; 2) COMPRESS_MODES/QUANT_DIVS 只展开出一组
#     (策略, 量化系数), 结果写入对应 restore_results/<策略>/q<量化>/ 下;
#     该组合须与产物实际来源一致 (脚本无法校验, 由使用者保证);
#     压缩统计不会产生/更新 (绘图里压缩率与吞吐为空)
#
# 与 syn_oi_dct.sh 的区别:
#   - 输入为自恰的完整数据集 (原图 + 派生图同在一棵目录树内),
#     直接作为压缩输入与 iqa 原图参照, 无需 mv 组合
#   - 压缩策略为 dct / pixel / auto 三种; pixel / auto 额外扫描
#     delta 量化系数 (DELTA_QUANT_DIV, 编译期宏)
#
# 量化系数维度 (选择性差量: diff 阶段除, restore 阶段乘回; 量化越强,
# 有损差量精度越低 -> 压缩率越高、恢复质量越低):
#   - pixel / auto: 逐量化系数 QUANT_DIVS (默认 5/10/20) 各全量重编一次,
#     每个系数下完整跑一遍 compress -> restore bench (时延 + 内联 iqa)
#   - dct: 纯无损路径 (仅 DCT_SUB), 不使用该宏, 只跑一遍
#     (编译时固定 DELTA_QUANT_DIV=DCT_QUANT_DIV)
#
# 数据集选取 (参考 realworld/compass.sh):
#   默认对数据集注册表中的全部数据集执行 (见 -d all); 可用 -d 从注册表挑选
#   多个 (逗号分隔), 或用 -i 直接给定任意数据集目录 (逗号分隔多个, 数据集名
#   取目录 basename, 与 -d 互斥); 每个数据集各自完整跑一遍流水线
#
# 产物保留策略 (空间有限):
#   压缩产物 (output) 为中间产物, 不按数据集保留, 全部数据集共用同一份目录,
#   由 helper 脚本在每次运行前清空重建 (上一轮的产物不留; -k 时跳过该步骤,
#   直接复用); 恢复不落盘
#   (无 restore 目录, 恢复止于像素); 仅统计结果 (compress_results /
#   restore_results / iqa_results) 按策略/量化系数/数据集分目录保存, 互不覆盖
#
# 用法:
#   exp_scripts/compress_mode/compress_mode.sh -q <iqa方法|none> [-k] [-d <数据集名>[,<数据集名>...]]
#   exp_scripts/compress_mode/compress_mode.sh -q <iqa方法|none> [-k] -i <数据集目录>[,<数据集目录>...]
#   (-q none = 不评估 iqa, 只跑 compress + 恢复时延;
#    -k = 跳过压缩, 直接对 ${EXP_DIR}/output/compress_mode 中已有产物跑恢复 bench)
#   结果根目录 EXP_DIR 默认为当前工作目录, 可用环境变量 EXP_DIR=<目录> 覆盖
#
# 可选数据集 (-d, 逗号分隔多个, all = 全部):
#   tb              ${HOME}/data/imdedup_plus/tb
#   seed-data-edit  ${HOME}/data/seed-data-edit
#   imagepulsev2    ${HOME}/data/imagepulsev2
#   mix             ${HOME}/data/syn_oi/mix
#
# 目录布局 (均位于 EXP_DIR 下, <数据集> 为注册表名或 -i 目录 basename,
# <量化> 为 QUANT_DIVS 数组内容):
#   output/compress_mode/                 压缩输出 (cmp + base 原图 + base_images.txt,
#                                         中间产物, 不按策略/量化/数据集保留, 每轮清空重建)
#   compress_results/<策略>/q<量化>/<数据集>/    压缩实验日志 (经 EXP_STATS_DIR
#                                         从 exp_results 重定向; pixel/auto)
#   compress_results/dct/<数据集>/               同上 (dct 无量化维度, 不带 q 一级)
#   restore_results/<策略>/q<量化>/<数据集>.txt  bench 恢复时延箱线图统计 summary
#                                         (三段: 含 base / 不含 base / 仅 base,
#                                         全部止于得到像素, 无重编码与落盘)
#   restore_results/<策略>/q<量化>/<数据集>_samples.csv
#                                         逐样本明细 (cmp,depth,rep,ms; 含保留原图解码行)
#   iqa_results/<策略>/q<量化>/<数据集>.txt      iqa 评估输出 (bench 内联像素级直评;
#                                         仅 -q psnr|ssim 时产出, -q none 不产出)
#   (策略 = COMPRESS_MODES 数组内容, 默认 dct|pixel|auto; dct 无 q<量化> 一级;
#    无 restore/ 目录 —— 恢复不重编码、不落盘)

set -euo pipefail

# 脚本位于 exp_scripts/compress_mode/, 同级实验脚本在 exp_scripts/ 下
EXP_SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# 项目根 (bench_abs_delta 二进制所在, 相对路径 bin/... 以此解析)
PROJECT_ROOT="$(cd "${EXP_SCRIPTS}/.." && pwd)"

# ==================== 配置区 ====================
# pixel-20-seed,mix / auto-5,10,20-seed,mix
COMPRESS_MODES=(pixel)       # 依次执行的压缩策略 (方法循环为最外层)
QUANT_DIVS=(10)                  # pixel/auto 依次测试的 delta 量化系数
DCT_QUANT_DIV=10                      # dct 为纯无损路径不使用量化, 仅以该值占位编译
IQA_METHOD=""                         # iqa 方法 psnr|ssim|none (用户指定; bench 内联
                                      # 像素级直评, 不落盘恢复图, 故仅此两种;
                                      # none = 不评估 iqa, 只跑恢复时延)
IQA_ON=1                              # 1 = 跑 iqa, 0 = -q none 跳过
SKIP_COMPRESS=0                       # 1 = -k: 跳过压缩, 复用已有产物直接 bench

# 数据集注册表: 名称 -> 路径 (顺序即 -d all 时的执行顺序, 路径用户可用 -d 挑选)
ALL_DATASET_NAMES=(tb seed-data-edit imagepulsev2 mix)
declare -A DATASET_PATHS=(
    [tb]="${HOME}/data/imdedup_plus/tb"
    [seed-data-edit]="${HOME}/data/seed-data-edit"
    [imagepulsev2]="${HOME}/data/imagepulsev2"
    [mix]="${HOME}/data/syn_oi/mix"
)

# 编译参数 (透传给 build.sh 的 make 变量):
#   METHOD=10          compass (旋转/翻转自适应)
#   CHAIN_MAX_DEPTH=8  差量链最大层数 (链条长度)
#   NUM_FEATURES=32    每张图提取的特征个数
#   DELTA_QUANT_DIV    选择性差量: 量化系数 (diff 阶段除, restore 阶段乘回),
#                      每轮由 QUANT_DIVS 逐个替换 (dct 固定 DCT_QUANT_DIV, 不生效)
BUILD_FIXED_ARGS=(METHOD=10 CHAIN_MAX_DEPTH=8 NUM_FEATURES=32)
BENCH_FIXED_ARGS=(CHAIN_MAX_DEPTH=8 NUM_FEATURES=32)

# ==================== 函数定义 ====================

# 转绝对路径 (helper 脚本内部会 cd 到项目根, 相对路径须在本脚本先展开)
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$PWD/$1" ;;
    esac
}

# 数据集内图片总数 (递归, jpg/jpeg 不分大小写), 结果写入第三个参数的变量名:
# bench 的 -t 用它算 iqa "含 base" 口径的 base 图数 (= 总数 - 恢复图片数,
# 同 iqa.sh -b 语义); 计数较慢, 结果按数据集缓存 (DATASET_TOTAL_IMGS)。
# 注: 结果经 printf -v 回填 (而非 stdout 回显), 缓存赋值才留在当前 shell
declare -A DATASET_TOTAL_IMGS=()
total_images_into() {
    local ds="$1" dir="$2" out="$3"
    if [ -z "${DATASET_TOTAL_IMGS[$ds]:-}" ]; then
        DATASET_TOTAL_IMGS[$ds]="$(find "${dir}" -type f \
            \( -iname '*.jpg' -o -iname '*.jpeg' \) | wc -l)"
    fi
    printf -v "${out}" '%s' "${DATASET_TOTAL_IMGS[$ds]}"
}

usage() {
    echo "用法: $0 -q <iqa方法|none> [-k] [-d <数据集名>[,<数据集名>...]]"
    echo "      $0 -q <iqa方法|none> [-k] -i <数据集目录>[,<数据集目录>...]"
    echo "选项:"
    echo "  -q <方法>     IQA 方法 psnr|ssim|none (必须): psnr/ssim 在 bench 内于"
    echo "                得到还原像素后立刻内联直评 (不重编码/不落盘恢复图);"
    echo "                none = 不评估 iqa, 只跑 compress + 恢复时延;"
    echo "                alex/vgg/squeeze/diff 需落盘恢复图, 与像素级直评不兼容"
    echo "  -d <名称>     数据集名, 逗号分隔可多个 (默认: all = 全部), 可选:"
    for ds in "${ALL_DATASET_NAMES[@]}"; do
        echo "                ${ds} -> ${DATASET_PATHS[$ds]}"
    done
    echo "  -i <目录>     直接给定任意数据集目录, 逗号分隔可多个 (数据集名取目录"
    echo "                basename, 需互不相同), 与 -d 互斥; 目录内原图与派生图"
    echo "                同在一棵目录树内, 直接作为压缩输入与 iqa 原图参照"
    echo "  -k            跳过压缩, 直接对已有压缩产物 (output/compress_mode) 跑"
    echo "                恢复 bench (+ iqa); 产物只有一份, 故仅限单数据集 + 单"
    echo "                (策略, 量化) 组合, 且须与产物实际来源一致; 不产出压缩统计"
    echo "  -h            显示帮助"
    echo "说明: 对 dct / pixel / auto 三种压缩策略 x 每个数据集各执行一遍完整"
    echo "      流水线 (策略集合见脚本配置区 COMPRESS_MODES 数组); 其中"
    echo "      pixel / auto 逐个测试量化系数 DELTA_QUANT_DIV = ${QUANT_DIVS[*]}"
    echo "      (编译期宏, 每个系数全量重编一次, 结果按量化系数分目录),"
    echo "      dct 为纯无损路径不使用量化, 只跑一遍;"
    echo "      恢复为 bin/bench_abs_delta 单次冷恢复 (与 abs_delta/compass.sh 同"
    echo "      一口径): 时延止于得到还原像素, 不重编码/不落盘恢复图; iqa 在同一"
    echo "      像素产出时内联计算; 保留原图 (base) 从原 JPEG 解码出像素并实测"
    echo "环境变量:"
    echo "  EXP_DIR       结果根目录 (默认: 当前工作目录); 统计结果"
    echo "                compress_results / restore_results / iqa_results 按"
    echo "                策略/量化系数/数据集分目录, 中间产物 output"
    echo "                不分数据集 (每次运行前清空重建)"
    exit 0
}

# ==================== 主逻辑 ====================

while getopts "q:d:i:kh" opt; do
    case $opt in
        q) IQA_METHOD="$OPTARG" ;;
        d) SELECTED_RAW="$OPTARG" ;;
        i) INPUT_RAW="$OPTARG" ;;
        k) SKIP_COMPRESS=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))

# 结果根目录: 默认当前工作目录 (可用环境变量 EXP_DIR 覆盖)
EXP_DIR="$(abspath "${EXP_DIR:-$PWD}")"
if [ -z "${IQA_METHOD}" ]; then
    echo "错误: 必须指定 IQA 方法 (-q psnr|ssim|none)"
    exit 1
fi
# iqa 在 bench 内于还原像素上直评 (不落盘恢复图), 只支持 psnr|ssim;
# 单方法限制同时保证 iqa 结果仍按 <数据集>.txt 单文件落盘 (与绘图脚本一致);
# none = 跳过 iqa (bench 不传 -q/-Q/-t), 只产出恢复时延统计
case "${IQA_METHOD}" in
    psnr|ssim) IQA_ON=1 ;;
    none)      IQA_ON=0 ;;
    *)
        echo "错误: 不支持的 iqa 方法 '${IQA_METHOD}' (可选 psnr|ssim|none;"
        echo "      bench 内联直评仅支持 psnr|ssim: alex/vgg/squeeze 需落盘恢复图"
        echo "      + torch, diff 需恢复 jpg 逐字节比对; 两者均与 \"恢复止于像素,"
        echo "      不重编码不落盘\" 的口径不兼容; none = 不评估 iqa, 仅恢复时延)"
        exit 1
        ;;
esac
if [ -n "${SELECTED_RAW:-}" ] && [ -n "${INPUT_RAW:-}" ]; then
    echo "错误: -d 与 -i 不能同时指定"
    exit 1
fi

# 解析数据集: SELECTED_DATASETS 为数据集名数组, DATASET_PATH_ABS 关联各自绝对路径
SELECTED_DATASETS=()
declare -A DATASET_PATH_ABS=()
if [ -n "${INPUT_RAW:-}" ]; then
    # -i: 逗号分隔的目录列表, 数据集名取目录 basename
    IFS=',' read -r -a INPUT_DIRS <<< "${INPUT_RAW}"
    for ds_dir in "${INPUT_DIRS[@]}"; do
        ds_path="$(abspath "${ds_dir}")"
        if [ ! -d "${ds_path}" ]; then
            echo "错误: 数据集目录不存在: ${ds_path}"
            exit 1
        fi
        ds="$(basename "${ds_path}")"
        if [ -n "${DATASET_PATH_ABS[$ds]:-}" ]; then
            echo "错误: 数据集名重复 '${ds}' (多个 -i 目录的 basename 需互不相同)"
            exit 1
        fi
        SELECTED_DATASETS+=("${ds}")
        DATASET_PATH_ABS[$ds]="${ds_path}"
    done
else
    # -d: 逗号分隔展开为数组, "all" 或空 = 全部注册数据集
    if [ -n "${SELECTED_RAW:-}" ] && [ "${SELECTED_RAW}" != "all" ]; then
        IFS=',' read -r -a SELECTED_DATASETS <<< "${SELECTED_RAW}"
    else
        SELECTED_DATASETS=("${ALL_DATASET_NAMES[@]}")
    fi
    # 校验数据集名称与路径, 解析为绝对路径 (关联数组同步填充)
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
fi

# 中间产物目录: 压缩输出不按数据集保留 (空间有限), 全部数据集/策略/量化取值
# 共用一份, 由 run_compress.sh 在每次运行前清空重建 (上一轮产物不留);
# 恢复不落盘 (无 restore 目录: 恢复止于像素, 不重编码恢复 jpg)
COMPRESS_OUT="${EXP_DIR}/output/compress_mode"
# 结果根: 内部按压缩策略 x 量化系数 x 数据集分目录/分文件, 统计结果互不覆盖
COMPRESS_RESULTS_ROOT="${EXP_DIR}/compress_results"
RESTORE_RESULTS_ROOT="${EXP_DIR}/restore_results"
IQA_RESULTS_ROOT="${EXP_DIR}/iqa_results"

mkdir -p "${COMPRESS_OUT}" "${RESTORE_RESULTS_ROOT}"
if [ "${SKIP_COMPRESS}" -eq 0 ]; then      # -k 不产生压缩统计, 不建 compress_results
    mkdir -p "${COMPRESS_RESULTS_ROOT}"
fi
if [ "${IQA_ON}" -eq 1 ]; then
    mkdir -p "${IQA_RESULTS_ROOT}"
fi

# -k: 复用已有压缩产物。产物只有一份且与 (数据集, 策略, 量化) 一一对应,
# 故限制为单数据集 + 单 (策略, 量化) 组合, 并确认产物非空
if [ "${SKIP_COMPRESS}" -eq 1 ]; then
    if [ "${#SELECTED_DATASETS[@]}" -ne 1 ]; then
        echo "错误: -k 复用已有压缩产物, 只能指定一个数据集 (当前: ${SELECTED_DATASETS[*]})"
        exit 1
    fi
    _combo=0
    for _m in "${COMPRESS_MODES[@]}"; do
        if [ "${_m}" = "dct" ]; then
            _combo=$((_combo + 1))
        else
            _combo=$((_combo + ${#QUANT_DIVS[@]}))
        fi
    done
    if [ "${_combo}" -ne 1 ]; then
        echo "错误: -k 只能对应一组 (策略, 量化系数), 当前 COMPRESS_MODES=(${COMPRESS_MODES[*]})"
        echo "      QUANT_DIVS=(${QUANT_DIVS[*]}) 展开为 ${_combo} 组; 请改成产物来源的那一组"
        exit 1
    fi
    if [ -z "$(find "${COMPRESS_OUT}" -type f \
            \( -name '*.cmp' -o -name '*.jls' -o -name '*.jxl' \) -print -quit 2>/dev/null)" ]; then
        echo "错误: -k 需要已有压缩产物, 但 ${COMPRESS_OUT} 下没有 .cmp/.jls/.jxl"
        echo "      请先不带 -k 跑一次完整压缩"
        exit 1
    fi
fi

echo "压缩策略: ${COMPRESS_MODES[*]}"
echo "量化系数: pixel/auto = ${QUANT_DIVS[*]}, dct 无 (纯无损, 编译占位 ${DCT_QUANT_DIV})"
if [ "${IQA_ON}" -eq 1 ]; then
    echo "IQA 方法: ${IQA_METHOD}"
else
    echo "IQA 方法: 未启用 (-q none: 仅恢复时延)"
fi
echo "数据集:   ${SELECTED_DATASETS[*]}"
echo "结果根:   ${EXP_DIR}"
if [ "${SKIP_COMPRESS}" -eq 1 ]; then
    echo "复用产物: 是 (-k: 跳过压缩, 直接 bench ${COMPRESS_OUT})"
fi

# ---- 编译: 量化系数为编译期宏, 每轮取值变化后全量重编, 并保持 bench_abs_delta 一致 ----
# 1) image_dedup: 透传 METHOD= 让 build.sh 自动 clean (make 不跟踪宏变化,
#    换量化系数必须全量重编才能生效)
# 2) 补编 bench_abs_delta: 不带 METHOD= (build.sh 检测到 METHOD= 会 clean, 连带
#    删除上面刚编好的 image_dedup); 对象已按同一组参数编译, 此处仅编
#    bench_abs_delta.o 并链接 (恢复端据此按同一量化系数反量化)
# 3) -k: 压缩端不参与, 只做第 2 步 (bench), 不做 image_dedup 的全量重编
build_for_quant() {
    local qdiv="$1"
    if [ "${SKIP_COMPRESS}" -eq 1 ]; then
        # -k 不跑压缩: 压缩端二进制与本次无关, 只编 bench (避免多余的全量重编)
        echo "[build] 编译 bench (CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${qdiv}, 复用产物)..."
    else
        echo "[build] 编译 (METHOD=10 Compass, CHAIN_MAX_DEPTH=8, NUM_FEATURES=32, DELTA_QUANT_DIV=${qdiv})..."
        "${EXP_SCRIPTS}/build.sh" "${BUILD_FIXED_ARGS[@]}" DELTA_QUANT_DIV="${qdiv}"
    fi
    "${EXP_SCRIPTS}/build.sh" -t bench_abs_delta "${BENCH_FIXED_ARGS[@]}" \
        DELTA_QUANT_DIV="${qdiv}"
    if [ ! -x "${PROJECT_ROOT}/bin/bench_abs_delta" ]; then
        echo "错误: bench_abs_delta 编译产物缺失: ${PROJECT_ROOT}/bin/bench_abs_delta"
        exit 1
    fi
}

# ---- 外层: 压缩策略循环; pixel/auto 再套一层量化系数循环 ----
# 每种策略下对每个数据集完整跑一遍 compress -> restore bench (时延止于像素 +
# 内联 iqa); pixel/auto 的每个量化系数各跑一遍, 结果按策略/量化系数/数据集
# 分目录/分文件, 互不覆盖
for mode in "${COMPRESS_MODES[@]}"; do
    # dct 是纯无损路径 (仅 DCT_SUB), 不使用 DELTA_QUANT_DIV: 无量化维度
    # (空元素 = 该策略只跑一轮, 结果目录不带 q 一级); pixel/auto 逐量化系数测试
    if [ "${mode}" = "dct" ]; then
        MODE_QUANTS=("")
    else
        MODE_QUANTS=("${QUANT_DIVS[@]}")
    fi
    COMPRESS_RESULTS_MODE="${COMPRESS_RESULTS_ROOT}/${mode}"
    RESTORE_RESULTS_MODE="${RESTORE_RESULTS_ROOT}/${mode}"
    IQA_RESULTS_MODE="${IQA_RESULTS_ROOT}/${mode}"

    for qdiv in "${MODE_QUANTS[@]}"; do
        # 结果目录: 有量化维度的策略再分 q<量化> 一级 (不同量化系数的统计结果
        # 按量化系数分文件夹, 互不覆盖/搞混); dct 无量化维度, 直接落策略目录下
        if [ -n "${qdiv}" ]; then
            COMPRESS_RESULTS="${COMPRESS_RESULTS_MODE}/q${qdiv}"
            RESTORE_RESULTS="${RESTORE_RESULTS_MODE}/q${qdiv}"
            IQA_RESULTS="${IQA_RESULTS_MODE}/q${qdiv}"
            BUILD_QUANT="${qdiv}"
            QUANT_DESC="量化系数: ${qdiv}"
        else
            COMPRESS_RESULTS="${COMPRESS_RESULTS_MODE}"
            RESTORE_RESULTS="${RESTORE_RESULTS_MODE}"
            IQA_RESULTS="${IQA_RESULTS_MODE}"
            BUILD_QUANT="${DCT_QUANT_DIV}"
            QUANT_DESC="量化系数: 无 (dct 纯无损)"
        fi
        mkdir -p "${RESTORE_RESULTS}"
        if [ "${SKIP_COMPRESS}" -eq 0 ]; then      # -k 不产生压缩统计, 不建空目录
            mkdir -p "${COMPRESS_RESULTS}"
        fi
        if [ "${IQA_ON}" -eq 1 ]; then
            mkdir -p "${IQA_RESULTS}"
        fi

        echo ""
        echo "############################################################"
        echo "#  压缩策略: ${mode}"
        echo "#  ${QUANT_DESC}"
        echo "############################################################"

        # 编译 (量化系数为编译期宏, 每轮全量重编并保持 bench_abs_delta 一致)
        build_for_quant "${BUILD_QUANT}"

        for ds in "${SELECTED_DATASETS[@]}"; do
            DS_PATH="${DATASET_PATH_ABS[$ds]}"

            echo ""
            echo "------------------------------------------------------------"
            echo "  数据集: ${ds} (${DS_PATH})"
            echo "------------------------------------------------------------"

            # 压缩: 输入即自恰数据集本身 (EXP_STATS_DIR 把压缩实验日志重定向到
            # compress_results/<策略>/[q<量化>/]<数据集>/, 统计结果按量化系数分
            # 目录; 压缩产物为中间产物, run_compress.sh 会先清空输出目录, 不按
            # 数据集保留); -k 时整段跳过, 直接复用已有产物
            if [ "${SKIP_COMPRESS}" -eq 1 ]; then
                echo "[compress] 跳过 (-k: 复用已有产物)"
            else
                echo "[compress] ${ds} (策略: ${mode}, ${QUANT_DESC})"
                EXP_STATS_DIR="${COMPRESS_RESULTS}/${ds}" \
                    "${EXP_SCRIPTS}/run_compress.sh" -d "${DS_PATH}" -o "${COMPRESS_OUT}" -m "${mode}"
            fi

            # 恢复 (+ iqa): bench_abs_delta 逐 cmp 冷恢复 (与
            # abs_delta/compass.sh 完全同口径), 单次恢复在重编码前的内存
            # 还原像素上完成: 恢复时延采样 (止于得到像素, 不重编码/不落盘);
            # -q psnr|ssim 时同一次恢复额外内联计算 iqa (同一还原像素 Y 平面
            # vs 原图解码 Y 平面), -q none 则不传 -q/-Q/-t, 只出恢复时延;
            # 保留原图 (base) 从原 JPEG 解码出像素并计时, 计入 [含 base] /
            # [仅 base]。-t 传数据集总图片数, iqa 含 base 口径据此反推 base 张数
            bench_or=(-r "${RESTORE_RESULTS}/${ds}.txt" \
                      -C "${RESTORE_RESULTS}/${ds}_samples.csv")
            if [ "${IQA_ON}" -eq 1 ]; then
                total_images_into "${ds}" "${DS_PATH}" DS_TOTAL_N
                bench_or+=(-q "${IQA_METHOD}" \
                           -Q "${IQA_RESULTS}/${ds}.txt" \
                           -t "${DS_TOTAL_N}")
                echo "[restore/bench + iqa] ${ds} (策略: ${mode}, ${QUANT_DESC})"
            else
                echo "[restore/bench] ${ds} (策略: ${mode}, ${QUANT_DESC})"
            fi
            (cd "${PROJECT_ROOT}" && ./bin/bench_abs_delta \
                -d "${COMPRESS_OUT}" \
                -i "${DS_PATH}" \
                "${bench_or[@]}")
            echo "  结果: ${RESTORE_RESULTS}/${ds}.txt (+ ${ds}_samples.csv)" \
                 "恢复时延, 含 base / 不含 base / 仅 base, 均到像素"
            if [ "${IQA_ON}" -eq 1 ]; then
                echo "  结果: ${IQA_RESULTS}/${ds}.txt (iqa/${IQA_METHOD}, 还原像素直评)"
            fi
        done
    done
done

echo ""
echo "============================================================"
echo "  全部完成! 结果位于 ${EXP_DIR}"
if [ "${IQA_ON}" -eq 1 ]; then
    echo "  (compress_results / restore_results / iqa_results 下按"
    echo "   <策略>/q<量化>/<数据集> 分目录, dct 无 q<量化> 一级;"
    echo "   恢复不重编码/不落盘, 时延止于得到像素, iqa 内联直评)"
else
    echo "  (compress_results / restore_results 下按"
    echo "   <策略>/q<量化>/<数据集> 分目录, dct 无 q<量化> 一级;"
    echo "   恢复不重编码/不落盘, 时延止于得到像素; iqa 已关闭 (-q none))"
fi
if [ "${SKIP_COMPRESS}" -eq 1 ]; then
    echo "  (-k: 本次未跑压缩, compress_results 未更新, 仅有恢复统计)"
fi
echo "============================================================"
