#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_syn_oi_dct.py — syn_oi (dct) 压缩实验热力图绘制 (2 方法 x 16 数据集)

实验脚本: exp_scripts/syn_oi_dct/syn_oi_dct.sh
被测方法: compass (旋转/翻转自适应, METHOD=10) / imdedup (DCT 块去重 + zstd, METHOD=3)
16 个数据集 <q>_<edit>: q ∈ {0,5,10,20} 质量下降 (jpeg 再编码质量下降),
edit ∈ {reencode-none,corner,small,large} = 编辑面积 0% / 3% / 10% / 25%
(见 data/synthesize_oi_dct.py; 热力图横轴刻度即按编辑面积显示)

数据来源 (默认为本脚本同级目录, 即 syn_oi_dct.sh 的 EXP_DIR):
    compress_results/<方法>/<数据集>/*.txt   压缩实验报告 (取文件名时间戳最新一份)

出图 (默认输出到脚本同级 plot/, 格式 = FIG_EXTS / --format, 默认 png + pdf):
    每个方法 2 张 4x4 热力图 (行 = 质量下降 q, 列 = 编辑面积 0%/3%/10%/25%), 共 4 张:
        recall_<方法>.{png,pdf}     召回率, 越高越好
        reduction_<方法>.{png,pdf}  reduction率 = 1 - 压缩率, 越高越好
    每个指标另出一张独立 colorbar 图 (热力图里不放 colorbar, 便于论文排版单独摆放):
        colorbar_recall.{png,pdf} / colorbar_reduction.{png,pdf}
        色条默认水平横放, 各指标色条等长 (长度 = CBAR_FIG['bar_length'], 与热力图绘制区等宽)
    同指标的图跨方法共用一套 colorbar 范围 (UNIFY_RANGE, 默认开启), 便于横向比较方法;
    需要每张图各自自适应时用 --no-unify-range (此时 colorbar 图按方法各出一张)。
    panels 拼图 (PANELS, 默认开启): 把指定 (方法, 指标) 的热力图水平并排成一张
        panels.{png,pdf}  (默认依次为 imdedup-recall / compass-recall / compass-reduction)
        各子图顶边写标题说明内容; 共享 y 轴刻度与两轴标签 (y 标签在最左, x 标签整幅居中)。

指标口径:
    reduction = 100 - 压缩率 (默认"整体压缩率"含 base 图; --nonbase 改用"非Base压缩率")
    召回率    = 报告"非Base图片数" / 数据集图片数 (真值, 默认扫 <input>/<数据集>;
                --recall-denom <数据集>=<数量> 显式指定; 真值缺失时该数据集置 N/A)

数值文本 (图内标注与终端表格同一套规则, 见 VALUE_COMPACT):
    个位数 (|v| < 10)  保留 1 位小数, 不四舍五入   9.8 -> 9.8 / 9.95 -> 9.9 / 8.65 -> 8.6
    两位数 (|v| >= 10) 四舍五入到整数              97.3 -> 97 / 35.8 -> 36
    四舍五入进位到 100 直接丢掉小数点后            99.9 -> 99 / 99.5 -> 99 (不显示 100)

用法:
    python3 plot_syn_oi_dct.py                    # 全部默认路径
    python3 plot_syn_oi_dct.py --nonbase          # reduction 改用非Base压缩率
    python3 plot_syn_oi_dct.py --methods compass  # 只画部分方法
    python3 plot_syn_oi_dct.py --no-unify-range   # 各图 colorbar 范围自适应 (默认跨方法统一)
    python3 plot_syn_oi_dct.py --recall-denom 0_corner=20908,5_corner=20908
    python3 plot_syn_oi_dct.py --format png,pdf   # 同时出 png 与 pdf (pdf 为矢量图, 便于排版)
    python3 plot_syn_oi_dct.py --format pdf       # 只出 pdf
    python3 plot_syn_oi_dct.py --results <结果根目录> --input <数据集根目录> --out <图目录>
    python3 plot_syn_oi_dct.py --dpi 300 [--show] [--list-style]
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
from matplotlib.transforms import Bbox

# ============================================================================
# 一、样式配置区 (调外观只改这里; --list-style 可打印全部生效值)
# ============================================================================

# ---------------- 全局 (字体 / 画布 / 保存) ----------------
FONT_FAMILY = ["DejaVu Sans"]        # 字体族 (图内文字一律英文; 如要中文可加 "Noto Sans CJK JP")
FONT_SIZE = 18.0                     # 基准字号
FIG_DPI = 200                        # 位图 (png) 分辨率; pdf 等矢量格式不受其影响
# 输出格式列表: 每项各存一份同名文件 ("png"/"pdf"/"svg" 等; CLI --format 覆写)
FIG_EXTS = ["png", "pdf"]
PDF_FONT_TYPE = 42                   # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌, 投稿常见要求)
SAVE_TRANSPARENT = False             # 保存背景透明
SAVE_PAD_INCHES = 0.01               # 保存时四周留白 (inch)
SHOW_AFTER_SAVE = False              # 保存后是否弹窗显示 (等同 --show)
OUT_DIRNAME = "plot"                 # --out 默认目录名 (相对脚本同级目录)
AXES_UNICODE_MINUS = False           # 负号用 ASCII 减号 (避免字体缺字)

# ---------------- 热力图 ----------------
# 版面 = 格子尺寸 x 行列数 (格子为正方形) + 四周标签留白; 画布外的空白由保存时的紧包围盒
# 裁掉, 故 PAD_* 只要够放刻度/标签即可, 多给的会被裁掉 => 整图无多余间隙。
CELL_SIZE = 0.65                     # 单格边长 (inch): 越小, 格子内数值离边框越近 (越紧凑)
PAD_LEFT_IN = 0.72                   # 热力图左侧留给 y 轴刻度 + 标签的宽度 (inch)
PAD_BOTTOM_IN = 0.68                 # 热力图下方留给 x 轴刻度 + 标签的高度 (inch)
PAD_RIGHT_IN = 0.04                  # 热力图右侧留白 (inch)
PAD_TOP_IN = 0.04                    # 热力图上方留白 (inch)
CMAP_NAME = "Blues"                  # 色图 (蓝色系)
# colorbar 范围: True = 同指标跨方法共用一套范围 (默认, 便于横向比较方法);
#                False = 每张图各自按自身数据自适应 (格子内已标注数值, 对比度更好,
#                        但两方法量级差异大时高值方法图内差异会被压扁);
#                CLI: --no-unify-range / --unify-range
UNIFY_RANGE = True
CLAMP_PCT_TO_100 = True              # 百分数指标 colorbar 范围限制在 [0, 100]
RANGE_PAD_FRAC = 0.02                # colorbar 上下各留该比例余量 (避免极值贴边)
INVERT_Y = True                      # 纵轴自下而上递增 (q=0 在底部, q=20 在顶部)
CELL_GRID_COLOR = "white"            # 格子分隔线颜色 (在格子边界上画)
CELL_GRID_LW = 1.6                   # 格子分隔线宽
XLABEL = "Edit Area"                 # 横轴: 叠加图案占图面积的比例 (刻度 0%/3%/10%/25%)
YLABEL = "Quality Degradation"              # 纵轴: 图像质量下降幅度 q (0/5/10/20)
# 备选 (由长到短, 换一行即可): "Quality Degradation" (原) / "Quality Loss" / "Degradation"
# 建议与正文/图注保持一致; 若正文用 q 描述, 也可直接用 "q" 并把刻度写成 0/5/10/20
# 以下字号均由 FONT_SIZE (基准字号) 按比例派生: 改 FONT_SIZE 即可整体缩放图内文字;
# 只想单独调某一类文字时, 直接改对应系数的行 (比例基于 FONT_SIZE=11 时的原值标定)。
XLABEL_FONTSIZE = 1 * FONT_SIZE   # 横轴标签
YLABEL_FONTSIZE = 1 * FONT_SIZE   # 纵轴标签
TITLE_ENABLE = False                 # 是否绘制图标题 (默认不出, 便于论文排版自行加标题)
TITLE_FONTSIZE = 1.14 * FONT_SIZE
TITLE_PAD = 10.0
TICK_FONTSIZE = 1 * FONT_SIZE     # 刻度标签 (0%/3%/... 与 0/5/10/20)
TICK_LENGTH = 3.5
TICK_WIDTH = 0.8
SPINE_LINEWIDTH = 0.8                # 坐标轴边框线宽
CBAR_LABEL_FONTSIZE = 0.95 * FONT_SIZE   # 独立 colorbar 的标签
CBAR_TICK_FONTSIZE = 0.86 * FONT_SIZE    # 独立 colorbar 的刻度

# ---------------- 独立 colorbar 图 (colorbar 已从热力图移出, 整理成单独一张) ----------------
# 热力图里不放 colorbar (图更干净, 数值已标在格子里); 同指标共用一套范围, colorbar 单独
# 出图 (colorbar_<指标>), 论文排版时可与热力图分开摆放/缩放。enable=False 则不生成。
CBAR_FIG = dict(enable=True,
                name="colorbar_{tag}",           # 文件名主干; {tag} = <指标> 或 <指标>_<方法>
                orientation="horizontal",        # 色条方向 (horizontal / vertical)
                bar_length=4.5,                  # 色条长度 (inch; 各指标固定同值 => 所有图等长)
                bar_thickness=0.22,              # 色条粗细 (inch)
                tick_side="bottom")              # 刻度/标签所在边 (横条: bottom/top, 竖条: left/right)

# ---------------- panels 拼图 (多张热力图并排成一张, 共享两轴标签) ----------------
PANELS = [                           # 依次排列的子图: (方法目录名, 指标键); 空列表 = 不出图
    ("imdedup", "recall"),
    ("compass", "recall"),
    ("compass", "reduction"),
]
PANELS_NAME = "panels"               # 输出文件名主干 => plot/panels.{png,pdf}
PANELS_TITLE_FMT = "{method}\n[{metric}]"   # 子图标题模板 ({method}=方法显示名, {metric}=指标名)
PANELS_TITLE_ENABLE = True           # 是否在各子图顶边画标题
PANELS_TITLE_FONTSIZE = 1 * FONT_SIZE   # 标题字号 (过宽时自动等比缩小, 见 fit_panels_titles)
PANELS_TITLE_PAD = 10.0               # 标题与热力图顶边的距离 (pt)
PANELS_GAP_IN = 0.15                 # 相邻子图之间的水平间隙 (inch; 仅白线分隔, 越小越紧凑)

# ---------------- 格子内数值标注 ----------------
VALUE_SHOW = True                    # 是否在格子里标注数值
# 数值文本规则 (VALUE_COMPACT=True 时生效; 数值越短, 格子越小越不乱):
#   整数部分为 1 位 (|v| < 10)  -> 保留 1 位小数, 不四舍五入 (多出的位直接截断):
#                                  9.8 -> 9.8 / 0.1 -> 0.1 / 9.95 -> 9.9 / 8.65 -> 8.6
#   整数部分为 2 位 (|v| >= 10) -> 四舍五入到整数: 97.3 -> 97 / 35.8 -> 36
#   四舍五入会进位到 100 时    -> 直接丢掉小数点后: 99.9 -> 99 / 99.5 -> 99 (不显示 100)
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

COMPRESS_ROOT = "compress_results"   # 报告根目录 (位于 --results 下)
INPUT_DIR_DEFAULT = "~/data/syn_oi/dct"   # 数据集根目录 (其下为 16 个 target 文件夹)

METHODS = [                          # (方法目录名, 显示名; 顺序即出图顺序)
    ("compass", "ImageDelta"),
    ("imdedup", "imDedup"),
]
METRICS = [                          # (指标键, 出图文件名主干; 顺序即出图顺序)
    ("recall", "recall"),
    ("reduction", "reduction"),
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

# 指标元信息: colorbar 标签 / 标题模板 (可占位 {method}/{ratio}) / 校验表标题
METRIC_META = {
    "recall":    dict(cbar="Recall (%)",
                      title="Recall (%) — {method}",
                      table="召回率 (%) = 非Base图片数 / 数据集图片数"),
    "reduction": dict(cbar="Reduction (%)",
                      title="Reduction (%) — {method} (1 - {ratio})",
                      table="reduction率 (%) = 1 - {ratio_key}"),
}

# ---------------- 报告字段正则 (行首锚定, 报告为 CRLF 行尾故不锚定行尾) ----------------
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_TOTAL_IMG = re.compile(r"^总图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_REPORT_TIME = re.compile(r"^(\d{8}_\d{6})")     # 报告文件名前缀时间戳


# ============================================================================
# 三、报告解析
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


# ============================================================================
# 四、结果发现与读取
# ============================================================================

def find_report(comp_dir: Path, method: str) -> Path | None:
    """定位 <方法>/<数据集>/ 下的压缩报告: 优先方法名匹配, 取文件名时间戳最新者。

    报告名形如 <时间戳>+<方法>+<策略>.txt, 名字序即时间序。
    """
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


def resolve_recall_denom(ds: str, overrides: dict[str, int], input_dir: Path):
    """解析召回率分母 (该数据集的图片真值总数), 返回 (分母 or nan, 来源说明)。"""
    if ds in overrides:
        return float(overrides[ds]), "命令行 --recall-denom 指定"
    n = count_dataset_images(input_dir / ds)
    if n:
        return float(n), f"{input_dir / ds} 图片数"
    return np.nan, (f"数据集目录不存在或无图片 (尝试: {input_dir / ds}; "
                    f"可用 --recall-denom {ds}=<数量> 指定)")


def load_method(results_dir: Path, method: str, denoms: dict[str, float],
                use_nonbase: bool):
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
# 五、绘图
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


def save_fig(fig, out_base: Path, show: bool, bbox_inches="tight"):
    """按 FIG_EXTS 逐种格式保存 (out_base = 不含扩展名的路径)。

    bbox_inches 默认 "tight" (按内容裁剪); 传具体 Bbox 可强制多张图共用同一画布。
    """
    out_base.parent.mkdir(parents=True, exist_ok=True)
    for ext in FIG_EXTS:
        out = out_base.with_name(f"{out_base.name}.{ext.lower().lstrip('.')}")
        fig.savefig(out, dpi=FIG_DPI, bbox_inches=bbox_inches, pad_inches=SAVE_PAD_INCHES,
                    transparent=SAVE_TRANSPARENT)
        print(f"[已保存] {out}")
    if show or SHOW_AFTER_SAVE:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


def merge_range(mats_by_method: dict, key: str, methods: list[str]):
    """把给定方法的指标矩阵合并取 colorbar 范围 (含余量; 百分数指标限制在 [0, 100])。

    调用方按 UNIFY_RANGE 决定合并范围: True = 传入全部方法 (跨方法统一);
    False = 只传入当前方法 (每张图各自自适应)。
    """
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


def round_decimal(v: float, ndigits: int, rounding) -> float:
    """按指定方式定点舍入; 用 Decimal 规避二进制浮点误差。"""
    q = Decimal(1) if ndigits == 0 else Decimal(1).scaleb(-ndigits)
    return float(Decimal(repr(float(v))).quantize(q, rounding=rounding))


def round_half_up(v: float, ndigits: int) -> float:
    """四舍五入 (ROUND_HALF_UP); 规避 round() 的银行家舍入与浮点误差。"""
    return round_decimal(v, ndigits, ROUND_HALF_UP)


def trunc_to(v: float, ndigits: int) -> float:
    """向零截断 (ROUND_DOWN); 即"丢掉小数点后"的多余位, 不做进位。"""
    return round_decimal(v, ndigits, ROUND_DOWN)


def fmt_value(v: float) -> str:
    """格式化格子内/表格里的数值 (规则见配置区 VALUE_COMPACT 注释)。"""
    if not VALUE_COMPACT:
        return VALUE_FMT.format(v)
    if abs(v) < 10.0:                         # 个位数: 保留 1 位小数, 不四舍五入 (截断)
        return f"{trunc_to(v, 1):.1f}"
    n = int(round_half_up(v, 0))              # 两位数: 四舍五入到整数
    if n >= 100:                              # 进位到 100 时直接丢掉小数点后
        n = int(trunc_to(v, 0))
    return f"{n}"


def draw_heatmap(ax, mat, title, vmin, vmax, show_xlabel: bool = True,
                 show_ylabel: bool = True):
    """在 ax 上画 4x4 热力图 (格子为正方形, 格子内标注数值), 返回 imshow 句柄。

    show_xlabel/show_ylabel=False 供 panels 拼图共享轴标签时使用 (标签只在其中一张上画)。
    """
    xlabels = [disp for _, disp in EDITS]
    ylabels = [str(q) for q in ROW_Q]

    im = ax.imshow(mat, cmap=CMAP_NAME, vmin=vmin, vmax=vmax, aspect="equal")
    ax.set_xticks(range(len(xlabels)))
    ax.set_xticklabels(xlabels, fontsize=TICK_FONTSIZE)
    ax.set_yticks(range(len(ylabels)))
    ax.set_yticklabels(ylabels, fontsize=TICK_FONTSIZE)
    if show_xlabel:
        ax.set_xlabel(XLABEL, fontsize=XLABEL_FONTSIZE)
    if show_ylabel:
        ax.set_ylabel(YLABEL, fontsize=YLABEL_FONTSIZE)
    if TITLE_ENABLE:
        ax.set_title(title, fontsize=TITLE_FONTSIZE, pad=TITLE_PAD)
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
    return im


def panel_layout():
    """由单格边长推算画布尺寸与 subplots_adjust 边距。

    热力图区 = (列数 x CELL_SIZE) x (行数 x CELL_SIZE), 与数据行列比一致,
    故 imshow(aspect="equal") 恰好铺满绘图区, 不留水平/垂直空白。
    """
    w_data = len(EDITS) * CELL_SIZE
    h_data = len(ROW_Q) * CELL_SIZE
    fig_w = PAD_LEFT_IN + w_data + PAD_RIGHT_IN
    fig_h = PAD_BOTTOM_IN + h_data + PAD_TOP_IN
    margins = dict(left=PAD_LEFT_IN / fig_w,
                   right=(PAD_LEFT_IN + w_data) / fig_w,
                   bottom=PAD_BOTTOM_IN / fig_h,
                   top=(PAD_BOTTOM_IN + h_data) / fig_h)
    return (fig_w, fig_h), margins


def plot_figure(mat, title, out_base: Path, vmin: float, vmax: float, show: bool):
    """单指标单方法一张热力图 (不含 colorbar), 按 FIG_EXTS 保存 (同名不同后缀)。"""
    figsize, margins = panel_layout()
    fig, ax = plt.subplots(figsize=figsize)
    draw_heatmap(ax, mat, title, vmin, vmax)
    fig.subplots_adjust(**margins)
    save_fig(fig, out_base, show)


def panels_layout(n_panels: int):
    """panels 拼图的画布尺寸与 subplots_adjust 边距。

    各子图与单张热力图同尺寸 (4 x 4 格, 格边长 = CELL_SIZE), 之间只留 PANELS_GAP_IN,
    故整幅图与单图一样紧凑; 顶部标题、底部共享 x 标签由紧包围盒兜住。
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
    """标题过宽时会与相邻子图标题相碰: 按子图宽度统一等比缩小字号。

    三个标题取同一缩放比 (而非各自缩放), 保证字号一致、看起来齐整。
    """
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
    for k, (ax, (title, mat, vmin, vmax)) in enumerate(zip(np.atleast_1d(axes), jobs)):
        draw_heatmap(ax, mat, title, vmin, vmax,
                     show_xlabel=False, show_ylabel=(k == 0))   # 轴标签共享, 只画一次
        if PANELS_TITLE_ENABLE:
            ax.set_title(title, fontsize=PANELS_TITLE_FONTSIZE, pad=PANELS_TITLE_PAD)
    fig.subplots_adjust(**margins)
    if PANELS_TITLE_ENABLE:                     # 标题过宽时整体缩字号 (相邻标题不相碰)
        fit_panels_titles(fig, np.atleast_1d(axes))
    fig.supxlabel(XLABEL, fontsize=XLABEL_FONTSIZE)             # 共享 x 轴标签 (整幅居中)
    save_fig(fig, out_base, show)


def build_colorbar_fig(cbar_label: str, vmin: float, vmax: float):
    """构建一张只含 colorbar 的图 (与对应热力图共用同一 vmin/vmax)。

    色条轴铺满画布, 故色条长度恒为 CBAR_FIG['bar_length'] (各指标等长);
    刻度/标签画在色条外侧, 由 savefig 的紧包围盒 (见 plot_colorbars) 兜住。
    """
    horizontal = CBAR_FIG["orientation"] == "horizontal"
    figsize = ((CBAR_FIG["bar_length"], CBAR_FIG["bar_thickness"]) if horizontal else
               (CBAR_FIG["bar_thickness"], CBAR_FIG["bar_length"]))
    fig = plt.figure(figsize=figsize)
    cax = fig.add_axes((0.0, 0.0, 1.0, 1.0))       # 色条铺满画布 => 各图色条等长
    sm = plt.cm.ScalarMappable(norm=Normalize(vmin=vmin, vmax=vmax), cmap=CMAP_NAME)
    cbar = fig.colorbar(sm, cax=cax, orientation=CBAR_FIG["orientation"])
    cbar.set_label(cbar_label, fontsize=CBAR_LABEL_FONTSIZE)
    cbar.ax.tick_params(labelsize=CBAR_TICK_FONTSIZE)
    side = CBAR_FIG["tick_side"]                   # 刻度与标签所在边
    if horizontal:
        cbar.ax.xaxis.set_ticks_position(side)
        cbar.ax.xaxis.set_label_position(side)
    else:
        cbar.ax.yaxis.set_ticks_position(side)
        cbar.ax.yaxis.set_label_position(side)
    return fig


def plot_colorbars(jobs, show: bool):
    """逐个出独立 colorbar 图; jobs = [(cbar_label, vmin, vmax, out_base)]。

    先量出各图紧包围盒取并集, 再用同一画布保存: 各色条等长 (长度 = bar_length),
    整图像素尺寸也完全一致, 排版对齐/叠加时不会错位。
    """
    jobs = [j for j in jobs if CBAR_FIG["enable"]]
    if not jobs:
        return
    bboxes = []
    for label, vmin, vmax, _ in jobs:               # 第一遍: 量各图紧包围盒
        fig = build_colorbar_fig(label, vmin, vmax)
        fig.canvas.draw()
        bboxes.append(fig.get_tightbbox(fig.canvas.get_renderer()))
        plt.close(fig)
    common = Bbox.union(bboxes)                     # 第二遍: 统一画布逐个出图
    for label, vmin, vmax, out_base in jobs:
        save_fig(build_colorbar_fig(label, vmin, vmax), out_base, show, bbox_inches=common)


# ============================================================================
# 六、文本校验表
# ============================================================================

def fmt_cell(v, width: int = 20) -> str:
    return f"{fmt_value(v):>{width}}" if np.isfinite(v) else f"{'N/A':>{width}}"


def print_table(title: str, mat: np.ndarray, width: int = 20):
    """行 = 质量下降 q, 列 = 编辑面积 (表头附带数据集名后缀, 便于核对)。

    数值文本与图内标注同一套规则 (见 fmt_value / VALUE_COMPACT)。
    """
    xlabels = [f"{disp} ({name})" for name, disp in EDITS]
    row_head = "q \\ edit"
    print(f"--- {title} ---")
    print(f"{row_head:<20}" + "".join(f"{c:>{width}}" for c in xlabels))
    for i, q in enumerate(ROW_Q):
        row = "".join(fmt_cell(mat[i, j], width) for j in range(len(EDITS)))
        print(f"{q:<20}{row}")
    print()


# ============================================================================
# 七、主流程
# ============================================================================

def parse_kv_pairs(raw: str | None, cast=str) -> dict:
    """解析 "k=v,k=v" 形式的命令行参数。"""
    out = {}
    if not raw:
        return out
    for item in raw.split(","):
        item = item.strip()
        if not item:
            continue
        if "=" not in item:
            sys.exit(f"错误: 参数项格式应为 <键>=<值>, 实际为 '{item}'")
        k, v = item.split("=", 1)
        out[k.strip()] = cast(v.strip())
    return out


def list_style():
    """打印当前生效的样式配置 (便于对照调试)。"""
    for name in ("FONT_FAMILY", "FONT_SIZE", "FIG_DPI", "FIG_EXTS", "PDF_FONT_TYPE",
                 "SAVE_TRANSPARENT", "SAVE_PAD_INCHES", "SHOW_AFTER_SAVE", "OUT_DIRNAME",
                 "AXES_UNICODE_MINUS", "CELL_SIZE", "PAD_LEFT_IN", "PAD_BOTTOM_IN",
                 "PAD_RIGHT_IN", "PAD_TOP_IN", "CMAP_NAME", "UNIFY_RANGE",
                 "CLAMP_PCT_TO_100", "RANGE_PAD_FRAC", "INVERT_Y", "CELL_GRID_COLOR",
                 "CELL_GRID_LW", "XLABEL", "YLABEL", "XLABEL_FONTSIZE",
                 "YLABEL_FONTSIZE", "TITLE_ENABLE", "TITLE_FONTSIZE", "TITLE_PAD",
                 "TICK_FONTSIZE", "TICK_LENGTH", "TICK_WIDTH", "SPINE_LINEWIDTH",
                 "CBAR_LABEL_FONTSIZE", "CBAR_TICK_FONTSIZE", "CBAR_FIG",
                 "PANELS", "PANELS_NAME", "PANELS_TITLE_FMT", "PANELS_TITLE_ENABLE",
                 "PANELS_TITLE_FONTSIZE", "PANELS_TITLE_PAD", "PANELS_GAP_IN",
                 "VALUE_SHOW", "VALUE_COMPACT", "VALUE_FMT", "VALUE_FONTSIZE",
                 "VALUE_DARK_LUM",
                 "VALUE_STROKE_LW", "VALUE_NA", "VALUE_NA_COLOR", "VALUE_NA_FONTSIZE",
                 "COMPRESS_ROOT", "INPUT_DIR_DEFAULT", "METHODS", "METRICS", "ROW_Q",
                 "EDITS", "DATASET_FMT", "IMAGE_EXTS", "METRIC_META"):
        print(f"{name}: {globals().get(name)}")


def main():
    global FIG_DPI, FIG_EXTS, UNIFY_RANGE
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="syn_oi (dct) 压缩实验热力图绘制 (compass / imdedup x 16 数据集)",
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
                    help="只画指定方法目录名 (逗号分隔; 默认全部)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率, 含 base 图)")
    ap.add_argument("--unify-range", action="store_true",
                    help="同指标跨方法统一 colorbar 范围 (默认开启, 此开关用于覆盖配置区)")
    ap.add_argument("--no-unify-range", action="store_true",
                    help="关闭统一范围: 每张热力图各自自适应, colorbar 图按方法各出一张")
    ap.add_argument("--recall-denom", default="",
                    help="召回率分母(数据集图片真值)覆写, 形如 0_corner=20908,5_corner=20908")
    ap.add_argument("--dpi", type=int, default=None, help=f"png 分辨率 (默认 {FIG_DPI})")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    ap.add_argument("--list-style", action="store_true", help="打印当前样式配置后退出")
    args = ap.parse_args()

    if args.list_style:
        list_style()
        return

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
    denom_overrides = parse_kv_pairs(args.recall_denom, int)
    ratio_key = "非Base压缩率" if args.nonbase else "整体压缩率"
    ratio_label = "non-base ratio" if args.nonbase else "overall ratio"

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

    print(f"[结果根目录] {results_dir}")
    print(f"[数据集根目录] {input_dir}")
    print(f"[方法] " + " | ".join(label for _, label in methods))
    print(f"[口径] reduction = 1 - {ratio_key}; 召回率 = 非Base图片数 / 数据集图片数")
    print(f"[输出格式] " + " | ".join(FIG_EXTS))

    # ---- 召回率分母 (每个数据集一次, 直接扫盘; 各方法共用同一真值) ----
    denoms, denom_src = {}, {}
    for ds in datasets:
        denoms[ds], denom_src[ds] = resolve_recall_denom(ds, denom_overrides, input_dir)
        if not np.isfinite(denoms[ds]):
            print(f"[警告] {ds} 召回率真值缺失 ({denom_src[ds]}), 该数据集置 N/A",
                  file=sys.stderr)
    print("[召回率分母] " + "; ".join(
        f"{d}: " + (f"{denoms[d]:.0f}" if np.isfinite(denoms[d]) else "N/A")
        for d in datasets))

    # ---- 读数 ----
    mats_by_method = {}
    for key, label in methods:
        mats_by_method[key] = load_method(results_dir, key, denoms, args.nonbase)
        n_ok = int(np.sum(np.isfinite(mats_by_method[key]["recall"])))
        print(f"[{label}] 有效格子: recall {n_ok} / {len(ROW_Q) * len(EDITS)}")

    # ---- 出图: 每方法 recall + reduction 各一张热力图 (不含 colorbar), 共 2 x 方法数 张;
    #      同指标跨方法统一 colorbar 范围, colorbar 单独成图 (每指标一张) ----
    method_keys = [k for k, _ in methods]
    cbar_jobs = []                      # [(cbar_label, vmin, vmax, out_base)] 稍后统一出图
    for metric, out_name in METRICS:
        meta = METRIC_META[metric]
        uni_range = merge_range(mats_by_method, metric, method_keys)   # 跨方法统一范围
        for key, label in methods:
            vmin, vmax = uni_range if UNIFY_RANGE \
                else merge_range(mats_by_method, metric, [key])
            plot_figure(
                mats_by_method[key][metric],
                title=meta["title"].format(method=label, ratio=ratio_label),
                out_base=out_dir / f"{out_name}_{key}",
                vmin=vmin, vmax=vmax, show=args.show,
            )
        # 独立 colorbar 图: 统一口径下每指标一张; 关闭统一时按方法各出一张 (范围需与图一致)
        if UNIFY_RANGE:
            cbar_jobs.append((meta["cbar"], *uni_range,
                              out_dir / CBAR_FIG["name"].format(tag=metric)))
        else:
            cbar_jobs += [(meta["cbar"], *merge_range(mats_by_method, metric, [key]),
                           out_dir / CBAR_FIG["name"].format(tag=f"{metric}_{key}"))
                          for key in method_keys]

    # colorbar 图统一画布出图 (各色条等长、整图尺寸一致, 排版对齐用)
    plot_colorbars(cbar_jobs, args.show)

    # ---- panels 拼图: 按 PANELS 指定次序把热力图并排成一张 (共享 y 轴刻度与两轴标签);
    #      范围口径与同一张单图一致 (UNIFY_RANGE 时同指标跨方法共用一套范围) ----
    if PANELS:
        label_by_key = dict(methods)
        jobs = []
        for key, metric in PANELS:
            if key not in mats_by_method:
                print(f"[警告] panels: 跳过未绘制的方法 '{key}'", file=sys.stderr)
                continue
            if metric not in METRIC_META:
                print(f"[警告] panels: 跳过未知指标 '{metric}'", file=sys.stderr)
                continue
            meta = METRIC_META[metric]
            vmin, vmax = (merge_range(mats_by_method, metric, method_keys) if UNIFY_RANGE
                          else merge_range(mats_by_method, metric, [key]))
            jobs.append((PANELS_TITLE_FMT.format(method=label_by_key[key], metric=meta["cbar"]),
                         mats_by_method[key][metric], vmin, vmax))
        if jobs:
            plot_panels(jobs, out_dir / PANELS_NAME, args.show)
        else:
            print("[警告] panels: 没有可画的子图", file=sys.stderr)

    # ---- 文本校验表 ----
    for key, label in methods:
        print(f"===== {label} =====")
        print_table(METRIC_META["recall"]["table"], mats_by_method[key]["recall"])
        print_table(METRIC_META["reduction"]["table"].format(ratio_key=ratio_key),
                    mats_by_method[key]["reduction"])
    print(f"reduction 口径: 1 - {ratio_key}; 图已输出到 {out_dir} "
          f"(格式: {', '.join(FIG_EXTS)})")


if __name__ == "__main__":
    main()
