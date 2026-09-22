#!/bin/bash
#
# IQA 统一评估脚本 - 支持多种图像质量评估方法
#
# 用法:
#   ./run_iqa.sh -i <input_dir> -o <original_dir> -m <method>[,<method>...] [-b <总图片数>]
#
# 方法:
#   psnr, ssim          - C 实现的 IQA (iqa/bin/iqa); 逗号分隔可多个,
#                         共用同一次灰度解码同时计算 (如 -m psnr,ssim)
#   alex, vgg, squeeze  - Python LPIPS (iqa/lpips_torch.py)
#   diff                - diff 逐文件比对原始 JPEG 二进制
#
# 示例:
#   ./run_iqa.sh -i test/restore/exp1 -o test/input -m psnr
#   ./run_iqa.sh -i test/restore/exp1 -o test/input -m alex
#   ./run_iqa.sh -i test/restore/exp1 -o test/input -m diff
#   ./run_iqa.sh -i test/restore/exp1 -o test/input -m psnr -v
#   ./run_iqa.sh -i test/restore/exp1 -o test/input -m psnr -b 204408
#
# 箱线图数据: 打分方法 (psnr/ssim/alex/vgg/squeeze) 额外输出两套口径
# (同 bench_restore 的 含 base / 不含 base):
#   失真样本数及失真值明细 (按固定阈值划分, 非离群点算法: psnr<20 dB; ssim<0.8; lpips>0.3)
#   及非失真样本的 最大值/最小值/1%分位/10%分位/25%分位/中位值/75%分位/90%分位/99%分位/平均值
#   psnr 统计封顶: 大于 100 dB 的值按 100 dB 计入 (与完全相同样本的返回值一致)
#   口径一 (原有): 仅被压缩 (非base) 图, 即 cmp 恢复出的图
#   口径二 (追加): 另计 base 图 (仅作 base 的未压缩图, 无差量、不产生 cmp,
#     完全无损) — 按无损分值计入: psnr=100 dB, ssim=1, lpips=0。
#     base 图数两种来源:
#       -b 总图片数: base 图不产生 cmp、恢复阶段也不输出, 按下式反推:
#           base 图数 = 总图片数 - 恢复图片数 (input 目录的 jpg/jpeg 数 = 非base 数)
#         适用于恢复目录只含被压缩图的实验 (主项目 dedup 系方法);
#         未给 -b 时按 base 0 张计, 两节箱线图数据完全相同 (仅为保持输出格式)
#       -B (逐位一致识别): 恢复图与原图逐位一致的文件即 base (压缩端回退
#         保留原 JPEG 字节、未真正压缩的图, 如 recompress 系方法), 打分时
#         跳过 base 解码, base 按无损计入口径二。适用于恢复目录含全部图片
#         的实验 (此时 总图片数-恢复图片数 恒为 0, -b 路线失效);
#         -b 与 -B 同时给出时 -B 优先; diff 方法忽略两者
#     -c <清单文件>: 显式给出 "真正被压缩" 的图片清单。dlpr/mlic 等方法压缩
#       产物不小于原图时会回退保留原 JPEG, 恢复输出因此混入未压缩图 —— 此时
#       恢复图片数恒等于总图片数, -b 的 "总数 - 恢复数" 推算恒得 base 0, 两套
#       口径都会被回退图 (= 原图, 满分) 拉高。清单接受 abs_delta 的
#       per_image.csv (取 rel 列) 或每行一个压缩产物 rel 的纯文本, 后缀统一
#       折算为恢复输出的 .jpg。给出时:
#         真正压缩图数 = 清单行数; base 图数 = 恢复图片数 - 真正压缩图数;
#         口径一只统计清单内图片 (不带 base), 汇总区另补一行
#         "均值 (仅真正压缩图, 不带 base 口径)"; 与 -b 同时给出时以 -c 为准
# 脚本末尾额外输出本次运行的总耗时 (墙钟时间)
#

set -euo pipefail

# 总运行时间计时起点 (纳秒)
RUN_START_NS="$(date +%s%N 2>/dev/null || echo 0)"

# 脚本位于 exp_scripts/, 项目根目录为其上一级
SCRIPT_PATH="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IQA_SRC_DIR="${PROJECT_ROOT}/iqa"
IQA_BIN_DIR="${PROJECT_ROOT}/iqa/bin"
IQA_BIN="${IQA_BIN_DIR}/iqa"
IQA_BUILD_STAMP="${IQA_BIN_DIR}/.build_flags"
JPEG_TURBO_DIR="${PROJECT_ROOT}/libjpeg-turbo-1.5.2/install-simd"

# LPIPS 类方法 (alex/vgg/squeeze) 使用的 Python 解释器: 需带 torch/torchvision/lpips,
# 默认 python3; 可用环境变量 IQA_PYTHON 覆盖 (如 conda 环境中的解释器路径)
IQA_PYTHON="${IQA_PYTHON:-python3}"

INPUT_DIR=""
ORIG_DIR=""
METHOD=""
METHODS=()                  # -m 逗号分隔展开; psnr/ssim 一次解码同时计算
TOTAL_IMGS=""               # -b: 数据集总图片数 (空 = 不给, 不计 base)
BASE_BYTES=0                # -B: 恢复图与原图逐位一致即 base (压缩端回退未压缩)
COMP_CSV=""                 # -c: 真正压缩图清单 (per_image.csv / rel 文本)
TMP_RELS=""                 # -c 解析出的 rel 列表 (临时文件)
TMP_COMPLIST=""             # -c 的 grep -F 锚定模式 (临时文件)
TMP_SRC=""                  # -c 时过滤后的逐文件分值行 (临时文件)
VERBOSE=0
SCORES_FILE=""              # -S: 复用已有逐文件分值 (跳过解码, 仅供 psnr/ssim)
SUMMARY_TPL=""              # -Q: 汇总输出路径模板 (%s = 方法名)
DUMP_SCORES=""              # -D: 仅跑 C 打分并写逐图分值 (分片并行用)
BUILD_ONLY=0                # -K: 只编译 C 打分工具后退出

usage() {
    echo "用法: $0 -i <input_dir> -o <original_dir> -m <method>[,<method>...] [-b <总图片数> | -B | -c <压缩清单>] [-v] [-Q <模板>]"
    echo ""
    echo "选项:"
    echo "  -i <目录>    待评估图片目录 (例如 restore 输出目录)"
    echo "  -o <目录>    原始图片目录 (ground truth)"
    echo "  -m <方法>    IQA 方法, 逗号分隔可多个: psnr | ssim | alex | vgg | squeeze | diff"
    echo "               psnr/ssim 合并为一次解码同时计算"
    echo "  -Q <模板>    汇总输出路径模板 (%s 代入方法名), 例如 .../%s/summary.txt"
    echo "  -S <文件>    使用已有逐文件分值 (psnr/ssim; 跳过解码, 内部使用)"
    echo "  -b <总图片数> 数据集总图片数 (仅 \"含 base\" 口径的箱线图数据用)。给了则"
    echo "                base 图数 = 总图片数 - 恢复图片数 (input 目录的 jpg/jpeg"
    echo "                数, 即非 base 图数), base 图按无损计入 (psnr=100 dB,"
    echo "                ssim=1, lpips=0); 不给则不含 base (两节统计完全相同,"
    echo "                仅为保持输出格式); 适用于恢复目录只含被压缩图的实验;"
    echo "                -b 只影响打分方法, diff 忽略"
    echo "  -B           恢复图与原图逐位一致的文件记为 base (压缩端回退保留原"
    echo "                JPEG 字节、未真正压缩的图, 如 recompress 系方法), 打分"
    echo "                方法跳过 base 解码, base 按无损计入 \"含 base\" 口径;"
    echo "                适用于恢复目录含全部图片的实验 (此时 -b 反推恒得 0);"
    echo "                与 -b 同时给出时 -B 优先; diff 忽略"
    echo "  -c <清单文件> 真正被压缩的图片清单: abs_delta 的 per_image.csv 或每行"
    echo "                一个压缩产物 rel 的文本 (后缀折算为 .jpg)。dlpr/mlic 等"
    echo "                回退流程的恢复输出混有未压缩图, 恢复图片数 = 总图片数,"
    echo "                -b 推算失效; 给出时 base 图数 = 恢复图片数 - 清单行数,"
    echo "                口径一仅统计清单内图片 (优先于 -b)"
    echo "  -v           详细输出 (每个文件的 IQA 值)"
    echo "  -h           帮助"
    echo ""
    echo "箱线图数据 (psnr/ssim/alex/vgg/squeeze 自动输出两套口径):"
    echo "  失真样本: psnr<20 dB; ssim<0.8; lpips>0.3 (固定阈值, 非离群点算法)"
    echo "  psnr 统计封顶: >100 dB 的值按 100 dB 计入"
    echo "  失真值明细: 输出全部失真样本分值 (升序, 供作图标记)"
    echo "  非失真样本: 最大值/最小值/1%分位/10%分位/25%分位/中位值/75%分位/90%分位/99%分位/平均值"
    echo "  口径一: 仅被压缩 (非base) 图 (原有); 口径二: 另计 base 图 (-b 总图片数反推或 -B 逐位一致识别, 按无损计)"
    echo ""
    echo "示例:"
    echo "  $0 -i test/restore/exp1 -o test/input -m psnr"
    echo "  $0 -i test/restore/exp1 -o test/input -m ssim"
    echo "  $0 -i test/restore/exp1 -o test/input -m alex"
    echo "  $0 -i test/restore/exp1 -o test/input -m diff"
    echo "  $0 -i test/restore/exp1 -o test/input -m psnr -b 204408"
    echo "  $0 -i test/restore/exp1 -o test/input -m psnr -B"
    exit 0
}

while getopts "i:o:m:b:c:BvQ:S:D:Kh" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        o) ORIG_DIR="$OPTARG" ;;
        m) METHOD="$OPTARG" ;;
        b) TOTAL_IMGS="$OPTARG" ;;
        c) COMP_CSV="$OPTARG" ;;
        B) BASE_BYTES=1 ;;
        v) VERBOSE=1 ;;
        Q) SUMMARY_TPL="$OPTARG" ;;
        S) SCORES_FILE="$OPTARG" ;;
        D) DUMP_SCORES="$OPTARG" ;;
        K) BUILD_ONLY=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done

if [ "${BUILD_ONLY}" != 1 ] \
    && { [ -z "${INPUT_DIR}" ] || [ -z "${ORIG_DIR}" ] || [ -z "${METHOD}" ]; }; then
    echo "错误: -i, -o, -m 均为必选参数"
    usage
fi

# 将传入的相对路径转为绝对路径: 脚本随后会 cd 到项目根, 否则按调用时的
# 工作目录给出的相对路径会被重新解释, 导致目录不存在
_abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "${PWD}/$1" ;;
    esac
}
INPUT_DIR="$(_abs_path "${INPUT_DIR}")"
ORIG_DIR="$(_abs_path "${ORIG_DIR}")"
if [ -n "${COMP_CSV}" ]; then
    COMP_CSV="$(_abs_path "${COMP_CSV}")"
fi

# 参考图路径解析 (后缀回退): 恢复输出统一写成 .jpg, 而原图可能是
# .jpeg/.JPG 等后缀 (见 pxdedup/restore.c: 去扩展名 + .jpg), 只按同名
# 查找会把这类图误判为 "原图缺失"。同名找不到时, 在 rel 所在目录下按
# 去后缀同名 (后缀为 jpg/jpeg, 不分大小写) 再找一次; 找不到回显空串。
resolve_orig() {
    local orig_dir="$1" rel="$2" cand d stem b bn nb ext n
    cand="${orig_dir}/${rel}"
    if [ -f "${cand}" ]; then
        printf '%s\n' "${cand}"
        return 0
    fi
    d="$(dirname "${rel}")"
    b="$(basename "${rel}")"
    stem="${b%.*}"
    for n in "${orig_dir}/${d}"/*; do
        [ -f "${n}" ] || continue
        bn="$(basename "${n}")"
        nb="${bn%.*}"
        ext="${bn##*.}"
        [ "${nb}" = "${stem}" ] || continue
        case "${ext,,}" in
            jpg|jpeg) printf '%s\n' "${n}"; return 0 ;;
        esac
    done
    return 0
}

cd "${PROJECT_ROOT}"

# ---- 编译 IQA C 工具 (psnr/ssim 需要) ----
compile_iqa() {
    echo "[build] 编译 iqa ..."
    mkdir -p "${IQA_BIN_DIR}"

    # IQA_DEBUG_PER_IMAGE: 始终输出逐文件分值, 供本脚本统计箱线图数据
    local cflags="-Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE -DIQA_DEBUG_PER_IMAGE -I${IQA_SRC_DIR} -I${JPEG_TURBO_DIR}/include"

    local ldflags="-L${JPEG_TURBO_DIR}/lib -Wl,-rpath,\$ORIGIN/../../${JPEG_TURBO_DIR#${PROJECT_ROOT}/}/lib -ljpeg -lm"

    gcc ${cflags} -o "${IQA_BIN}" \
        "${IQA_SRC_DIR}/main.c" \
        "${IQA_SRC_DIR}/iqa_psnr.c" \
        "${IQA_SRC_DIR}/iqa_ssim.c" \
        ${ldflags} 2>&1

    echo "IQA_DEBUG_PER_IMAGE" > "${IQA_BUILD_STAMP}"
    echo "      编译完成: ${IQA_BIN}"
}

# 按需编译 C 打分工具 (psnr/ssim)
ensure_iqa_bin() {
    local need=0
    if [ ! -f "${IQA_BIN}" ] \
        || [ "${IQA_SRC_DIR}/main.c" -nt "${IQA_BIN}" ] \
        || [ "${IQA_SRC_DIR}/iqa_psnr.c" -nt "${IQA_BIN}" ] \
        || [ "${IQA_SRC_DIR}/iqa_ssim.c" -nt "${IQA_BIN}" ]; then
        need=1
    fi
    if [ ! -f "${IQA_BUILD_STAMP}" ] \
        || [ "$(cat "${IQA_BUILD_STAMP}" 2>/dev/null)" != "IQA_DEBUG_PER_IMAGE" ]; then
        need=1
    fi
    if [ "${need}" = 1 ]; then
        compile_iqa
    fi
}

# -K: 仅编译 C 工具 (供并行分片在启动前统一预编译, 避免并发编译)
if [ "${BUILD_ONLY}" = 1 ]; then
    ensure_iqa_bin
    exit 0
fi

# ---- 参数校验 ----
if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: input 目录不存在: ${INPUT_DIR}"
    exit 1
fi
if [ ! -d "${ORIG_DIR}" ]; then
    echo "错误: original 目录不存在: ${ORIG_DIR}"
    exit 1
fi

# ---- 方法列表解析/去重 ----
IFS=',' read -r -a _RAW_METHODS <<< "${METHOD}"
METHODS=()
for _m in "${_RAW_METHODS[@]}"; do
    _m="${_m// /}"
    _m="${_m//$'\t'/}"
    [ -z "${_m}" ] && continue
    case "${_m}" in
        psnr|ssim|alex|vgg|squeeze|diff) ;;
        *)
            echo "错误: 未知方法 '${_m}' (支持: psnr, ssim, alex, vgg, squeeze, diff)"
            exit 1
            ;;
    esac
    _dup=0
    for _x in ${METHODS[@]+"${METHODS[@]}"}; do
        [ "${_x}" = "${_m}" ] && _dup=1
    done
    [ "${_dup}" = 1 ] && continue
    METHODS+=("${_m}")
done
if [ ${#METHODS[@]} -eq 0 ]; then
    echo "错误: -m 未指定有效方法"
    exit 1
fi
METHOD="${METHODS[0]}"

# -D: 只跑 C 打分并把“逐图分值 + 汇总块”写到文件 (分片并行用), 不做统计
if [ -n "${DUMP_SCORES}" ]; then
    if [ -n "${SCORES_FILE}" ]; then
        echo "错误: -D 与 -S 不能同时使用"
        exit 1
    fi
    for _m in "${METHODS[@]}"; do
        case "${_m}" in
            psnr|ssim) ;;
            *) echo "错误: -D 仅支持 psnr/ssim (收到 ${_m})"; exit 1 ;;
        esac
    done
    ensure_iqa_bin
    mkdir -p "$(dirname "${DUMP_SCORES}")"
    _base_arg=()
    [ "${BASE_BYTES}" = 1 ] && _base_arg=(--base-bytes)
    _csv="$(IFS=,; echo "${METHODS[*]}")"
    "${IQA_BIN}" "${ORIG_DIR}" "${INPUT_DIR}" "${_csv}" \
        ${_base_arg[@]+"${_base_arg[@]}"} > "${DUMP_SCORES}"
    exit 0
fi

# -S 复用分值仅支持单个 psnr/ssim
if [ -n "${SCORES_FILE}" ]; then
    if [ ${#METHODS[@]} -ne 1 ]; then
        echo "错误: -S 一次只能复用一个方法的分值"
        exit 1
    fi
    case "${METHOD}" in
        psnr|ssim) ;;
        *) echo "错误: -S 仅支持 psnr/ssim"; exit 1 ;;
    esac
    if [ ! -f "${SCORES_FILE}" ]; then
        echo "错误: -S 分值文件不存在: ${SCORES_FILE}"
        exit 1
    fi
fi

# ---- 多方法: psnr/ssim 合并为一次解码; 其他方法各自执行 ----
# 父进程只负责 C 方法的一次性解码与调度, 汇总仍由子进程按单方法生成
if [ ${#METHODS[@]} -gt 1 ]; then
    C_METHODS=()
    for _m in "${METHODS[@]}"; do
        case "${_m}" in
            psnr|ssim) C_METHODS+=("${_m}") ;;
        esac
    done

    TMP_SCORES=""
    TMP_SCORE_DIR=""
    _wall_s=""
    if [ ${#C_METHODS[@]} -gt 0 ]; then
        ensure_iqa_bin
        TMP_SCORES="$(mktemp)"
        _base_arg=()
        [ "${BASE_BYTES}" = 1 ] && _base_arg=(--base-bytes)
        _csv="$(IFS=,; echo "${C_METHODS[*]}")"
        _t0="$(date +%s%N 2>/dev/null || echo 0)"
        "${IQA_BIN}" "${ORIG_DIR}" "${INPUT_DIR}" "${_csv}" \
            ${_base_arg[@]+"${_base_arg[@]}"} > "${TMP_SCORES}"
        _t1="$(date +%s%N 2>/dev/null || echo 0)"
        _wall_s="$(awk -v a="${_t0}" -v b="${_t1}" \
            'BEGIN { if (a <= 0 || b <= 0 || b < a) print ""; else printf "%.2f", (b - a) / 1e9 }')"
        # 拆成每个方法一份: 逐图分值 + 该方法的汇总块 (以 #METHOD 分段)
        TMP_SCORE_DIR="$(mktemp -d)"
        for _m in "${C_METHODS[@]}"; do
            _sf="${TMP_SCORE_DIR}/${_m}.scores"
            grep -E "  ${_m} = " "${TMP_SCORES}" > "${_sf}" || true
            awk -v want="${_m}" '
                /^#METHOD / { cur = $2; next }
                cur == want { print }
            ' "${TMP_SCORES}" >> "${_sf}"
        done
    fi

    if [ -n "${SUMMARY_TPL}" ]; then
        case "${SUMMARY_TPL}" in
            *%s*) ;;
            *) echo "错误: 多方法时 -Q 模板必须包含 %s"; exit 1 ;;
        esac
    fi

    for _m in "${METHODS[@]}"; do
        _args=(-i "${INPUT_DIR}" -o "${ORIG_DIR}" -m "${_m}")
        [ -n "${TOTAL_IMGS}" ] && _args+=(-b "${TOTAL_IMGS}")
        [ "${BASE_BYTES}" = 1 ] && _args+=(-B)
        [ -n "${COMP_CSV}" ] && _args+=(-c "${COMP_CSV}")
        [ "${VERBOSE}" = 1 ] && _args+=(-v)
        _is_c=0
        for _x in "${C_METHODS[@]}"; do
            [ "${_x}" = "${_m}" ] && _is_c=1
        done
        if [ "${_is_c}" = 1 ]; then
            _args+=(-S "${TMP_SCORE_DIR}/${_m}.scores")
        fi

        if [ -n "${SUMMARY_TPL}" ]; then
            _target="${SUMMARY_TPL//%s/${_m}}"
            mkdir -p "$(dirname "${_target}")"
            if [ "${_is_c}" = 1 ] && [ -n "${_wall_s}" ]; then
                IQA_WALL_S="${_wall_s}" \
                    "${SCRIPT_PATH}" "${_args[@]}" > "${_target}"
            else
                "${SCRIPT_PATH}" "${_args[@]}" > "${_target}"
            fi
            echo "  结果: ${_target}"
        else
            echo ""
            echo "============================================================"
            echo "  方法: ${_m}"
            echo "============================================================"
            if [ "${_is_c}" = 1 ] && [ -n "${_wall_s}" ]; then
                IQA_WALL_S="${_wall_s}" "${SCRIPT_PATH}" "${_args[@]}"
            else
                "${SCRIPT_PATH}" "${_args[@]}"
            fi
        fi
    done
    if [ -n "${TMP_SCORES}" ]; then
        rm -f "${TMP_SCORES}"
    fi
    if [ -n "${TMP_SCORE_DIR}" ]; then
        rm -rf "${TMP_SCORE_DIR}"
    fi
    exit 0
fi

# ---- -c 压缩图清单解析: 逐行折算为恢复输出 rel (压缩产物后缀 -> .jpg) ----
# 接受 per_image.csv (首行 "rel,..." 表头, 取 rel 列) 或每行一个 rel 的纯文本
if [ -n "${COMP_CSV}" ]; then
    if [ ! -f "${COMP_CSV}" ]; then
        echo "错误: 压缩图清单不存在: ${COMP_CSV}"
        exit 1
    fi
    TMP_RELS="$(mktemp)"
    TMP_COMPLIST="$(mktemp)"
    if head -n 1 "${COMP_CSV}" | grep -q '^rel[,.]'; then
        tail -n +2 "${COMP_CSV}"
    else
        cat "${COMP_CSV}"
    fi | cut -d, -f1 | sed -e 's/\r$//' -e 's/[[:space:]]*$//' \
        -e '/^$/d' -e 's|\.[^./]*$|.jpg|' | LC_ALL=C sort -u > "${TMP_RELS}"
    COMP_N="$(wc -l < "${TMP_RELS}")"
    if [ "${COMP_N}" -eq 0 ]; then
        echo "错误: 压缩图清单为空: ${COMP_CSV}"
        exit 1
    fi
    # grep -F 锚定模式 (行首两空格 + rel + 两空格): 逐文件行格式为
    # "  <rel><补位空格>  <方法> = <值>", 锚定后 rel 互为前缀也不会误匹配
    sed -e 's|^|  |' -e 's|$|  |' "${TMP_RELS}" > "${TMP_COMPLIST}"
fi

# ---- 单方法: 编译/依赖检查 ----
case "${METHOD}" in
    psnr|ssim)
        if [ -z "${SCORES_FILE}" ]; then
            ensure_iqa_bin
        fi
        ;;
    alex|vgg|squeeze)
        if ! command -v "${IQA_PYTHON}" &> /dev/null; then
            echo "错误: 需要 Python 解释器 (${IQA_PYTHON}, 可用 IQA_PYTHON 指定)"
            exit 1
        fi
        ;;
    diff)
        ;;
esac

# ---- 单方法 -Q: 汇总写入模板指定文件 ----
if [ -n "${SUMMARY_TPL}" ]; then
    _target="${SUMMARY_TPL//%s/${METHOD}}"
    mkdir -p "$(dirname "${_target}")"
    exec > "${_target}"
fi

# ---- 统计输入 (递归遍历所有子目录): 恢复图片数 = 非 base 图数 ----
IMG_COUNT=$(find "${INPUT_DIR}" \( -iname '*.jpg' -o -iname '*.jpeg' \) | wc -l)

# ---- base 图数 (仅作 base 的未压缩图, 供 "含 base" 口径; 仅打分方法使用) ----
# base 图无差量、不产生 cmp, 恢复阶段不会输出, 故需调用方显式给出总图片数
# (-b) 才能算出: base = 总图片数 - 恢复图片数 (input 目录图片数)。
# 不给 -b 则按 base 0 张计 (两节箱线图数据完全相同, 仅为保持输出格式)。
BASE_N=0
BASE_SRC=""
case "${METHOD}" in
    psnr|ssim|alex|vgg|squeeze)
        if [ "${BASE_BYTES}" = 1 ]; then
            # -B: base 张数由打分工具逐位比对得出 (执行后回填), -b 弃用
            BASE_SRC=""
        elif [ -n "${COMP_CSV}" ]; then
            # -c 显式清单: base = 恢复图片数 - 真正压缩图数 (回退流程的恢复
            # 输出含未压缩图, 恢复图片数 = 总图片数, "总数 - 恢复数" 恒得 0)
            if [ "${COMP_N}" -gt "${IMG_COUNT}" ]; then
                echo "错误: 清单压缩图数 ${COMP_N} 超过恢复图片数 ${IMG_COUNT}: ${COMP_CSV}"
                exit 1
            fi
            if [ -n "${TOTAL_IMGS}" ]; then
                echo "警告: -b 与 -c 同时给出, 按 -c 清单计算 base, -b 忽略" >&2
            fi
            BASE_N=$((IMG_COUNT - COMP_N))
            BASE_SRC="恢复图片数 ${IMG_COUNT} - 真正压缩图数 ${COMP_N} (-c 清单) = ${BASE_N}"
        elif [ -z "${TOTAL_IMGS}" ]; then
            BASE_SRC="未指定总图片数 (-b), 按 base 0 张计"
        else
            case "${TOTAL_IMGS}" in
                ''|*[!0-9]*)
                    echo "错误: 总图片数必须为非负整数: ${TOTAL_IMGS}"
                    exit 1
                    ;;
            esac
            if [ "${TOTAL_IMGS}" -lt "${IMG_COUNT}" ]; then
                echo "警告: 总图片数 ${TOTAL_IMGS} 小于恢复图片数 ${IMG_COUNT}, 按 base 0 张计"
                BASE_SRC="总图片数 ${TOTAL_IMGS} < 恢复图片数 ${IMG_COUNT}, 按 base 0 张计"
            else
                BASE_N=$((TOTAL_IMGS - IMG_COUNT))
                BASE_SRC="-b ${TOTAL_IMGS} (总图片数) - ${IMG_COUNT} (恢复图片数) = ${BASE_N}"
            fi
        fi
        ;;
esac

echo ""
echo "============================================================"
echo "  IQA 评估"
echo "============================================================"
echo "  方法:        ${METHOD}"
echo "  input 目录:  ${INPUT_DIR}"
echo "  original 目录: ${ORIG_DIR}"
echo "  文件数量:    ${IMG_COUNT}"
if [ -n "${COMP_CSV}" ]; then
    echo "  真正压缩图:  ${COMP_N} (-c ${COMP_CSV}; 其余 ${BASE_N} 张为回退未压缩图)"
fi
if [ "${BASE_BYTES}" = 1 ]; then
    echo "  base 识别:   恢复图与原图逐位一致即 base (-B: 压缩端回退保留原"
    echo "               JPEG 字节、未真正压缩的图, 打分跳过 base 解码, 按无损"
    echo "               计入含 base 口径; 张数执行后统计)"
elif [ -n "${BASE_SRC}" ]; then
    echo "  base 图数:   ${BASE_N} (仅作 base 的未压缩图, 按无损计入含 base 口径;"
    echo "               来源: ${BASE_SRC})"
fi
echo "============================================================"
echo ""

if [ "${IMG_COUNT}" -eq 0 ]; then
    echo "错误: input 目录中没有 jpg 文件"
    exit 1
fi

# ---- 执行 ----
# 逐文件分值捕获到临时文件, 供箱线图数据统计
TMP_OUT="$(mktemp)"
TMP_SORTED="$(mktemp)"
trap 'rm -f "${TMP_OUT}" "${TMP_SORTED}" ${TMP_RELS:+"${TMP_RELS}"} ${TMP_COMPLIST:+"${TMP_COMPLIST}"} ${TMP_SRC:+"${TMP_SRC}"}' EXIT

if [ -n "${SCORES_FILE}" ]; then
    # -S: 复用父进程一次解码得到的“逐图分值 + 汇总块”, 仅做统计, 不再解码
    # (父进程按方法拆分, 因此这里无需再按方法过滤)
    cp "${SCORES_FILE}" "${TMP_OUT}"
    if [ "${VERBOSE}" = 1 ]; then
        cat "${TMP_OUT}"
    else
        grep -v ' = ' "${TMP_OUT}" || true
    fi
else
case "${METHOD}" in
    psnr|ssim)
        base_arg=()
        [ "${BASE_BYTES}" = 1 ] && base_arg=(--base-bytes)
        if [ "${VERBOSE}" = 1 ]; then
            "${IQA_BIN}" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" \
                ${base_arg[@]+"${base_arg[@]}"} | tee "${TMP_OUT}"
        else
            # 逐文件分值写入临时文件供统计, 界面仅显示汇总
            "${IQA_BIN}" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" \
                ${base_arg[@]+"${base_arg[@]}"} > "${TMP_OUT}"
            grep -v ' = ' "${TMP_OUT}" || true
        fi
        ;;
    alex|vgg|squeeze)
        # 始终输出逐文件分值 (--verbose) 供统计; 非 verbose 时过滤显示
        base_arg=()
        [ "${BASE_BYTES}" = 1 ] && base_arg=(--base-bytes)
        if [ "${VERBOSE}" = 1 ]; then
            "${IQA_PYTHON}" "${IQA_SRC_DIR}/lpips_torch.py" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" --verbose \
                ${base_arg[@]+"${base_arg[@]}"} | tee "${TMP_OUT}"
        else
            "${IQA_PYTHON}" "${IQA_SRC_DIR}/lpips_torch.py" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" --verbose \
                ${base_arg[@]+"${base_arg[@]}"} > "${TMP_OUT}"
            grep -v ' = ' "${TMP_OUT}" || true
        fi
        ;;
    diff)
        if [ "${BASE_BYTES}" = 1 ]; then
            echo "  注: -B 对 diff 忽略 (diff 的逐位比对自身已区分: 相同 = 回退未压缩)"
        fi
        total=0
        same=0
        diff_count=0
        missing=0

        # 递归遍历 INPUT_DIR, 参考图按相同子目录路径在 ORIG_DIR 下查找
        # (后缀回退: 原图可能是 .jpeg/.JPG, 见 resolve_orig)
        while IFS= read -r f; do
            [ -f "$f" ] || continue
            rel="${f#"${INPUT_DIR}"/}"
            orig="$(resolve_orig "${ORIG_DIR}" "${rel}")"
            total=$((total + 1))

            if [ -z "${orig}" ]; then
                if [ "${VERBOSE}" = 1 ]; then
                    echo "  [跳过] ${rel} (原图缺失)"
                fi
                missing=$((missing + 1))
                continue
            fi

            if diff -q "$f" "$orig" > /dev/null 2>&1; then
                [ "${VERBOSE}" = 1 ] && echo "  ${rel}: 相同"
                same=$((same + 1))
            else
                [ "${VERBOSE}" = 1 ] && echo "  ${rel}: 不同"
                diff_count=$((diff_count + 1))
            fi
        done < <(find "${INPUT_DIR}" -type f \( -iname '*.jpg' -o -iname '*.jpeg' \) | sort)

        echo ""
        echo "  汇总: ${total} 文件, ${same} 相同, ${diff_count} 不同, ${missing} 跳过"
        ;;
esac
fi

# ---- -B: 从工具输出提取 base 张数 (恢复图与原图逐位一致, 执行后回填) ----
if [ "${BASE_BYTES}" = 1 ]; then
    case "${METHOD}" in
        psnr|ssim|alex|vgg|squeeze)
            BASE_N="$(LC_ALL=C sed -n 's/^  base 图 (与原图逐位一致, 记为 base): \([0-9]\{1,\}\) 张$/\1/p' "${TMP_OUT}" | head -1)"
            BASE_N="${BASE_N:-0}"
            BASE_SRC="恢复图与原图逐位一致 (-B): ${BASE_N} 张 (压缩端回退保留原 JPEG 字节)"
            echo ""
            echo "  base 图数:   ${BASE_N} (未真正压缩, 打分时跳过, 按无损计入含 base 口径)"
            echo "               来源: ${BASE_SRC}"
            ;;
    esac
fi

# ---- 箱线图数据统计 ----
# 失真区域按固定阈值划分 (非离群点算法):
#   psnr < 20 dB / ssim < 0.8 / lpips > 0.3 记为失真值, 不参与箱线图统计
# 两套口径: 口径一仅被压缩 (非base) 图 (原有); 口径二另计 base 图 —
# base 无差量、不产生 cmp, 完全无损, 按无损分值 BASE_VAL 计入
# (psnr=100 dB / ssim=1 / lpips=0, 即各方法的 "完全一致" 返回值)
PSNR_CAP=""
BASE_VAL=""
case "${METHOD}" in
    psnr)             DISTORT_MODE="lt"; DISTORT_THR="20";  DISTORT_UNIT=" dB"; PSNR_CAP="100 dB"; BASE_VAL="100" ;;
    ssim)             DISTORT_MODE="lt"; DISTORT_THR="0.8"; DISTORT_UNIT="";     BASE_VAL="1" ;;
    alex|vgg|squeeze) DISTORT_MODE="gt"; DISTORT_THR="0.3"; DISTORT_UNIT="";     BASE_VAL="0" ;;
    *)                DISTORT_MODE="" ;;
esac

# 口径一 (箱线图第一节) 标题: -c 时点明 "仅真正压缩图 (不带 base)"
BOX1_TITLE="箱线图数据 (失真区域按固定阈值划分, 非离群点算法)"
if [ -n "${COMP_CSV}" ]; then
    BOX1_TITLE="箱线图数据 (不带 base 口径: 仅真正压缩图)"
fi

if [ -n "${DISTORT_MODE}" ]; then
    # 从逐文件行 "  <file>  <method> = <value>[ unit]" 提取分值并升序排序
    # -c 时仅保留清单内 (真正压缩) 图的行: 口径一 = 不带 base
    if [ -n "${COMP_CSV}" ]; then
        TMP_SRC="$(mktemp)"
        LC_ALL=C grep -F -f "${TMP_COMPLIST}" "${TMP_OUT}" > "${TMP_SRC}"
    else
        TMP_SRC="${TMP_OUT}"
    fi
    # psnr: > 100 dB 的值封顶为 100 (与完全相同样本 mse=0 时返回 100 一致)
    if [ "${METHOD}" = "psnr" ]; then
        LC_ALL=C sed -n 's/^.* = \(-\{0,1\}[0-9][0-9.eE+-]*\).*$/\1/p' "${TMP_SRC}" \
            | awk '{ v = $1 + 0; if (v > 100) v = 100; printf "%.17g\n", v }' \
            | LC_ALL=C sort -g > "${TMP_SORTED}"
    else
        LC_ALL=C sed -n 's/^.* = \(-\{0,1\}[0-9][0-9.eE+-]*\).*$/\1/p' "${TMP_SRC}" \
            | LC_ALL=C sort -g > "${TMP_SORTED}"
    fi
    # 一致性核验: 清单内每张图都应产出分值 (原图缺失/解码失败会被二进制跳过)
    if [ -n "${COMP_CSV}" ] && [ "$(wc -l < "${TMP_SORTED}")" -ne "${COMP_N}" ]; then
        echo "警告: 清单压缩图 ${COMP_N} 张, 实际得分 $(wc -l < "${TMP_SORTED}") 张 (清单与恢复输出可能不同轮?)" >&2
    fi

    if [ -s "${TMP_SORTED}" ]; then
        # -c: 补一行不带 base 的总体均值 (清单内全部图片, 含失真样本)
        if [ -n "${COMP_CSV}" ]; then
            awk -v unit="${DISTORT_UNIT}" \
                '{ s += $1; n++ }
                 END { if (n > 0)
                     printf "  均值 (仅真正压缩图 %d 张, 不带 base 口径): %.4f%s\n", n, s / n, unit }' \
                "${TMP_SORTED}"
        fi
        awk -v method="${METHOD}" -v mode="${DISTORT_MODE}" \
            -v thr="${DISTORT_THR}" -v unit="${DISTORT_UNIT}" \
            -v cap="${PSNR_CAP}" -v nb="${BASE_N}" -v bv="${BASE_VAL}" \
            -v bsrc="${BASE_SRC}" -v ctitle="${BOX1_TITLE}" '
        # 当前口径 (pass) 的取值/样本数/求和: pass=1 仅被压缩 cmp 恢复图,
        # pass=2 另计 base 图 (无损常量 bv)
        function gval(i) { return (pass == 2 && nb > 0) ? m[i] : a[i] }
        function gn()    { return (pass == 2) ? nd + nb : nd }
        function gsum()  { return (pass == 2) ? sum + nb * bv : sum }
        # 线性插值分位数 (同 numpy 默认, 与 bench 统计一致)
        function pct(p,    n, idx, lo, frac) {
            n = gn()
            if (n <= 1) return gval(1)
            idx  = (n - 1) * p
            lo   = int(idx)
            frac = idx - lo
            if (lo + 1 >= n) return gval(n)
            return gval(lo + 1) + frac * (gval(lo + 2) - gval(lo + 1))
        }
        # 当前口径的非失真统计 (失真值/明细由调用处先行输出)
        function stats(   n) {
            n = gn()
            if (pass == 2)
                printf "  非失真样本: %d 张 (非base %d 张 + base %d 张)\n", n, nd, nb
            else
                printf "  非失真样本: %d 张\n", n
            if (n > 0) {
                printf "%s统计:\n", (pass == 2) ? "  含 base " : "  非失真"
                printf "    最大值    : %.4f%s\n", gval(n), unit
                printf "    最小值    : %.4f%s\n", gval(1), unit
                printf "    1%%分位    : %.4f%s\n", pct(0.01), unit
                printf "    10%%分位   : %.4f%s\n", pct(0.10), unit
                printf "    25%%分位   : %.4f%s\n", pct(0.25), unit
                printf "    中位值    : %.4f%s\n", pct(0.50), unit
                printf "    75%%分位   : %.4f%s\n", pct(0.75), unit
                printf "    90%%分位   : %.4f%s\n", pct(0.90), unit
                printf "    99%%分位   : %.4f%s\n", pct(0.99), unit
                printf "    平均值    : %.4f%s\n", gsum() / n, unit
            } else {
                print "  无非失真样本, 无法计算箱线图统计"
            }
        }
        {
            if (NF == 0) next
            v = $1 + 0
            if ((mode == "lt" && v < thr) || (mode == "gt" && v > thr)) {
                bad++
                bn++
                bs[bn] = $1        # 保留工具输出的原始精度
            } else { nd++; a[nd] = v; sum += v }
        }
        END {
            # base 样本 (无损常量 bv) 并入升序样本: 插在全部小于 bv 的样本之后
            if (nb > 0) {
                k = 0
                while (k < nd && a[k + 1] < bv) k++
                for (i = 1; i <= k; i++)       m[i]      = a[i]
                for (i = 1; i <= nb; i++)      m[k + i]  = bv
                for (i = k + 1; i <= nd; i++)  m[nb + i] = a[i]
            }

            # ---- 口径一: 仅被压缩 (非base) 图, 即 cmp 恢复图 ----
            pass = 1
            print ""
            print "============================================================"
            print "  " ctitle
            print "============================================================"
            if (cap != "")
                printf "  注: %s > %s 的样本按 %s 计入统计\n", method, cap, cap
            if (mode == "lt")
                printf "  失真值 (%s < %s%s) : %d 张\n", method, thr, unit, bad
            else
                printf "  失真值 (%s > %s%s) : %d 张\n", method, thr, unit, bad
            if (bn > 0) {
                printf "  失真值明细 (共 %d 张, 升序, 供作图标记):\n", bn
                for (i = 1; i <= bn; i++)
                    printf "    %s\n", bs[i]
            } else {
                print "  失真值明细: 无"
            }
            stats()

            # ---- 口径二: 另计 base 图 (base 完全无损, 不会失真) ----
            pass = 2
            print ""
            print "============================================================"
            print "  箱线图数据 (含 base 口径: base 图按无损计入)"
            print "============================================================"
            if (nb > 0) {
                if (cap != "")
                    printf "  注: %s > %s 的样本按 %s 计入统计 (base 图无损, 不受影响)\n", method, cap, cap
                printf "  注: base 图 %d 张按无损计入: %s = %s%s\n", nb, method, bv, unit
            } else {
                print "  注: base 图 0 张, 本节统计与上一节完全相同"
            }
            printf "  base 图数来源: %s\n", bsrc
            if (mode == "lt")
                printf "  失真值 (%s < %s%s) : %d 张 (与上一节相同, base 无损不计失真)\n", method, thr, unit, bad
            else
                printf "  失真值 (%s > %s%s) : %d 张 (与上一节相同, base 无损不计失真)\n", method, thr, unit, bad
            stats()
        }' "${TMP_SORTED}"
    fi
fi

# ---- 总运行时间 ----
# 分片并行时由调用方通过 IQA_WALL_S 传入实际打分墙钟时间 (各分片同时运行,
# 单进程 -S 统计耗时没有意义)
if [ -n "${IQA_WALL_S:-}" ]; then
    echo ""
    awk -v d="${IQA_WALL_S}" '
    BEGIN {
        if (d < 60)
            printf "  总运行时间  : %.2f 秒\n", d
        else
            printf "  总运行时间  : %d 分 %.1f 秒\n", int(d / 60), d % 60
    }'
else
    _run_end_ns="$(date +%s%N 2>/dev/null || echo 0)"
    echo ""
    awk -v s="${RUN_START_NS}" -v e="${_run_end_ns}" '
    BEGIN {
        if (s <= 0 || e <= 0 || e < s) {
            print "  总运行时间  : N/A (date 不支持纳秒)"
            exit
        }
        d = (e - s) / 1e9
        if (d < 60)
            printf "  总运行时间  : %.2f 秒\n", d
        else
            printf "  总运行时间  : %d 分 %.1f 秒\n", int(d / 60), d % 60
    }'
fi

echo ""
