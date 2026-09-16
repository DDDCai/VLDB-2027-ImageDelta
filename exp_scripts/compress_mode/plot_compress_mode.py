#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_compress_mode.py — compress_mode 实验绘图

实验变量: 7 个压缩模式 = dct(纯无损) + pixel(q=5/10/20) + auto(q=5/10/20)
数据来源 (结果根目录, 与 compress_mode.sh 的 EXP_DIR 布局一致):
    compress_results/<模式>[/q<量化>]/<数据集>/*.txt   压缩实验报告 (取目录内最新一份)
    restore_results/<模式>[/q<量化>]/<数据集>.txt      bench 恢复时延 summary
    iqa_results/<模式>[/q<量化>]/<数据集>.txt          iqa 恢复质量报告
    (dct 无量化维度, 目录不带 q<量化> 一级; 模式/数据集全部自动发现)

出图 (默认输出到脚本同级 plot/; 格式 = FIG_EXTS / --format, 默认 png + pdf):
    1) bar_metrics.<ext>   柱状图 1x3: 压缩吞吐 | reduction率 | 召回率
       x 轴 = 数据集分组, 每组 n 根柱子 = n 个压缩模式 (颜色=方法族, 条纹=量化系数),
       数值标注在柱顶
    2) box_quality.<ext>   箱线图 1xN: 恢复质量 (每个数据集一个子图, 各模式并排)
    3) box_latency.<ext>   箱线图 1xN: 恢复时延 (同上; 上须极长时该子图自动升级为断轴)
    4) legend.<ext>        单独的图例图 (颜色=方法族, 条纹=量化系数); 柱状图与箱线图
       共用同一套配色, 故只出这一份, 便于论文排版时单独摆放 (见 LEGEND_FIG)
    说明: 子图标题默认都不出 (柱状图的指标名 = BAR_SHOW_TITLE, 箱线图的数据集名 =
    BOX_SHOW_TITLE), 需要时置 True 恢复; 箱线图的模式名仍在 x 轴刻度上。

指标口径:
    压缩吞吐    = 报告"总吞吐" (MB/s)
    reduction率 = 100 - 压缩率 (默认"整体压缩率"; --nonbase 改用"非Base压缩率")
    召回率      = 报告"非Base图片数" / 数据集派生图总数 (真值, 解析规则见下)
    恢复质量    = iqa"非失真统计" 5 数概括 (min/q1/median/q3/max, 均值菱形标记) +
                  P1/P10 分位刻度, 失真值明细以散点叠加
    恢复时延    = bench summary 5 数概括 (默认"不含 base"口径 = 仅被压缩图, 与模式
                  强相关; --latency-include-base 改用"含 base"口径 = 未压缩 base 计 0ms) +
                  P90/P99 分位刻度

召回率真值 (分母) 解析顺序:
    1) --recall-denom <数据集>=<数量> 显式指定 (最高优先级)
    2) <数据集目录>/edit/ 递归图片数            (mix 布局: 顶层原图 + edit/ 派生图)
    3) 数据集专属折算规则 RECALL_DENOM_GROUP_RULES (真值 = Σ 图片数/每样本图数;
       imagepulsev2: Crop/3 + AddRemove/2 + Change/2 + HumanFace/2)
    4) 派生图命名规则统计                        (seed-data-edit 布局:
         *[-_]edit<数字>.jpg                        multi_turn_editing 编辑图
         *_1.jpg (且存在同名 *_0.jpg)               real_editing 原图/编辑图对)
    5) 以上均无 -> 该数据集召回率置 N/A 并按需提示 (可用 --recall-denom 补充)

样式: 所有可调外观参数集中在下方"样式配置区", 改完直接重跑即可; --list-style 打印生效值。

用法:
    python3 plot_compress_mode.py                    # 全部默认路径
    python3 plot_compress_mode.py --nonbase          # reduction 改用非Base压缩率
    python3 plot_compress_mode.py --latency-include-base
    python3 plot_compress_mode.py --recall-denom imagepulsev2=113059
    python3 plot_compress_mode.py --datasets mix,seed-data-edit
    python3 plot_compress_mode.py --format png,pdf  # 同时出 png 与 pdf (pdf 为矢量图)
    python3 plot_compress_mode.py --format pdf      # 只出 pdf
    python3 plot_compress_mode.py --results <根目录> --out <图目录> --dpi 300 [--show]
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

# ============================================================================
# 一、样式配置区 (调试外观只改这里)
# ============================================================================

# ---------------- 全局 (字体/画布/保存) ----------------
FONT_FAMILY = ["DejaVu Sans"]        # 字体族 (可填 ["Times New Roman", "SimSun"] 等)
FONT_SIZE = 15.0                     # 基准字号 (字号总开关: 下方所有 *_FONTSIZE 都按它的比例派生)
# 下方字号 = 系数 x FONT_SIZE (括号内为 11pt 基准下的标定原值); 整套缩放只改 FONT_SIZE,
# 只想单独调某一类文字时改对应那一行的系数即可。
HATCH_LW = 0.8                       # 条纹线宽
FIG_DPI = 200                        # 出图 dpi (位图分辨率; pdf 等矢量格式不受其影响)
# 输出格式列表: 每项各存一份同名文件 ("png"/"pdf"/"svg" 等; CLI --format 覆写)。
# pdf/svg 为矢量图 (文字线条不糊), 论文排版常用; 只想出 png 时设 ["png"] 或传 --format png。
FIG_EXTS = ["png", "pdf"]
PDF_FONT_TYPE = 42                   # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌, 投稿常见要求;
                                     # 3 = Matplotlib 默认 Type3)
SAVE_TRANSPARENT = False             # 保存背景透明
SAVE_PAD_INCHES = 0.02               # 保存时四周留白 (单位: inch)
SHOW_AFTER_SAVE = False              # 保存后是否弹窗显示 (等同 --show)

# ---------------- 模式外观 (颜色 = 方法族, 条纹 = 量化系数) ----------------
FAMILY_COLORS = {                    # 方法族主色
    "dct": "#4daf4a",                # 绿
    "pixel": "#377eb8",              # 蓝
    "auto": "#e41a1c",               # 红
}
DEFAULT_COLOR = "#7f7f7f"            # 未登记方法的兜底色
FAMILY_LABELS = {                    # 方法族显示名
    "dct": "DCT",
    "pixel": "Pixel",
    "auto": "Auto",
}
FAMILY_HATCH = {"dct": ""}           # 无量化维度方法的条纹
QUANT_HATCH = {5: "", 10: "///", 20: "xxx"}   # 量化系数 -> 条纹
QUANT_LABEL_FMT = " q{q}"            # 量化系数在显示名里的后缀格式
PATCH_ALPHA = 0.92                   # 柱子/箱体透明度
EDGE_COLOR = "black"                 # 柱子/箱体描边色
EDGE_LW = 0.8                        # 柱子/箱体描边线宽
# 单个模式样式覆写 (键 = 模式 key, 如 "dct" / "pixelq5"; 只写要改的字段):
VARIANT_STYLE_OVERRIDES: dict[str, dict] = {
    # "pixelq20": {"facecolor": "#08519c", "hatch": "\\\\\\"},
}

# ---------------- 柱状图 ----------------
BAR_PANEL_SIZE = (4.9, 4.3)          # 单个子图尺寸 (宽, 高); 图宽 = 宽 x 子图数
BAR_MARGINS = dict(left=0.055, right=0.995, top=0.90, bottom=0.185, wspace=0.24)
BAR_GROUP_WIDTH = 0.78               # 一个数据集组占 x 轴的总宽 (x 轴组间距为 1)
BAR_INNER_GAP_RATIO = 0.10           # 组内柱间距 / 单柱槽宽
BAR_XTICK_FONTSIZE = 0.91 * FONT_SIZE   # 数据集名 (x 轴刻度) 字号 (11pt 基准下 = 10.0)
BAR_XTICK_ROTATION = 0               # 数据集名旋转角度
BAR_YLABEL_FONTSIZE = 1.00 * FONT_SIZE  # (11.0)
BAR_YTICK_FONTSIZE = 0.86 * FONT_SIZE   # (9.5)
BAR_SHOW_TITLE = False               # 是否画子图标题 (指标名, 见 BAR_METRICS; 默认不出)
BAR_TITLE_FONTSIZE = 1.14 * FONT_SIZE   # (11pt 基准下 = 12.5)
BAR_TITLE_PAD = 8.0
BAR_SUPTITLE = ""                    # 总标题 (留空不出)
BAR_SUPTITLE_FONTSIZE = 1.18 * FONT_SIZE   # (13.0)
BAR_VALUE_SHOW = True                # 是否标注柱顶数值
BAR_VALUE_FONTSIZE = 0.62 * FONT_SIZE      # (6.8)
BAR_VALUE_ROTATION = 90              # 数值旋转角度 (柱子窄时可设 90 防重叠)
BAR_VALUE_OFFSET_FRAC = 0.015        # 数值相对 y 轴上限的抬高量
BAR_VALUE_NA = "N/A"                 # 缺失值显示文本
BAR_VALUE_NA_COLOR = "0.45"
BAR_YLIM_HEADROOM = 1.16             # y 轴上限 = 最大值 x 该系数
BAR_YLIM_MIN = 1.0                   # 全缺失时的兜底上限
BAR_GRID_PROPS = dict(axis="y", linestyle="--", linewidth=0.7, alpha=0.45)
# 主图内图例: 默认关闭 (图例已改为单独出一张图, 见 LEGEND_FIG); 置 show=True 恢复画在图内
BAR_LEGEND = dict(show=False, loc="lower center", bbox=(0.5, 0.005), ncol=7,
                  fontsize=0.86 * FONT_SIZE, frameon=False, columnspacing=1.0, handlelength=1.5,
                  handleheight=0.9, title=None)

# ---------------- 单独图例图 (图例从主图移出, 单独出一张) ----------------
# 柱状图与箱线图共用同一套配色/条纹 (颜色 = 方法族, 条纹 = 量化系数), 故图例只出一份:
# out/legend.<ext>, 便于论文排版时单独摆放 (可缩放/换行数); enable=False 则不生成。
LEGEND_FIG = dict(enable=True, name="legend", loc="center", ncol=7, fontsize=1.00 * FONT_SIZE,
                  frameon=False, columnspacing=1.4, handlelength=1.6, handleheight=1.0,
                  labelspacing=0.5, title=None, figsize=(6.4, 0.8))
# 三个指标 (键, 子图标题, y 轴标签, 数值格式)
BAR_METRICS = [
    ("throughput", "Compression Throughput", "Throughput (MB/s)", "{:.1f}"),
    ("reduction", "Reduction (1 - ratio)", "Reduction (%)", "{:.1f}"),
    ("recall", "Recall", "Recall (%)", "{:.1f}"),
]
BAR_REDUCTION_TITLE = "Reduction (1 - {ratio})"   # {ratio} = overall ratio / non-base ratio
BAR_REDUCTION_YLABEL = "Reduction (%)"

# ---------------- 箱线图 (质量 / 时延通用) ----------------
BOX_PANEL_SIZE = (4.9, 4.7)          # 单个子图尺寸 (宽, 高); 图宽 = 宽 x 子图数
BOX_MARGINS = dict(left=0.085, right=0.995, top=0.88, bottom=0.30, wspace=0.22)
BOX_WIDTH = 0.55                     # 箱体宽度
BOX_SHOWMEANS = True                 # 是否画均值标记
BOX_SHOWFLIERS = True                # 是否画离群点 (质量图的失真值散点)
BOX_MEDIAN_PROPS = dict(color="black", linewidth=1.4)
BOX_WHISKER_PROPS = dict(color="black", linewidth=1.1)
BOX_CAP_PROPS = dict(color="black", linewidth=1.1)
BOX_MEAN_PROPS = dict(marker="D", markerfacecolor="white", markeredgecolor="black",
                      markersize=5.0, markeredgewidth=0.8)
BOX_FLIER_PROPS = dict(marker="o", markersize=3.0, markerfacecolor="0.35",
                       markeredgecolor="0.35", alpha=0.55)
BOX_XTICK_FONTSIZE = 0.86 * FONT_SIZE   # 模式名 (x 轴刻度) 字号 (11pt 基准下 = 9.5)
BOX_XTICK_ROTATION = 30              # 模式名旋转角度
BOX_XTICK_HA = "right"
BOX_YTICK_FONTSIZE = 0.86 * FONT_SIZE   # (9.5)
BOX_SHOW_TITLE = False               # 是否画子图标题 (数据集名; 默认不出)
BOX_TITLE_FONTSIZE = 1.09 * FONT_SIZE   # 数据集名 (子图标题) 字号 (12.0)
BOX_TITLE_PAD = 8.0
BOX_YLABEL_FONTSIZE = 1.00 * FONT_SIZE   # (11.0)
BOX_YLABEL_X = 0.022                 # 整图 y 轴标签位置 (figure 坐标, 过小会被裁切)
BOX_GRID_PROPS = dict(axis="y", linestyle="--", linewidth=0.7, alpha=0.45)
BOX_YLIM_PAD_LO = 0.95               # y 下限 = 最小值 x 该系数 (下限为"自动"时生效)
BOX_YLIM_PAD_HI = 1.06               # y 上限 = 最大值 x 该系数 (未断轴时生效)
BOX_YLIM_AUTO_BOTTOM = True          # 自动下限 (False = 从 0 开始)
BOX_YLIM_FIXED = {                   # 硬指定 y 范围 (None = 自动), 如 {"quality": (20, 105)}
    "quality": None,
    "latency": None,
}

# ---------------- 箱线图上的额外分位刻度 ----------------
PCT_MARKS = {                        # 各图叠加的分位刻度 (None = 不画)
    "quality": ("p1", "p10"),        # 恢复质量: 标低分位
    "latency": ("p90", "p99"),       # 恢复时延: 标高分段
}
PCT_COLOR = "#d62728"
PCT_LW = 1.5
PCT_HALF_WIDTH = 0.22                # 刻度线半宽 (箱体位置单位)
PCT_FONTSIZE = 0.73 * FONT_SIZE      # (11pt 基准下 = 8.0)
PCT_LABEL_OFFSET_PTS = (3.0, 2.0)    # 文字相对刻度线偏移 (points, 低分位自动取负)

# ---------------- 断轴 (时延上须极长时) ----------------
BREAK_ENABLE = True                  # 是否允许自动断轴
BREAK_MIN_RATIO = 1.9                # 最大值 / 断点 超过该比例才断轴
BREAK_P99_PAD = 1.15                 # 断点 >= 全体 P99 x 该系数
BREAK_Q3_PAD = 1.30                  # 断点 >= 全体 Q3 x 该系数
BREAK_TOP_PAD = 1.06                 # 上轴上限 = 全体最大值 x 该系数
BREAK_HEIGHT_RATIOS = (1.0, 4.0)     # 断轴上下段高度比
BREAK_HSPACE = 0.08                  # 断轴上下段间距
BREAK_MARKER_SIZE = 10.0             # 断口斜线尺寸
BREAK_MARKER_D = 0.5                 # 断口斜线斜率参数

# ---------------- 图内文字 (标题/轴标签, 单位已在轴标签中) ----------------
QUALITY_YLABEL_FMT = "{method} (dB)"     # {method} = iqa 方法名 (psnr/ssim/...)
QUALITY_YLABEL_NO_UNIT = "{method}"      # 无单位方法 (如 ssim) 的标签格式
LATENCY_YLABEL = "Restore Latency (ms)"
LATENCY_YLABEL_NONBASE = "Restore Latency (ms, compressed images only)"
DATASET_TITLES: dict[str, str] = {}       # 数据集显示名覆写, 如 {"mix": "Mix"}

# ---------------- 时延口径 ----------------
LATENCY_SCOPE = "nonbase"            # nonbase = 不含 base (默认); all = 含 base

# ============================================================================
# 二、实验数据配置 (结果布局 / 顺序 / 数据集路径 / 召回率真值规则)
# ============================================================================

COMPRESS_ROOT = "compress_results"
RESTORE_ROOT = "restore_results"
IQA_ROOT = "iqa_results"

MODES_ORDER = ["dct", "pixel", "auto"]      # 模式显示/配色顺序 (未列出的按字母序追加)
QUANTS_ORDER = [5, 10, 20]                  # 量化系数顺序 (未列出的按数值追加)
DATASETS_ORDER = ["mix", "seed-data-edit", "imagepulsev2"]   # 数据集显示顺序
DATASET_PATHS = {                           # 数据集名 -> 目录 (召回率真值统计用)
    "tb": "~/data/imdedup_plus/tb",
    "seed-data-edit": "~/data/seed-data-edit",
    "imagepulsev2": "~/data/imagepulsev2",
    "mix": "~/data/syn_oi/mix",
}
DATASET_PATH_FALLBACK = "~/data/{ds}"       # 未登记数据集尝试的目录模板

IMAGE_EXTS = (".jpg", ".jpeg")     # 与压缩器输入口径一致 (src/pipe_read.c 只读 jpg/jpeg)
RECALL_EDIT_DIRNAME = "edit"                # 规则2: <数据集>/edit/ 为派生图目录
RE_DERIVED_STEM = re.compile(r"[-_]edit\d*$", re.I)   # 规则4: <名>-edit3 / <名>_edit12
PAIR_ORIG_SUFFIX, PAIR_DERIVED_SUFFIX = "_0", "_1"    # 规则4: <名>_0(原图) / _1(编辑图)
# 规则3: 数据集专属折算规则 (子目录 -> 该子目录每样本图片数; 真值 = Σ 图片数/每样本图数)。
# imagepulsev2 每个样本含 1 张源图 + 若干编辑图 (Crop 3 张, 其余类 2 张),
# 应被检出为 non-base 的是其中的编辑图, 故按该比例折算。
RECALL_DENOM_GROUP_RULES: dict[str, dict[str, int]] = {
    "imagepulsev2": {"Crop": 3, "AddRemove": 2, "Change": 2, "HumanFace": 2},
}

# ---------------- 报告字段正则 ----------------
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_TOTAL_IMG = re.compile(r"^总图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)
# bench summary: 普通键 = 含 base; nonbase_ 前缀 = 不含 base
RE_BENCH = re.compile(r"^(nonbase_)?(count|fail|mean|min|p1|p10|q1|median|q3|p90|p99"
                      r"|max|iqr)=([\d.eE+-]+)", re.M)
# iqa 报告
RE_IQA_MEAN = re.compile(r"^\s*均值\s*\(全部[^)]*\):\s*([\d.]+)", re.M)
RE_IQA_METHOD = re.compile(r"^\s*方法:\s*(\S+)", re.M)
RE_IQA_STAT = re.compile(r"(最大值|最小值|10%分位|1%分位|25%分位|中位值|75%分位"
                         r"|90%分位|99%分位|平均值)\s*:\s*([\d.]+)")
RE_IQA_DISTORT = re.compile(r"失真值明细[^\n:]*:\s*\n((?:\s+[-+0-9.eE]+\s*\n)+)")
IQA_STAT_KEY = {"最大值": "max", "最小值": "min", "1%分位": "p1", "10%分位": "p10",
                "25%分位": "q1", "中位值": "median", "75%分位": "q3",
                "90%分位": "p90", "99%分位": "p99", "平均值": "mean"}

BOX_KEYS = ("min", "p1", "p10", "q1", "median", "q3", "p90", "p99", "max", "mean")


# ============================================================================
# 三、报告解析
# ============================================================================

def parse_compress_report(path: Path):
    """压缩实验报告 -> {nonbase, total, ratio_overall, ratio_nonbase, throughput}。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_nb = RE_NONBASE.search(text)
    if m_nb is None:
        return None
    return dict(
        nonbase=int(m_nb.group(1)),
        total=int(m.group(1)) if (m := RE_TOTAL_IMG.search(text)) else None,
        ratio_overall=float(m.group(1)) if (m := RE_RATIO_ALL.search(text)) else None,
        ratio_nonbase=float(m.group(1)) if (m := RE_RATIO_NB.search(text)) else None,
        throughput=float(m.group(1)) if (m := RE_THROUGHPUT.search(text)) else None,
    )


def parse_restore_summary(path: Path):
    """bench summary -> {"all": {...}, "nonbase": {...}} (含/不含 base 两套分位统计)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    out: dict[str, dict[str, float]] = {"all": {}, "nonbase": {}}
    for prefix, key, val in RE_BENCH.findall(text):
        out["nonbase" if prefix else "all"][key] = float(val)
    return out if (out["all"] or out["nonbase"]) else None


def parse_iqa_report(path: Path):
    """iqa 输出 -> (方法名, 全部均值, 非失真统计 dict, 失真值明细 list)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_mean = RE_IQA_MEAN.search(text)
    if m_mean is None:
        return None
    m_method = RE_IQA_METHOD.search(text)
    stats: dict[str, float] = {}
    if (m_blk := re.search(r"非失真统计:\s*\n(.*?)(?=\n\s*\n|\Z)", text, re.S)):
        for name, val in RE_IQA_STAT.findall(m_blk.group(1)):
            stats[IQA_STAT_KEY[name]] = float(val)
    distort = ([float(v) for v in
                re.findall(r"[-+]?\d*\.?\d+(?:[eE][-+]?\d+)?", m_d.group(1))]
               if (m_d := RE_IQA_DISTORT.search(text)) else [])
    return (m_method.group(1) if m_method else None), float(m_mean.group(1)), stats, distort


# ============================================================================
# 四、结果发现与读取
# ============================================================================

@dataclass(frozen=True)
class Variant:
    """一个压缩模式 (方法族 + 可选的量化系数)。"""
    mode: str
    quant: int | None = None

    @property
    def key(self) -> str:
        return f"{self.mode}q{self.quant}" if self.quant is not None else self.mode

    @property
    def rel(self) -> str:
        """结果目录下的相对路径 (dct 无 q 一级)。"""
        return f"{self.mode}/q{self.quant}" if self.quant is not None else self.mode

    @property
    def label(self) -> str:
        name = FAMILY_LABELS.get(self.mode, self.mode.upper())
        return name + (QUANT_LABEL_FMT.format(q=self.quant) if self.quant is not None else "")


RE_QUANT_DIR = re.compile(r"^q(\d+)$")


def _mode_sort_key(mode: str):
    """MODES_ORDER 里的按配置顺序, 其余按字母序排在其后。"""
    return (MODES_ORDER.index(mode) if mode in MODES_ORDER else len(MODES_ORDER), mode)


def _quant_sort_key(quant: int | None):
    if quant is None:
        return (0, 0)
    return (QUANTS_ORDER.index(quant) + 1 if quant in QUANTS_ORDER else len(QUANTS_ORDER) + 1,
            quant)


def discover_variants(results_dir: Path) -> list[Variant]:
    """扫描三个结果根目录, 汇总实际存在的模式 (含量化系数维度)。"""
    pairs: set[tuple[str, int | None]] = set()
    for root in (COMPRESS_ROOT, RESTORE_ROOT, IQA_ROOT):
        base = results_dir / root
        if not base.is_dir():
            continue
        for mode_dir in sorted(p for p in base.iterdir() if p.is_dir()):
            qdirs = [d for d in sorted(mode_dir.iterdir()) if d.is_dir()
                     and RE_QUANT_DIR.match(d.name)]
            if qdirs:
                for qd in qdirs:
                    pairs.add((mode_dir.name, int(RE_QUANT_DIR.match(qd.name).group(1))))
            else:
                pairs.add((mode_dir.name, None))
    variants = [Variant(m, q) for m, q in pairs]
    variants.sort(key=lambda v: (_mode_sort_key(v.mode), _quant_sort_key(v.quant)))
    return variants


def discover_datasets(results_dir: Path, variants: list[Variant]) -> list[str]:
    """扫描三个结果根目录, 汇总实际存在的数据集名。"""
    names: set[str] = set()
    for v in variants:
        d = results_dir / COMPRESS_ROOT / v.rel
        if d.is_dir():
            names.update(p.name for p in d.iterdir() if p.is_dir())
        for root in (RESTORE_ROOT, IQA_ROOT):        # 单文件结果: <数据集>.txt
            d = results_dir / root / v.rel
            if d.is_dir():
                names.update(p.stem for p in d.iterdir()
                             if p.is_file() and p.suffix.lower() == ".txt")
    ordered = [d for d in DATASETS_ORDER if d in names]
    ordered += sorted(d for d in names if d not in DATASETS_ORDER)
    return ordered


def count_images(folder: Path, exts=IMAGE_EXTS) -> int:
    """递归统计目录下图片数 (目录不存在返回 0)。"""
    if not folder.is_dir():
        return 0
    return sum(1 for p in folder.rglob("*")
               if p.is_file() and p.suffix.lower() in exts)


def count_derived_images(root: Path, exts=IMAGE_EXTS) -> int:
    """按命名规则统计派生图: *[-_]edit<数字>.jpg / 成对 *_1.jpg (存在同名 *_0.jpg)。"""
    n = 0
    for p in root.rglob("*"):
        if not p.is_file() or p.suffix.lower() not in exts:
            continue
        stem = p.stem
        if RE_DERIVED_STEM.search(stem):
            n += 1
        elif stem.endswith(PAIR_DERIVED_SUFFIX):
            orig = p.with_name(stem[: -len(PAIR_DERIVED_SUFFIX)] + PAIR_ORIG_SUFFIX + p.suffix)
            if orig.exists():
                n += 1
    return n


def resolve_dataset_path(ds: str, overrides: dict[str, str]) -> Path | None:
    """数据集目录: CLI 覆写 > DATASET_PATHS 注册表 > ~/data/<ds> 兜底。"""
    if ds in overrides:
        return Path(overrides[ds]).expanduser()
    if ds in DATASET_PATHS:
        return Path(DATASET_PATHS[ds]).expanduser()
    cand = Path(DATASET_PATH_FALLBACK.format(ds=ds)).expanduser()
    return cand if cand.is_dir() else None


def count_group_derived(root: Path, groups: dict[str, int], exts=IMAGE_EXTS):
    """按数据集专属折算规则统计派生图真值, 返回 (数量, 说明)。

    真值 = Σ (子目录图片数 / 该子目录每样本图片数); 图片数不能整除时告警并取整,
    规则里列出的子目录缺失时告警并跳过。
    """
    total, parts, missing = 0, [], []
    for sub, div in groups.items():
        d = root / sub
        if not d.is_dir():
            missing.append(sub)
            continue
        n = count_images(d, exts)
        if div > 0 and n % div:
            print(f"[警告] {d} 图片数 {n} 不能被每样本图数 {div} 整除, 按整数折算",
                  file=sys.stderr)
        total += n // max(div, 1)
        parts.append(f"{sub} {n}/{div}")
    if missing:
        print(f"[警告] 数据集专属规则中的子目录不存在, 已跳过: {'/'.join(missing)}"
              f" ({root})", file=sys.stderr)
    return total, ("数据集专属折算规则 (" + " + ".join(parts) + ")" if parts else "")


def resolve_recall_denom(ds: str, overrides: dict[str, int], path_overrides: dict[str, str]):
    """解析召回率分母 (派生图真值总数), 返回 (分母 or nan, 来源说明)。

    优先级: 命令行 > <数据集>/edit/ 目录 > 数据集专属折算规则 > 派生图命名规则。
    """
    if ds in overrides:
        return float(overrides[ds]), "命令行 --recall-denom 指定"
    root = resolve_dataset_path(ds, path_overrides)
    if root is None or not root.is_dir():
        return np.nan, f"数据集目录不存在 (尝试: {root})"
    edit_dir = root / RECALL_EDIT_DIRNAME
    if (n := count_images(edit_dir)):
        return float(n), f"{edit_dir} 递归图片数"
    if ds in RECALL_DENOM_GROUP_RULES:
        n, desc = count_group_derived(root, RECALL_DENOM_GROUP_RULES[ds])
        if n:
            return float(n), desc
    if (n := count_derived_images(root)):
        return float(n), "派生图命名规则统计 (edit<数字> / _0-_1 成对)"
    return np.nan, f"未找到真值 (可用 --recall-denom {ds}=<数量> 指定)"


def load_variant(results_dir: Path, v: Variant, ds: str, use_nonbase: bool,
                 latency_scope: str):
    """读入 (模式, 数据集) 的全部结果, 返回指标 dict (缺项为 nan/None)。"""
    out = dict(throughput=np.nan, reduction=np.nan, recall=np.nan, nonbase=np.nan,
               total=np.nan, bar=None, quality=None, latency=None, latency_used=None)

    # ---- 压缩报告: 吞吐 / reduction / 召回率分子 ----
    comp_dir = results_dir / COMPRESS_ROOT / v.rel / ds
    txts = sorted(comp_dir.glob("*.txt"))
    if not txts:
        print(f"[警告] 缺少压缩报告: {comp_dir}", file=sys.stderr)
    elif (rep := parse_compress_report(txts[-1])) is None:
        print(f"[警告] 压缩报告解析失败: {txts[-1]}", file=sys.stderr)
    else:
        out["bar"] = rep
        out["nonbase"] = float(rep["nonbase"])
        out["total"] = float(rep["total"]) if rep["total"] is not None else np.nan
        ratio_pct = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
        if ratio_pct is not None:
            out["reduction"] = 100.0 - ratio_pct          # reduction率 = 1 - 压缩率
        else:
            print(f"[警告] 压缩报告缺压缩率字段: {txts[-1].name}", file=sys.stderr)
        if rep["throughput"] is not None:
            out["throughput"] = rep["throughput"]
        else:
            print(f"[警告] 压缩报告缺吞吐字段: {txts[-1].name}", file=sys.stderr)

    # ---- 恢复时延 summary: 箱线图 5 数 ----
    lat_path = results_dir / RESTORE_ROOT / v.rel / f"{ds}.txt"
    if not lat_path.is_file():
        print(f"[警告] 缺少恢复时延 summary: {lat_path}", file=sys.stderr)
    elif (summary := parse_restore_summary(lat_path)) is None:
        print(f"[警告] 恢复时延 summary 解析失败: {lat_path}", file=sys.stderr)
    else:
        out["latency"] = summary
        out["latency_used"] = latency_scope
        if not summary[latency_scope]:
            other = "all" if latency_scope == "nonbase" else "nonbase"
            print(f"[警告] {lat_path.name} 缺 {latency_scope} 口径统计, 回退 {other} 口径",
                  file=sys.stderr)
            out["latency_used"] = other

    # ---- iqa 报告: 恢复质量 5 数 ----
    iqa_path = results_dir / IQA_ROOT / v.rel / f"{ds}.txt"
    if not iqa_path.is_file():
        print(f"[警告] 缺少 iqa 报告: {iqa_path}", file=sys.stderr)
    elif (q := parse_iqa_report(iqa_path)) is None:
        print(f"[警告] iqa 报告解析失败: {iqa_path}", file=sys.stderr)
    else:
        out["quality"] = q
    return out


# ============================================================================
# 五、绘图
# ============================================================================

def apply_rc():
    """应用全局样式。"""
    matplotlib.rcParams["font.family"] = FONT_FAMILY
    matplotlib.rcParams["font.size"] = FONT_SIZE
    matplotlib.rcParams["axes.unicode_minus"] = False
    matplotlib.rcParams["hatch.linewidth"] = HATCH_LW
    matplotlib.rcParams["figure.dpi"] = FIG_DPI
    matplotlib.rcParams["savefig.dpi"] = FIG_DPI
    matplotlib.rcParams["pdf.fonttype"] = PDF_FONT_TYPE   # pdf 字体嵌入 (TrueType, 可编辑/可被投稿系统接受)
    matplotlib.rcParams["ps.fonttype"] = PDF_FONT_TYPE


def variant_style(v: Variant) -> dict:
    """模式 -> 面/边/条纹样式 (支持 VARIANT_STYLE_OVERRIDES 覆写)。"""
    style = dict(facecolor=FAMILY_COLORS.get(v.mode, DEFAULT_COLOR),
                 hatch=(QUANT_HATCH.get(v.quant, "") if v.quant is not None
                        else FAMILY_HATCH.get(v.mode, "")),
                 edgecolor=EDGE_COLOR, linewidth=EDGE_LW, alpha=PATCH_ALPHA)
    style.update(VARIANT_STYLE_OVERRIDES.get(v.key, {}))
    return style


def legend_handles(variants: list[Variant]) -> list:
    """图例手柄: 与柱子/箱体同款 (颜色 = 方法族, 条纹 = 量化系数)。"""
    return [Patch(label=v.label, **variant_style(v)) for v in variants]


def ds_title(ds: str) -> str:
    return DATASET_TITLES.get(ds, ds)


def save_fig(fig, out_base: Path, show: bool):
    """按 FIG_EXTS 逐种格式保存 (out_base = 不含扩展名的路径; pdf 等矢量图不受 dpi 限制)。"""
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


def plot_legend(variants: list[Variant], out_base: Path, show: bool):
    """单独一张图例图 (图例已从主图移出; 柱状图与箱线图共用同一套配色, 故只出一份)。"""
    if not LEGEND_FIG["enable"] or not variants:
        return
    fig = plt.figure(figsize=LEGEND_FIG["figsize"])
    fig.legend(legend_handles(variants), [v.label for v in variants],
               loc=LEGEND_FIG["loc"], ncol=min(LEGEND_FIG["ncol"], len(variants)),
               fontsize=LEGEND_FIG["fontsize"], frameon=LEGEND_FIG["frameon"],
               columnspacing=LEGEND_FIG["columnspacing"],
               handlelength=LEGEND_FIG["handlelength"],
               handleheight=LEGEND_FIG["handleheight"],
               labelspacing=LEGEND_FIG["labelspacing"], title=LEGEND_FIG["title"])
    save_fig(fig, out_base, show)


# ---------------- 柱状图 ----------------

def plot_bars(mats: dict[str, np.ndarray], variants: list[Variant], datasets: list[str],
              out_base: Path, ratio_label: str, show: bool):
    """1x3 柱状图: 压缩吞吐 | reduction率 | 召回率 (x = 数据集分组, 每组 = 各模式)。

    子图标题按 BAR_SHOW_TITLE; 图例默认不在图内 (改为单独出图, 见 plot_legend)。
    """
    n_v, n_d = len(variants), len(datasets)
    slot = BAR_GROUP_WIDTH / n_v
    bar_w = slot * (1.0 - BAR_INNER_GAP_RATIO)
    offsets = (np.arange(n_v) - (n_v - 1) / 2.0) * slot
    x = np.arange(n_d, dtype=float)

    fig, axes = plt.subplots(1, 3, figsize=(BAR_PANEL_SIZE[0] * 3, BAR_PANEL_SIZE[1]))
    for ax, (key, title, ylab, fmt) in zip(axes, BAR_METRICS):
        mat = mats[key]                                  # [n_v, n_d]
        for i, v in enumerate(variants):
            ax.bar(x + offsets[i], mat[i], width=bar_w, label=v.label, **variant_style(v))
        vmax = np.nanmax(mat) if np.any(np.isfinite(mat)) else np.nan
        top = vmax * BAR_YLIM_HEADROOM if np.isfinite(vmax) else BAR_YLIM_MIN
        ax.set_ylim(0, max(top, BAR_YLIM_MIN))
        if BAR_VALUE_SHOW:
            off = BAR_VALUE_OFFSET_FRAC * ax.get_ylim()[1]
            for i in range(n_v):
                for j in range(n_d):
                    val = mat[i, j]
                    if np.isfinite(val):
                        ax.text(x[j] + offsets[i], val + off, fmt.format(val),
                                ha="center", va="bottom", rotation=BAR_VALUE_ROTATION,
                                fontsize=BAR_VALUE_FONTSIZE, clip_on=False)
                    else:
                        ax.text(x[j] + offsets[i], off, BAR_VALUE_NA, ha="center",
                                va="bottom", fontsize=BAR_VALUE_FONTSIZE,
                                color=BAR_VALUE_NA_COLOR, clip_on=False)
        if key == "reduction":
            title = BAR_REDUCTION_TITLE.format(ratio=ratio_label)
            ylab = BAR_REDUCTION_YLABEL
        ax.set_xticks(x)
        ax.set_xticklabels([ds_title(d) for d in datasets], fontsize=BAR_XTICK_FONTSIZE,
                           rotation=BAR_XTICK_ROTATION,
                           ha="center" if BAR_XTICK_ROTATION == 0 else "right")
        ax.set_ylabel(ylab, fontsize=BAR_YLABEL_FONTSIZE)
        if BAR_SHOW_TITLE:
            ax.set_title(title, fontsize=BAR_TITLE_FONTSIZE, pad=BAR_TITLE_PAD)
        ax.tick_params(axis="y", labelsize=BAR_YTICK_FONTSIZE)
        ax.grid(**BAR_GRID_PROPS)
        ax.set_axisbelow(True)
    if BAR_SUPTITLE:
        fig.suptitle(BAR_SUPTITLE, fontsize=BAR_SUPTITLE_FONTSIZE)
    fig.subplots_adjust(**BAR_MARGINS)
    if BAR_LEGEND["show"]:
        fig.legend(legend_handles(variants), [v.label for v in variants],
                   loc=BAR_LEGEND["loc"], bbox_to_anchor=BAR_LEGEND["bbox"],
                   ncol=min(BAR_LEGEND["ncol"], n_v), fontsize=BAR_LEGEND["fontsize"],
                   frameon=BAR_LEGEND["frameon"], columnspacing=BAR_LEGEND["columnspacing"],
                   handlelength=BAR_LEGEND["handlelength"],
                   handleheight=BAR_LEGEND["handleheight"], title=BAR_LEGEND["title"])
    save_fig(fig, out_base, show)


# ---------------- 箱线图 ----------------

def bxp_stats(entries):
    """[(stats dict, fliers list)] -> ax.bxp 的 stats (须线 = min/max)。"""
    out = []
    for s, fliers in entries:
        st = dict(med=s["median"], q1=s["q1"], q3=s["q3"],
                  whislo=s["min"], whishi=s["max"], fliers=list(fliers or []))
        if np.isfinite(s.get("mean", np.nan)):
            st["mean"] = s["mean"]
        out.append(st)
    return out


def draw_boxes(ax, entries, variants, pct_keys, axes_pool):
    """在 ax 上画箱体 (样式取各模式配置), 并在 axes_pool 中各轴上叠加分位刻度。"""
    bp = ax.bxp(bxp_stats(entries), showmeans=BOX_SHOWMEANS, showfliers=BOX_SHOWFLIERS,
                patch_artist=True, widths=BOX_WIDTH, meanprops=BOX_MEAN_PROPS,
                medianprops=BOX_MEDIAN_PROPS, whiskerprops=BOX_WHISKER_PROPS,
                capprops=BOX_CAP_PROPS, flierprops=BOX_FLIER_PROPS)
    for patch, v in zip(bp["boxes"], variants):
        patch.set(**variant_style(v))
    if pct_keys:
        _add_pct_marks(axes_pool, entries, pct_keys)
    return bp


def _pct_tick(axes_pool, x, val, label: str, above: bool):
    """在箱体位置 x 处画分位短横线并标注 (只画在 val 落入其 y 范围的那根轴上)。"""
    if val is None or not np.isfinite(val):
        return
    for ax in axes_pool:
        lo, hi = ax.get_ylim()
        if lo <= val <= hi:
            ax.hlines(val, x - PCT_HALF_WIDTH, x + PCT_HALF_WIDTH, color=PCT_COLOR,
                      linewidth=PCT_LW, zorder=4)
            dx, dy = PCT_LABEL_OFFSET_PTS
            ax.annotate(f"P{label.upper()}", xy=(x + PCT_HALF_WIDTH, val),
                        xytext=(dx, dy if above else -dy), textcoords="offset points",
                        fontsize=PCT_FONTSIZE, color=PCT_COLOR,
                        ha="left", va="bottom" if above else "top", zorder=5)
            return


def _add_pct_marks(axes_pool, entries, pct_keys):
    """为每个箱体叠加分位刻度 (低分位标在线下方, 高分位标在线上方)。"""
    for i, (s, _) in enumerate(entries):
        for k in pct_keys:
            _pct_tick(axes_pool, i + 1, s.get(k, np.nan), k, above=(k in ("p10", "p90", "p99")))


def _panel_break(entries) -> tuple[float, float] | None:
    """判断该子图是否需要断轴, 需要则返回 (断点, 上轴上限)。"""
    if not BREAK_ENABLE:
        return None
    q3_max = max(s["q3"] for s, _ in entries)
    vmax = max(s["max"] for s, _ in entries)
    p99_max = max(s.get("p99", s["q3"]) for s, _ in entries)
    brk = max(p99_max * BREAK_P99_PAD, q3_max * BREAK_Q3_PAD)
    top_hi = vmax * BREAK_TOP_PAD
    if brk >= top_hi or vmax < q3_max * BREAK_MIN_RATIO:
        return None                                   # 尾部不重, 不需要断轴
    return brk, top_hi


def plot_box_panels(metric: str, panels, variants, ylabel: str, out_base: Path, show: bool):
    """1xN 箱线图 (每个数据集一个子图, 子图内各模式并排)。

    panels: [(数据集名, [(stats, fliers), ...]), ...] (顺序与 variants 对齐)
    子图标题 (数据集名) 按 BOX_SHOW_TITLE; 模式名在 x 轴刻度上 (图例另见 plot_legend)。
    """
    ncol = len(panels)
    breaks = [_panel_break(e) for _, e in panels]
    fig = plt.figure(figsize=(BOX_PANEL_SIZE[0] * ncol, BOX_PANEL_SIZE[1]))
    if any(breaks):
        gs = fig.add_gridspec(2, ncol, height_ratios=BREAK_HEIGHT_RATIOS,
                              hspace=BREAK_HSPACE, **BOX_MARGINS)
    else:
        gs = fig.add_gridspec(1, ncol, **BOX_MARGINS)

    pct_keys = PCT_MARKS.get(metric) or ()
    fixed = BOX_YLIM_FIXED.get(metric)
    for j, (ds, entries) in enumerate(panels):
        brk = breaks[j]
        if brk is not None:
            ax_bot = fig.add_subplot(gs[1, j])
            ax_top = fig.add_subplot(gs[0, j], sharex=ax_bot)
            ax_pool = [ax_bot, ax_top]
            # 先定 y 范围再画箱体 (分位刻度按各自 ylim 决定画在哪根轴上)
            ax_bot.set_ylim(0, brk[0])
            ax_top.set_ylim(brk[0], brk[1])
            draw_boxes(ax_bot, entries, variants, pct_keys, ax_pool)
            bp_top = draw_boxes(ax_top, entries, variants, None, ax_pool)
            # 上轴只保留须线尾段 (须线 + max 端封口): 箱体/中位线/均值/离群点都在断口
            # 之下, 保留会被 matplotlib 夹到轴下边界, 在断口处渲染出一道多余横线
            for name in ("boxes", "medians", "means", "fliers"):
                for artist in bp_top[name]:
                    artist.set_visible(False)
            # 断开相接的 spine 并加斜线断口标记
            ax_top.spines["bottom"].set_visible(False)
            ax_bot.spines["top"].set_visible(False)
            ax_top.tick_params(top=False, bottom=False, labeltop=False, labelbottom=False)
            kw = dict(marker=[(-1, -BREAK_MARKER_D), (1, BREAK_MARKER_D)],
                      markersize=BREAK_MARKER_SIZE, linestyle="none", color="k",
                      mec="k", mew=1, clip_on=False)
            ax_bot.plot([0, 1], [1, 1], transform=ax_bot.transAxes, **kw)
            ax_top.plot([0, 1], [0, 0], transform=ax_top.transAxes, **kw)
            for ax in ax_pool:
                ax.grid(**BOX_GRID_PROPS)
                ax.set_axisbelow(True)
                ax.tick_params(axis="y", labelsize=BOX_YTICK_FONTSIZE)
            if BOX_SHOW_TITLE:
                ax_top.set_title(ds_title(ds), fontsize=BOX_TITLE_FONTSIZE, pad=BOX_TITLE_PAD)
            label_ax = ax_bot
        else:
            ax = fig.add_subplot(gs[:, j])
            lo = min(s["min"] for s, _ in entries)
            hi = max(s["max"] for s, _ in entries)
            y0 = lo * BOX_YLIM_PAD_LO if BOX_YLIM_AUTO_BOTTOM else 0.0
            ax.set_ylim(*(fixed if fixed else (y0, hi * BOX_YLIM_PAD_HI)))
            draw_boxes(ax, entries, variants, pct_keys, [ax])
            ax.grid(**BOX_GRID_PROPS)
            ax.set_axisbelow(True)
            ax.tick_params(axis="y", labelsize=BOX_YTICK_FONTSIZE)
            if BOX_SHOW_TITLE:
                ax.set_title(ds_title(ds), fontsize=BOX_TITLE_FONTSIZE, pad=BOX_TITLE_PAD)
            label_ax = ax
        label_ax.set_xticks(range(1, len(variants) + 1))
        label_ax.set_xticklabels([v.label for v in variants], fontsize=BOX_XTICK_FONTSIZE,
                                 rotation=BOX_XTICK_ROTATION, ha=BOX_XTICK_HA)
    fig.text(BOX_YLABEL_X, 0.5, ylabel, rotation=90, va="center", ha="center",
             fontsize=BOX_YLABEL_FONTSIZE)
    save_fig(fig, out_base, show)


# ============================================================================
# 六、文本校验表
# ============================================================================

def fmt_cell(v, width, spec=".2f"):
    return f"{v:>{width}{spec}}" if np.isfinite(v) else f"{'N/A':>{width}}"


def print_matrix(title: str, mat: np.ndarray, variants, datasets, spec=".2f", width=10):
    print(f"--- {title} ---")
    print(f"{'mode':<14}" + "".join(f"{ds_title(d):>{max(width, len(ds_title(d)) + 1)}}"
                                    for d in datasets))
    for i, v in enumerate(variants):
        row = "".join(fmt_cell(mat[i, j], max(width, len(ds_title(datasets[j])) + 1), spec)
                      for j in range(len(datasets)))
        print(f"{v.label:<14}{row}")
    print()


def print_box_table(title, mats, variants, datasets, spec=".3f"):
    """箱线图分位统计校验表: 行 = 模式, 列 = (数据集 x 分位键)。"""
    print(f"--- {title} ---")
    head = f"{'mode':<14}"
    for ds in datasets:
        head += f"| {ds_title(ds):<{9 * len(BOX_KEYS)}}"
    print(head)
    print(f"{'':<14}" + "".join("| " + "".join(f"{k:>9}" for k in BOX_KEYS) for _ in datasets))
    for i, v in enumerate(variants):
        row = f"{v.label:<14}"
        for j, _ in enumerate(datasets):
            stats = mats[i][j] or {}
            row += "| " + "".join(fmt_cell(stats.get(k, np.nan), 9, spec) for k in BOX_KEYS)
        print(row)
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
    """打印当前生效的主要样式项 (便于对照调试)。"""
    def dump(name, obj):
        print(f"{name}: {obj}")
    for name in ("FONT_FAMILY", "FONT_SIZE", "HATCH_LW", "FIG_DPI", "FIG_EXTS",
                 "PDF_FONT_TYPE", "SAVE_TRANSPARENT",
                 "SAVE_PAD_INCHES", "FAMILY_COLORS", "FAMILY_LABELS", "FAMILY_HATCH",
                 "QUANT_HATCH", "QUANT_LABEL_FMT", "PATCH_ALPHA", "EDGE_COLOR", "EDGE_LW",
                 "VARIANT_STYLE_OVERRIDES", "BAR_PANEL_SIZE", "BAR_MARGINS",
                 "BAR_GROUP_WIDTH", "BAR_INNER_GAP_RATIO", "BAR_VALUE_ROTATION",
                 "BAR_VALUE_FONTSIZE", "BAR_VALUE_SHOW", "BAR_YLIM_HEADROOM", "BAR_LEGEND",
                 "LEGEND_FIG", "BAR_XTICK_FONTSIZE", "BAR_SHOW_TITLE", "BAR_TITLE_FONTSIZE",
                 "BAR_GRID_PROPS",
                 "BOX_PANEL_SIZE", "BOX_MARGINS", "BOX_WIDTH", "BOX_SHOWMEANS",
                 "BOX_SHOWFLIERS", "BOX_MEDIAN_PROPS", "BOX_WHISKER_PROPS", "BOX_MEAN_PROPS",
                 "BOX_FLIER_PROPS", "BOX_XTICK_ROTATION", "BOX_XTICK_FONTSIZE",
                 "BOX_SHOW_TITLE", "BOX_TITLE_FONTSIZE", "BOX_YLABEL_FONTSIZE", "BOX_GRID_PROPS",
                 "BOX_YLIM_PAD_LO", "BOX_YLIM_PAD_HI", "BOX_YLIM_AUTO_BOTTOM",
                 "BOX_YLIM_FIXED", "PCT_MARKS", "PCT_COLOR", "PCT_LW", "PCT_HALF_WIDTH",
                 "PCT_FONTSIZE", "PCT_LABEL_OFFSET_PTS", "BREAK_ENABLE", "BREAK_MIN_RATIO",
                 "BREAK_P99_PAD", "BREAK_Q3_PAD", "BREAK_TOP_PAD", "BREAK_HEIGHT_RATIOS",
                 "BREAK_HSPACE", "BREAK_MARKER_SIZE", "BREAK_MARKER_D", "LATENCY_SCOPE",
                 "DATASET_PATHS", "RECALL_EDIT_DIRNAME", "RECALL_DENOM_GROUP_RULES"):
        dump(name, globals().get(name))


def main():
    global FIG_DPI, FIG_EXTS
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="compress_mode 实验绘图 (dct / pixel[q] / auto[q])",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default=str(here),
                    help="实验结果根目录, 内含 compress_results/ restore_results/ iqa_results/"
                         f" (默认: 脚本同级目录 {here})")
    ap.add_argument("--out", default=str(here / "plot"), help="图片输出目录 (默认: 脚本同级 plot/)")
    ap.add_argument("--format", default="",
                    help=f"输出格式, 逗号分隔 (默认 {','.join(FIG_EXTS)}; 如 png,pdf / pdf / svg)")
    ap.add_argument("--datasets", default="",
                    help="只画指定数据集 (逗号分隔; 默认全部自动发现)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率, 含 base 图)")
    ap.add_argument("--latency-include-base", action="store_true",
                    help="时延箱线图改用含 base 口径 (默认不含 base, 即仅被压缩图)")
    ap.add_argument("--dataset-path", default="",
                    help="数据集目录覆写, 形如 ds=/path,ds=/path")
    ap.add_argument("--recall-denom", default="",
                    help="召回率分母(派生图真值总数)覆写, 形如 ds=12345,ds=678")
    ap.add_argument("--dpi", type=int, default=None, help=f"位图 (png) 分辨率 (默认 {FIG_DPI})")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    ap.add_argument("--list-style", action="store_true", help="打印当前样式配置后退出")
    args = ap.parse_args()

    if args.list_style:
        list_style()
        return

    if args.dpi:
        FIG_DPI = args.dpi
    if args.format:
        FIG_EXTS = [e.strip().lower().lstrip(".") for e in args.format.split(",") if e.strip()]
        if not FIG_EXTS:
            sys.exit("错误: --format 未给出有效格式 (示例: --format png,pdf)")
    latency_scope = "all" if args.latency_include_base else LATENCY_SCOPE
    apply_rc()

    results_dir = Path(args.results).expanduser()
    out_dir = Path(args.out).expanduser()
    path_overrides = {k: str(Path(v).expanduser())
                      for k, v in parse_kv_pairs(args.dataset_path).items()}
    denom_overrides = parse_kv_pairs(args.recall_denom, int)
    ratio_key = "非Base压缩率" if args.nonbase else "整体压缩率"
    ratio_label = "non-base ratio" if args.nonbase else "overall ratio"

    variants = discover_variants(results_dir)
    datasets = discover_datasets(results_dir, variants)
    if args.datasets:
        want = [d.strip() for d in args.datasets.split(",") if d.strip()]
        missing = [d for d in want if d not in datasets]
        if missing:
            sys.exit(f"错误: 结果目录中不存在数据集 {missing} (可用: {datasets})")
        datasets = want
    if not variants or not datasets:
        sys.exit(f"错误: 结果目录中未发现实验数据: {results_dir}")

    print(f"[结果根目录] {results_dir}")
    print(f"[模式] {len(variants)} 个: " + " | ".join(v.label for v in variants))
    print(f"[数据集] {len(datasets)} 个: " + " | ".join(ds_title(d) for d in datasets))
    print(f"[口径] reduction = 1 - {ratio_key}; 恢复时延 = "
          f"{'含 base (未压缩图计 0ms)' if latency_scope == 'all' else '不含 base (仅被压缩图)'}")
    print(f"[输出格式] {', '.join(FIG_EXTS)}")

    # ---- 召回率分母 (每个数据集一次, 直接扫盘, 有缓存) ----
    denoms, denom_src = {}, {}
    for ds in datasets:
        denoms[ds], denom_src[ds] = resolve_recall_denom(ds, denom_overrides, path_overrides)
        if not np.isfinite(denoms[ds]):
            print(f"[警告] {ds_title(ds)} 召回率真值缺失 ({denom_src[ds]}), "
                  f"该数据集召回率置 N/A", file=sys.stderr)
    print("[召回率真值] " + "; ".join(
        f"{ds_title(d)}: " + (f"{denoms[d]:.0f} ({denom_src[d]})" if np.isfinite(denoms[d])
                              else denom_src[d]) for d in datasets))

    # ---- 读数 ----
    n_v, n_d = len(variants), len(datasets)
    data = {}
    for v in variants:
        data[v.key] = {ds: load_variant(results_dir, v, ds, args.nonbase, latency_scope)
                       for ds in datasets}
        cnt = lambda key: sum(1 for ds in datasets if data[v.key][ds][key] is not None)  # noqa: E731
        print(f"[{v.label}] 有效数据: 吞吐/reduction {cnt('bar')}/{n_d} 压缩报告, "
              f"质量 {cnt('quality')}/{n_d}, 时延 {cnt('latency')}/{n_d}")

    # ---- 指标矩阵 (召回率 = 非Base图片数 / 数据集派生图真值) ----
    mats = {k: np.full((n_v, n_d), np.nan) for k in ("throughput", "reduction", "recall")}
    for i, v in enumerate(variants):
        for j, ds in enumerate(datasets):
            d = data[v.key][ds]
            for k in mats:
                mats[k][i, j] = d[k]
            if np.isfinite(denoms[ds]) and np.isfinite(d["nonbase"]):
                mats["recall"][i, j] = 100.0 * d["nonbase"] / denoms[ds]
            d["recall"] = mats["recall"][i, j]

    # ---- 1) 柱状图: 吞吐 / reduction / 召回率 ----
    plot_bars(mats, variants, datasets, out_dir / "bar_metrics", ratio_label, args.show)

    # ---- 1b) 单独图例图 (图例已从主图移出; 柱状图与箱线图共用同一套配色) ----
    plot_legend(variants, out_dir / LEGEND_FIG["name"], args.show)

    # ---- 2) 箱线图: 恢复质量 (iqa 5 数 + 失真散点) ----
    panels_q, methods = [], set()
    for j, ds in enumerate(datasets):
        entries = []
        for i, v in enumerate(variants):
            q = data[v.key][ds]["quality"]
            if q is None or not {"min", "q1", "median", "q3", "max"} <= q[2].keys():
                print(f"[警告] {v.label} / {ds} 缺 iqa 非失真统计, 质量箱体跳过",
                      file=sys.stderr)
                continue
            methods.add((q[0] or "iqa").lower())
            entries.append((q[2], q[3]))
        if entries:
            panels_q.append((ds, entries))
    if panels_q:
        method = sorted(methods)[0] if len(methods) == 1 else "+".join(sorted(methods))
        ylabel = (QUALITY_YLABEL_FMT.format(method=method.upper()) if method in ("psnr",)
                  else QUALITY_YLABEL_NO_UNIT.format(method=method.upper()))
        plot_box_panels("quality", panels_q, variants, ylabel,
                        out_dir / "box_quality", args.show)

    # ---- 3) 箱线图: 恢复时延 (bench 5 数, 尾部极重自动断轴) ----
    panels_l, used_scopes = [], set()
    for j, ds in enumerate(datasets):
        entries = []
        for i, v in enumerate(variants):
            d = data[v.key][ds]
            scope = d["latency_used"] or latency_scope
            stats = (d["latency"] or {}).get(scope, {})
            if not {"min", "q1", "median", "q3", "max"} <= stats.keys():
                print(f"[警告] {v.label} / {ds} 缺时延分位统计, 时延箱体跳过", file=sys.stderr)
                continue
            used_scopes.add(scope)
            entries.append((stats, []))
        if entries:
            panels_l.append((ds, entries))
    if panels_l:
        ylabel = LATENCY_YLABEL if (used_scopes == {"all"}) else LATENCY_YLABEL_NONBASE
        plot_box_panels("latency", panels_l, variants, ylabel,
                        out_dir / "box_latency", args.show)

    # ---- 文本校验表 ----
    print_matrix("压缩吞吐 (MB/s) — 行=模式, 列=数据集", mats["throughput"], variants, datasets)
    print_matrix(f"reduction率 (%) = 1 - {ratio_key}", mats["reduction"], variants, datasets)
    print_matrix(f"召回率 (%) = 非Base图片数 / 派生图真值 (分母: "
                 + ", ".join(f"{ds_title(d)}=" + (f"{denoms[d]:.0f}" if np.isfinite(denoms[d])
                                                  else "N/A") for d in datasets) + ")",
                 mats["recall"], variants, datasets)
    if panels_q:
        qm = [[data[v.key][ds]["quality"][2] if data[v.key][ds]["quality"] else {}
               for ds in datasets] for v in variants]
        print_box_table(f"恢复质量分位统计 ({method})", qm, variants, datasets)
    if panels_l:
        lm = [[(data[v.key][ds]["latency"] or {}).get(
            data[v.key][ds]["latency_used"] or latency_scope, {}) for ds in datasets]
            for v in variants]
        print_box_table("恢复时延分位统计 (ms, "
                        + ("含 base" if used_scopes == {"all"} else "不含 base") + ")",
                        lm, variants, datasets)
    print(f"reduction 分子口径: 1 - {ratio_key}; 召回率分子: 报告非Base图片数; "
          f"图已输出到 {out_dir} (格式: {', '.join(FIG_EXTS)})")


if __name__ == "__main__":
    main()
