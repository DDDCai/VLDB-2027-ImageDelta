#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_feature_num_panel.py — feature_num 实验折线图 (半栏 panels 版)

与 plot_feature_num.py 的区别 (数据口径 / 读数逻辑完全一致, 只改版式):
    老脚本每个指标各占一张 7.2x3.8 in 画布 (再加一张 1x3 组合图 = 14.7 in 宽),
    排进论文要占很大篇幅; 本脚本把三个指标 (吞吐 / reduction / 召回率) 并排拼成
    一张 1 行 x 3 列 的 panels 图, 只占论文半栏空间:
        - 整图宽度 = HALF_COL_WIDTH (默认 3.5 in, IEEE 单栏宽; ACM 3.33 /
          Elsevier 3.54 改这一行即可); 每列宽 = 整图宽 / 3, 子图高 = PANEL_HEIGHT;
        - 三列共享 x 轴 (横轴 = 每张图特征数, sharex=True): 三列刻度完全对齐,
          整图只在最下方居中共用一条 x 轴标签;
        - 指标名 + 单位放子图标题 (半栏三列下每列只有 ~1.17 in 宽, 放不下旋转 y 轴
          标签; 想要旋转标签可开 YLABEL_SHOW, 并把 PANEL_MARGINS 的 left 调大);
        - 三个数据集只有一份图例: 默认画在整图最上方 (三列共用), 同时另出一张单独
          的图例图 legend.<ext>, 便于论文排版时自己摆放 (LEGEND_FIG.enable 可关)。
    图内默认不标数值 (VALUE_ANNOTATE=False, 半栏图里数字会顶满), 数值校验看脚本
    打印的终端表格。

横轴落位 (X_MODE):
    "numeric"     特征数取数值本身落位 (默认, 与老脚本一致: 8→16 间距 8, 16→32 间距
                  16, 32→64 间距 32): 曲线的陡缓如实反映特征数增长的边际收益, 不会
                  因为把横轴拉成"等间距"而显得虚陡
    "log2"        特征数取 log2 落位 (8/16/32/64 等间距, x 轴上"每翻一倍"等宽)
    "categorical" 等间距序号 (完全不看数值; 想均匀展示 8/12/16/... 时用)

数据来源 (与 feature_num.sh 的 EXP_DIR 布局一致):
    compress_results/f<特征数>/<数据集>/<时间戳>+compass+auto.txt   压缩实验报告
    (同一目录下可能同时存在 pixel 等其它模式的历史报告, 按文件名末段模式标签过滤;
     同模式存在多份时取文件名时间戳最新的一份)

出图 (默认输出到脚本同级 fea_num/, 格式 = FIG_EXTS / --format, 默认 png + pdf):
    1) line_metrics_panel.<ext>   1 行 x 3 列 panels 图 (左→右 = 召回率 / reduction /
       吞吐; 三列共享 x 轴, 列序 = METRICS 列表顺序), 论文半栏直接摆
    2) legend.<ext>               单独的图例图 (每条折线一项, 顺序 = DATASET_ORDER)

指标口径 (与 plot_feature_num.py 一致):
    压缩吞吐    = 报告"总吞吐" (MB/s)
    reduction率 = 100 - 压缩率 (默认"整体压缩率"含 base 图; --nonbase 改用"非Base压缩率")
    召回率      = 报告"非Base图片数" / 数据集派生图真值 (分母解析规则见下)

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
    python3 plot_feature_num_panel.py                    # 全部默认路径 (结果=脚本同级, 图=fea_num/)
    python3 plot_feature_num_panel.py --features all      # 画结果里出现过的全部特征数
    python3 plot_feature_num_panel.py --features 8,16,32,64
    python3 plot_feature_num_panel.py --datasets mix,seed-data-edit
    python3 plot_feature_num_panel.py --nonbase           # reduction 改用非Base压缩率
    python3 plot_feature_num_panel.py --results <根目录> --out <图目录> --dpi 600 [--show]
    python3 plot_feature_num_panel.py --format pdf        # 只出 pdf
    python3 plot_feature_num_panel.py --format png,pdf,svg
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.ticker import MaxNLocator

# ============================================================================
# 一、样式配置区 (调试外观只改这里; --list-style 可打印全部生效值)
# ============================================================================

# ---------------- 全局 (字体 / 画布 / 保存) ----------------
# 半栏排版: 整图宽度固定为该值 (inch), 高度 = PANEL_HEIGHT x 指标数。
# 常用单栏宽: IEEE 3.5 / ACM 3.33 / Elsevier 3.54。
HALF_COL_WIDTH = 3.5
FIG_WIDTH = HALF_COL_WIDTH            # 整图宽度 (改这一行即整体换栏宽)
FONT_FAMILY = ["DejaVu Sans"]         # 字体族, 如 ["Times New Roman", "SimSun"]
FONT_SIZE = 8.0                       # 基准字号 (字号总开关: 下方所有 *_FONTSIZE 都按它的比例派生)
# 下方字号 = 系数 x FONT_SIZE; 整套缩放只改 FONT_SIZE, 只想单独调某一类文字时改对应系数。
# 半栏图宽度只有 3.5 in, 基准字号须比整栏图小得多, 否则字会顶满整幅图。
FIG_DPI = 600                         # 出图 dpi (位图; --dpi 可覆盖; 矢量格式不受其影响)
# 输出格式列表: 每项各存一份同名文件 ("png"/"pdf"/"svg" 等; CLI --format 覆写)。
FIG_EXTS = ["png", "pdf"]
PDF_FONT_TYPE = 42                    # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌, 投稿常见要求)
SAVE_TRANSPARENT = False              # 保存背景透明
SAVE_PAD_INCHES = 0.02                # 保存时四周留白 (inch)
SHOW_AFTER_SAVE = False               # 保存后是否弹窗显示 (等同 --show)
AXES_UNICODE_MINUS = False            # 负号用 ASCII 减号 (避免字体缺字)

# ---------------- 数据集外观 (颜色 / 点型 / 线型 / 显示名) ----------------
DATASET_ORDER = ["seed-data-edit", "imagepulsev2", "mix"]   # 折线绘制 / 图例 / 表格行顺序
DATASET_COLORS = {                    # 折线颜色
    "mix": "#1f77b4",                 # 蓝
    "seed-data-edit": "#d62728",      # 红
    "imagepulsev2": "#2ca02c",        # 绿
}
DATASET_MARKERS = {                   # 数据点图案
    "mix": "o",                       # 圆
    "seed-data-edit": "s",            # 方
    "imagepulsev2": "D",              # 菱形
}
DATASET_LINESTYLES = {                # 线型
    "mix": "-",
    "seed-data-edit": "--",
    "imagepulsev2": "-.",
}
DATASET_LABELS = {                    # 图例/表格显示名 (未登记的用原名)
    "mix": "Mix",
    "seed-data-edit": "Seed-Data-Edit",
    "imagepulsev2": "ImagePulseV2",
}
DEFAULT_COLOR = "#7f7f7f"             # 未登记数据集的兜底颜色
DEFAULT_MARKER = "D"                  # 未登记数据集的兜底点型
DEFAULT_LINESTYLE = ":"               # 未登记数据集的兜底线型
# 单个数据集样式覆写 (键 = 数据集名, 只写要改的字段):
DATASET_STYLE_OVERRIDES: dict[str, dict] = {
    # "mix": {"color": "#333333", "marker": "*"},
}

# ---------------- 折线 / 数据点 (半栏图: 线细, 点要看得见) ----------------
LINE_WIDTH = 1.2                      # 线宽
LINE_ALPHA = 1.0                      # 线透明度
LINE_ZORDER = 2
MARKER_SIZE = 4.6                     # 点大小 (半栏图里太小会看不出点在哪儿, 故比线粗一截)
MARKER_EDGE_COLOR = "white"           # 点描边色
MARKER_EDGE_WIDTH = 0.7               # 点描边线宽
MARKER_FILLED = True                  # 点是否填充 (False = 空心, 用 MARKER_FACE_COLOR)
MARKER_FACE_COLOR = "white"           # 空心点的填充色
CLIP_ON = True                        # 数据点超出坐标范围时是否裁切

# ---------------- 数值标注 (数据点旁的数字; 半栏图默认关闭) ----------------
VALUE_ANNOTATE = False                # 是否标注数值 (默认关闭: 点旁不显示数字)
VALUE_FONTSIZE = 0.75 * FONT_SIZE     # 数据点数值标注
VALUE_OFFSET_PTS = (0.0, 4.0)         # 相对数据点的偏移 (points, x 右为正 y 上为正)
VALUE_OFFSET_PTS_BY_DS: dict[str, tuple] = {}   # 逐数据集微调, 如 {"mix": (0, -7)}
VALUE_ROTATION = 0                    # 数值旋转角度
VALUE_HA = "center"                   # 水平对齐 (left / center / right)
VALUE_VA = "bottom"                   # 垂直对齐 (top / center / bottom)
VALUE_COLOR_FOLLOW_LINE = True        # 数值颜色跟随折线色 (False = 用 VALUE_COLOR)
VALUE_COLOR = "black"                 # 固定数值颜色 (VALUE_COLOR_FOLLOW_LINE=False 时生效)
VALUE_BBOX = None                     # 数值背景框, 如 dict(facecolor="white", alpha=0.7,
                                      #                        edgecolor="none", pad=0.6)
VALUE_ZORDER = 3

# ---------------- 横轴 (特征数) 落位 / 坐标轴 / 网格 ----------------
X_MODE = "numeric"                    # 特征数落位方式: numeric (默认, 按数值比例) / log2 / categorical
XLABEL = "Features per Image"
XLABEL_FONTSIZE = 0.90 * FONT_SIZE
XLABEL_PAD = 3.0
YLABEL_FONTSIZE = 0.90 * FONT_SIZE
YLABEL_PAD = 3.0
TICK_FONTSIZE = 0.85 * FONT_SIZE      # 刻度数字
X_MAXTICKS = 4                        # 每列最多画几个 x 刻度名 (特征数多于它时自动抽稀, 见 tick_indices)
X_TICK_ROTATION = 0                   # x 轴刻度旋转角度 (特征数名很短, 平放即可)
Y_TICK_ROTATION = 0
TICK_DIRECTION = "out"                # 刻度朝向 (out / in / inout)
TICK_LENGTH = 2.0
TICK_WIDTH = 0.8
TICK_COLOR = "black"
SPINE_LINEWIDTH = 0.8                 # 坐标轴边框线宽
SPINE_COLOR = "black"
SPINE_TOP_RIGHT = True                # 是否保留上/右边框
GRID_PROPS = dict(which="major", axis="both", linestyle="--", linewidth=0.5, alpha=0.8)
AXES_BELOW = True                     # 网格置于数据线之下
X_MARGIN = 0.05                       # 首末数据点距左右边界的留白 (占 x 轴跨度比例)
Y_PAD_LO = 0.08                       # y 下限 = 最小值 - 该比例 x 数据跨度
Y_PAD_HI = 0.12                       # y 上限 = 最大值 + 该比例 x 数据跨度
Y_MIN_ZERO = False                    # y 下限是否强制取 0 (True 时忽略 Y_PAD_LO)
# 各指标 y 轴范围 (None = 按数据自动; 元组可以只写一端, 如 (0, None) = 下限锁 0、
# 上限仍按数据自动留白)。throughput 默认锁 0 起点: 它在各数据集上的相对变化很小
# (f8→f64 只有约 -1% ~ -13%), 锁 0 才不会把这点小波动画成大起大落; 想放大差异,
# 把它改回 None 即可 (上限也能单独钉, 如 (0, 60))。
Y_LIMITS: dict[str, tuple[float | None, float | None] | None] = {
    "throughput": (0, 65),
    "reduction": None,
    "recall": None,
}

# ---------------- panels 画布 (1 行 x 3 列, 三列并排共享 x 轴) ----------------
PANEL_HEIGHT = 1.6                    # 子图高度 (inch); 整图高 = 该值 (+ 顶部图例)
PANEL_MARGINS = dict(left=0.066, right=0.988, top=0.819, bottom=0.238, wspace=0.32)
# 半栏三列: 每列绘图区只有 ~0.9 in 宽, left 要放下最左那列的 y 刻度名 ("25"/"50"),
# wspace 只要放得下相邻列的 y 刻度名 (3 位数 "100" 只在最右列, 靠 right 一侧无需留);
# bottom 放 x 刻度名 + 整图共用的 x 轴标签, top 放子图标题 (图例在画布外, 见 LEGEND)。
# top/bottom 是画布高度比例, 改 PANEL_HEIGHT 后要同步换算: 这里按"绝对留白不变"
# 折算 (原 2.0 in: 顶 0.29 / 底 0.38 in -> 新 1.6 in: 0.29/1.6=0.181, 0.38/1.6=0.238),
# 否则图一矮, x 刻度名 / 子图标题就会被边框挤住。
PANEL_NAME = "line_metrics_panel"     # panels 图文件名主干 (后缀由 FIG_EXTS 决定)
TITLE_SHOW = True                     # 子图标题 = 指标名 + 单位 (三列下没有旋转 y 轴标签的位置)
TITLE_FONTSIZE = 0.90 * FONT_SIZE
TITLE_PAD = 3.0
YLABEL_SHOW = False                   # 是否另画旋转 y 轴标签 (开了要把 PANEL_MARGINS.left 调到 ~0.11)
Y_MAXTICKS = 5                        # 每列 y 轴最多几个刻度 (列窄, 刻度名容易互相顶)
Y_TICK_EDGE_TRIM = 0.02               # 距上下边框小于该比例 (占 y 跨度) 的 y 刻度丢掉; 0 = 不丢
XLABEL_Y = 0.044                      # 整图 x 轴标签位置 (figure 坐标, 由 fig.supxlabel 画)
                                      # 0.044 x 1.6 in = 0.07 in, 与原 2.0 in 图同高

# ---------------- 图例 (整图共用一份, 默认画在整图最上方) ----------------
# 三个数据集共用一份图例: 画在整图顶部 (figure 坐标, y > 1 = 画布外, 保存时由
# bbox_inches="tight" 收进画布), 不占任何子图的绘图区; 半栏宽度下 3 项横排刚好
# 放得下; 不想画在图上就设 show=False, 排版时改用单独的图例图 (见 LEGEND_FIG)。
# bbox 的 y 是图例框下沿 (figure 坐标): 0.88 时图例底边距子图标题上沿约 0.026 in
# (实测; 再往下调到 0.87 只剩 ~0.01 in, 低于 0.86 就会压住标题)。
LEGEND = dict(show=True, loc="lower center", bbox=(0.5, 0.88), ncol=3,
              fontsize=0.85 * FONT_SIZE, frameon=False,
              columnspacing=1.0, handlelength=1.6, handletextpad=0.4,
              labelspacing=0.4, title=None)

# ---------------- 单独图例图 (图例从主图移出, 单独出一张) ----------------
# out/legend.<ext>: 每条折线一项 (顺序 = DATASET_ORDER), 便于论文排版时单独摆放
# (可缩放/换行数); enable=False 则不生成。
LEGEND_FIG = dict(enable=True, name="legend", loc="center", ncol=3,
                  fontsize=1.00 * FONT_SIZE, frameon=False, columnspacing=1.4,
                  handlelength=1.8, handletextpad=0.4, labelspacing=0.5,
                  title=None, figsize=(HALF_COL_WIDTH, 0.42))

# ---------------- 三个指标 (键, 出图名, 子图标题, y 轴标签, 数值格式, 数值单位) ----------------
# 顺序 = panels 图从左到右的列序; 标题里的 {ratio} 会被替换为 reduction 的口径说明
# (overall ratio / non-base ratio); 用不用长标题由 RATIO_IN_TITLE 决定 (半栏三列下
# 每列标题只有 ~0.9 in 宽, 默认只用短标题, 口径写进图注 / 正文里说明)。
METRICS = [
    dict(key="recall", out="line_recall",
         title="Recall (%)", title_ratio="Recall (%)",
         ylabel="Recall (%)", fmt="{:.2f}", unit="%"),
    dict(key="reduction", out="line_reduction",
         title="Reduction (%)", title_ratio="Reduction (%)\n= 1 - {ratio}",
         ylabel="Reduction (%)", fmt="{:.2f}", unit="%"),
    dict(key="throughput", out="line_throughput",
         title="Throughput (MB/s)", title_ratio="Throughput (MB/s)",
         ylabel="Throughput (MB/s)", fmt="{:.1f}", unit=""),
]
RATIO_IN_TITLE = False                # True = reduction 子图标题写出口径 (= 1 - overall ratio)

# ============================================================================
# 二、实验数据配置 (结果布局 / 顺序 / 数据集路径 / 召回率真值规则)
# ============================================================================

COMPRESS_ROOT = "compress_results"    # 报告根目录 (位于 --results 下)
MODE_TAG = "auto"                     # 只取该压缩模式报告 (文件名末段标签)
METHOD_TAG = "compass"                # 只取该方法的报告 (文件名中段标签; "" = 不过滤)
FEATURE_NUMS = [8, 16, 32, 64]        # 横轴特征数 (只画这些; --features 可覆盖, all = 全部)

DATASET_PATHS = {                     # 数据集名 -> 目录 (召回率真值统计用)
    "tb": "~/data/imdedup_plus/tb",
    "seed-data-edit": "~/data/seed-data-edit",
    "imagepulsev2": "~/data/imagepulsev2",
    "mix": "~/data/syn_oi/mix",
}
DATASET_PATH_FALLBACK = "~/data/{ds}"          # 未登记数据集尝试的目录模板

IMAGE_EXTS = (".jpg", ".jpeg")                 # 与压缩器输入口径一致 (只读 jpg/jpeg)
RECALL_EDIT_DIRNAME = "edit"                   # 规则2: <数据集>/edit/ 为派生图目录
RE_DERIVED_STEM = re.compile(r"[-_]edit\d*$", re.I)   # 规则4: <名>-edit3 / <名>_edit12
PAIR_ORIG_SUFFIX, PAIR_DERIVED_SUFFIX = "_0", "_1"    # 规则4: <名>_0(原图) / _1(编辑图)
# 规则3: 数据集专属折算规则 (子目录 -> 该子目录每样本图片数; 真值 = Σ 图片数/每样本图数)
RECALL_DENOM_GROUP_RULES: dict[str, dict[str, int]] = {
    "imagepulsev2": {"Crop": 3, "AddRemove": 2, "Change": 2, "HumanFace": 2},
}

# ---------------- 报告字段正则 (行首锚定, 报告为 CRLF 行尾故不锚定行尾) ----------------
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_TOTAL_IMG = re.compile(r"^总图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)
RE_FDIR = re.compile(r"^f(\d+)$")              # 特征数结果目录: f8 / f16 / ...
RE_REPORT_TIME = re.compile(r"^(\d{8}_\d{6})")  # 报告文件名前缀时间戳


# ============================================================================
# 三、报告解析
# ============================================================================

def parse_report(path: Path):
    """解析单份压缩实验报告, 缺字段为 None, 报告不可用返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_nb = RE_NONBASE.search(text)
    if m_nb is None:
        return None
    return dict(
        nonbase=int(m_nb.group(1)),
        total=int(m.group(1)) if (m := RE_TOTAL_IMG.search(text)) else None,
        ratio_nonbase=float(m.group(1)) if (m := RE_RATIO_NB.search(text)) else None,
        ratio_overall=float(m.group(1)) if (m := RE_RATIO_ALL.search(text)) else None,
        throughput=float(m.group(1)) if (m := RE_THROUGHPUT.search(text)) else None,
    )


def find_report(fdir: Path, ds: str):
    """定位 f<特征数>/<数据集>/ 下目标模式的报告: 按文件名模式标签过滤, 取时间戳最新。"""
    comp_dir = fdir / ds
    if not comp_dir.is_dir():
        return None
    best_time, best = "", None
    for p in sorted(comp_dir.glob("*.txt")):
        tags = p.stem.split("+")
        if tags[-1] != MODE_TAG:                       # 末段 = 压缩模式
            continue
        if METHOD_TAG and METHOD_TAG not in tags[:-1]:  # 中段 = 压缩方法
            continue
        t = m.group(1) if (m := RE_REPORT_TIME.match(p.stem)) else ""
        if best is None or t >= best_time:
            best_time, best = t, p
    return best


# ============================================================================
# 四、结果发现与读取
# ============================================================================

def scan_features(results_dir: Path) -> list[int]:
    """扫描结果根目录下的 f<特征数> 目录, 返回全部特征数 (升序)。"""
    present = sorted(int(m.group(1)) for d in results_dir.iterdir()
                     if d.is_dir() and (m := RE_FDIR.match(d.name)))
    if not present:
        sys.exit(f"错误: 结果根目录下无 f<特征数> 目录: {results_dir}")
    return present


def discover_features(results_dir: Path, wanted: list[int] | None) -> list[int]:
    """返回本次要画的特征数 (wanted=None 表示全部); 与结果目录取交集后按 wanted 排序。"""
    present = set(scan_features(results_dir))
    if wanted is None:
        return sorted(present)
    nums = [n for n in wanted if n in present]
    extra = sorted(present - set(nums))
    if extra:
        print(f"[提示] 结果中存在但未绘制的特征数: {extra} (可用 --features 指定, all = 全部)")
    if not nums:
        sys.exit(f"错误: 结果目录中不存在特征数 {wanted} 的数据: {results_dir}")
    return nums


def discover_datasets(results_dir: Path, feats: list[int]) -> list[str]:
    """汇总各 f<特征数> 目录下出现的数据集名, 按 DATASET_ORDER 排序。"""
    names: set[str] = set()
    for n in feats:
        d = results_dir / f"f{n}"
        if d.is_dir():
            names.update(p.name for p in d.iterdir() if p.is_dir())
    ordered = [d for d in DATASET_ORDER if d in names]
    ordered += sorted(d for d in names if d not in DATASET_ORDER)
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


def resolve_dataset_path(ds: str, overrides: dict[str, str]) -> Path | None:
    """数据集目录: CLI 覆写 > DATASET_PATHS 注册表 > ~/data/<ds> 兜底。"""
    if ds in overrides:
        return Path(overrides[ds]).expanduser()
    if ds in DATASET_PATHS:
        return Path(DATASET_PATHS[ds]).expanduser()
    cand = Path(DATASET_PATH_FALLBACK.format(ds=ds)).expanduser()
    return cand if cand.is_dir() else None


def resolve_recall_denom(ds: str, overrides: dict[str, int], path_overrides: dict[str, str]):
    """解析召回率分母 (派生图真值总数), 返回 (分母 or nan, 来源说明)。"""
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
        return n, "派生图命名规则统计 (edit<数字> / _0-_1 成对)"
    return np.nan, f"未找到真值 (可用 --recall-denom {ds}=<数量> 指定)"


def load_matrices(results_dir: Path, feats: list[int], datasets: list[str],
                  denoms: dict[str, float], use_nonbase: bool):
    """读入全部 (特征数 x 数据集) 报告, 返回各指标矩阵 [n_ds, n_feat]。

    矩阵元素为 nan 表示该项缺失 (画图时跳过该点, 校验表中显示 N/A)。
    """
    n_d, n_f = len(datasets), len(feats)
    mats = {k: np.full((n_d, n_f), np.nan)
            for k in ("throughput", "reduction", "recall", "nonbase", "total")}
    ratio_key = "非Base压缩率" if use_nonbase else "整体压缩率"
    for j, ds in enumerate(datasets):
        for i, num in enumerate(feats):
            path = find_report(results_dir / f"f{num}", ds)
            if path is None:
                print(f"[警告] 缺少 f{num}/{ds} 的 {MODE_TAG} 模式报告, 该点置 N/A",
                      file=sys.stderr)
                continue
            rep = parse_report(path)
            if rep is None:
                print(f"[警告] 报告解析失败: {path}", file=sys.stderr)
                continue
            if rep["throughput"] is not None:
                mats["throughput"][j, i] = rep["throughput"]
            else:
                print(f"[警告] 报告缺吞吐字段: {path.name}", file=sys.stderr)
            ratio = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
            if ratio is not None:
                mats["reduction"][j, i] = 100.0 - ratio      # reduction率 = 1 - 压缩率
            else:
                print(f"[警告] 报告缺{ratio_key}字段: {path.name}", file=sys.stderr)
            mats["nonbase"][j, i] = float(rep["nonbase"])
            mats["total"][j, i] = float(rep["total"]) if rep["total"] is not None else np.nan
            if np.isfinite(denoms[ds]):
                mats["recall"][j, i] = 100.0 * rep["nonbase"] / denoms[ds]
            print(f"[读取] f{num}/{ds}: {path.name} "
                  f"(吞吐 {fmt_cell(mats['throughput'][j, i])} MB/s, "
                  f"reduction {fmt_cell(mats['reduction'][j, i])}%, "
                  f"recall {fmt_cell(mats['recall'][j, i])}%)")
    return mats


# ============================================================================
# 五、绘图
# ============================================================================

def apply_rc():
    """应用全局样式。"""
    matplotlib.rcParams["font.family"] = FONT_FAMILY
    matplotlib.rcParams["font.size"] = FONT_SIZE
    matplotlib.rcParams["axes.unicode_minus"] = AXES_UNICODE_MINUS
    matplotlib.rcParams["figure.dpi"] = FIG_DPI
    matplotlib.rcParams["savefig.dpi"] = FIG_DPI
    matplotlib.rcParams["pdf.fonttype"] = PDF_FONT_TYPE   # pdf 字体嵌入 (TrueType, 投稿常要求)
    matplotlib.rcParams["ps.fonttype"] = PDF_FONT_TYPE


def ds_label(ds: str) -> str:
    return DATASET_LABELS.get(ds, ds)


def ds_style(ds: str) -> dict:
    """数据集 -> 折线样式 (支持 DATASET_STYLE_OVERRIDES 覆写)。"""
    style = dict(color=DATASET_COLORS.get(ds, DEFAULT_COLOR),
                 marker=DATASET_MARKERS.get(ds, DEFAULT_MARKER),
                 linestyle=DATASET_LINESTYLES.get(ds, DEFAULT_LINESTYLE))
    style.update(DATASET_STYLE_OVERRIDES.get(ds, {}))
    return style


def x_positions(nums: list[int]) -> np.ndarray:
    """横轴坐标: 见 X_MODE (log2 / categorical / numeric)。"""
    vals = np.asarray(nums, dtype=float)
    if X_MODE == "categorical":
        return np.arange(len(nums), dtype=float)
    if X_MODE == "log2":
        return np.log2(vals)
    if X_MODE == "numeric":
        return vals
    sys.exit(f"错误: X_MODE 只能是 log2 / categorical / numeric, 实际为 {X_MODE}")


def tick_indices(nums: list[int]) -> list[int]:
    """选择要画 x 刻度名的下标 (特征数多到一列放不下时抽稀, 免得刻度名互相压字)。

    优先保留 2 的幂 (8/16/32/64 恰好是实验常用档位); 保留数量仍超 X_MAXTICKS 时
    退回等距下采样 (始终保住首末两个)。返回的下标按原顺序排列。
    """
    n = len(nums)
    if n <= X_MAXTICKS:
        return list(range(n))
    keep = [i for i, v in enumerate(nums) if v > 0 and (v & (v - 1)) == 0]
    if len(keep) < 2 or len(keep) > X_MAXTICKS:
        step = int(np.ceil((n - 1) / (X_MAXTICKS - 1)))
        keep = list(range(0, n, step))
        if keep[-1] != n - 1:
            keep.append(n - 1)
    return keep


def metric_spec(key: str) -> dict:
    for spec in METRICS:
        if spec["key"] == key:
            return spec
    sys.exit(f"错误: METRICS 中未定义指标 {key}")


def metric_title(spec: dict, ratio_label: str) -> str:
    """子图标题: RATIO_IN_TITLE=True 时 reduction 的标题里带上口径说明。"""
    tmpl = spec["title_ratio"] if RATIO_IN_TITLE else spec["title"]
    return tmpl.format(ratio=ratio_label) if "{ratio}" in tmpl else tmpl


def draw_series(ax, key: str, nums, datasets, mats, spec):
    """在 ax 上画某指标的全部折线 (每条 = 一个数据集)。"""
    x = x_positions(nums)
    drawn = False
    for j, ds in enumerate(datasets):
        y = mats[key][j]
        mask = np.isfinite(y)
        if not mask.any():
            continue
        st = ds_style(ds)
        color = st["color"]
        ax.plot(x[mask], y[mask], linewidth=LINE_WIDTH, markersize=MARKER_SIZE,
                markeredgecolor=MARKER_EDGE_COLOR, markeredgewidth=MARKER_EDGE_WIDTH,
                markerfacecolor=color if MARKER_FILLED else MARKER_FACE_COLOR,
                alpha=LINE_ALPHA, label=ds_label(ds), clip_on=CLIP_ON,
                zorder=LINE_ZORDER, **st)
        drawn = True
        if not VALUE_ANNOTATE:
            continue
        dx, dy = VALUE_OFFSET_PTS_BY_DS.get(ds, VALUE_OFFSET_PTS)
        for xv, yv in zip(x[mask], y[mask]):
            ax.annotate(spec["fmt"].format(yv) + spec.get("unit", ""), (xv, yv),
                        textcoords="offset points", xytext=(dx, dy),
                        ha=VALUE_HA, va=VALUE_VA, rotation=VALUE_ROTATION,
                        fontsize=VALUE_FONTSIZE, zorder=VALUE_ZORDER,
                        color=color if VALUE_COLOR_FOLLOW_LINE else VALUE_COLOR,
                        bbox=VALUE_BBOX, clip_on=CLIP_ON)
    return drawn


def setup_axis(ax, spec: dict, nums, mats, *, ratio_label: str):
    """设置单列坐标轴 (刻度 / 标题 / 网格); x 轴由三列的 subplots 共享。"""
    key = spec["key"]
    x = x_positions(nums)
    span = float(x.max() - x.min()) if len(x) > 1 else 1.0
    ax.set_xlim(x.min() - X_MARGIN * span, x.max() + X_MARGIN * span)
    idx = tick_indices(nums)           # 特征数多时抽稀, 只画得下 X_MAXTICKS 个刻度名
    ax.set_xticks([x[i] for i in idx])
    ax.set_xticklabels([str(nums[i]) for i in idx], fontsize=TICK_FONTSIZE,
                       rotation=X_TICK_ROTATION)

    # y 范围: 自动 = 数据 min/max 加留白; Y_LIMITS 给了值就以它为准, 且允许只钉一端
    # ((0, None) = 下限锁 0, 上限仍按数据自动; Y_MIN_ZERO 是"全部指标都锁 0"的总开关)
    ylim = Y_LIMITS.get(key)
    auto = None
    vals = mats[key][np.isfinite(mats[key])]
    if vals.size:
        lo, hi = float(vals.min()), float(vals.max())
        span_y = (hi - lo) if hi > lo else max(abs(hi), 1.0)
        y0 = 0.0 if Y_MIN_ZERO else lo - Y_PAD_LO * span_y
        auto = (y0, hi + Y_PAD_HI * span_y)
    if ylim is None:
        ylim = auto
    elif auto is not None:                     # 只钉了单端时, 另一端仍用自动值
        ylim = (auto[0] if ylim[0] is None else ylim[0],
                auto[1] if ylim[1] is None else ylim[1])
    if ylim is not None:
        ax.set_ylim(*ylim)
    ax.yaxis.set_major_locator(MaxNLocator(nbins=Y_MAXTICKS))   # 列窄: 少画几个 y 刻度
    if Y_TICK_EDGE_TRIM > 0:           # 贴着上下边框的刻度名会与边框/标题挤在一起, 丢掉
        ylo, yhi = ax.get_ylim()
        pad = Y_TICK_EDGE_TRIM * (yhi - ylo)
        # 0 例外: 锁 0 起点的轴 (throughput) 必须看得见 "0", 否则会被误读成从 15 起
        keep = [t for t in ax.get_yticks()
                if abs(t) < 1e-12 or ylo + pad < t < yhi - pad]
        if keep:
            ax.set_yticks(keep)

    if YLABEL_SHOW:
        ax.set_ylabel(spec["ylabel"], fontsize=YLABEL_FONTSIZE, labelpad=YLABEL_PAD)
    if TITLE_SHOW:
        ax.set_title(metric_title(spec, ratio_label), fontsize=TITLE_FONTSIZE,
                     pad=TITLE_PAD)
    ax.tick_params(axis="x", labelsize=TICK_FONTSIZE, rotation=X_TICK_ROTATION,
                   direction=TICK_DIRECTION, length=TICK_LENGTH, width=TICK_WIDTH,
                   color=TICK_COLOR, labelbottom=True)
    ax.tick_params(axis="y", labelsize=TICK_FONTSIZE, rotation=Y_TICK_ROTATION,
                   direction=TICK_DIRECTION, length=TICK_LENGTH, width=TICK_WIDTH,
                   color=TICK_COLOR)
    for name, spine in ax.spines.items():
        spine.set_linewidth(SPINE_LINEWIDTH)
        spine.set_color(SPINE_COLOR)
        if name in ("top", "right"):
            spine.set_visible(SPINE_TOP_RIGHT)
    ax.grid(**GRID_PROPS)
    ax.set_axisbelow(AXES_BELOW)
    return ax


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


def plot_panels(nums, datasets, mats, out_base: Path, ratio_label: str, show: bool):
    """半栏 panels 图: 1 行 x 3 列 (左→右 = METRICS 顺序), 三列共享 x 轴 = 特征数。

    共享 x 轴 -> 三列的 x 范围/刻度完全对齐, 整图只在最下方画一条共用的 x 轴标签;
    指标名 + 单位放子图标题; 三个数据集共用一份图例 (默认画在整图最上方), 不占数据区。
    """
    ncol = len(METRICS)
    fig, axes = plt.subplots(1, ncol, figsize=(FIG_WIDTH, PANEL_HEIGHT), sharex=True)
    axes = np.atleast_1d(axes)
    handles = labels = None
    for ax, spec in zip(axes, METRICS):
        if draw_series(ax, spec["key"], nums, datasets, mats, spec) and handles is None:
            handles, labels = ax.get_legend_handles_labels()    # 图例取首个有数据的列
        setup_axis(ax, spec, nums, mats, ratio_label=ratio_label)
    fig.subplots_adjust(**PANEL_MARGINS)
    fig.supxlabel(XLABEL, x=0.5, y=XLABEL_Y, fontsize=XLABEL_FONTSIZE)   # 三列共用一条
    if LEGEND.get("show") and handles:
        fig.legend(handles, labels, loc=LEGEND.get("loc", "lower center"),
                   bbox_to_anchor=LEGEND.get("bbox"),
                   ncol=min(LEGEND.get("ncol", 1), len(labels)),
                   fontsize=LEGEND.get("fontsize", FONT_SIZE),
                   frameon=LEGEND.get("frameon", False),
                   columnspacing=LEGEND.get("columnspacing", 1.0),
                   handlelength=LEGEND.get("handlelength", 1.6),
                   handletextpad=LEGEND.get("handletextpad", 0.4),
                   labelspacing=LEGEND.get("labelspacing", 0.4),
                   title=LEGEND.get("title"))
    save_fig(fig, out_base, show)


def ds_handle(ds: str) -> Line2D:
    """单个数据集的图例手柄 (与折线同款: 颜色 / 点型 / 线型 / 点大小)。"""
    st = ds_style(ds)
    return Line2D([], [], label=ds_label(ds), linewidth=LINE_WIDTH,
                  markersize=MARKER_SIZE, markeredgecolor=MARKER_EDGE_COLOR,
                  markeredgewidth=MARKER_EDGE_WIDTH,
                  markerfacecolor=st["color"] if MARKER_FILLED else MARKER_FACE_COLOR,
                  alpha=LINE_ALPHA, **st)


def plot_legend(datasets, mats, out_base: Path, show: bool):
    """单独一张图例图 (便于论文排版时自己摆放): 每条折线一项, 顺序 = DATASET_ORDER。"""
    if not LEGEND_FIG["enable"]:
        return
    keys = [spec["key"] for spec in METRICS]
    drawn = [ds for j, ds in enumerate(datasets)
             if any(np.isfinite(mats[k][j]).any() for k in keys)]
    if not drawn:
        print("[提示] 无可用数据, 跳过单独图例图", file=sys.stderr)
        return
    fig = plt.figure(figsize=LEGEND_FIG["figsize"])
    fig.legend([ds_handle(d) for d in drawn], [ds_label(d) for d in drawn],
               loc=LEGEND_FIG["loc"], ncol=min(LEGEND_FIG["ncol"], len(drawn)),
               fontsize=LEGEND_FIG["fontsize"], frameon=LEGEND_FIG["frameon"],
               columnspacing=LEGEND_FIG["columnspacing"],
               handletextpad=LEGEND_FIG["handletextpad"],
               handlelength=LEGEND_FIG["handlelength"],
               labelspacing=LEGEND_FIG["labelspacing"], title=LEGEND_FIG["title"])
    save_fig(fig, out_base, show)


# ============================================================================
# 六、文本校验表
# ============================================================================

def fmt_cell(v, width: int = 10, spec: str = ".2f") -> str:
    return f"{v:>{width}{spec}}" if np.isfinite(v) else f"{'N/A':>{width}}"


def print_table(title: str, mat: np.ndarray, datasets, feats, spec=".2f", width=10):
    """行 = 数据集, 列 = 特征数。"""
    print(f"--- {title} ---")
    print(f"{'dataset':<16}" + "".join(f"{n:>{width}}" for n in feats))
    for j, ds in enumerate(datasets):
        row = "".join(fmt_cell(mat[j, i], width, spec) for i in range(len(feats)))
        print(f"{ds_label(ds):<16}{row}")
    print()


# ============================================================================
# 七、主流程
# ============================================================================

def parse_kv_pairs(raw: str, cast=str) -> dict:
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
    for name in ("HALF_COL_WIDTH", "FIG_WIDTH", "FONT_FAMILY", "FONT_SIZE", "FIG_DPI",
                 "FIG_EXTS", "PDF_FONT_TYPE", "SAVE_TRANSPARENT", "SAVE_PAD_INCHES",
                 "SHOW_AFTER_SAVE", "AXES_UNICODE_MINUS",
                 "DATASET_ORDER", "DATASET_COLORS", "DATASET_MARKERS",
                 "DATASET_LINESTYLES", "DATASET_LABELS", "DEFAULT_COLOR",
                 "DEFAULT_MARKER", "DEFAULT_LINESTYLE", "DATASET_STYLE_OVERRIDES",
                 "LINE_WIDTH", "LINE_ALPHA", "LINE_ZORDER", "MARKER_SIZE",
                 "MARKER_EDGE_COLOR", "MARKER_EDGE_WIDTH", "MARKER_FILLED",
                 "MARKER_FACE_COLOR", "CLIP_ON",
                 "VALUE_ANNOTATE", "VALUE_FONTSIZE", "VALUE_OFFSET_PTS",
                 "VALUE_OFFSET_PTS_BY_DS", "VALUE_ROTATION", "VALUE_HA", "VALUE_VA",
                 "VALUE_COLOR_FOLLOW_LINE", "VALUE_COLOR", "VALUE_BBOX", "VALUE_ZORDER",
                 "X_MODE", "XLABEL", "XLABEL_FONTSIZE", "XLABEL_PAD", "YLABEL_FONTSIZE",
                 "YLABEL_PAD", "TICK_FONTSIZE", "X_TICK_ROTATION", "Y_TICK_ROTATION",
                 "TICK_DIRECTION", "TICK_LENGTH", "TICK_WIDTH", "TICK_COLOR",
                 "SPINE_LINEWIDTH", "SPINE_COLOR", "SPINE_TOP_RIGHT", "GRID_PROPS",
                 "AXES_BELOW", "X_MARGIN", "Y_PAD_LO", "Y_PAD_HI", "Y_MIN_ZERO",
                 "Y_LIMITS", "PANEL_HEIGHT", "PANEL_MARGINS", "PANEL_NAME",
                 "TITLE_SHOW", "TITLE_FONTSIZE", "TITLE_PAD", "YLABEL_SHOW",
                 "Y_MAXTICKS", "Y_TICK_EDGE_TRIM", "XLABEL_Y",
                 "LEGEND", "LEGEND_FIG", "METRICS", "RATIO_IN_TITLE",
                 "COMPRESS_ROOT", "MODE_TAG", "METHOD_TAG", "FEATURE_NUMS",
                 "DATASET_PATHS", "RECALL_DENOM_GROUP_RULES"):
        print(f"{name}: {globals().get(name)}")


def main():
    global FIG_DPI, FIG_EXTS
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="feature_num 实验绘图 (半栏 panels 版: 1 行 x 3 列共享 x 轴, "
                    "NUM_FEATURES = 8/16/32/64, auto 模式)",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default=str(here),
                    help=f"实验结果根目录, 内含 {COMPRESS_ROOT}/f<特征数>/<数据集>/ "
                         f"(默认: 脚本同级目录 {here})")
    ap.add_argument("--out", default=str(here / "fea_num"),
                    help="图片输出目录 (默认: 脚本同级 fea_num/)")
    ap.add_argument("--features", default="",
                    help="只画指定的特征数 (逗号分隔; all = 画结果里出现过的全部; 默认 "
                         + ",".join(str(n) for n in FEATURE_NUMS) + ")")
    ap.add_argument("--datasets", default="",
                    help="只画指定数据集 (逗号分隔; 默认全部自动发现)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率, 含 base 图)")
    ap.add_argument("--dataset-path", default="",
                    help="数据集目录覆写, 形如 ds=/path,ds=/path")
    ap.add_argument("--recall-denom", default="",
                    help="召回率分母(派生图真值总数)覆写, 形如 ds=12345,ds=678")
    ap.add_argument("--format", "--formats", dest="fmt", default="",
                    help="输出格式, 逗号分隔 (默认 " + ",".join(FIG_EXTS)
                         + "; 如 png,pdf / pdf / svg)")
    ap.add_argument("--dpi", type=int, default=None, help=f"位图 (png) 分辨率 (默认 {FIG_DPI})")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    ap.add_argument("--list-style", action="store_true", help="打印当前样式配置后退出")
    args = ap.parse_args()

    if args.list_style:
        list_style()
        return

    if args.dpi:
        FIG_DPI = args.dpi
    if args.fmt:
        FIG_EXTS = [e.strip().lower().lstrip(".") for e in args.fmt.split(",") if e.strip()]
        if not FIG_EXTS:
            sys.exit("错误: --format 未给出有效格式 (示例: --format png,pdf)")
    apply_rc()
    print(f"[输出格式] " + " | ".join(FIG_EXTS))

    results_dir = Path(args.results).expanduser()
    # --results 给实验根目录时自动下沉到 compress_results/ (也允许直接指向它)
    if (sub := results_dir / COMPRESS_ROOT).is_dir():
        results_dir = sub
    elif not results_dir.is_dir():
        sys.exit(f"错误: 结果目录不存在: {results_dir}")
    out_dir = Path(args.out).expanduser()
    path_overrides = {k: str(Path(v).expanduser())
                      for k, v in parse_kv_pairs(args.dataset_path).items()}
    denom_overrides = parse_kv_pairs(args.recall_denom, int)
    ratio_key = "非Base压缩率" if args.nonbase else "整体压缩率"
    ratio_label = "non-base ratio" if args.nonbase else "overall ratio"

    # ---- 特征数与数据集 ----
    raw_feats = args.features.strip().lower()
    if raw_feats == "all":
        wanted = None
    elif raw_feats:
        wanted = [int(v) for v in args.features.split(",") if v.strip()]
    else:
        wanted = FEATURE_NUMS
    feats = discover_features(results_dir, wanted)
    datasets = discover_datasets(results_dir, feats)
    if args.datasets:
        want_ds = [d.strip() for d in args.datasets.split(",") if d.strip()]
        missing = [d for d in want_ds if d not in datasets]
        if missing:
            sys.exit(f"错误: 结果目录中不存在数据集 {missing} (可用: {datasets})")
        datasets = want_ds
    if not datasets:
        sys.exit(f"错误: 结果目录中未发现实验数据: {results_dir}")

    print(f"[结果根目录] {results_dir}")
    print(f"[压缩模式] {MODE_TAG} (方法 {METHOD_TAG or '不限'})")
    print(f"[特征数] " + " | ".join(str(n) for n in feats) + f"  (x 轴落位 = {X_MODE})")
    print(f"[数据集] " + " | ".join(ds_label(d) for d in datasets))
    print(f"[口径] reduction = 1 - {ratio_key}; 召回率 = 非Base图片数 / 派生图真值")
    print(f"[版式] 半栏 panels: 宽 {FIG_WIDTH} in x 高 {PANEL_HEIGHT} in, 1 行 x "
          f"{len(METRICS)} 列共享 x 轴 (自左向右 = "
          + " / ".join(spec["key"] for spec in METRICS) + ")")

    # ---- 召回率分母 (每个数据集一次, 直接扫盘) ----
    denoms, denom_src = {}, {}
    for ds in datasets:
        denoms[ds], denom_src[ds] = resolve_recall_denom(ds, denom_overrides,
                                                         path_overrides)
        if not np.isfinite(denoms[ds]):
            print(f"[警告] {ds_label(ds)} 召回率真值缺失 ({denom_src[ds]}), "
                  f"该数据集召回率置 N/A", file=sys.stderr)
    print("[召回率真值] " + "; ".join(
        f"{ds_label(d)}: " + (f"{denoms[d]:.0f} ({denom_src[d]})"
                              if np.isfinite(denoms[d]) else denom_src[d])
        for d in datasets))

    # ---- 读数 ----
    mats = load_matrices(results_dir, feats, datasets, denoms, args.nonbase)

    # ---- 出图: 半栏 panels 图 (三行共享 x 轴) + 单独图例图 ----
    plot_panels(feats, datasets, mats, out_dir / PANEL_NAME, ratio_label, args.show)
    plot_legend(datasets, mats, out_dir / LEGEND_FIG["name"], args.show)

    # ---- 文本校验表 ----
    print_table("压缩吞吐 (MB/s)", mats["throughput"], datasets, feats, ".2f")
    print_table(f"reduction率 (%) = 1 - {ratio_key}", mats["reduction"], datasets,
                feats, ".2f")
    print_table("召回率 (%) = 非Base图片数 / 派生图真值 (分母: "
                + ", ".join(f"{ds_label(d)}=" + (f"{denoms[d]:.0f}"
                                                 if np.isfinite(denoms[d]) else "N/A")
                            for d in datasets) + ")",
                mats["recall"], datasets, feats, ".2f")
    print_table("非Base图片数 (分子, 供核对)", mats["nonbase"], datasets, feats, ".0f")
    print(f"reduction 口径: 1 - {ratio_key}; 图已输出到 {out_dir} "
          f"(格式: {', '.join(FIG_EXTS)})")


if __name__ == "__main__":
    main()
