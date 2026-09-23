#!/bin/bash
#
# IQA 统一评估脚本 - 支持多种图像质量评估方法
#
# 用法:
#   ./run_iqa.sh -i <input_dir> -o <original_dir> -m <method> [-b <总图片数>]
#
# 方法:
#   psnr, ssim          - C 实现的 IQA (iqa/bin/iqa)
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
# 脚本末尾额外输出本次运行的总耗时 (墙钟时间)
#

set -euo pipefail

# 总运行时间计时起点 (纳秒)
RUN_START_NS="$(date +%s%N 2>/dev/null || echo 0)"

# 脚本位于 exp_scripts/, 项目根目录为其上一级
PROJECT_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IQA_SRC_DIR="${PROJECT_ROOT}/iqa"
IQA_BIN_DIR="${PROJECT_ROOT}/iqa/bin"
IQA_BIN="${IQA_BIN_DIR}/iqa"
IQA_BUILD_STAMP="${IQA_BIN_DIR}/.build_flags"
JPEG_TURBO_DIR="${PROJECT_ROOT}/libjpeg-turbo-1.5.2/install-simd"

INPUT_DIR=""
ORIG_DIR=""
METHOD=""
TOTAL_IMGS=""               # -b: 数据集总图片数 (空 = 不给, 不计 base)
BASE_BYTES=0                # -B: 恢复图与原图逐位一致即 base (压缩端回退未压缩)
VERBOSE=0

usage() {
    echo "用法: $0 -i <input_dir> -o <original_dir> -m <method> [-b <总图片数> | -B] [-v]"
    echo ""
    echo "选项:"
    echo "  -i <目录>    待评估图片目录 (例如 restore 输出目录)"
    echo "  -o <目录>    原始图片目录 (ground truth)"
    echo "  -m <方法>    IQA 方法: psnr | ssim | alex | vgg | squeeze | diff"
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

while getopts "i:o:m:b:Bvh" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        o) ORIG_DIR="$OPTARG" ;;
        m) METHOD="$OPTARG" ;;
        b) TOTAL_IMGS="$OPTARG" ;;
        B) BASE_BYTES=1 ;;
        v) VERBOSE=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done

if [ -z "${INPUT_DIR}" ] || [ -z "${ORIG_DIR}" ] || [ -z "${METHOD}" ]; then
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

# ---- 参数校验 ----
if [ ! -d "${INPUT_DIR}" ]; then
    echo "错误: input 目录不存在: ${INPUT_DIR}"
    exit 1
fi
if [ ! -d "${ORIG_DIR}" ]; then
    echo "错误: original 目录不存在: ${ORIG_DIR}"
    exit 1
fi

case "${METHOD}" in
    psnr|ssim)
        _needs_recompile=0
        if [ ! -f "${IQA_BIN}" ] \
            || [ "${IQA_SRC_DIR}/main.c" -nt "${IQA_BIN}" ] \
            || [ "${IQA_SRC_DIR}/iqa_psnr.c" -nt "${IQA_BIN}" ] \
            || [ "${IQA_SRC_DIR}/iqa_ssim.c" -nt "${IQA_BIN}" ]; then
            _needs_recompile=1
        fi
        # 编译选项变化 (如新增 IQA_DEBUG_PER_IMAGE) 也需要重新编译
        if [ ! -f "${IQA_BUILD_STAMP}" ] \
            || [ "$(cat "${IQA_BUILD_STAMP}" 2>/dev/null)" != "IQA_DEBUG_PER_IMAGE" ]; then
            _needs_recompile=1
        fi
        if [ "${_needs_recompile}" = 1 ]; then
            compile_iqa
        fi
        ;;
    alex|vgg|squeeze)
        if ! command -v python3 &> /dev/null; then
            echo "错误: 需要 python3"
            exit 1
        fi
        ;;
    diff)
        ;;
    *)
        echo "错误: 未知方法 '${METHOD}' (支持: psnr, ssim, alex, vgg, squeeze, diff)"
        exit 1
        ;;
esac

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
trap 'rm -f "${TMP_OUT}" "${TMP_SORTED}"' EXIT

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
            python3 "${IQA_SRC_DIR}/lpips_torch.py" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" --verbose \
                ${base_arg[@]+"${base_arg[@]}"} | tee "${TMP_OUT}"
        else
            python3 "${IQA_SRC_DIR}/lpips_torch.py" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" --verbose \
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

if [ -n "${DISTORT_MODE}" ]; then
    # 从逐文件行 "  <file>  <method> = <value>[ unit]" 提取分值并升序排序
    # psnr: > 100 dB 的值封顶为 100 (与完全相同样本 mse=0 时返回 100 一致)
    if [ "${METHOD}" = "psnr" ]; then
        LC_ALL=C sed -n 's/^.* = \(-\{0,1\}[0-9][0-9.eE+-]*\).*$/\1/p' "${TMP_OUT}" \
            | awk '{ v = $1 + 0; if (v > 100) v = 100; printf "%.17g\n", v }' \
            | LC_ALL=C sort -g > "${TMP_SORTED}"
    else
        LC_ALL=C sed -n 's/^.* = \(-\{0,1\}[0-9][0-9.eE+-]*\).*$/\1/p' "${TMP_OUT}" \
            | LC_ALL=C sort -g > "${TMP_SORTED}"
    fi

    if [ -s "${TMP_SORTED}" ]; then
        awk -v method="${METHOD}" -v mode="${DISTORT_MODE}" \
            -v thr="${DISTORT_THR}" -v unit="${DISTORT_UNIT}" \
            -v cap="${PSNR_CAP}" -v nb="${BASE_N}" -v bv="${BASE_VAL}" \
            -v bsrc="${BASE_SRC}" '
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
            print "  箱线图数据 (失真区域按固定阈值划分, 非离群点算法)"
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

echo ""
