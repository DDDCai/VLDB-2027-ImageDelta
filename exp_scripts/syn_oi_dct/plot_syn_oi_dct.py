#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_syn_oi_dct.py — syn_oi (dct) 压缩实验 panels 热力图 (只出 panels 一张图)

实验脚本: exp_scripts/syn_oi_dct/syn_oi_dct.sh
被测方法: compass (METHOD=10) / imdedup (DCT 块去重 + zstd, METHOD=3)
16 个数据集 <q>_<edit>: q ∈ {0,5,10,20} 质量下降, edit ∈ {reencode-none,corner,small,large}
                     = 编辑面积 0% / 3% / 10% / 25%

数据来源 (默认为脚本同级目录, 即 syn_oi_dct.sh 的 EXP_DIR):
    compress_results/<方法>/<数据集>/*.txt   压缩实验报告 (取文件名时间戳最新一份)

出图 (默认输出到脚本同级 plot/ 目录, 格式 = FIG_EXTS / --format, 默认 png + pdf):
    panels.{png,pdf}   若干张 4x4 热力图 (行 = 质量下降 q, 列 = 编辑面积) 水平并排;
                       默认依次为 imdedup-recall / compass-recall / compass-reduction,
                       各子图顶边写标题, 共享 y 轴刻度与 x/y 轴标签

指标口径:
    reduction = 100 - 压缩率 (默认"整体压缩率"含 base 图; --nonbase 改用"非Base压缩率")
    召回率    = 报告"非Base图片数" / 数据集图片数
                分母优先级: --recall-denom (单个整数 = 全部数据集, 或 <数据集>=<数量>)
                            -> 扫描 <input>/<数据集>
                            -> 配置区 DATASET_IMG_COUNT 兜底 (数据集跑完即删时仍可出图,
                               与 syn_oi_pixel 的固定真值用法一致; 三者皆无则该格置 N/A)

数值文本 (图内标注):
    个位数 (|v| < 10)  保留 1 位小数, 不四舍五入   9.8 -> 9.8 / 9.95 -> 9.9
    两位数 (|v| >= 10) 四舍五入到整数              97.3 -> 97 / 35.8 -> 36
    进位到 100 时直接丢掉小数点后                   99.9 -> 99 (不显示 100)

用法:
    python3 plot_syn_oi_dct.py                    # 全部默认路径
    python3 plot_syn_oi_dct.py --nonbase          # reduction 改用非Base压缩率
    python3 plot_syn_oi_dct.py --methods compass  # 只用部分方法
    python3 plot_syn_oi_dct.py --no-unify-range   # 各子图 colorbar 范围自适应 (默认跨方法统一)
    python3 plot_syn_oi_dct.py --recall-denom 20908   # 全部数据集同一真值 (数据集目录已删时)
    python3 plot_syn_oi_dct.py --recall-denom 0_corner=20908,5_corner=20908
    python3 plot_syn_oi_dct.py --format pdf       # 只出 pdf
    python3 plot_syn_oi_dct.py --results <结果根目录> --input <数据集根目录> --out <图目录>
"""

from __future__ import annotations

import argparse
import re
import sys
from decimal import ROUND_DOWN, ROUND_HALF_UP, Decimal
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt
from matplotlib import patheffects as pe
from matplotlib.colors import Normalize

# ============================================================================
# 一、样式配置区 (调外观只改这里)
# ============================================================================

# ---------------- 全局 (字体 / 画布 / 保存) ----------------
FONT_FAMILY = ["DejaVu Sans"]        # 字体族 (图内文字一律英文)
FONT_SIZE = 18.0                     # 基准字号
FIG_DPI = 200                        # 位图 (png) 分辨率; pdf 等矢量格式不受其影响
FIG_EXTS = ["png", "pdf"]            # 输出格式列表 (CLI --format 覆写)
PDF_FONT_TYPE = 42                   # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌)
SAVE_TRANSPARENT = False             # 保存背景透明
SAVE_PAD_INCHES = 0.01               # 保存时四周留白 (inch)
SHOW_AFTER_SAVE = False              # 保存后是否弹窗显示 (等同 --show)
OUT_DIRNAME = "plot"                 # --out 默认目录名 (相对脚本同级目录)
AXES_UNICODE_MINUS = False           # 负号用 ASCII 减号 (避免字体缺字)

# ---------------- 热力图 ----------------
# 版面 = 格子尺寸 x 行列数 (格子为正方形) + 四周标签留白; 画布外空白由保存时的紧包围盒裁掉
CELL_SIZE = 0.65                     # 单格边长 (inch): 越小, 格子内数值离边框越近
PAD_LEFT_IN = 0.72                   # 左侧留给 y 轴刻度 + 标签的宽度 (inch)
PAD_BOTTOM_IN = 0.68                 # 下方留给 x 轴刻度 + 标签的高度 (inch)
PAD_RIGHT_IN = 0.04                  # 右侧留白 (inch)
PAD_TOP_IN = 0.04                    # 上方留白 (inch)
CMAP_NAME = "Blues"                  # 色图 (蓝色系)
# colorbar 范围: True = 同指标跨方法共用一套范围 (便于横向比较方法);
#                False = 每张图各自按自身数据自适应
#                CLI: --no-unify-range / --unify-range
UNIFY_RANGE = True
CLAMP_PCT_TO_100 = True              # 百分数指标 colorbar 范围限制在 [0, 100]
RANGE_PAD_FRAC = 0.02                # colorbar 上下各留该比例余量 (避免极值贴边)
INVERT_Y = True                      # 纵轴自下而上递增 (q=0 在底部, q=20 在顶部)
CELL_GRID_COLOR = "white"            # 格子分隔线颜色
CELL_GRID_LW = 1.6                   # 格子分隔线宽
XLABEL = "Edit Area"                 # 横轴: 叠加图案占图面积的比例 (刻度 0%/3%/10%/25%)
YLABEL = "Quality Degradation"       # 纵轴: 图像质量下降幅度 q (0/5/10/20)
XLABEL_FONTSIZE = 1 * FONT_SIZE      # 横轴标签
YLABEL_FONTSIZE = 1 * FONT_SIZE      # 纵轴标签
TICK_FONTSIZE = 1 * FONT_SIZE        # 刻度标签
TICK_LENGTH = 3.5
TICK_WIDTH = 0.8
SPINE_LINEWIDTH = 0.8                # 坐标轴边框线宽

# ---------------- panels 拼图 (多张热力图并排成一张, 共享两轴标签) ----------------
PANELS = [                           # 依次排列的子图: (方法目录名, 指标键); 空列表 = 不出图
    ("imdedup", "recall"),
    ("compass", "recall"),
    ("compass", "reduction"),
]
PANELS_NAME = "panels"               # 输出文件名主干 => plot/panels.{png,pdf}
PANELS_TITLE_FMT = "{method}\n[{metric}]"   # 子图标题模板 ({method}=方法显示名, {metric}=指标名)
PANELS_TITLE_ENABLE = True           # 是否在各子图顶边画标题
PANELS_TITLE_FONTSIZE = 1 * FONT_SIZE   # 标题字号 (过宽时自动等比缩小)
PANELS_TITLE_PAD = 10.0              # 标题与热力图顶边的距离 (pt)
PANELS_GAP_IN = 0.15                 # 相邻子图之间的水平间隙 (inch)

# ---------------- 格子内数值标注 ----------------
VALUE_SHOW = True                    # 是否在格子里标注数值
# 数值文本规则 (见文件头说明); VALUE_COMPACT=False 时改用 VALUE_FMT
VALUE_COMPACT = True
VALUE_FMT = "{:.1f}"                 # VALUE_COMPACT=False 时的固定小数位格式
VALUE_FONTSIZE = 1.00 * FONT_SIZE    # 格子内数值
VALUE_DARK_LUM = 0.60                # 背景亮度低于该值用白字 + 黑描边 (否则黑字)
VALUE_STROKE_LW = 2.2                # 白字描边线宽
VALUE_NA = "N/A"                     # 缺失值显示文本
VALUE_NA_COLOR = "0.35"
VALUE_NA_FONTSIZE = 0.91 * FONT_SIZE

# ============================================================================
# 二、实验数据配置 (布局 / 方法 / 数据集网格 / 召回率真值)
# ============================================================================

COMPRESS_ROOT = "compress_results"        # 报告根目录 (位于 --results 下)
INPUT_DIR_DEFAULT = "~/data/syn_oi/dct"   # 数据集根目录 (其下为 16 个 target 文件夹)
# 每个 target 数据集的图片真值数 (16 个数据集相同; 压缩报告里 总图片数 = base 池 + 该值)。
# 数据集目录常在实验跑完后清理/移走, 扫不到 <input>/<数据集> 时用此值作召回率分母;
# 设 0 = 不做兜底 (真值缺失的数据集置 N/A), 也可用 --recall-denom 覆盖。
DATASET_IMG_COUNT = 20908

METHODS = [                          # (方法目录名, 显示名; 顺序即出图顺序)
    ("compass", "ImageDelta"),
    ("imdedup", "imDedup"),
]

ROW_Q = [0, 5, 10, 20]               # 纵轴: 质量下降 q
EDITS = [                            # 横轴: 编辑面积 (数据集名后缀, 刻度显示名)
    ("reencode-none", "0%"),         # 仅重编码, 不加图案
    ("corner",        "3%"),         # 角标 (3% 面积)
    ("small",         "10%"),        # 小徽标 (10% 面积)
    ("large",         "25%"),        # 大图案 (25% 面积)
]
DATASET_FMT = "{q}_{edit}"           # 数据集名 = <q>_<edit>

IMAGE_EXTS = (".jpg", ".jpeg")       # 与压缩器输入口径一致 (只读 jpg/jpeg)

# 指标元信息: colorbar 标签 (也用作 panels 子图标题里的指标名)
METRIC_META = {
    "recall":    dict(cbar="Recall (%)"),
    "reduction": dict(cbar="Reduction (%)"),
}

# ---------------- 报告字段正则 (行首锚定, 报告为 CRLF 行尾故不锚定行尾) ----------------
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_TOTAL_IMG = re.compile(r"^总图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)


# ============================================================================
# 三、报告解析与结果读取
# ============================================================================

def parse_report(path: Path):
    """解析单份压缩实验报告, 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_nb = RE_NONBASE.search(text)
    if m_nb is None:
        return None
    return dict(
        nonbase=int(m_nb.group(1)),
        total=int(m.group(1)) if (m := RE_TOTAL_IMG.search(text)) else None,
        ratio_nonbase=float(m.group(1)) if (m := RE_RATIO_NB.search(text)) else None,
        ratio_overall=float(m.group(1)) if (m := RE_RATIO_ALL.search(text)) else None,
    )


def find_report(comp_dir: Path, method: str) -> Path | None:
    """定位 <方法>/<数据集>/ 下的压缩报告: 优先方法名匹配, 取文件名时间戳最新者。"""
    if not comp_dir.is_dir():
        return None
    cand = [p for p in sorted(comp_dir.glob("*.txt"))
            if p.is_file() and p.stat().st_size > 0]
    if not cand:
        return None
    pref = [p for p in cand if f"+{method}+" in p.stem]
    return max(pref or cand, key=lambda p: p.name)


def count_dataset_images(folder: Path, exts=IMAGE_EXTS) -> int:
    """统计数据集文件夹下的图片数 (平铺文件; 目录不存在返回 0)。"""
    if not folder.is_dir():
        return 0
    return sum(1 for p in folder.iterdir()
               if p.is_file() and p.suffix.lower() in exts)


def resolve_recall_denom(ds: str, overrides: dict, input_dir: Path):
    """解析召回率分母 (该数据集的图片真值总数), 返回 (分母 or nan, 来源说明)。

    优先级: --recall-denom 指定 -> 扫描 <input>/<数据集> -> DATASET_IMG_COUNT 兜底。
    数据集目录在实验跑完后常被清理/移走, 故扫不到时用配置区的固定真值, 保证仍能出图。
    """
    if ds in overrides:
        return float(overrides[ds]), "命令行 --recall-denom 指定"
    n = count_dataset_images(input_dir / ds)
    if n:
        return float(n), f"{input_dir / ds} 图片数"
    if DATASET_IMG_COUNT > 0:
        return float(DATASET_IMG_COUNT), "配置区 DATASET_IMG_COUNT 兜底"
    return np.nan, (f"数据集目录不存在或无图片 (尝试: {input_dir / ds}; "
                    f"可用 --recall-denom {ds}=<数量> 指定)")


def load_method(results_dir: Path, method: str, denoms: dict, use_nonbase: bool):
    """读入一个方法在 16 个数据集上的报告, 返回 {指标: 4x4 矩阵}。

    矩阵元素为 nan 表示该项缺失 (画图时显示 N/A, 且不参与 colorbar 范围计算)。
    """
    mats = {k: np.full((len(ROW_Q), len(EDITS)), np.nan) for k in ("recall", "reduction")}
    ratio_key = "非Base压缩率" if use_nonbase else "整体压缩率"
    for i, q in enumerate(ROW_Q):
        for j, (edit, _disp) in enumerate(EDITS):
            ds = DATASET_FMT.format(q=q, edit=edit)
            comp_dir = results_dir / COMPRESS_ROOT / method / ds
            rep_p = find_report(comp_dir, method)
            if rep_p is None:
                print(f"[警告] {method}: 缺少压缩报告: {comp_dir}", file=sys.stderr)
                continue
            rep = parse_report(rep_p)
            if rep is None:
                print(f"[警告] {method}: 报告解析失败: {rep_p}", file=sys.stderr)
                continue

            ratio_pct = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
            if ratio_pct is not None:
                mats["reduction"][i, j] = 100.0 - ratio_pct   # reduction率 = 1 - 压缩率
            else:
                print(f"[警告] {method}/{ds}: 报告缺 {ratio_key} 字段: {rep_p.name}",
                      file=sys.stderr)

            if np.isfinite(denoms.get(ds, np.nan)):
                mats["recall"][i, j] = 100.0 * rep["nonbase"] / denoms[ds]
    return mats


# ============================================================================
# 四、绘图
# ============================================================================

def apply_rc():
    """应用全局样式。"""
    matplotlib.rcParams["font.family"] = FONT_FAMILY
    matplotlib.rcParams["font.size"] = FONT_SIZE
    matplotlib.rcParams["axes.unicode_minus"] = AXES_UNICODE_MINUS
    matplotlib.rcParams["axes.linewidth"] = SPINE_LINEWIDTH
    matplotlib.rcParams["figure.dpi"] = FIG_DPI
    matplotlib.rcParams["savefig.dpi"] = FIG_DPI
    matplotlib.rcParams["pdf.fonttype"] = PDF_FONT_TYPE   # pdf 字体嵌入 (TrueType)
    matplotlib.rcParams["ps.fonttype"] = PDF_FONT_TYPE


def save_fig(fig, out_base: Path, show: bool):
    """按 FIG_EXTS 逐种格式保存 (out_base = 不含扩展名的路径)。"""
    out_base.parent.mkdir(parents=True, exist_ok=True)
    for ext in FIG_EXTS:
        out = out_base.with_name(f"{out_base.name}.{ext.lower().lstrip('.')}")
        fig.savefig(out, dpi=FIG_DPI, bbox_inches="tight", pad_inches=SAVE_PAD_INCHES,
                    transparent=SAVE_TRANSPARENT)
        print(f"[已保存] {out}")
    if show or SHOW_AFTER_SAVE:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


def merge_range(mats_by_method: dict, key: str, methods: list):
    """把给定方法的指标矩阵合并取 colorbar 范围 (含余量; 百分数指标限制在 [0, 100])。"""
    vals = [mats_by_method[m][key][np.isfinite(mats_by_method[m][key])] for m in methods]
    vals = np.concatenate(vals) if vals else np.array([])
    if vals.size == 0:
        return 0.0, 100.0
    vmin, vmax = float(vals.min()), float(vals.max())
    pad = RANGE_PAD_FRAC * (vmax - vmin) if vmax > vmin else 1.0
    vmin, vmax = vmin - pad, vmax + pad
    if CLAMP_PCT_TO_100:
        vmin, vmax = max(0.0, vmin), min(100.0, vmax)
    return vmin, vmax


def _round(v: float, ndigits: int, rounding) -> float:
    """按指定方式定点舍入; 用 Decimal 规避二进制浮点误差。"""
    q = Decimal(1) if ndigits == 0 else Decimal(1).scaleb(-ndigits)
    return float(Decimal(repr(float(v))).quantize(q, rounding=rounding))


def fmt_value(v: float) -> str:
    """格式化格子内数值 (规则见文件头说明)。"""
    if not VALUE_COMPACT:
        return VALUE_FMT.format(v)
    if abs(v) < 10.0:                          # 个位数: 保留 1 位小数, 截断
        return f"{_round(v, 1, ROUND_DOWN):.1f}"
    n = int(_round(v, 0, ROUND_HALF_UP))       # 两位数: 四舍五入到整数
    if n >= 100:                               # 进位到 100 时直接丢掉小数点后
        n = int(_round(v, 0, ROUND_DOWN))
    return f"{n}"


def draw_heatmap(ax, mat, title, vmin, vmax, show_ylabel: bool = True):
    """在 ax 上画 4x4 热力图 (格子为正方形, 格子内标注数值)。

    show_ylabel=False 供 panels 拼图共享 y 轴标签时使用。
    """
    xlabels = [disp for _, disp in EDITS]
    ylabels = [str(q) for q in ROW_Q]

    ax.imshow(mat, cmap=CMAP_NAME, vmin=vmin, vmax=vmax, aspect="equal")
    ax.set_xticks(range(len(xlabels)))
    ax.set_xticklabels(xlabels, fontsize=TICK_FONTSIZE)
    ax.set_yticks(range(len(ylabels)))
    ax.set_yticklabels(ylabels, fontsize=TICK_FONTSIZE)
    if show_ylabel:
        ax.set_ylabel(YLABEL, fontsize=YLABEL_FONTSIZE)
    if INVERT_Y:
        ax.invert_yaxis()      # 纵轴自下而上递增: q=0 在底部, q=20 在顶部
    ax.tick_params(which="major", labelsize=TICK_FONTSIZE, length=TICK_LENGTH,
                   width=TICK_WIDTH)

    # 白色网格线分隔格子 (画在格子边界上)
    ax.set_xticks(np.arange(-0.5, len(xlabels), 1), minor=True)
    ax.set_yticks(np.arange(-0.5, len(ylabels), 1), minor=True)
    ax.grid(which="minor", color=CELL_GRID_COLOR, linewidth=CELL_GRID_LW)
    ax.tick_params(which="minor", length=0)

    # 数值标注 (按背景亮度选择黑/白字)
    if VALUE_SHOW:
        norm = Normalize(vmin=vmin, vmax=vmax)
        cmap = plt.get_cmap(CMAP_NAME)
        for i in range(mat.shape[0]):
            for j in range(mat.shape[1]):
                v = mat[i, j]
                if not np.isfinite(v):
                    ax.text(j, i, VALUE_NA, ha="center", va="center",
                            color=VALUE_NA_COLOR, fontsize=VALUE_NA_FONTSIZE)
                    continue
                r, g, b, _ = cmap(norm(v))
                lum = 0.299 * r + 0.587 * g + 0.114 * b
                if lum < VALUE_DARK_LUM:      # 深色背景用白字 + 深描边
                    t = ax.text(j, i, fmt_value(v), ha="center", va="center",
                                fontsize=VALUE_FONTSIZE, color="white",
                                fontweight="bold")
                    t.set_path_effects([pe.withStroke(linewidth=VALUE_STROKE_LW,
                                                      foreground="black")])
                else:                          # 浅色背景用黑字
                    ax.text(j, i, fmt_value(v), ha="center", va="center",
                            fontsize=VALUE_FONTSIZE, color="black")


def panels_layout(n_panels: int):
    """panels 拼图的画布尺寸与 subplots_adjust 边距。

    各子图为 4 x 4 格 (格边长 = CELL_SIZE), 之间只留 PANELS_GAP_IN, 整幅同样紧凑;
    顶部标题、底部共享 x 标签由紧包围盒兜住。
    """
    w_data = len(EDITS) * CELL_SIZE
    h_data = len(ROW_Q) * CELL_SIZE
    w_all = n_panels * w_data + (n_panels - 1) * PANELS_GAP_IN
    fig_w = PAD_LEFT_IN + w_all + PAD_RIGHT_IN
    fig_h = PAD_BOTTOM_IN + h_data + PAD_TOP_IN
    margins = dict(left=PAD_LEFT_IN / fig_w,
                   right=(PAD_LEFT_IN + w_all) / fig_w,
                   bottom=PAD_BOTTOM_IN / fig_h,
                   top=(PAD_BOTTOM_IN + h_data) / fig_h,
                   wspace=PANELS_GAP_IN / w_data)
    return (fig_w, fig_h), margins


def fit_panels_titles(fig, axes, keep: float = 0.98):
    """标题过宽时会与相邻子图标题相碰: 按子图宽度统一等比缩小字号。"""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    scale = 1.0
    for ax in axes:
        w_ax = ax.get_window_extent(r).width
        bb = ax.title.get_window_extent(r)
        if w_ax > 0 and bb.width > 0:
            scale = min(scale, keep * w_ax / bb.width)
    if scale < 1.0:
        for ax in axes:
            ax.title.set_fontsize(ax.title.get_fontsize() * scale)


def plot_panels(jobs, out_base: Path, show: bool):
    """把多张热力图水平并排成一张 panels 图 (共享 y 轴刻度与 x/y 轴标签)。

    jobs = [(标题, 矩阵, vmin, vmax)]; 标题写在各自图头 (顶边);
    两轴标签只出现一次: y 轴标签在最左子图, x 轴标签居中于整幅图底部。
    """
    n = len(jobs)
    figsize, margins = panels_layout(n)
    fig, axes = plt.subplots(1, n, figsize=figsize, sharey=True)
    axes = np.atleast_1d(axes)
    for k, (ax, (title, mat, vmin, vmax)) in enumerate(zip(axes, jobs)):
        draw_heatmap(ax, mat, title, vmin, vmax, show_ylabel=(k == 0))
        if PANELS_TITLE_ENABLE:
            ax.set_title(title, fontsize=PANELS_TITLE_FONTSIZE, pad=PANELS_TITLE_PAD)
    fig.subplots_adjust(**margins)
    if PANELS_TITLE_ENABLE:                     # 标题过宽时整体缩字号 (相邻标题不相碰)
        fit_panels_titles(fig, axes)
    fig.supxlabel(XLABEL, fontsize=XLABEL_FONTSIZE)             # 共享 x 轴标签 (整幅居中)
    save_fig(fig, out_base, show)


# ============================================================================
# 五、主流程
# ============================================================================

def parse_denom_arg(raw: str, all_datasets: list) -> dict:
    """解析 --recall-denom: 单个整数 (全部数据集) 或 <数据集>=<数量> 列表。"""
    raw = (raw or "").strip()
    if not raw:
        return {}
    if "=" not in raw:
        try:
            n = int(raw)
        except ValueError:
            sys.exit(f"错误: --recall-denom 应为整数或 <数据集>=<数量>, 实际为 '{raw}'")
        return {ds: n for ds in all_datasets}
    out = {}
    for item in raw.split(","):
        item = item.strip()
        if not item:
            continue
        if "=" not in item:
            sys.exit(f"错误: --recall-denom 参数项格式应为 <数据集>=<数量>, 实际为 '{item}'")
        k, v = item.split("=", 1)
        try:
            out[k.strip()] = int(v.strip())
        except ValueError:
            sys.exit(f"错误: --recall-denom 数量应为整数, 实际为 '{v.strip()}'")
    return out


def main():
    global FIG_DPI, FIG_EXTS, UNIFY_RANGE
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="syn_oi (dct) 压缩实验 panels 热力图 (compass / imdedup x 16 数据集)",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default=str(here),
                    help=f"实验结果根目录, 内含 {COMPRESS_ROOT}/<方法>/<数据集>/ "
                         f"(默认: 脚本同级目录 {here})")
    ap.add_argument("--input", default=INPUT_DIR_DEFAULT,
                    help=f"数据集根目录 (召回率真值统计用; 默认: {INPUT_DIR_DEFAULT})")
    ap.add_argument("--out", default=str(here / OUT_DIRNAME),
                    help=f"图片输出目录 (默认: 脚本同级 {OUT_DIRNAME}/)")
    ap.add_argument("--format", default="",
                    help=f"输出格式, 逗号分隔 (默认 {','.join(FIG_EXTS)}; 如 png,pdf / pdf / svg)")
    ap.add_argument("--methods", default="",
                    help="只用指定方法目录名 (逗号分隔; 默认全部)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率, 含 base 图)")
    ap.add_argument("--unify-range", action="store_true",
                    help="同指标跨方法统一 colorbar 范围 (默认开启, 此开关用于覆盖配置区)")
    ap.add_argument("--no-unify-range", action="store_true",
                    help="关闭统一范围: 每张热力图各自自适应")
    ap.add_argument("--recall-denom", default="",
                    help="召回率分母(数据集图片真值)覆写: 单个整数 = 全部数据集; "
                         "或 <数据集>=<数量> 列表, 如 0_corner=20908,5_corner=20908")
    ap.add_argument("--dpi", type=int, default=None, help=f"png 分辨率 (默认 {FIG_DPI})")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    args = ap.parse_args()

    if args.dpi:
        FIG_DPI = args.dpi
    if args.unify_range:
        UNIFY_RANGE = True
    if args.no_unify_range:
        UNIFY_RANGE = False
    if args.format:
        FIG_EXTS = [e.strip().lower().lstrip(".") for e in args.format.split(",") if e.strip()]
        if not FIG_EXTS:
            sys.exit("错误: --format 未给出有效格式 (示例: --format png,pdf)")
    apply_rc()

    results_dir = Path(args.results).expanduser()
    input_dir = Path(args.input).expanduser()
    out_dir = Path(args.out).expanduser()
    ratio_key = "非Base压缩率" if args.nonbase else "整体压缩率"

    # --results 给实验根目录 (其下含 compress_results/); 也允许直接指向 compress_results/
    if results_dir.name == COMPRESS_ROOT and results_dir.is_dir():
        results_dir = results_dir.parent
    if not (results_dir / COMPRESS_ROOT).is_dir():
        sys.exit(f"错误: 结果目录不存在: {results_dir / COMPRESS_ROOT} "
                 f"(--results 应为含 {COMPRESS_ROOT}/ 的实验根目录)")

    want = [m.strip() for m in args.methods.split(",") if m.strip()]
    methods = [(k, label) for k, label in METHODS if not want or k in want]
    if not methods:
        sys.exit(f"错误: 没有匹配的方法 (可用: {[k for k, _ in METHODS]})")

    # ---- 数据集网格 (行 = 质量下降 q, 列 = 编辑类型) ----
    datasets = [DATASET_FMT.format(q=q, edit=edit) for q in ROW_Q for edit, _ in EDITS]
    denom_overrides = parse_denom_arg(args.recall_denom, datasets)

    print(f"[结果根目录] {results_dir}")
    print(f"[方法] " + " | ".join(label for _, label in methods))
    print(f"[口径] reduction = 1 - {ratio_key}; 召回率 = 非Base图片数 / 数据集图片数")

    # ---- 召回率分母 (每个数据集一次; 各方法共用同一真值) ----
    denoms, srcs = {}, {}
    for ds in datasets:
        denoms[ds], srcs[ds] = resolve_recall_denom(ds, denom_overrides, input_dir)
        if not np.isfinite(denoms[ds]):
            print(f"[警告] {ds} 召回率真值缺失 ({srcs[ds]}), 该数据集置 N/A", file=sys.stderr)
    uniq_n = sorted(set(float(v) for v in denoms.values() if np.isfinite(v)))
    if len(uniq_n) == 1 and all(np.isfinite(v) for v in denoms.values()):
        print(f"[召回率分母] {uniq_n[0]:.0f} (全部 {len(datasets)} 个数据集; "
              f"{sorted(set(srcs.values()))[0]})")
    else:
        print("[召回率分母] " + "; ".join(
            f"{d}: " + (f"{denoms[d]:.0f}" if np.isfinite(denoms[d]) else "N/A")
            for d in datasets))

    # ---- 读数 ----
    mats_by_method = {key: load_method(results_dir, key, denoms, args.nonbase)
                      for key, _label in methods}

    # ---- 出图: 按 PANELS 指定次序把热力图并排成一张 (共享 y 轴刻度与两轴标签) ----
    label_by_key = dict(methods)
    method_keys = [k for k, _ in methods]
    jobs = []
    for key, metric in PANELS:
        if key not in mats_by_method:
            print(f"[警告] panels: 跳过未绘制的方法 '{key}'", file=sys.stderr)
            continue
        if metric not in METRIC_META:
            print(f"[警告] panels: 跳过未知指标 '{metric}'", file=sys.stderr)
            continue
        vmin, vmax = (merge_range(mats_by_method, metric, method_keys) if UNIFY_RANGE
                      else merge_range(mats_by_method, metric, [key]))
        jobs.append((PANELS_TITLE_FMT.format(method=label_by_key[key],
                                             metric=METRIC_META[metric]["cbar"]),
                     mats_by_method[key][metric], vmin, vmax))
    if not jobs:
        sys.exit("错误: panels 没有可画的子图 (检查 PANELS / --methods)")
    plot_panels(jobs, out_dir / PANELS_NAME, args.show)


if __name__ == "__main__":
    main()
