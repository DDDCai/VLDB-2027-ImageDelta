#!/bin/bash
#
# IQA 统一评估脚本 - 支持多种图像质量评估方法
#
# 用法:
#   ./run_iqa.sh -i <input_dir> -o <original_dir> -m <method>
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
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IQA_SRC_DIR="${SCRIPT_DIR}/iqa"
IQA_BIN_DIR="${SCRIPT_DIR}/iqa/bin"
IQA_BIN="${IQA_BIN_DIR}/iqa"
IQA_VERBOSE_MARKER="${IQA_BIN_DIR}/.verbose"
JPEG_TURBO_DIR="${SCRIPT_DIR}/libjpeg-turbo-1.5.2/install-simd"

INPUT_DIR=""
ORIG_DIR=""
METHOD=""
VERBOSE=0

usage() {
    echo "用法: $0 -i <input_dir> -o <original_dir> -m <method> [-v]"
    echo ""
    echo "选项:"
    echo "  -i <目录>    待评估图片目录 (例如 restore 输出目录)"
    echo "  -o <目录>    原始图片目录 (ground truth)"
    echo "  -m <方法>    IQA 方法: psnr | ssim | alex | vgg | squeeze | diff"
    echo "  -v           详细输出 (每个文件的 IQA 值)"
    echo "  -h           帮助"
    echo ""
    echo "示例:"
    echo "  $0 -i test/restore/exp1 -o test/input -m psnr"
    echo "  $0 -i test/restore/exp1 -o test/input -m ssim"
    echo "  $0 -i test/restore/exp1 -o test/input -m alex"
    echo "  $0 -i test/restore/exp1 -o test/input -m diff"
    exit 0
}

while getopts "i:o:m:vh" opt; do
    case $opt in
        i) INPUT_DIR="$OPTARG" ;;
        o) ORIG_DIR="$OPTARG" ;;
        m) METHOD="$OPTARG" ;;
        v) VERBOSE=1 ;;
        h) usage ;;
        *) usage ;;
    esac
done

if [ -z "${INPUT_DIR}" ] || [ -z "${ORIG_DIR}" ] || [ -z "${METHOD}" ]; then
    echo "错误: -i, -o, -m 均为必选参数"
    usage
fi

cd "${SCRIPT_DIR}"

# ---- 编译 IQA C 工具 (psnr/ssim 需要) ----
compile_iqa() {
    local verbose_flag="$1"  # 0 or 1
    echo "[build] 编译 iqa ..."
    mkdir -p "${IQA_BIN_DIR}"

    local cflags="-Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE -I${IQA_SRC_DIR} -I${JPEG_TURBO_DIR}/include"
    if [ "${verbose_flag}" = "1" ]; then
        cflags="${cflags} -DIQA_DEBUG_PER_IMAGE"
        touch "${IQA_VERBOSE_MARKER}"
    else
        rm -f "${IQA_VERBOSE_MARKER}"
    fi

    local ldflags="-L${JPEG_TURBO_DIR}/lib -Wl,-rpath,\$ORIGIN/../../${JPEG_TURBO_DIR#${SCRIPT_DIR}/}/lib -ljpeg -lm"

    gcc ${cflags} -o "${IQA_BIN}" \
        "${IQA_SRC_DIR}/main.c" \
        "${IQA_SRC_DIR}/iqa_psnr.c" \
        "${IQA_SRC_DIR}/iqa_ssim.c" \
        ${ldflags} 2>&1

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
        # verbose 状态变化也需要重新编译
        if [ "${VERBOSE}" = 1 ] && [ ! -f "${IQA_VERBOSE_MARKER}" ]; then
            _needs_recompile=1
        elif [ "${VERBOSE}" = 0 ] && [ -f "${IQA_VERBOSE_MARKER}" ]; then
            _needs_recompile=1
        fi
        if [ "${_needs_recompile}" = 1 ]; then
            compile_iqa "${VERBOSE}"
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

# ---- 统计输入 (递归遍历所有子目录) ----
IMG_COUNT=$(find "${INPUT_DIR}" \( -iname '*.jpg' -o -iname '*.jpeg' \) | wc -l)

echo ""
echo "============================================================"
echo "  IQA 评估"
echo "============================================================"
echo "  方法:        ${METHOD}"
echo "  input 目录:  ${INPUT_DIR}"
echo "  original 目录: ${ORIG_DIR}"
echo "  文件数量:    ${IMG_COUNT}"
echo "============================================================"
echo ""

if [ "${IMG_COUNT}" -eq 0 ]; then
    echo "错误: input 目录中没有 jpg 文件"
    exit 1
fi

# ---- 执行 ----
case "${METHOD}" in
    psnr|ssim)
        "${IQA_BIN}" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}"
        ;;
    alex|vgg|squeeze)
        extra_args=()
        [ "${VERBOSE}" = 1 ] && extra_args=("--verbose")
        python3 "${IQA_SRC_DIR}/lpips_torch.py" "${ORIG_DIR}" "${INPUT_DIR}" "${METHOD}" "${extra_args[@]}"
        ;;
    diff)
        total=0
        same=0
        diff_count=0
        missing=0

        # 递归遍历 INPUT_DIR, 参考图按相同子目录路径在 ORIG_DIR 下查找
        while IFS= read -r f; do
            [ -f "$f" ] || continue
            rel="${f#"${INPUT_DIR}"/}"
            orig="${ORIG_DIR}/${rel}"
            total=$((total + 1))

            if [ ! -f "${orig}" ]; then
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

echo ""
