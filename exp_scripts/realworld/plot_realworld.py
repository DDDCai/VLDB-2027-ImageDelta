#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_realworld.py — realworld 真实数据集实验绘图 (3 数据集 x 6 方法)

实验脚本: exp_scripts/realworld/{xdelta,imdedup,pxdedup,compass,jxl,mlic}.sh
数据集:   seed-data-edit / imagepulsev2 / mix
方法:     xdelta | imdedup | pxdedup(q5) | compass(q10) | jxl | mlic(q6)
配套脚本: plot_realworld_nonbase.py — 同一套图/表, 但 iqa 质量与恢复时延均换成 "不计 base" 口径

数据来源 (ROOT 默认为本脚本同级目录, 与各实验脚本的输出布局一致):
    ROOT/<数据集>/<方法>/compress_results/[q<量化>/]*.txt      压缩报告 (取最新一份)
    ROOT/<数据集>/<方法>/restore_results/[q<量化>.txt|summary.txt]  bench 时延 summary
    ROOT/<数据集>/<方法>/iqa_results/<iqa方法>/[q<量化>.txt|summary.txt]  iqa 质量报告
    ROOT/<数据集>/<方法>/iqa_results/diff/summary.txt          无损校验 (质量回退依据)

出图 (默认输出到脚本同级 plot/; 格式 = FIG_EXTS / --format, 默认 png, 可加 pdf 等矢量格式):
    1) quality_<指标>_<数据集>.<ext>   6 张 (psnr/ssim x 3 数据集)
       横轴 = reduction 率 (1 - 压缩率, 显示数值刻度, 见 QUALITY_XTICK_SHOW); 纵轴 = 恢复图质量
       (范围自动包住全部箱体上下沿与失真值散点, 见 QUALITY_YLIM_PAD_LO/HI, 可硬指定);
       6 个方法各画一个箱线 (箱体横坐标 = 该方法的 reduction 率, 也可切成等距分类);
       均值用与吞吐-时延箱线图同款的方法标记标注 (形状/颜色 = 图例手柄), 一眼对应箱体与方法;
       图例样式与散点图完全统一 (LEGEND_STYLE: 坐标区内右上角, 方法标记 + 方法色);
       相邻箱体可能只差 1~2 个百分点, 逐箱文字标注会压叠, 需要时用 --label-mode annot
       改成箱体上方竖排标注, 脚本会自动留出顶部空间)
    2) throughput_latency_<数据集>.<ext>  3 张 (箱线图)
       每方法一个竖直箱线: 箱体横坐标 = 压缩吞吐 (MB/s, 对数), 纵向 = 恢复时延分位
       (箱 = q1-q3, 中线 = median, 须 = SCATTER_BOX_WHISKER, 均值 = 与图例同款的方法标记)

指标口径:
    reduction = 100 x (1 - (输出总大小 + 指纹索引) / 输入总大小)
        pxdedup 的 fp_index_{Y,Cb,Cr}.dat 是恢复端定位 non-kept 块源数据的唯一依据
        (pxdedup/restore.c 启动时反序列化), 必须落盘, 故计入输出 (见 COUNT_INDEX_BYTES);
        其余方法的特征索引是压缩期内存结构 (恢复不需要), 不计入。
        报告若已是 "输出总大小(含索引)" / "整体压缩率(...含指纹索引...)" 口径则直接采用。
    恢复质量 = iqa 分位统计 (5 数概括) + 失真值明细散点 + P1/P10 分位刻度, 口径见 IQA_SCOPE:
        "base" (默认) = "含 base 统计" 段 (仅作 base 的未压缩图按无损计: psnr=100 dB, ssim=1);
        "nonbase"    = "非失真统计" 段 (仅被压缩/恢复图, 不计 base);
        该口径缺段时自动回退另一段并告警;
        无损方法 (xdelta/imdedup/jxl) 只有 diff 校验、没有 psnr/ssim 报告时,
        按无损回退为常数分布 (见 LOSSLESS_QUALITY_FALLBACK, 运行时会打印警告与 diff 结论)。
    压缩吞吐 = 压缩报告 "总吞吐" (MB/s)
    恢复时延 = bench summary 分位统计, 口径见 LATENCY_SCOPE:
        "all" (默认) = 含 base (未压缩 base 图计 0ms); "nonbase" = 仅被压缩 cmp 图 (nonbase_* 键);
        该口径缺数据时自动回退另一口径并告警 (老的 bench 运行可能没写 nonbase_* 段);
        时延箱线: 箱 = q1-q3, 中线 = median, 须线 = SCATTER_BOX_WHISKER, 均值 = 方法标记;
        LATENCY_STAT 仅用于文本校验表 (含 base 时大量 0ms 会拉低分位, 建议 nonbase 口径)。

样式: 所有可调外观参数集中在下方"样式配置区", 改完直接重跑即可; --list-style 打印生效值。

用法:
    python3 plot_realworld.py                       # 全部默认 (iqa 与时延均为含 base 口径)
    python3 plot_realworld.py --datasets mix        # 只画一个数据集
    python3 plot_realworld.py --methods xdelta,jxl  # 只画部分方法
    python3 plot_realworld.py --iqa-scope nonbase --latency-scope nonbase --latency-stat median
    python3 plot_realworld.py --x-mode categorical  # 质量图横轴改等距分类
    python3 plot_realworld.py --label-mode annot    # 质量图方法名改成箱体上方竖排标注
    python3 plot_realworld.py --unify-axes          # 跨数据集统一坐标 (同类图共用 x/y 范围与刻度)
    python3 plot_realworld.py --format png,pdf      # 同时输出 png 与 pdf (pdf 为矢量图, 便于排版)
    python3 plot_realworld.py --format pdf          # 只输出 pdf
    python3 plot_realworld.py --out <图目录> --dpi 300 [--show] [--list-style]

配套脚本 (iqa 与恢复时延均不计 base):
    python3 plot_realworld_nonbase.py               # 等同上一条 --iqa-scope/--latency-scope
    python3 plot_realworld_nonbase.py --datasets mix --dpi 300
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt

# ============================================================================
# 一、样式配置区 (调外观只改这里)
# ============================================================================

# ---------------- 全局 (字体/画布/保存) ----------------
FONT_FAMILY = ["DejaVu Sans"]        # 字体族 (可填 ["Times New Roman", "SimSun"] 等)
FONT_SIZE = 18.0                     # 基准字号 (字号总开关: 下方所有 *_FONTSIZE 都按它的比例派生)
# 下方字号 = 系数 x FONT_SIZE (括号内为 11pt 基准下的标定原值); 整套缩放只改 FONT_SIZE,
# 只想单独调某一类文字时改对应那一行的系数即可。
FIG_DPI = 200                        # 出图 dpi
SAVE_TRANSPARENT = False             # 保存背景透明
SAVE_PAD_INCHES = 0.02               # 保存时四周留白 (inch)
SHOW_AFTER_SAVE = False              # 保存后是否弹窗显示 (等同 --show)
OUT_DIRNAME = "plot"                 # --out 默认目录名 (相对脚本同级目录; 配套脚本改为 plot_nonbase)
# 输出格式列表: 每项各存一份同名文件 ("png"/"pdf"/"svg" 等; CLI --format 覆写)。
# pdf/svg 为矢量图 (文字线条不糊), 论文排版常用; 只想出 pdf 时设 ["pdf"] 或传 --format pdf。
FIG_EXTS = ["png"]
PDF_FONT_TYPE = 42                   # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌, 投稿常见要求; 3 = Matplotlib 默认 Type3)
FIG_NAME_SUFFIX = ""                 # 输出文件名后缀 (如 "_nonbase"; 配套脚本覆写, 避免覆盖主脚本的图)
GRID_PROPS = dict(axis="both", linestyle="--", linewidth=0.7, alpha=0.45)
AXES_LINEWIDTH = 0.8                 # 坐标轴框线宽
# 跨数据集统一坐标: True = 同类图 (同指标质量图 / 吞吐-时延图) 在数据集间共用同一
# x/y 范围与刻度 (联合全部数据集的数据计算, 填充比例与图例避让规则不变, 避让余量取
# 各数据集需求的最大值); False = 各数据集独立自适应。
# *_OVERRIDE 表里手指定的条目始终优先, 不被统一计算覆写。CLI: --unify-axes/--no-unify-axes。
UNIFY_AXES = False

# ---------------- 方法外观 (颜色/标记/条纹) ----------------
METHOD_COLORS = {                    # 方法主色 (箱体填充 / 散点)
    "xdelta":  "#1f77b4",
    "imdedup": "#2ca02c",
    "pxdedup": "#ff7f0e",
    "compass": "#d62728",
    "jxl":     "#9467bd",
    "mlic":    "#8c564b",
}
METHOD_MARKERS = {                   # 散点图标记
    "xdelta":  "o",
    "imdedup": "s",
    "pxdedup": "^",
    "compass": "D",
    "jxl":     "v",
    "mlic":    "P",
}
METHOD_HATCH = {                     # 箱体条纹 (区分同色方法用; 空串 = 无)
    "xdelta":  "",
    "imdedup": "",
    "pxdedup": "",
    "compass": "",
    "jxl":     "",
    "mlic":    "",
}
DEFAULT_COLOR = "#7f7f7f"            # 未登记方法的兜底色
DEFAULT_MARKER = "o"
DEFAULT_HATCH = ""
PATCH_ALPHA = 0.92                   # 箱体/散点透明度
EDGE_COLOR = "black"                 # 箱体描边色
EDGE_LW = 0.8                        # 箱体描边线宽

# ---------------- 统一图例 (质量箱线图与吞吐-时延散点图共用同一套样式) ----------------
LEGEND_STYLE = dict(show=True, loc="upper right", fontsize=0.86 * FONT_SIZE, frameon=False,
                    ncol=2, columnspacing=1.0, handletextpad=0.4)

# ---------------- 质量箱线图 (横轴 = reduction 率, 纵轴 = 质量) ----------------
QUALITY_PANEL_SIZE = (6.4, 4.9)      # 单张图尺寸 (宽, 高) inch
QUALITY_MARGINS = dict(left=0.10, right=0.985, top=0.90, bottom=0.145)   # 版面对齐散点图 (图例已移入坐标区内)
# 图例: 与散点图共用 LEGEND_STYLE (右上角 + 方法标记); 需要单独调时在此覆写对应键。
# 图例压住箱体/失真散点时自动扩展 y 上限让位 (见 _legend_avoid_overlap)
QUALITY_LEGEND = dict(LEGEND_STYLE)
QUALITY_X_MODE = "reduction"         # "reduction" = 箱体按 reduction 率摆放; "categorical" = 等距分类
QUALITY_X_FROM = "reduction"         # reduction 取值来源: "reduction" (含索引口径) / "reduction_noindex"
QUALITY_XLIM_PAD_FRAC = 0.06         # x 轴两端留白 (占 x 数据跨度的比例, reduction 模式)
QUALITY_XLIM_OVERRIDE: dict[str, tuple] = {}   # {数据集: (lo, hi)} 硬指定 x 范围
BOX_WIDTH_REDUCTION = 3.0            # reduction 模式箱体宽度 (x 轴单位 = reduction 百分点)
BOX_WIDTH_CAT = 0.55                 # categorical 模式箱体宽度 (分类单位)
BOX_SHOWMEANS = True                 # 是否画均值标记 (与图例/散点图同款的方法标记, 一眼识别箱体)
BOX_SHOWFLIERS = True                # 是否画离群点 (质量图的失真值散点)
BOX_MEDIAN_PROPS = dict(color="black", linewidth=1.5)
BOX_WHISKER_PROPS = dict(color="black", linewidth=1.1)
BOX_CAP_PROPS = dict(color="black", linewidth=1.1)
BOX_FLIER_PROPS = dict(marker="o", markersize=3.2, markerfacecolor="0.30",
                       markeredgecolor="0.30", alpha=0.65)
QUALITY_YLABEL_FMT = {"psnr": "PSNR (dB)", "ssim": "SSIM"}
QUALITY_TITLE_FMT = "{dataset} — Restored-image quality ({metric})"
QUALITY_SHOW_TITLE = True
QUALITY_XLABEL = "Reduction (1 - ratio, %)"        # reduction 模式的 x 轴标签
QUALITY_XLABEL_CAT = ""                            # categorical 模式的 x 轴标签
QUALITY_YLABEL_FONTSIZE = 1.05 * FONT_SIZE   # (11pt 基准下 = 11.5)
QUALITY_XLABEL_FONTSIZE = 1.05 * FONT_SIZE   # (11.5)
QUALITY_TITLE_FONTSIZE = 1.14 * FONT_SIZE    # (12.5)
QUALITY_TITLE_PAD = 8.0
QUALITY_TICK_FONTSIZE = 0.86 * FONT_SIZE     # (9.5)
QUALITY_GRID_PROPS = dict(axis="y", linestyle="--", linewidth=0.7, alpha=0.45)

# 质量 y 范围: 自动 = [数据下限 - 跨度*LO, 数据上限 + 跨度*HI]; 也可按下表硬指定
QUALITY_YLIM_PAD_LO = 0.06
QUALITY_YLIM_PAD_HI = 0.10
QUALITY_YLIM_OVERRIDE: dict[tuple, tuple] = {      # {(指标, 数据集): (lo, hi)}, 空 dict = 全自动
    # ("psnr", "seed-data-edit"): (25, 105),
    # ("ssim", "mix"): (0.82, 1.02),
}

# 方法名标签 (标签模式: "legend" = 图例; "annot" = 箱体上方竖排文字; "xtick" = x 轴刻度; "none")
# 箱体横坐标由 reduction 决定, 相邻箱体可能很近 (如 29.8 / 31.6), 逐箱文字标注容易互相压叠,
# 故默认用图例; 若改用 "annot", 脚本会自动在 y 轴顶部为竖排文字留出空间。
QUALITY_LABEL_MODE = "legend"
QUALITY_ANNOT_LABELS: dict[str, str] = {}   # 标注用的短名覆写 (空 = 用 METHOD_LABELS)
QUALITY_ANNOT_FONTSIZE = 0.86 * FONT_SIZE   # (11pt 基准下 = 9.5)
QUALITY_ANNOT_ROTATION = 90
QUALITY_ANNOT_OFFSET_PTS = 3.0       # 文字相对箱体顶部的偏移 (points)
QUALITY_ANNOT_STAGGER_PTS = 0.0      # 相邻箱体过近时的上下错位量 (points, 交替使用; 0 = 不错位)
QUALITY_ANNOT_COLOR = "black"
QUALITY_ANNOT_AUTO_HEADROOM = True   # 自动在 y 轴顶部为竖排标注留出空间
QUALITY_XTICK_ROTATION = 25
QUALITY_XTICK_HA = "right"
QUALITY_XTICK_SHOW = True            # reduction 模式是否显示 x 轴数值刻度 (reduction 百分点, 自动定位)

# 无损方法 (无 psnr/ssim 报告, 按无损常量回退) 的标注
LOSSLESS_LEGEND_SUFFIX = " [lossless]"   # 追加到图例名后 (空串 = 不加)
LOSSLESS_ANNOT = ""                  # 箱体旁的额外文字 (空串 = 不画; 箱体常退化为一条线, 易压叠)
LOSSLESS_ANNOT_FONTSIZE = 0.73 * FONT_SIZE   # (11pt 基准下 = 8.0)
LOSSLESS_ANNOT_COLOR = "0.35"
LOSSLESS_ANNOT_OFFSET_PTS = (0.0, 3.0)   # 相对箱体顶部中心的偏移 (points)
LOSSLESS_ANNOT_SKIP_DEGENERATE = True    # 仅退化箱体 (min==max) 才画旁注

# 箱体上的额外分位刻度 (低分位 = 质量尾部; 空 tuple = 不画)
QUALITY_PCT_MARKS = ("p1", "p10")
QUALITY_PCT_COLOR = "#d62728"
QUALITY_PCT_LW = 1.5
QUALITY_PCT_HALF_RATIO = 0.34        # 刻度线半宽 / 箱体宽度
QUALITY_PCT_FONTSIZE = 0.73 * FONT_SIZE   # (11pt 基准下 = 8.0)
QUALITY_PCT_LABEL_OFFSET_PTS = (3.0, 2.0)
QUALITY_PCT_LABEL_SHOW = True         # 刻度线旁是否标注 P1/P10 文字 (False = 只画刻度线)

# ---------------- 质量图附加层: 平均每像素绝对误差 (默认关; abs_delta 配套脚本注入) ----------------
# 每方法一个点 (横坐标 = 箱体位置, 点样式 = 图例同款方法标记略小), 按 x 顺序虚线相连;
# 画在独立右轴 (twinx) 上, 纵向刻度独立于质量轴; 图例自动改挂右轴, 仍压在附加层之上。
QUALITY_ERR_OVERLAY = None            # None = 关闭; 配套脚本传 dict:
                                      #   data       = {(method_key, dataset): 平均每像素|Δ|}
                                      #   ylabel     = 右轴标签 (缺省 "Mean |Δ| per Pixel")
                                      #   ylim       = (lo, hi); 缺省按 data 联合 [0, max] 自适应
                                      #   line_props = 覆写虚线样式的键 (基于 QUALITY_ERR_LINE_PROPS)
QUALITY_ERR_LINE_PROPS = dict(color="0.30", linewidth=1.2, linestyle="--", alpha=0.9)
QUALITY_ERR_MARKER_SCALE = 0.75       # 附加层点大小 / 均值标记大小 (略小, 与箱体均值标记区分)

# ---------------- 吞吐-时延箱线图 (每方法一个竖直箱线: 位置 = 吞吐, 分布 = 恢复时延分位) ----------------
# 箱体中线/须/帽样式复用质量图配置 (BOX_MEDIAN_PROPS / BOX_WHISKER_PROPS / BOX_CAP_PROPS)
SCATTER_PANEL_SIZE = (6.4, 4.9)
SCATTER_MARGINS = dict(left=0.115, right=0.975, top=0.90, bottom=0.145)
SCATTER_XLOG = True                  # x 轴对数 (吞吐跨 3 个数量级); 有非正值时自动退化为线性
SCATTER_YLOG = True                  # y 轴对数 (按中位数判断; 中位数有非正值时退化为线性)
SCATTER_BOX_WHISKER = ("p10", "p90") # 须线量位 (min/p1/p10/q1/q3/p90/p99/max; None = 须线藏进箱缘)
SCATTER_BOX_HALF_DECADE = 0.11       # 对数轴箱体半宽 (log10 单位, 约 ±29%)
SCATTER_BOX_WIDTH_FRAC = 0.06        # 线性轴箱体宽度 (占 x 跨度比例; 仅 x 退化线性时用)
SCATTER_MARKER_SIZE = 9.5            # 均值标记大小 (= 图例手柄, 与质量图均值标记一致)
SCATTER_MARKER_EDGE_LW = 1.0
SCATTER_MARKER_ALPHA = 0.95
SCATTER_XLABEL = "Compression Throughput (MB/s)"
SCATTER_YLABEL = "Restore Latency (ms, incl. base)"        # 含 base 口径 (LATENCY_SCOPE=all)
SCATTER_YLABEL_NONBASE = "Restore Latency (ms, excl. base)"  # 不含 base 口径
SCATTER_TITLE_FMT = "{dataset} — Throughput vs. Restore Latency"
SCATTER_SHOW_TITLE = True
SCATTER_TITLE_FONTSIZE = 1.14 * FONT_SIZE   # (11pt 基准下 = 12.5)
SCATTER_LABEL_FONTSIZE = 1.05 * FONT_SIZE   # (11.5)
SCATTER_TICK_FONTSIZE = 0.86 * FONT_SIZE    # (9.5)
SCATTER_GRID_PROPS = dict(axis="both", linestyle="--", linewidth=0.7, alpha=0.45)
SCATTER_LEGEND = dict(LEGEND_STYLE)   # 图例 = 统一样式 (与质量箱线图一致)
SCATTER_XLIM_PAD_FRAC = 0.12         # 对数轴按 log10 跨度留白
SCATTER_YLIM_PAD_FRAC = 0.12
SCATTER_XLIM_OVERRIDE: dict[str, tuple] = {}
SCATTER_YLIM_OVERRIDE: dict[str, tuple] = {}
LATENCY_ERR_FLOOR = 1e-3             # 对数轴下 0/负时延分位的截断替代值 (>0; 含 base 口径可能触到)
# 跨数据集统一坐标: 吞吐-时延图的对数/线性联合判定 ({数据集: (xlog, ylog)}, 由 unify_axes_limits 填充)
_UNIFIED_SCATTER_SCALES: dict[str, tuple[bool, bool]] = {}

# ---------------- 图内文字/数据集显示名 ----------------
DATASET_TITLES: dict[str, str] = {}   # 数据集显示名覆写, 如 {"mix": "Mix"}
METHOD_LABELS: dict[str, str] = {     # 方法显示名覆写
    "xdelta":  "XDelta",
    "imdedup": "IMDedup",
    "pxdedup": "PXDedup (q5)",
    "compass": "Compass (q10)",
    "jxl":     "JXL",
    "mlic":    "MLIC++ (q6)",
}

# ============================================================================
# 二、实验数据配置 (布局 / 方法 / 口径)
# ============================================================================

ROOT: Path | None = None             # 结果根目录 (None = 脚本同级目录, 可用 --root 覆写)
DATASETS = ["seed-data-edit", "imagepulsev2", "mix"]
METHODS: list[tuple[str, int | None]] = [    # (方法目录名, 量化/质量等级; None = 无变量)
    ("xdelta", None),
    ("imdedup", None),
    ("pxdedup", 5),
    ("compass", 10),
    ("jxl", None),
    ("mlic", 6),
]
QUALITY_METRICS = ["psnr", "ssim"]   # 要画的质量指标 (= iqa_results 下的子目录名)

# 目录/文件名
COMPRESS_DIRNAME = "compress_results"
RESTORE_DIRNAME = "restore_results"
IQA_DIRNAME = "iqa_results"
SUMMARY_NAME = "summary.txt"
QUANT_DIR_FMT = "q{q}"
DIFF_DIRNAME = "diff"                # 无损校验 (diff 方法) 结果目录

# 压缩报告识别 (报告文件名形如 <时间>+<工具>.txt; 排除误放的其他方法报告)
REPORT_TOOL_PAT = {
    "xdelta":  r"\+xdelta\b",
    "imdedup": r"\+imdedup\b",
    "pxdedup": r"\+pxdedup\b",
    "compass": r"\+compass\b",
    "jxl":     r"\+jxl\b",
    "mlic":    r"\+mlic\b",
}

# ---------------- 口径 ----------------
# reduction 是否计入"必须落盘的额外索引": pxdedup 的指纹索引是恢复端必备数据, 计入
COUNT_INDEX_BYTES: dict[str, bool] = {"pxdedup": True}
LATENCY_SCOPE = "all"                # all = 含 base (默认, 未压缩 base 图计 0ms); nonbase = 不含 base
IQA_SCOPE = "base"                   # base = iqa "含 base 统计" (默认); nonbase = "非失真统计" (仅被压缩图)
LATENCY_STAT = "mean"                # 时延文本校验表统计量: min/p10/q1/median/mean/q3/p90/p99/max
# 报告时间戳与 restore/iqa 结果时间差超过该天数时告警 (天; <=0 = 不检查)
REPORT_AGE_WARN_DAYS = 3.0

# ---------------- 无损方法的质量回退 ----------------
# 这些方法恢复图与原始图完全一致 (无损), 但结果目录里只有 diff 校验、没有 psnr/ssim 报告;
# 缺报告时按无损常量分布画箱体 (psnr 统计在 100 dB 封顶, ssim = 1, 与 iqa.sh 的 base 口径一致)。
LOSSLESS_QUALITY_FALLBACK: dict[str, dict[str, float]] = {
    "xdelta":  {"psnr": 100.0, "ssim": 1.0},
    "imdedup": {"psnr": 100.0, "ssim": 1.0},
    "jxl":     {"psnr": 100.0, "ssim": 1.0},
}

# ============================================================================
# 三、报告解析
# ============================================================================

RE_INPUT_MB = re.compile(r"^(?:输入总大小|原始总大小):\s*([\d.]+)\s*MB", re.M)
RE_OUTPUT_MB = re.compile(r"^输出总大小:\s*([\d.]+)\s*MB", re.M)
RE_OUTPUT_INCL_INDEX_MB = re.compile(r"^输出总大小\(含索引\):\s*([\d.]+)\s*MB", re.M)
RE_INDEX_MB_PAREN = re.compile(r"^索引合计:.*?\(\s*([\d.]+)\s*MB", re.M)          # 旧版: 索引合计: N 条目 (X MB)
RE_INDEX_MB_PLAIN = re.compile(r"^指纹索引大小:\s*([\d.]+)\s*MB", re.M)           # 新版
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL_NOIDX = re.compile(r"^整体压缩率\(无索引\):\s*([\d.]+)%", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)
RE_INPUT_PATH = re.compile(r"^输入路径:\s*(\S+)", re.M)
RE_TOTAL_IMGS = re.compile(r"^(?:总图片数|总文件数):\s*(\d+)", re.M)
RE_BASE_IMGS = re.compile(r"^(?:保留原 JPEG 数|回退保留原图数|回退保留原文件数):\s*(\d+)", re.M)
RE_RATIO_HAS_INDEX = re.compile(r"^整体压缩率:.*含指纹索引", re.M)   # 报告已把索引算进压缩率

# bench summary: 普通键 = 含 base 口径; nonbase_ 前缀 = 不含 base 口径
RE_BENCH = re.compile(r"^(nonbase_)?(count|fail|mean|min|p1|p10|q1|median|q3|p90|p99"
                      r"|max|iqr)=([\d.eE+-]+)", re.M)

# iqa 报告
RE_IQA_METHOD = re.compile(r"^\s*方法:\s*(\S+)", re.M)
RE_IQA_BASE_BLOCK = re.compile(r"含 base 统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_IQA_NONBASE_BLOCK = re.compile(r"非失真统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_IQA_STAT = re.compile(r"(最大值|最小值|1%分位|10%分位|25%分位|中位值|75%分位"
                         r"|90%分位|99%分位|平均值)\s*:\s*([\d.]+)")
RE_IQA_DISTORT = re.compile(r"失真值明细[^\n:]*:\s*\n((?:[ \t]+[-+]?[\d.][\d.eE+-]*[ \t]*\n)+)")
IQA_STAT_KEY = {"最大值": "max", "最小值": "min", "1%分位": "p1", "10%分位": "p10",
                "25%分位": "q1", "中位值": "median", "75%分位": "q3",
                "90%分位": "p90", "99%分位": "p99", "平均值": "mean"}
RE_DIFF_SUMMARY = re.compile(r"汇总:\s*(\d+)\s*文件,\s*(\d+)\s*相同,\s*(\d+)\s*不同"
                             r",\s*(\d+)\s*跳过")
RE_REPORT_TIME = re.compile(r"^(\d{8})_(\d{6})")

BOX_KEYS = ("min", "p1", "p10", "q1", "median", "q3", "p90", "p99", "max", "mean")
BXP_REQUIRED = ("min", "q1", "median", "q3", "max")


def parse_compress_report(path: Path) -> dict | None:
    """压缩报告 -> 大小/压缩率/吞吐 等原始字段 (缺项为 None)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    g = lambda rx: (float(m.group(1)) if (m := rx.search(text)) else None)  # noqa: E731
    input_mb = g(RE_INPUT_MB)
    out_mb = g(RE_OUTPUT_MB)
    if input_mb is None or (out_mb is None and g(RE_OUTPUT_INCL_INDEX_MB) is None):
        return None
    return dict(
        input_mb=input_mb,
        output_mb=out_mb,
        output_incl_index_mb=g(RE_OUTPUT_INCL_INDEX_MB),
        index_mb=(g(RE_INDEX_MB_PLAIN) if g(RE_INDEX_MB_PLAIN) is not None
                  else g(RE_INDEX_MB_PAREN)),
        ratio_overall=g(RE_RATIO_ALL),
        ratio_overall_noindex=g(RE_RATIO_ALL_NOIDX),
        ratio_nonbase=g(RE_RATIO_NB),
        throughput=g(RE_THROUGHPUT),
        input_path=(m.group(1) if (m := RE_INPUT_PATH.search(text)) else ""),
        total_imgs=(int(m.group(1)) if (m := RE_TOTAL_IMGS.search(text)) else None),
        base_imgs=(int(m.group(1)) if (m := RE_BASE_IMGS.search(text)) else None),
        ratio_has_index=bool(RE_RATIO_HAS_INDEX.search(text)),
    )


def parse_restore_summary(path: Path) -> dict:
    """bench summary -> {"all": {...}, "nonbase": {...}} (含/不含 base 两套分位统计)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    out: dict[str, dict[str, float]] = {"all": {}, "nonbase": {}}
    for prefix, key, val in RE_BENCH.findall(text):
        out["nonbase" if prefix else "all"][key] = float(val)
    return out


def parse_diff_summary(path: Path) -> tuple[int, int, int, int] | None:
    """diff 校验报告 -> (文件数, 相同, 不同, 跳过)。"""
    m = RE_DIFF_SUMMARY.search(path.read_text(encoding="utf-8", errors="replace"))
    return tuple(int(v) for v in m.groups()) if m else None


def parse_iqa_report(path: Path) -> dict | None:
    """iqa 报告 -> {scope, stats, fliers, mean_all, method, has_base_section}。

    scope 按 IQA_SCOPE 取: "base" = "含 base 统计" 段 (base 图按无损计);
    "nonbase" = "非失真统计" 段 (仅被压缩/恢复图, 不计仅作 base 的未压缩图);
    该口径缺段时回退另一段 (scope 字段回显实际采用值, 由调用方告警)。
    """
    text = path.read_text(encoding="utf-8", errors="replace")
    m_method = RE_IQA_METHOD.search(text)
    m_mean = re.search(r"均值 \(全部[^)]*\):\s*([\d.]+)", text)
    blocks: dict[str, str] = {}
    if (m := RE_IQA_BASE_BLOCK.search(text)):
        blocks["base"] = m.group(1)
    if (m := RE_IQA_NONBASE_BLOCK.search(text)):
        blocks["nonbase"] = m.group(1)
    if not blocks:
        return None
    scope = IQA_SCOPE if IQA_SCOPE in blocks else ("base" if "base" in blocks else "nonbase")
    stats = {}
    for name, val in RE_IQA_STAT.findall(blocks[scope]):
        stats[IQA_STAT_KEY[name]] = float(val)
    if not stats:
        return None
    fliers = ([float(v) for v in
               re.findall(r"[-+]?\d*\.?\d+(?:[eE][-+]?\d+)?", m_d.group(1))]
              if (m_d := RE_IQA_DISTORT.search(text)) else [])
    return dict(method=(m_method.group(1) if m_method else None),
                mean_all=(float(m_mean.group(1)) if m_mean else None),
                stats=stats, fliers=fliers, scope=scope,
                has_base_section=scope == "base")


# ============================================================================
# 四、结果发现与读取
# ============================================================================

@dataclass(frozen=True)
class Method:
    """一个被测方法 (方法目录名 + 可选的量化/质量等级)。"""
    key: str
    quant: int | None = None

    @property
    def label(self) -> str:
        return METHOD_LABELS.get(self.key, self.key)

    @property
    def quant_dir(self) -> str:
        return QUANT_DIR_FMT.format(q=self.quant) if self.quant is not None else ""

    @property
    def color(self) -> str:
        return METHOD_COLORS.get(self.key, DEFAULT_COLOR)

    @property
    def marker(self) -> str:
        return METHOD_MARKERS.get(self.key, DEFAULT_MARKER)

    @property
    def hatch(self) -> str:
        return METHOD_HATCH.get(self.key, DEFAULT_HATCH)


@dataclass
class Cell:
    """一个 (方法, 数据集) 单元的全部读数。"""
    method: Method
    dataset: str
    reduction: float = np.nan           # 含索引口径
    reduction_noindex: float = np.nan   # 不含索引口径 (对照)
    index_counted: bool = False
    throughput: float = np.nan
    input_mb: float = np.nan
    output_mb: float = np.nan
    index_mb: float = np.nan
    latency_all: dict = field(default_factory=dict)
    latency_nonbase: dict = field(default_factory=dict)
    quality: dict = field(default_factory=dict)      # {指标: parse_iqa_report 结果}
    lossless: dict = field(default_factory=dict)     # {指标: True 表示常数无损回退}
    paths: dict = field(default_factory=dict)
    notes: list = field(default_factory=list)

    @property
    def latency(self) -> dict:
        """当前口径 (LATENCY_SCOPE) 的分位统计; 该口径在 summary 里缺数据时回退另一口径。

        回退时 load_cell 会打印告警 (老 bench 运行可能没写 nonbase_* 段)。
        """
        pref = self.latency_nonbase if LATENCY_SCOPE == "nonbase" else self.latency_all
        other = self.latency_all if LATENCY_SCOPE == "nonbase" else self.latency_nonbase
        return pref or other

    def reduction_for_x(self) -> float:
        return self.reduction_noindex if QUALITY_X_FROM == "reduction_noindex" else self.reduction

    def latency_stat(self, key: str = LATENCY_STAT) -> float:
        return self.latency.get(key, np.nan)


def pick_newest(paths, prefer_re) -> Path | None:
    """候选文件里挑名字最大者 (报告名以 <时间戳>+ 开头, 名字序即时间序)。"""
    cand = [p for p in paths if p.is_file() and p.stat().st_size > 0]
    if prefer_re:
        pref = [p for p in cand if prefer_re.search(p.name)]
        if pref:
            cand = pref
    return max(cand, key=lambda p: p.name) if cand else None


def find_compress_report(root: Path, ds: str, m: Method) -> Path | None:
    d = root / ds / m.key / COMPRESS_DIRNAME / m.quant_dir
    if not d.is_dir():
        return None
    pat = REPORT_TOOL_PAT.get(m.key)
    return pick_newest(sorted(d.glob("*.txt")), re.compile(pat) if pat else None)


def find_restore_summary(root: Path, ds: str, m: Method) -> Path | None:
    d = root / ds / m.key / RESTORE_DIRNAME
    if m.quant is not None and (p := d / f"{m.quant_dir}.txt").is_file():
        return p
    p = d / SUMMARY_NAME
    return p if p.is_file() else None


def find_iqa_report(root: Path, ds: str, m: Method, iqa: str) -> Path | None:
    d = root / ds / m.key / IQA_DIRNAME / iqa
    if m.quant is not None and (p := d / f"{m.quant_dir}.txt").is_file():
        return p
    p = d / SUMMARY_NAME
    return p if p.is_file() else None


def report_age_days(report: Path, others) -> float | None:
    """报告名里的时间戳 与 其他结果文件 mtime 的差 (天, 正 = 报告更早)。"""
    m = RE_REPORT_TIME.match(report.name)
    if not m:
        return None
    import datetime
    try:
        t = datetime.datetime.strptime(m.group(1) + m.group(2), "%Y%m%d%H%M%S").timestamp()
    except ValueError:
        return None
    ref = [p.stat().st_mtime for p in others if p and Path(p).is_file()]
    if not ref:
        return None
    return (min(ref) - t) / 86400.0


def load_cell(root: Path, ds: str, m: Method) -> Cell:
    c = Cell(method=m, dataset=ds)
    tag = f"{ds}/{m.key}"

    # ---- 压缩报告: reduction / 吞吐 ----
    rep_p = find_compress_report(root, ds, m)
    c.paths["compress"] = rep_p
    if rep_p is None:
        c.notes.append(f"缺少压缩报告: {root / ds / m.key / COMPRESS_DIRNAME / m.quant_dir}")
    elif (rep := parse_compress_report(rep_p)) is None:
        c.notes.append(f"压缩报告解析失败: {rep_p}")
    else:
        c.input_mb = rep["input_mb"]
        c.output_mb = rep["output_mb"] or np.nan
        c.index_mb = rep["index_mb"] or 0.0
        c.throughput = rep["throughput"] if rep["throughput"] is not None else np.nan
        # 输出分子: 报告已给"含索引"口径则直接用, 否则按配置决定是否补上索引字节
        if rep["output_incl_index_mb"] is not None:
            num_mb, c.index_counted = rep["output_incl_index_mb"], True
        elif COUNT_INDEX_BYTES.get(m.key, False) and rep["index_mb"]:
            num_mb, c.index_counted = c.output_mb + rep["index_mb"], True
        else:
            num_mb, c.index_counted = c.output_mb, False
        c.reduction = 100.0 * (1.0 - num_mb / rep["input_mb"])
        c.reduction_noindex = 100.0 * (1.0 - c.output_mb / rep["input_mb"])
        if rep["ratio_has_index"]:
            c.notes.append("报告的整体压缩率已含指纹索引, 直接采用")
        if "tiny_datasets" in (rep["input_path"] or ""):
            c.notes.append(f"压缩输入为 tiny 数据集 ({rep['input_path']}), "
                           f"{rep['total_imgs']} 张, 与其余方法的完整数据集不同尺度")
    if rep_p is not None and not np.isfinite(c.throughput):
        c.notes.append(f"压缩报告缺吞吐字段: {rep_p.name}")

    # ---- 恢复时延 summary ----
    lat_p = find_restore_summary(root, ds, m)
    c.paths["restore"] = lat_p
    if lat_p is None:
        c.notes.append(f"缺少恢复时延 summary: {root / ds / m.key / RESTORE_DIRNAME}")
    else:
        summ = parse_restore_summary(lat_p)
        c.latency_all, c.latency_nonbase = summ["all"], summ["nonbase"]
        if LATENCY_SCOPE == "nonbase" and not c.latency_nonbase:
            c.notes.append(f"{lat_p.name} 无 nonbase 口径, 回退含 base 口径")
        if LATENCY_SCOPE == "all" and not c.latency_all:
            c.notes.append(f"{lat_p.name} 无含 base 口径, 回退 nonbase 口径")

    # ---- 恢复质量 (iqa) ----
    for metric in QUALITY_METRICS:
        q_p = find_iqa_report(root, ds, m, metric)
        c.paths[f"iqa_{metric}"] = q_p
        if q_p is not None and (q := parse_iqa_report(q_p)) is not None:
            c.quality[metric] = q
            if q["scope"] != IQA_SCOPE:
                want = "含 base" if IQA_SCOPE == "base" else "不计 base (非失真)"
                got = "含 base" if q["scope"] == "base" else "不计 base (非失真)"
                c.notes.append(f"{metric} 报告无 '{want}' 段, 采用 '{got}' 段")
        else:
            # 无损回退: 该方法 (该数据集) 没有 psnr/ssim 报告, 用 diff 校验 + 配置兜底
            fb = LOSSLESS_QUALITY_FALLBACK.get(m.key, {}).get(metric)
            diff_p = root / ds / m.key / IQA_DIRNAME / DIFF_DIRNAME / SUMMARY_NAME
            if fb is None:
                c.notes.append(f"缺少 iqa {metric} 报告且未配置无损回退: "
                               f"{root / ds / m.key / IQA_DIRNAME / metric}")
                continue
            stats = {k: float(fb) for k in BOX_KEYS}
            c.quality[metric] = dict(method=metric, mean_all=float(fb), stats=stats,
                                     fliers=[], scope="lossless", has_base_section=False)
            c.lossless[metric] = True
            if diff_p.is_file() and (d := parse_diff_summary(diff_p)):
                n, same, diff_n, miss = d
                if diff_n:
                    c.notes.append(f"{metric} 无报告, 按无损回退 {fb} "
                                   f"(diff 校验: {same}/{n} 相同, {diff_n} 不同 — 字节不完全一致, "
                                   f"需确认是否 DCT 无损)")
                else:
                    c.notes.append(f"{metric} 无报告, 按无损回退 {fb} "
                                   f"(diff 校验: {n} 文件全部相同)")
            else:
                c.notes.append(f"{metric} 无报告, 按配置无损回退 {fb} (未找到 diff 校验)")

    # ---- 压缩报告与 restore/iqa 结果的时间一致性 ----
    if (rep_p is not None) and REPORT_AGE_WARN_DAYS > 0:
        age = report_age_days(rep_p, [lat_p] + [c.paths.get(f"iqa_{k}") for k in QUALITY_METRICS])
        if age is not None and age > REPORT_AGE_WARN_DAYS:
            c.notes.append(f"压缩报告 {rep_p.name} 比 restore/iqa 结果早 {age:.1f} 天, "
                           f"可能不是同一次运行 (请核对)")

    if c.notes:
        for n in c.notes:
            print(f"[警告] {tag}: {n}", file=sys.stderr)
    return c


def load_all(root: Path, datasets, methods) -> dict:
    return {m.key: {ds: load_cell(root, ds, m) for ds in datasets} for m in methods}


# ============================================================================
# 五、绘图
# ============================================================================

def apply_rc():
    matplotlib.rcParams["font.family"] = FONT_FAMILY
    matplotlib.rcParams["font.size"] = FONT_SIZE
    matplotlib.rcParams["axes.unicode_minus"] = False
    matplotlib.rcParams["axes.linewidth"] = AXES_LINEWIDTH
    matplotlib.rcParams["figure.dpi"] = FIG_DPI
    matplotlib.rcParams["savefig.dpi"] = FIG_DPI
    matplotlib.rcParams["pdf.fonttype"] = PDF_FONT_TYPE   # pdf 字体嵌入 (TrueType, 可编辑/可被投稿系统接受)
    matplotlib.rcParams["ps.fonttype"] = PDF_FONT_TYPE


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


def ds_title(ds: str) -> str:
    return DATASET_TITLES.get(ds, ds)


def _bxp(stats: dict, fliers) -> dict:
    """5 数概括 -> ax.bxp 的 stats 项 (须线 = min/max; 均值由 plot_quality 用方法标记另画)。"""
    return dict(med=stats["median"], q1=stats["q1"], q3=stats["q3"],
                whislo=stats["min"], whishi=stats["max"], fliers=list(fliers or []))


def _pad_limits(vals, lo_frac, hi_frac):
    lo, hi = float(np.min(vals)), float(np.max(vals))
    span = hi - lo
    if span <= 0:
        span = max(abs(hi), 1.0) * 0.05
    return lo - span * lo_frac, hi + span * hi_frac


def _annot_headroom_frac(items) -> float:
    """估算方法名标注需要的 y 轴顶部留白 (占最终 y 轴范围的比例; 仅 annot 模式)。"""
    if QUALITY_LABEL_MODE != "annot" or not QUALITY_ANNOT_AUTO_HEADROOM:
        return 0.0
    labels = [QUALITY_ANNOT_LABELS.get(c.method.key, c.method.label) for (c, *_r) in items]
    if not labels:
        return 0.0
    nch = max(len(s) for s in labels)
    # 竖排: 文字纵向长度 ~ 字宽 x 字数; 横排: 文字高度 ~ 行高 (+ 错位)
    if QUALITY_ANNOT_ROTATION % 180 == 90:
        pts = 0.60 * QUALITY_ANNOT_FONTSIZE * nch
    else:
        pts = 1.45 * (QUALITY_ANNOT_FONTSIZE + QUALITY_ANNOT_STAGGER_PTS) * 2.0
    pts += QUALITY_ANNOT_OFFSET_PTS
    plot_h_inch = QUALITY_PANEL_SIZE[1] * (QUALITY_MARGINS["top"] - QUALITY_MARGINS["bottom"])
    return min(pts / 72.0 / max(plot_h_inch, 0.5), 0.40)


def _method_legend_handles(pairs) -> list:
    """统一图例手柄: 与均值标记同款 (方法 marker + 方法色 + 黑描边)。pairs: [(Method, lossless)]。"""
    return [plt.Line2D([], [], marker=m.marker, linestyle="none",
                       markerfacecolor=m.color, markeredgecolor=EDGE_COLOR,
                       markersize=SCATTER_MARKER_SIZE, markeredgewidth=SCATTER_MARKER_EDGE_LW,
                       label=m.label + (LOSSLESS_LEGEND_SUFFIX if ll else ""))
            for (m, ll) in pairs]


def _legend_push_ylim(lx0: float, ly0: float, rects, ylim: tuple) -> tuple | None:
    """图例遮挡判定核心: 图例左/下边缘 (数据坐标) + 遮挡物 rects -> 让位后的 ylim。

    rects: [(x0, x1, y_top)]; 无需扩展 (图例落在空白区等) 返回 None。
    """
    lo, hi = ylim
    tops = [t for (x0, x1, t) in rects if x1 >= lx0]
    if not tops:
        return None
    top = max(tops)
    if top < ly0:
        return None
    t = (top - lo) / (hi - lo)              # 箱体顶部的当前高度占比
    b = (ly0 - lo) / (hi - lo)              # 图例底边的坐标区占比 (扩 y 后保持不变)
    m = 0.02                                # 图例与箱体顶端间留 2% 间隔
    if b - m <= 0.0 or t <= b - m:
        return None
    return (lo, lo + (hi - lo) * t / (b - m))


def _legend_avoid_overlap(ax, leg, rects, cfg) -> None:
    """图例 (坐标区内) 压住箱体/须线时, 扩展 y 轴上限让其让位。

    rects: [(x0, x1, y_top)] 遮挡物候选 (箱体横向范围与最高点)。图例锚定在坐标区角部,
    扩 y 后自动重挂到新顶角; 仅当图例矩形与右侧遮挡物实际相交时才扩展,
    图例落在空白区时不牺牲绘图面积。cfg 配置 bbox (图例在坐标区外) 时不生效;
    硬指定 ylim 时由调用方跳过。统一坐标的预计算版见 _legend_fit_ylim。
    """
    if cfg.get("bbox"):
        return
    fig = ax.figure
    try:
        fig.canvas.draw()
        bb = leg.get_window_extent(fig.canvas.get_renderer())
        (lx0, ly0), _ = ax.transData.inverted().transform([(bb.x0, bb.y0), (bb.x1, bb.y1)])
    except Exception:
        return
    if (new_ylim := _legend_push_ylim(lx0, ly0, rects, ax.get_ylim())) is not None:
        ax.set_ylim(*new_ylim)


def _legend_fit_ylim(handles, cfg, xlim, ylim, rects, panel_size, margins,
                     xlog: bool = False, ylog: bool = False) -> tuple | None:
    """统一坐标预计算: 给定范围与图例配置时的避让需求 (与 _legend_avoid_overlap 同法测量)。

    用临时 figure 实际渲染图例测出底边位置, 不修改任何状态; 返回让位后的 ylim,
    无需扩展时返回 None。
    """
    if cfg.get("bbox") or not handles:
        return None
    fig = plt.figure(figsize=panel_size)
    try:
        ax = fig.add_subplot(111)
        fig.subplots_adjust(**margins)
        if xlog:
            ax.set_xscale("log")
        if ylog:
            ax.set_yscale("log")
        ax.set_xlim(*xlim)
        ax.set_ylim(*ylim)
        leg = ax.legend(handles=handles, loc=cfg["loc"], bbox_to_anchor=cfg.get("bbox"),
                        fontsize=cfg["fontsize"], frameon=cfg["frameon"], ncol=cfg["ncol"],
                        columnspacing=cfg.get("columnspacing", 1.0),
                        handletextpad=cfg.get("handletextpad", 0.4))
        fig.canvas.draw()
        bb = leg.get_window_extent(fig.canvas.get_renderer())
        (lx0, ly0), _ = ax.transData.inverted().transform([(bb.x0, bb.y0), (bb.x1, bb.y1)])
    except Exception:
        plt.close(fig)
        return None
    plt.close(fig)
    return _legend_push_ylim(lx0, ly0, rects, ylim)


def _plot_quality_err_overlay(ax, items, ds: str):
    """质量图附加层: 平均每像素绝对误差 (右轴; 数据 = QUALITY_ERR_OVERLAY 注入, 默认关)。

    每方法一个点 (横坐标 = 箱体位置, 点样式 = 图例同款方法标记略小), 按 x 顺序虚线
    相连; 画在独立右轴 (twinx) 上, 纵向刻度独立于质量轴。返回右轴 axes (图例改挂
    其上, 保证压在附加层之上; 避让计算仍按主轴质量数据), 无可用数据时返回 None。
    """
    cfg = QUALITY_ERR_OVERLAY or {}
    data = cfg.get("data") or {}
    pts = []
    for (c, x, *_rest) in items:
        v = data.get((c.method.key, ds), np.nan)
        if np.isfinite(v):
            pts.append((x, v, c.method))
    if not pts:
        return None
    ax2 = ax.twinx()
    line_props = dict(QUALITY_ERR_LINE_PROPS)
    line_props.update(cfg.get("line_props") or {})
    color = line_props.get("color", "0.30")
    pts = sorted(pts, key=lambda t: t[0])          # 虚线按横坐标顺序连接
    ax2.plot([x for (x, _v, _m) in pts], [v for (_x, v, _m) in pts], zorder=5, **line_props)
    for (x, v, m) in pts:
        ax2.plot([x], [v], marker=m.marker, linestyle="none",
                 markersize=SCATTER_MARKER_SIZE * QUALITY_ERR_MARKER_SCALE,
                 markerfacecolor=m.color, markeredgecolor=EDGE_COLOR,
                 markeredgewidth=SCATTER_MARKER_EDGE_LW, alpha=SCATTER_MARKER_ALPHA,
                 zorder=7)
    ax2.set_ylim(*(cfg.get("ylim")
                   or _pad_limits([v for (_x, v, _m) in pts] + [0.0], 0.06, 0.14)))
    ax2.set_ylabel(cfg.get("ylabel", "Mean |Δ| per Pixel"),
                   fontsize=QUALITY_YLABEL_FONTSIZE, color=color)
    ax2.tick_params(axis="y", labelsize=QUALITY_TICK_FONTSIZE, colors=color)
    return ax2


def plot_quality(metric: str, ds: str, cells: list[Cell], out_base: Path, show: bool):
    """质量箱线图: 横轴 = reduction 率 (或等距分类), 纵轴 = 恢复质量。"""
    items = []                                     # (Cell, x, stats, fliers, lossless)
    pos = 0
    for c in cells:
        q = c.quality.get(metric)
        if q is None or not set(BXP_REQUIRED) <= q["stats"].keys():
            print(f"[警告] {ds}/{c.method.key} 缺 {metric} 分位统计, 箱体跳过", file=sys.stderr)
            continue
        if QUALITY_X_MODE == "categorical":
            pos += 1
            x = float(pos)
        else:
            x = c.reduction_for_x()
            if not np.isfinite(x):
                print(f"[警告] {ds}/{c.method.key} 缺 reduction, 箱体跳过", file=sys.stderr)
                continue
        items.append((c, x, q["stats"], q["fliers"], c.lossless.get(metric, False)))
    if not items:
        print(f"[警告] {ds}: {metric} 无可用箱体, 跳过出图", file=sys.stderr)
        return

    fig = plt.figure(figsize=QUALITY_PANEL_SIZE)
    ax = fig.add_subplot(111)
    positions = [it[1] for it in items]
    width = BOX_WIDTH_CAT if QUALITY_X_MODE == "categorical" else BOX_WIDTH_REDUCTION
    bp = ax.bxp([_bxp(it[2], it[3]) for it in items], positions=positions, widths=width,
                showmeans=False, showfliers=BOX_SHOWFLIERS, patch_artist=True,
                manage_ticks=False, medianprops=BOX_MEDIAN_PROPS,
                whiskerprops=BOX_WHISKER_PROPS, capprops=BOX_CAP_PROPS,
                flierprops=BOX_FLIER_PROPS)
    for patch, it in zip(bp["boxes"], items):
        patch.set(facecolor=it[0].method.color, hatch=it[0].method.hatch,
                  edgecolor=EDGE_COLOR, linewidth=EDGE_LW, alpha=PATCH_ALPHA)

    # ---- 均值标记: 与吞吐-时延散点图/图例手柄同款 (方法 marker + 方法色), 一眼对应箱体 ----
    if BOX_SHOWMEANS:
        for (c, x, st, _f, _ll) in items:
            if not np.isfinite(st.get("mean", np.nan)):
                continue
            ax.plot([x], [st["mean"]], marker=c.method.marker, linestyle="none",
                    markersize=SCATTER_MARKER_SIZE, markerfacecolor=c.method.color,
                    markeredgecolor=EDGE_COLOR, markeredgewidth=SCATTER_MARKER_EDGE_LW,
                    alpha=SCATTER_MARKER_ALPHA, zorder=6)

    # ---- 分位刻度 (P1/P10; 退化箱体 min==max 不画, 没有意义) ----
    if QUALITY_PCT_MARKS:
        half = width * QUALITY_PCT_HALF_RATIO
        for (c, x, st, _fl, _ll) in items:
            if st["max"] <= st["min"]:
                continue
            for k in QUALITY_PCT_MARKS:
                v = st.get(k, np.nan)
                if not np.isfinite(v):
                    continue
                ax.hlines(v, x - half, x + half, color=QUALITY_PCT_COLOR,
                          linewidth=QUALITY_PCT_LW, zorder=4)
                if QUALITY_PCT_LABEL_SHOW:
                    dx, dy = QUALITY_PCT_LABEL_OFFSET_PTS
                    above = k in ("p10", "q1", "median", "mean", "q3", "p90", "p99")
                    ax.annotate(k.upper(), xy=(x + half, v), xytext=(dx, dy if above else -dy),
                                textcoords="offset points", fontsize=QUALITY_PCT_FONTSIZE,
                                color=QUALITY_PCT_COLOR, ha="left",
                                va="bottom" if above else "top", zorder=5)

    # ---- 方法名标签 ----
    # 注意: 箱体顶端 (max) 只用于标签定位; y 范围须另算 (见下), 否则低质量方法的下半箱体会被切掉
    if QUALITY_LABEL_MODE == "annot":
        for i, (c, x, st, _fl, lossless) in enumerate(items):
            dy = QUALITY_ANNOT_OFFSET_PTS + (QUALITY_ANNOT_STAGGER_PTS if i % 2 else 0.0)
            txt = QUALITY_ANNOT_LABELS.get(c.method.key, c.method.label)
            ax.annotate(txt, xy=(x, st["max"]), xytext=(0.0, dy), textcoords="offset points",
                        ha="center", va="bottom", rotation=QUALITY_ANNOT_ROTATION,
                        fontsize=QUALITY_ANNOT_FONTSIZE, color=QUALITY_ANNOT_COLOR,
                        clip_on=False, zorder=6)
    if QUALITY_LABEL_MODE == "xtick" or QUALITY_X_MODE == "categorical":
        # 分类模式: x 轴刻度直接用方法名 (reduction 模式下相邻箱体可能很近, 故不用方法名做刻度)
        ax.set_xticks(positions)
        ax.set_xticklabels([c.method.label for (c, _x, _s, _f, _l) in items],
                           rotation=QUALITY_XTICK_ROTATION, ha=QUALITY_XTICK_HA,
                           fontsize=QUALITY_TICK_FONTSIZE)
    elif QUALITY_XTICK_SHOW:
        # reduction 模式: 保留数值刻度 (Matplotlib 自动定位; xlim 在本函数末尾才设定,
        # 自动刻度会在绘制时按最终范围计算)
        ax.tick_params(axis="x", labelsize=QUALITY_TICK_FONTSIZE)
    else:
        ax.set_xticks([])
        ax.tick_params(axis="x", labelsize=QUALITY_TICK_FONTSIZE)

    # ---- 范围 ----
    x0, x1 = min(positions), max(positions)
    if QUALITY_X_MODE == "categorical":
        ax.set_xlim(x0 - 0.6, x1 + 0.6)
    else:
        pad = max((x1 - x0) * QUALITY_XLIM_PAD_FRAC, width)
        ax.set_xlim(*(QUALITY_XLIM_OVERRIDE.get(ds) or (x0 - pad, x1 + pad)))
    # y 范围 = 全部箱体的上下沿 (含须线两端) + 失真值散点;
    # 只按箱顶算会把低质量方法 (如 psnr 40 出头、而其他方法 100) 的下半箱体切出画面
    allv = ([st["max"] for (_c, _x, st, _f, _l) in items]
            + [st["min"] for (_c, _x, st, _f, _l) in items]
            + [v for (_c, _x, _s, f, _l) in items for v in f])
    lo, hi = _pad_limits(allv, QUALITY_YLIM_PAD_LO, QUALITY_YLIM_PAD_HI)
    frac = _annot_headroom_frac(items)          # 顶部留白 = frac x 最终 y 轴范围
    if frac > 0:
        hi = lo + (hi - lo) / (1.0 - frac)
    ax.set_ylim(*(QUALITY_YLIM_OVERRIDE.get((metric, ds)) or (lo, hi)))

    # ---- 无损旁注 (退化箱体上方标 "lossless") ----
    if LOSSLESS_ANNOT:
        dx, dy = LOSSLESS_ANNOT_OFFSET_PTS
        for (c, x, st, _fl, lossless) in items:
            degenerate = st["max"] <= st["min"]
            if not lossless or (LOSSLESS_ANNOT_SKIP_DEGENERATE and not degenerate):
                continue
            ax.annotate(LOSSLESS_ANNOT, xy=(x, st["max"]), xytext=(dx, dy),
                        textcoords="offset points", fontsize=LOSSLESS_ANNOT_FONTSIZE,
                        color=LOSSLESS_ANNOT_COLOR, ha="center", va="bottom",
                        clip_on=False, zorder=6)

    ax.set_ylabel(QUALITY_YLABEL_FMT.get(metric, metric.upper()),
                  fontsize=QUALITY_YLABEL_FONTSIZE)
    xlabel = QUALITY_XLABEL if QUALITY_X_MODE == "reduction" else QUALITY_XLABEL_CAT
    if xlabel:
        ax.set_xlabel(xlabel, fontsize=QUALITY_XLABEL_FONTSIZE)
    if QUALITY_SHOW_TITLE:
        ax.set_title(QUALITY_TITLE_FMT.format(dataset=ds_title(ds), metric=metric.upper()),
                     fontsize=QUALITY_TITLE_FONTSIZE, pad=QUALITY_TITLE_PAD)
    ax.grid(**QUALITY_GRID_PROPS)
    ax.set_axisbelow(True)
    ax.tick_params(axis="y", labelsize=QUALITY_TICK_FONTSIZE)
    fig.subplots_adjust(**QUALITY_MARGINS)      # 先定版式, 图例避让要用到最终显示坐标
    # ---- 附加层: 平均每像素绝对误差 (右轴; 数据由配套脚本注入, 默认关) ----
    # 图例挂在右轴上, 保证压在附加层点之上 (避让计算仍按主轴质量数据)
    ax_err = _plot_quality_err_overlay(ax, items, ds) if QUALITY_ERR_OVERLAY else None
    if QUALITY_LEGEND["show"] and QUALITY_LABEL_MODE != "xtick":
        # 统一图例: 手柄与均值标记同款 (方法 marker + 方法色 + 黑描边)
        leg = (ax_err or ax).legend(handles=_method_legend_handles([(it[0].method, it[4]) for it in items]),
                                    loc=QUALITY_LEGEND["loc"],
                                    bbox_to_anchor=QUALITY_LEGEND.get("bbox"),
                        fontsize=QUALITY_LEGEND["fontsize"], frameon=QUALITY_LEGEND["frameon"],
                        ncol=QUALITY_LEGEND["ncol"],
                        columnspacing=QUALITY_LEGEND.get("columnspacing", 1.0),
                        handletextpad=QUALITY_LEGEND.get("handletextpad", 0.4))
        if QUALITY_YLIM_OVERRIDE.get((metric, ds)) is None:   # 硬指定 ylim 时不做图例避让
            rects = [(x - width / 2.0, x + width / 2.0, max([st["max"]] + list(f or [])))
                     for (_c, x, st, f, _ll) in items]
            _legend_avoid_overlap(ax, leg, rects, QUALITY_LEGEND)
    save_fig(fig, out_base, show)


def _scatter_geometry(items, xlog: bool, ylog: bool):
    """吞吐-时延图的箱体统计/均值标记/箱宽与 x/y 坐标范围。

    items: [(Cell, 吞吐, 时延分位统计)]。须线下限/箱下缘的非正值在对数轴上截到
    LATENCY_ERR_FLOOR (clipped 返回被截方法名列表)。单数据集绘图与跨数据集统一
    坐标 (unify_axes_limits) 共用本计算, 保证口径一致。
    返回 (bxp_stats, mean_pts, tops, clipped, widths, xlim, ylim);
    items 为空时返回空结果 (xlim/ylim 为 None)。
    """
    if not items:
        return [], [], [], [], [], None, None
    wk_lo, wk_hi = (SCATTER_BOX_WHISKER or (None, None))
    bxp_stats, mean_pts, tops, clipped = [], [], [], []
    for (c, x, st) in items:
        q1, med, q3 = st["q1"], st["median"], st["q3"]
        wlo = st.get(wk_lo, np.nan) if wk_lo else np.nan
        whi = st.get(wk_hi, np.nan) if wk_hi else np.nan
        if not np.isfinite(wlo):
            wlo = q1                               # 缺须线量位: 零长须 (藏进箱缘)
        if not np.isfinite(whi):
            whi = q3
        clip = False
        if ylog:
            if q1 <= 0:
                q1, clip = LATENCY_ERR_FLOOR, True
            if wlo <= 0:
                wlo, clip = LATENCY_ERR_FLOOR, True
        mean = st.get("mean", np.nan)
        if np.isfinite(mean) and (not ylog or mean > 0):
            mean_pts.append((c, x, mean))
        bxp_stats.append(dict(med=med, q1=q1, q3=q3,
                              whislo=min(wlo, q1), whishi=max(whi, q3), fliers=[]))
        tops.append(max(med, q3, whi, mean if np.isfinite(mean) else med))
        if clip:
            clipped.append(c.method.label)
    xs = [x for (_c, x, _st) in items]
    if xlog:
        half = SCATTER_BOX_HALF_DECADE
        widths = [x * (10.0 ** half - 10.0 ** -half) for x in xs]
        lx = np.log10(xs)
        pad = max((lx.max() - lx.min()) * SCATTER_XLIM_PAD_FRAC, half * 1.6)
        xlim = (10 ** (lx.min() - pad), 10 ** (lx.max() + pad))
    else:
        span = (max(xs) - min(xs)) or (max(abs(v) for v in xs) or 1.0)
        widths = [span * SCATTER_BOX_WIDTH_FRAC] * len(xs)
        pad = span * SCATTER_XLIM_PAD_FRAC + max(widths) / 2.0
        xlim = (min(xs) - pad, max(xs) + pad)
    vals = [v for st in bxp_stats
            for v in (st["whislo"], st["q1"], st["med"], st["q3"], st["whishi"])]
    vals += [m for (_c, _x, m) in mean_pts]
    ref = [v for v in vals if np.isfinite(v)] or [1.0]
    if ylog:
        ly = np.log10([max(v, LATENCY_ERR_FLOOR) for v in ref])
        pad = max((ly.max() - ly.min()) * SCATTER_YLIM_PAD_FRAC, 0.05)
        ylim = (10 ** (ly.min() - pad), 10 ** (ly.max() + pad))
    else:
        pad = (max(ref) - min(ref)) * SCATTER_YLIM_PAD_FRAC or max(ref) * 0.1
        ylim = (min(ref) - pad, max(ref) + pad)
    return bxp_stats, mean_pts, tops, clipped, widths, xlim, ylim


def plot_throughput_latency(ds: str, cells: list[Cell], out_base: Path, show: bool):
    """吞吐-时延箱线图: 每方法一个竖直箱线 (箱体横坐标 = 压缩吞吐, 纵向 = 恢复时延分位)。

    箱 = q1-q3, 中线 = median, 须 = SCATTER_BOX_WHISKER, 均值 = 与图例同款的方法标记。
    """
    items = []                                     # (Cell, 吞吐, 时延分位统计)
    for c in cells:
        st = c.latency
        if not (np.isfinite(c.throughput) and {"q1", "median", "q3"} <= st.keys()):
            print(f"[警告] {ds}/{c.method.key} 缺吞吐或时延分位统计, 箱线跳过", file=sys.stderr)
            continue
        items.append((c, c.throughput, st))
    if not items:
        print(f"[警告] {ds}: 无可用吞吐/时延数据, 跳过出图", file=sys.stderr)
        return

    xs = [x for (_c, x, _st) in items]
    if ds in _UNIFIED_SCATTER_SCALES:
        # 统一坐标: 对数/线性判定与坐标范围来自 unify_axes_limits 的全数据集联合结果
        xlog, ylog = _UNIFIED_SCATTER_SCALES[ds]
    else:
        xlog = SCATTER_XLOG and all(x > 0 for x in xs)
        ylog = SCATTER_YLOG and all(st["median"] > 0 for (_c, _x, st) in items)
        if SCATTER_XLOG and not xlog:
            print(f"[警告] {ds}: 吞吐存在非正值, x 轴退化为线性", file=sys.stderr)
        if SCATTER_YLOG and not ylog:
            print(f"[警告] {ds}: 时延中位数存在非正值 ({LATENCY_SCOPE} 口径), y 轴退化为线性",
                  file=sys.stderr)

    # ---- 箱体统计与坐标范围 (须线下限/下缘非正值在对数轴上截到 LATENCY_ERR_FLOOR, 同旧误差棒的 clip;
    #      统一坐标模式下范围取联合结果, 单数据集值仅用于画箱/均值标记/图例遮挡判定) ----
    bxp_stats, mean_pts, tops, clipped, widths, xlim, ylim = \
        _scatter_geometry(items, xlog, ylog)
    if clipped:
        print(f"[警告] {ds}: 时延下分位含 0/负值, 对数轴上截到 {LATENCY_ERR_FLOOR} ms: "
              + ", ".join(clipped), file=sys.stderr)

    fig = plt.figure(figsize=SCATTER_PANEL_SIZE)
    ax = fig.add_subplot(111)
    fig.subplots_adjust(**SCATTER_MARGINS)
    if xlog:
        ax.set_xscale("log")
    if ylog:
        ax.set_yscale("log")

    ax.set_xlim(*(SCATTER_XLIM_OVERRIDE.get(ds) or xlim))
    ax.set_ylim(*(SCATTER_YLIM_OVERRIDE.get(ds) or ylim))

    # ---- 箱线 (样式与质量箱线图一致: 箱体填充 = 方法色, 中线/须/帽 = 黑) ----
    bp = ax.bxp(bxp_stats, positions=xs, widths=widths, showmeans=False, showfliers=False,
                patch_artist=True, manage_ticks=False, medianprops=BOX_MEDIAN_PROPS,
                whiskerprops=BOX_WHISKER_PROPS, capprops=BOX_CAP_PROPS)
    for patch, (c, _x, _st) in zip(bp["boxes"], items):
        patch.set(facecolor=c.method.color, hatch=c.method.hatch,
                  edgecolor=EDGE_COLOR, linewidth=EDGE_LW, alpha=PATCH_ALPHA)

    # ---- 均值标记: 与质量图均值/图例手柄同款 (方法 marker + 方法色) ----
    for (c, x, m) in mean_pts:
        ax.plot([x], [m], marker=c.method.marker, linestyle="none",
                markersize=SCATTER_MARKER_SIZE, markerfacecolor=c.method.color,
                markeredgecolor=EDGE_COLOR, markeredgewidth=SCATTER_MARKER_EDGE_LW,
                alpha=SCATTER_MARKER_ALPHA, zorder=6)

    ax.set_xlabel(SCATTER_XLABEL, fontsize=SCATTER_LABEL_FONTSIZE)
    ylab = SCATTER_YLABEL if LATENCY_SCOPE == "all" else SCATTER_YLABEL_NONBASE
    ax.set_ylabel(ylab, fontsize=SCATTER_LABEL_FONTSIZE)
    if SCATTER_SHOW_TITLE:
        ax.set_title(SCATTER_TITLE_FMT.format(dataset=ds_title(ds)),
                     fontsize=SCATTER_TITLE_FONTSIZE, pad=QUALITY_TITLE_PAD)
    ax.grid(**SCATTER_GRID_PROPS)
    ax.set_axisbelow(True)
    ax.tick_params(labelsize=SCATTER_TICK_FONTSIZE)
    fig.subplots_adjust(**SCATTER_MARGINS)      # 先定版式, 图例避让要用到最终显示坐标
    if SCATTER_LEGEND["show"]:
        # 统一图例: 手柄与均值标记同款 (方法 marker + 方法色 + 黑描边)
        leg = ax.legend(handles=_method_legend_handles([(c.method, False)
                                                        for (c, _x, _st) in items]),
                        loc=SCATTER_LEGEND["loc"], fontsize=SCATTER_LEGEND["fontsize"],
                        frameon=SCATTER_LEGEND["frameon"], ncol=SCATTER_LEGEND["ncol"],
                        columnspacing=SCATTER_LEGEND["columnspacing"],
                        handletextpad=SCATTER_LEGEND["handletextpad"])
        if SCATTER_YLIM_OVERRIDE.get(ds) is None:   # 硬指定 ylim 时不做图例避让
            rects = [(x - w / 2.0, x + w / 2.0, tops[i])
                     for i, (x, w) in enumerate(zip(xs, widths))]
            _legend_avoid_overlap(ax, leg, rects, SCATTER_LEGEND)
    save_fig(fig, out_base, show)


def unify_axes_limits(data, methods, datasets):
    """跨数据集统一坐标 (UNIFY_AXES): 用全部数据集的数据联合计算各类图坐标范围。

    结果写入 *_OVERRIDE 表 (手指定条目不覆写), 使同类图 (同指标质量图 / 吞吐-时延图)
    在数据集间共用同一 x/y 范围与刻度; 吞吐-时延图的对数/线性判定同样取联合结果
    (_UNIFIED_SCATTER_SCALES)。图例避让需求取各数据集的最大值并入统一 y 上限,
    保证同一张范围对所有数据集都够用。
    """
    # ---- 质量箱线图: 逐指标联合 y; x 在 (指标, 数据集) 间联合 (reduction 模式) ----
    qitems_all: dict[str, list] = {}       # {指标: [(Cell, x, stats, fliers, lossless)]}
    for metric in QUALITY_METRICS:
        merged: list = []
        for ds in datasets:
            pos = 0
            for m in methods:
                c = data[m.key][ds]
                q = c.quality.get(metric)
                if q is None or not set(BXP_REQUIRED) <= q["stats"].keys():
                    continue
                if QUALITY_X_MODE == "categorical":
                    pos += 1
                    x = float(pos)         # 分类模式箱位 1..n, 数据集间本就一致
                else:
                    x = c.reduction_for_x()
                    if not np.isfinite(x):
                        continue
                merged.append((c, x, q["stats"], q["fliers"],
                               c.lossless.get(metric, False)))
        if merged:
            qitems_all[metric] = merged

    width = BOX_WIDTH_CAT if QUALITY_X_MODE == "categorical" else BOX_WIDTH_REDUCTION
    qxlim: tuple | None = None
    if QUALITY_X_MODE == "reduction":
        xs = [x for its in qitems_all.values() for (_c, x, _s, _f, _ll) in its]
        if xs:
            pad = max((max(xs) - min(xs)) * QUALITY_XLIM_PAD_FRAC, width)
            qxlim = (min(xs) - pad, max(xs) + pad)
            for ds in datasets:
                QUALITY_XLIM_OVERRIDE.setdefault(ds, qxlim)

    for metric, merged in qitems_all.items():
        # y 基线: 取值集合与填充比例同 plot_quality (含 annot 模式顶部留白)
        allv = ([st["max"] for (_c, _x, st, _f, _ll) in merged]
                + [st["min"] for (_c, _x, st, _f, _ll) in merged]
                + [v for (_c, _x, _s, f, _ll) in merged for v in f])
        lo, hi = _pad_limits(allv, QUALITY_YLIM_PAD_LO, QUALITY_YLIM_PAD_HI)
        frac = _annot_headroom_frac(merged)
        if frac > 0:
            hi = lo + (hi - lo) / (1.0 - frac)
        # 图例避让需求取各数据集最大值 (手指定 ylim 的数据集出图时自成规则, 不参与)
        fits = []
        if QUALITY_LEGEND["show"] and QUALITY_LABEL_MODE != "xtick":
            for ds in datasets:
                if QUALITY_YLIM_OVERRIDE.get((metric, ds)) is not None:
                    continue
                its = [it for it in merged if it[0].dataset == ds]
                if not its:
                    continue
                if qxlim is not None:
                    ds_xlim = qxlim
                else:                       # categorical: 各数据集 xlim = 1-0.6 .. n+0.6
                    ds_xlim = (min(x for (_c, x, _s, _f, _ll) in its) - 0.6,
                               max(x for (_c, x, _s, _f, _ll) in its) + 0.6)
                rects = [(x - width / 2.0, x + width / 2.0, max([st["max"]] + list(f)))
                         for (_c, x, st, f, _ll) in its]
                handles = _method_legend_handles([(c.method, ll)
                                                  for (c, _x, _s, _f, ll) in its])
                fit = _legend_fit_ylim(handles, QUALITY_LEGEND, ds_xlim, (lo, hi), rects,
                                       QUALITY_PANEL_SIZE, QUALITY_MARGINS)
                if fit is not None:
                    fits.append(fit[1])
        if fits:
            hi = max(hi, max(fits))
        for ds in datasets:
            QUALITY_YLIM_OVERRIDE.setdefault((metric, ds), (lo, hi))
        if qxlim is not None:
            print(f"[统一坐标] quality {metric.upper()}: "
                  f"x ∈ ({qxlim[0]:.2f}, {qxlim[1]:.2f}), y ∈ ({lo:.3f}, {hi:.3f})")
        else:
            print(f"[统一坐标] quality {metric.upper()}: y ∈ ({lo:.3f}, {hi:.3f})")

    # ---- 吞吐-时延图: x/y 范围与对数/线性判定均按全数据集联合 ----
    sitems_all: dict[str, list] = {}
    for ds in datasets:
        its = []
        for m in methods:
            c = data[m.key][ds]
            st = c.latency
            if np.isfinite(c.throughput) and {"q1", "median", "q3"} <= st.keys():
                its.append((c, c.throughput, st))
        if its:
            sitems_all[ds] = its
    if sitems_all:
        merged = [it for its in sitems_all.values() for it in its]
        xs = [x for (_c, x, _st) in merged]
        xlog = SCATTER_XLOG and all(x > 0 for x in xs)
        ylog = SCATTER_YLOG and all(st["median"] > 0 for (_c, _x, st) in merged)
        _UNIFIED_SCATTER_SCALES.clear()
        _UNIFIED_SCATTER_SCALES.update({ds: (xlog, ylog) for ds in datasets})
        _b, _m, _t, clipped, _w, sxlim, sylim = _scatter_geometry(merged, xlog, ylog)
        fits = []
        if SCATTER_LEGEND["show"]:
            for ds, its in sitems_all.items():
                if SCATTER_YLIM_OVERRIDE.get(ds) is not None:
                    continue
                _b2, _m2, tops, _c2, widths, _x2, _y2 = _scatter_geometry(its, xlog, ylog)
                rects = [(x - w / 2.0, x + w / 2.0, tops[i])
                         for i, (x, w) in enumerate(zip([x for (_c, x, _st) in its], widths))]
                handles = _method_legend_handles([(c.method, False)
                                                  for (c, _x, _st) in its])
                fit = _legend_fit_ylim(handles, SCATTER_LEGEND, sxlim, sylim, rects,
                                       SCATTER_PANEL_SIZE, SCATTER_MARGINS,
                                       xlog=xlog, ylog=ylog)
                if fit is not None:
                    fits.append(fit[1])
        if fits and sylim is not None:
            sylim = (sylim[0], max(sylim[1], max(fits)))
        for ds in datasets:
            if sxlim is not None:
                SCATTER_XLIM_OVERRIDE.setdefault(ds, sxlim)
            if sylim is not None:
                SCATTER_YLIM_OVERRIDE.setdefault(ds, sylim)
        if sxlim is not None and sylim is not None:
            print(f"[统一坐标] throughput-latency: "
                  f"x ∈ ({sxlim[0]:.3g}, {sxlim[1]:.3g}) ({'log' if xlog else 'linear'}), "
                  f"y ∈ ({sylim[0]:.3g}, {sylim[1]:.3g}) ({'log' if ylog else 'linear'})")
        if clipped:
            print(f"[警告] 统一坐标: 部分数据集时延下分位含 0/负值, 对数轴上截到 "
                  f"{LATENCY_ERR_FLOOR} ms: " + ", ".join(sorted(set(clipped))), file=sys.stderr)


# ============================================================================
# 六、文本校验表
# ============================================================================

def fmt(v, spec=".2f", width=9) -> str:
    return f"{v:>{width}{spec}}" if isinstance(v, (int, float)) and np.isfinite(v) \
        else f"{'N/A':>{width}}"


def print_cell_table(title: str, methods, datasets, getter, spec=".2f", width=9):
    print(f"--- {title} ---")
    print(f"{'method':<16}" + "".join(f"{ds_title(d):>{max(width, len(ds_title(d)) + 1)}}"
                                      for d in datasets))
    for m in methods:
        row = "".join(fmt(getter(m, ds), spec, max(width, len(ds_title(ds)) + 1))
                      for ds in datasets)
        print(f"{m.label:<16}{row}")
    print()


def print_box_table(title, methods, datasets, data, spec=".3f"):
    print(f"--- {title} ---")
    print(f"{'method':<16}" + "".join(f"| {ds_title(d):<{9 * len(BOX_KEYS)}}" for d in datasets))
    print(f"{'':<16}" + "".join("| " + "".join(f"{k:>9}" for k in BOX_KEYS) for _ in datasets))
    for m in methods:
        row = f"{m.label:<16}"
        for ds in datasets:
            st = (data[m.key][ds] or {}).get("stats", {})
            row += "| " + "".join(fmt(st.get(k, np.nan), spec, 9) for k in BOX_KEYS)
        print(row)
    print()


# ============================================================================
# 七、主流程
# ============================================================================

def list_style():
    names = [n for n in (
        "FONT_FAMILY", "FONT_SIZE", "FIG_DPI", "SAVE_TRANSPARENT", "SAVE_PAD_INCHES",
        "OUT_DIRNAME", "FIG_EXTS", "PDF_FONT_TYPE", "FIG_NAME_SUFFIX",
        "GRID_PROPS", "AXES_LINEWIDTH", "UNIFY_AXES",
        "METHOD_COLORS", "METHOD_MARKERS", "METHOD_HATCH",
        "DEFAULT_COLOR", "DEFAULT_MARKER", "PATCH_ALPHA", "EDGE_COLOR", "EDGE_LW",
        "LEGEND_STYLE",
        "QUALITY_PANEL_SIZE", "QUALITY_MARGINS", "QUALITY_X_MODE", "QUALITY_X_FROM",
        "QUALITY_XLIM_PAD_FRAC", "QUALITY_XLIM_OVERRIDE", "BOX_WIDTH_REDUCTION",
        "BOX_WIDTH_CAT", "BOX_SHOWMEANS", "BOX_SHOWFLIERS", "BOX_MEDIAN_PROPS",
        "BOX_WHISKER_PROPS", "BOX_CAP_PROPS", "BOX_FLIER_PROPS",
        "QUALITY_YLABEL_FMT", "QUALITY_TITLE_FMT", "QUALITY_SHOW_TITLE", "QUALITY_XLABEL",
        "QUALITY_XLABEL_CAT", "QUALITY_YLABEL_FONTSIZE", "QUALITY_XLABEL_FONTSIZE",
        "QUALITY_TITLE_FONTSIZE", "QUALITY_TITLE_PAD", "QUALITY_TICK_FONTSIZE",
        "QUALITY_GRID_PROPS", "QUALITY_YLIM_PAD_LO", "QUALITY_YLIM_PAD_HI",
        "QUALITY_YLIM_OVERRIDE", "QUALITY_LABEL_MODE", "QUALITY_ANNOT_LABELS",
        "QUALITY_ANNOT_FONTSIZE", "QUALITY_ANNOT_ROTATION", "QUALITY_ANNOT_OFFSET_PTS",
        "QUALITY_ANNOT_STAGGER_PTS", "QUALITY_ANNOT_COLOR", "QUALITY_ANNOT_AUTO_HEADROOM",
        "QUALITY_XTICK_ROTATION", "QUALITY_XTICK_HA", "QUALITY_XTICK_SHOW",
        "LOSSLESS_LEGEND_SUFFIX",
        "LOSSLESS_ANNOT", "LOSSLESS_ANNOT_FONTSIZE", "LOSSLESS_ANNOT_OFFSET_PTS",
        "QUALITY_PCT_MARKS", "QUALITY_PCT_COLOR", "QUALITY_PCT_LW",
        "QUALITY_PCT_HALF_RATIO", "QUALITY_PCT_FONTSIZE", "QUALITY_PCT_LABEL_OFFSET_PTS",
        "QUALITY_PCT_LABEL_SHOW",
        "QUALITY_ERR_OVERLAY", "QUALITY_ERR_LINE_PROPS", "QUALITY_ERR_MARKER_SCALE",
        "SCATTER_PANEL_SIZE", "SCATTER_MARGINS", "SCATTER_XLOG", "SCATTER_YLOG",
        "SCATTER_BOX_WHISKER", "SCATTER_BOX_HALF_DECADE", "SCATTER_BOX_WIDTH_FRAC",
        "SCATTER_MARKER_SIZE", "SCATTER_MARKER_EDGE_LW", "SCATTER_MARKER_ALPHA",
        "SCATTER_XLABEL", "SCATTER_YLABEL", "SCATTER_YLABEL_NONBASE",
        "SCATTER_TITLE_FMT", "SCATTER_SHOW_TITLE",
        "SCATTER_TITLE_FONTSIZE", "SCATTER_LABEL_FONTSIZE", "SCATTER_TICK_FONTSIZE",
        "SCATTER_GRID_PROPS", "SCATTER_LEGEND", "SCATTER_XLIM_PAD_FRAC",
        "SCATTER_YLIM_PAD_FRAC", "SCATTER_XLIM_OVERRIDE", "SCATTER_YLIM_OVERRIDE",
        "LATENCY_ERR_FLOOR", "DATASET_TITLES", "METHOD_LABELS", "DATASETS", "METHODS",
        "COUNT_INDEX_BYTES", "LATENCY_SCOPE", "IQA_SCOPE", "LATENCY_STAT", "REPORT_AGE_WARN_DAYS",
        "LOSSLESS_QUALITY_FALLBACK",
    )]
    for n in names:
        print(f"{n}: {globals().get(n)}")


def parse_kv(raw: str | None, cast=str) -> dict:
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


def main():
    global FIG_DPI, FIG_EXTS, LATENCY_SCOPE, LATENCY_STAT, IQA_SCOPE
    global QUALITY_X_MODE, QUALITY_LABEL_MODE, UNIFY_AXES
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="realworld 实验绘图 (6 方法 x 3 数据集: 质量箱线 + 吞吐时延散点)",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=str(here),
                    help=f"实验结果根目录 (默认: 脚本同级目录 {here})")
    ap.add_argument("--out", default=str(here / OUT_DIRNAME),
                    help=f"图片输出目录 (默认: 脚本同级 {OUT_DIRNAME}/)")
    ap.add_argument("--format", default="",
                    help=f"输出格式, 逗号分隔 (默认 {','.join(FIG_EXTS)}; 如 png,pdf / pdf / svg)")
    ap.add_argument("--datasets", default="", help="只画指定数据集 (逗号分隔; 默认全部)")
    ap.add_argument("--methods", default="", help="只画指定方法目录名 (逗号分隔; 默认全部)")
    ap.add_argument("--quant", default="", help="覆写方法的量化/质量等级, 形如 pxdedup=5,mlic=6")
    ap.add_argument("--x-mode", default="", choices=["", "reduction", "categorical"],
                    help="质量图横轴: reduction = 按 reduction 率摆放 (默认); categorical = 等距分类")
    ap.add_argument("--label-mode", default="", choices=["", "legend", "annot", "xtick", "none"],
                    help=f"质量图方法名标注: legend (默认) / annot (箱体上方竖排文字) / "
                         f"xtick (x 轴刻度) / none")
    ap.add_argument("--unify-axes", action="store_true",
                    help="跨数据集统一坐标: 同类图 (同指标质量图/吞吐-时延图) 在数据集间共用"
                         "同一 x/y 范围与刻度 (联合全部数据集计算; 覆写 False 默认)")
    ap.add_argument("--no-unify-axes", action="store_true",
                    help="关闭跨数据集统一坐标 (覆写 True 默认, 如 plot_realworld_nonbase.py)")
    ap.add_argument("--latency-scope", default="", choices=["", "all", "nonbase"],
                    help="时延口径: all = 含 base (默认); nonbase = 不含 base")
    ap.add_argument("--iqa-scope", default="", choices=["", "base", "nonbase"],
                    help="iqa 口径: base = 含 base 统计 (默认); "
                         "nonbase = 非失真统计 (仅被压缩/恢复图, 不计 base)")
    ap.add_argument("--latency-stat", default="",
                    help=f"散点图时延口径 (默认 {LATENCY_STAT}): "
                         f"min/p10/q1/median/mean/q3/p90/p99/max")
    ap.add_argument("--dpi", type=int, default=None, help=f"png 分辨率 (默认 {FIG_DPI})")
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
    if args.latency_scope:
        LATENCY_SCOPE = args.latency_scope
    if args.iqa_scope:
        IQA_SCOPE = args.iqa_scope
    if args.latency_stat:
        LATENCY_STAT = args.latency_stat
    if args.x_mode:
        QUALITY_X_MODE = args.x_mode
    if args.label_mode:
        QUALITY_LABEL_MODE = args.label_mode
    if args.unify_axes:
        UNIFY_AXES = True
    if args.no_unify_axes:
        UNIFY_AXES = False
    apply_rc()

    root = Path(args.root).expanduser()
    out_dir = Path(args.out).expanduser()
    datasets = [d.strip() for d in args.datasets.split(",") if d.strip()] or list(DATASETS)
    quant_ovr = parse_kv(args.quant, int)
    want = [m.strip() for m in args.methods.split(",") if m.strip()]
    methods = [Method(k, quant_ovr.get(k, q)) for k, q in METHODS
               if not want or k in want]
    if not methods:
        sys.exit("错误: 没有匹配的方法 (检查 --methods)")
    if not root.is_dir():
        sys.exit(f"错误: 结果根目录不存在: {root}")

    print(f"[结果根目录] {root}")
    print(f"[输出目录]   {out_dir}")
    print(f"[方法] " + " | ".join(f"{m.label}[{m.key}{m.quant_dir}]" for m in methods))
    print(f"[数据集] " + " | ".join(ds_title(d) for d in datasets))
    print(f"[口径] reduction = 1 - (输出"
          + (" + 指纹索引)" if any(COUNT_INDEX_BYTES.get(m.key) for m in methods) else ")")
          + " / 输入; 质量 = iqa "
          + ("含 base 口径" if IQA_SCOPE == "base" else "不计 base 口径 (仅被压缩/恢复图)")
          + "; 时延 = "
          + ("含 base (未压缩图计 0ms)" if LATENCY_SCOPE == "all" else "不含 base")
          + f", 时延箱线 = q1-q3/median/须线, 文本表取 {LATENCY_STAT}"
          + ("; 坐标 = 跨数据集统一 (联合计算)" if UNIFY_AXES else ""))
    print()

    data = load_all(root, datasets, methods)
    if UNIFY_AXES:
        unify_axes_limits(data, methods, datasets)
    out_dir.mkdir(parents=True, exist_ok=True)

    # ---- 1) 质量箱线图: 每个 (指标, 数据集) 一张 ----
    for ds in datasets:
        cells = [data[m.key][ds] for m in methods]
        for metric in QUALITY_METRICS:
            plot_quality(metric, ds, cells,
                         out_dir / f"quality_{metric}_{ds}{FIG_NAME_SUFFIX}", args.show)

    # ---- 2) 吞吐-时延散点图: 每个数据集一张 ----
    for ds in datasets:
        cells = [data[m.key][ds] for m in methods]
        plot_throughput_latency(ds, cells,
                                out_dir / f"throughput_latency_{ds}{FIG_NAME_SUFFIX}",
                                args.show)

    # ---- 文本校验表 ----
    print_cell_table("reduction 率 (%) — 含指纹索引 (pxdedup)", methods, datasets,
                     lambda m, ds: data[m.key][ds].reduction, ".2f")
    print_cell_table("reduction 率 (%) — 不含任何索引 (对照)", methods, datasets,
                     lambda m, ds: data[m.key][ds].reduction_noindex, ".2f")
    print_cell_table("压缩吞吐 (MB/s)", methods, datasets,
                     lambda m, ds: data[m.key][ds].throughput, ".2f")
    print_cell_table(f"恢复时延 {LATENCY_STAT} (ms, "
                     + ("含 base" if LATENCY_SCOPE == "all" else "不含 base") + ")",
                     methods, datasets, lambda m, ds: data[m.key][ds].latency_stat(), ".3f")
    for metric in QUALITY_METRICS:
        qm = {m.key: {ds: data[m.key][ds].quality.get(metric) for ds in datasets}
              for m in methods}
        print_box_table(f"恢复质量分位统计 ({metric}, iqa "
                        + ("含 base 口径" if IQA_SCOPE == "base" else "不计 base 口径")
                        + "; lossless = 无损常量回退)",
                        methods, datasets, qm)
    print(f"reduction 口径: 100 x (1 - (输出总大小 + 指纹索引)/输入总大小), "
          f"索引计入: {[k for k, v in COUNT_INDEX_BYTES.items() if v]}")
    print(f"图已输出到 {out_dir} (格式: {', '.join(FIG_EXTS)})")


if __name__ == "__main__":
    main()
