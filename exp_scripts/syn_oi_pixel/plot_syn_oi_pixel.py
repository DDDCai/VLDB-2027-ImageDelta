#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_syn_oi_pixel.py — syn_oi (pixel) 压缩实验热力图绘制 (compass / pxdedup x 16 数据集 x 2 趟)

实验脚本: exp_scripts/syn_oi_pixel/syn_oi_pixel.sh
被测方法: compass (METHOD=10 旋转/翻转自适应) / pxdedup (pixel 域块级指纹去重)
16 个数据集 <q>_<crop>:
    q    ∈ {0,5,10,20}      质量下降 delta
    crop ∈ {1-32,1-16,1-8,1-4}  裁剪比例 (横轴刻度显示 1/32 ~ 1/4)
两趟 (两部分):
    fixed: 数据集名 = <q>_<crop>_fixed (无随机旋转/翻转)
    rot  : 数据集名 = <q>_<crop>       (随机旋转 + 水平翻转)

数据来源 (默认为本脚本同级目录, 即 syn_oi_pixel.sh 的 EXP_DIR):
    compress_results/<方法>/<趟>/<数据集>/*.txt   压缩实验报告 (取文件名时间戳最新一份)

出图 (默认输出到脚本同级 plot/, 格式 = FIG_EXTS / --format, 默认 png + pdf):
    样式与 syn_oi_dct/plot_syn_oi_dct.py 完全一致: 版面按格子尺寸推算 + 保存时紧包围盒裁边,
    独立 colorbar 图 (色条等长、整图像素尺寸一致), panels 拼图, 数值文本规则见 VALUE_COMPACT。
    1) 两部分 x 每个方法 2 个指标 = 8 张 4x4 热力图 (不含 colorbar 与标题, 便于论文排版):
        fixed 部分: compass_recall_fixed / compass_reduction_fixed /
                    pxdedup_block_dedup_rate_fixed / pxdedup_reduction_fixed
        rot   部分: 同上 *_rot
    行 = 质量下降 q, 列 = 裁剪比例; 格子为正方形, 格子内标注数值 (缺失显示 N/A)。
    2) colorbar 从热力图移出, 每个"范围分组"单独出一张 colorbar 图 (横放, 各图长度完全相同,
    便于并排/上下摆放):
        group 口径 = colorbar_detection / colorbar_reduction
        (detect 组 = compass 召回率 + pxdedup 相似块检测率, 两者共用一套范围与同一张
         colorbar; reduction 组 = 两方法的 reduction 共用一套范围, 方法间可直接比较)
    范围分组方式 (RANGE_SCOPE / --range-scope, 默认 group): "panel" = 每个 (方法, 指标)
    面板跨部分统一 (colorbar_<方法>_<指标>); "off" = 每张图各自自适应
    (colorbar_<方法>_<指标>_<部分>, 此时数字不可跨图比较)。
    3) panels 拼图 (PANELS, 默认开启): 把 pxdedup 相似块检测率 / compass 召回率 /
    compass reduction 三张热力图 (均取 rot 趟结果) 水平并排成一张 panels.{png,pdf};
    各子图顶边写标题 (方法 + 指标), 共享 y 轴刻度与两轴标签 (y 标签在最左, x 标签整幅居中)。
    字号: 配置区 FONT_SIZE 是唯一总开关 (其余 *_FONTSIZE 均按它的比例派生, 只改这一行即整体变字号),
    图内全部文字 = 派生字号 x FONT_SCALE; --font-size <pt> 把整体字号切到指定基准
    (缩放系数 = <pt> / FONT_SIZE, 如 FONT_SIZE=18 时 --font-size 9 表示缩小一半)。
    热力图画布由 CELL_SIZE 与 PAD_*_IN 推算 (需要整张图等比放大时改 CELL_SIZE)。

指标口径:
    compass recall    = 报告"非Base图片数" / 目标图像数 (目标图像数 = 报告"总图片数" / 2,
                        原图池与移入的 target 各占一半, 故不再扫数据集目录;
                        --recall-denom 可显式覆写, 如 --recall-denom 20700 或 0_1-32=20700)
    reduction         = 100 - 压缩率 (默认"整体压缩率": compass 为 输出/原始(含base图);
                        pxdedup 为 (输出+索引)/输入, 指纹索引是恢复端必备数据故计入;
                        --nonbase 改用两者的"非Base压缩率";
                        --pxd-no-index 令 pxdedup 改用"整体压缩率(无索引)"对照口径)
    pxdedup 相似块检测率 = 报告"冗余率" = 冗余块数 / 总块数 (指纹已存在、内容由源块回填的块占比;
                        旧版报告无"块去重统计"段时该格置 N/A)

用法:
    python3 plot_syn_oi_pixel.py                    # 全部默认路径, 出 png + pdf (含 panels)
    python3 plot_syn_oi_pixel.py --modes fixed      # 只画 fixed 部分 (panels 取 rot, 会被跳过)
    python3 plot_syn_oi_pixel.py --nonbase          # reduction 改用非Base压缩率
    python3 plot_syn_oi_pixel.py --pxd-no-index     # pxdedup reduction 用无索引口径 (对照)
    python3 plot_syn_oi_pixel.py --range-scope off  # 各图 colorbar 范围自适应
    python3 plot_syn_oi_pixel.py --font-size 14     # 全体字体按 14pt 基准等比放大
    python3 plot_syn_oi_pixel.py --format pdf       # 只出 pdf
    python3 plot_syn_oi_pixel.py --results <报告根目录> --out <图目录>
    python3 plot_syn_oi_pixel.py --dpi 300 [--show] [--list-style]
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
FONT_SIZE = 18.0                     # 基准字号 (字号总开关: 下方所有 *_FONTSIZE 都按它的比例派生, 改这一行即整体变字号)
FONT_SCALE = 1.0                     # 附加缩放系数: 全部文字再乘该值 (由 --font-size 相对 FONT_SIZE 换算, 见 fs())
FIG_DPI = 200                        # 位图 (png) 分辨率; pdf 等矢量格式不受其影响
# 输出格式列表: 每项各存一份同名文件 ("png"/"pdf"/"svg" 等; CLI --format 覆写)
FIG_EXTS = ["png", "pdf"]
PDF_FONT_TYPE = 42                   # pdf/ps 字体嵌入类型 (42 = TrueType 内嵌, 投稿常见要求)
SAVE_TRANSPARENT = False             # 保存背景透明
SAVE_PAD_INCHES = 0.01               # 保存时四周留白 (inch)
SHOW_AFTER_SAVE = False              # 保存后是否弹窗显示 (等同 --show)
OUT_DIRNAME = "plot"                 # --out 默认目录名 (相对脚本同级目录)
AXES_UNICODE_MINUS = False           # 负号用 ASCII 减号 (避免字体缺字)

# ---------------- 热力图 (不含 colorbar 与标题, 便于论文排版自行摆放) ----------------
# 版面 = 格子尺寸 x 行列数 (格子为正方形) + 四周标签留白; 画布外的空白由保存时的紧包围盒
# 裁掉, 故 PAD_* 只要够放刻度/标签即可, 多给的会被裁掉 => 整图无多余间隙。
CELL_SIZE = 0.65                     # 单格边长 (inch): 越小, 格子内数值离边框越近 (越紧凑)
PAD_LEFT_IN = 0.72                   # 热力图左侧留给 y 轴刻度 + 标签的宽度 (inch)
PAD_BOTTOM_IN = 0.68                 # 热力图下方留给 x 轴刻度 + 标签的高度 (inch)
PAD_RIGHT_IN = 0.04                  # 热力图右侧留白 (inch)
PAD_TOP_IN = 0.04                    # 热力图上方留白 (inch)
CMAP_NAME = "Blues"                  # 色图 (蓝色系)
# colorbar 范围分组方式 (CLI: --range-scope):
#   "group" (默认) = 按 METRICS 的 "group" 字段分组 (组内共用一套范围与同一张 colorbar 图,
#                    组名/标签见下方 GROUP_META): detect = compass 召回率 + pxdedup 相似块检测率,
#                    reduction = compass 与 pxdedup 的 reduction;
#   "panel"        = 每个 (方法, 指标) 面板跨部分统一 (如 compass_reduction 的 fixed/rot 同范围);
#   "off"          = 每张图各自按自身数据自适应 (对比度最好, 但数值不可跨图比较)。
RANGE_SCOPE = "group"
CLAMP_PCT_TO_100 = True              # 百分数指标 colorbar 范围限制在 [0, 100]
RANGE_PAD_FRAC = 0.02                # colorbar 上下各留该比例余量 (避免极值贴边)
INVERT_Y = True                      # 纵轴自下而上递增 (q=0 在底部, q=20 在顶部)
CELL_GRID_COLOR = "white"            # 格子分隔线颜色 (画在格子边界上)
CELL_GRID_LW = 1.6                   # 格子分隔线宽
XLABEL = "Crop Ratio"                # 横轴: 裁剪比例 (刻度 1/32 ~ 1/4)
YLABEL = "Quality Degradation"       # 纵轴: 质量下降 q
# 以下字号均由 FONT_SIZE (基准字号) 按比例派生 (系数口径与 plot_syn_oi_dct.py 一致):
# 改 FONT_SIZE 即可整体缩放图内文字; 只想单独调某一类文字时直接改对应系数的行。
XLABEL_FONTSIZE = 1 * FONT_SIZE      # 横轴标签
YLABEL_FONTSIZE = 1 * FONT_SIZE      # 纵轴标签
TITLE_ENABLE = False                 # 是否绘制图标题 (默认不出, 便于论文排版自行加标题)
TITLE_FONTSIZE = 1.14 * FONT_SIZE
TITLE_PAD = 10.0
TICK_FONTSIZE = 1 * FONT_SIZE        # 刻度标签 (1/32 ~ 1/4 与 0/5/10/20)
TICK_LENGTH = 3.5
TICK_WIDTH = 0.8
SPINE_LINEWIDTH = 0.8                # 坐标轴边框线宽

# ---------------- 独立 colorbar 图 (colorbar 已从热力图移出, 单独成图) ----------------
# 每个"范围分组"出一张 colorbar 图 (分组内共用同一 vmin/vmax; 分组方式见 RANGE_SCOPE):
#   group 口径 = colorbar_detection / colorbar_reduction
#   panel 口径 = colorbar_<方法>_<指标>
#   off   口径 = colorbar_<方法>_<指标>_<部分>
# 色条轴铺满画布 => 色条长度恒为 bar_length (各图等长); 各图统一用同一个紧包围盒保存
# (见 plot_colorbars), 故所有 colorbar 图的像素尺寸完全一致, 排版时可精确对齐/叠加。
CBAR_FIG = dict(enable=True,
                name="colorbar_{tag}",           # 文件名主干; {tag} = 范围分组名
                orientation="horizontal",        # 色条方向 (horizontal / vertical)
                bar_length=4.5,                  # 色条长度 (inch; 各图固定同值 => 所有色条等长)
                bar_thickness=0.22,              # 色条粗细 (inch)
                tick_side="bottom")              # 刻度/标签所在边 (横条: bottom/top; 竖条: left/right)
CBAR_LABEL_FONTSIZE = 0.95 * FONT_SIZE   # 独立 colorbar 的标签
CBAR_TICK_FONTSIZE = 0.86 * FONT_SIZE    # 独立 colorbar 的刻度

# ---------------- panels 拼图 (多张热力图并排成一张, 共享两轴标签) ----------------
# 依次排列的子图: (趟键, 方法目录名, 指标 id); 空列表 = 不出图。
# 默认 = pxdedup 相似块检测率 / compass 召回率 / compass reduction, 三张均取 rot 趟结果。
PANELS = [
    ("rot", "pxdedup", "pxdedup_dedup_rate"),
    ("rot", "compass", "compass_recall"),
    ("rot", "compass", "compass_reduction"),
]
PANELS_NAME = "panels"               # 输出文件名主干 => plot/panels.{png,pdf}
PANELS_TITLE_FMT = "{method}\n[{metric}]"   # 子图标题模板 ({method}=方法显示名, {metric}=指标名)
PANELS_TITLE_ENABLE = True           # 是否在各子图顶边画标题
PANELS_TITLE_FONTSIZE = 1 * FONT_SIZE   # 标题字号 (过宽时自动等比缩小, 见 fit_panels_titles)
PANELS_TITLE_PAD = 10.0              # 标题与热力图顶边的距离 (pt)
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
# 二、实验数据配置 (布局 / 方法 / 数据集网格 / 指标口径)
# ============================================================================

COMPRESS_ROOT = "compress_results"       # 报告根目录 (位于 --results 下)
TARGET_DENOM_DIV = 2                     # 目标图像数 = 报告"总图片数" / 该值 (召回率分母)

# (方法目录名, 显示名); 顺序即读取顺序
METHODS = [
    ("compass", "ImageDelta"),
    ("pxdedup", "PXDedup"),
]

# (趟键, 结果子目录, 数据集名后缀, 显示名); 顺序即出图顺序 (先 fixed 后 rot)
MODES = [
    ("fixed", "fixed", "_fixed", "Fixed"),
    ("rot",   "rot",   "",       "Rot"),
]

ROW_Q = [0, 5, 10, 20]               # 纵轴: 质量下降 q
CROPS = [                            # 横轴: 裁剪比例 (刻度显示名, 数据集名片段)
    ("1/32", "1-32"),
    ("1/16", "1-16"),
    ("1/8",  "1-8"),
    ("1/4",  "1-4"),
]
DATASET_FMT = "{q}_{crop}"           # 数据集基础名 = <q>_<crop> (趟后缀另加)

# 指标清单 (顺序即出图顺序): method = 报告来源方法, key = 口径, fname = 文件名主干,
# group = colorbar 范围分组键 (同组 = 共用一套 vmin/vmax 与同一张 colorbar 图, 见 GROUP_META)
METRICS = [
    dict(id="compass_recall", method="compass", key="recall", group="detect",
         fname="compass_recall", label="召回率", cbar="Recall (%)",
         title="Recall (%) — Compass ({mode})",
         desc="召回率 (%) = 非Base图片数 / 目标图像数 (总图片数/2)"),
    dict(id="compass_reduction", method="compass", key="reduction", group="reduction",
         fname="compass_reduction", label="reduction率", cbar="Reduction (%)",
         title="Reduction (%) — Compass ({mode}, {ratio})",
         desc="reduction率 (%) = 1 - 压缩率"),
    dict(id="pxdedup_dedup_rate", method="pxdedup", key="dedup_rate", group="detect",
         fname="pxdedup_block_dedup_rate", label="相似块检测率", cbar="Detection Rate (%)",
         panel_label="Recall (%)",      # panels 拼图标题里的显示名 (单图/colorbar 仍用 cbar)
         title="Block Dedup Rate (%) — PXDedup ({mode})",
         desc="相似块检测率 (%) = 冗余块数 / 总块数 (报告 '冗余率')"),
    dict(id="pxdedup_reduction", method="pxdedup", key="reduction", group="reduction",
         fname="pxdedup_reduction", label="reduction率", cbar="Reduction (%)",
         title="Reduction (%) — PXDedup ({mode}, {ratio})",
         desc="reduction率 (%) = 1 - 压缩率"),
]

# colorbar 范围分组的显示信息 (RANGE_SCOPE="group" 时生效): 组名 -> 文件名 tag / colorbar 标签。
# 同组指标 (可跨方法/指标) 共用一套 vmin/vmax 与同一张 colorbar 图, 标签取该组的统一名。
# 注: detect 组把 compass 的图片级召回率与 pxdedup 的块级检测率放在同一尺度上, 两者量级
#     相差很大 (约 99% vs 约 7%), 图上以格子内标注的数值为准。
GROUP_META = {
    "detect":    dict(tag="detection", cbar="Detection Rate (%)"),
    "reduction": dict(tag="reduction", cbar="Reduction (%)"),
}

# ---------------- 报告字段正则 (行首锚定, 报告为 CRLF 行尾故不锚定行尾) ----------------
RE_NONBASE_IMGS = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL_NOIDX = re.compile(r"^整体压缩率\(无索引\):\s*([\d.]+)%", re.M)
RE_DUP_RATE = re.compile(r"^冗余率:\s*([\d.]+)%", re.M)     # pxdedup 相似块检测率 (冗余块/总块)
RE_TOTAL_IMGS = re.compile(r"总图片数:\s*(\d+)")            # 报告"总图片数" (compass 统计框图带 '│ ', 故不锚行首)


# ============================================================================
# 三、报告解析
# ============================================================================

def parse_report(path: Path) -> dict:
    """解析单份压缩实验报告 -> 各原始字段 (缺项为 None)。

    两方法的 "总图片数" 均取自报告的图片统计段; compass 与 pxdedup 字段名兼容:
    前者有 "非Base图片数", 后者有 "冗余率" 与 "整体压缩率(无索引)"。
    """
    text = path.read_text(encoding="utf-8", errors="replace")

    def num(rx: re.Pattern):
        m = rx.search(text)
        return float(m.group(1)) if m else None

    return dict(
        total_imgs=(int(m.group(1)) if (m := RE_TOTAL_IMGS.search(text)) else None),
        nonbase_imgs=(int(m.group(1)) if (m := RE_NONBASE_IMGS.search(text)) else None),
        ratio_nonbase=num(RE_RATIO_NB),
        ratio_overall=num(RE_RATIO_ALL),
        ratio_overall_noindex=num(RE_RATIO_ALL_NOIDX),
        dup_rate=num(RE_DUP_RATE),
    )


def find_report(folder: Path, method: str):
    """定位 <方法>/<趟>/<数据集>/ 下的压缩报告, 返回 (路径, 解析结果); 无则 None。

    报告名形如 <时间戳>+<方法>[...].txt (名字序即时间序), 取最新一份;
    最新一份若解析不出任何已知字段 (如 pxdedup 旧版报告), 继续向前找。
    """
    if not folder.is_dir():
        return None
    cand = [p for p in sorted(folder.glob("*.txt")) if p.is_file() and p.stat().st_size > 0]
    if not cand:
        return None
    pref = [p for p in cand if f"+{method}" in p.stem]
    for p in sorted(pref or cand, key=lambda p: p.name, reverse=True):
        rep = parse_report(p)
        # "总图片数" 任何一版都有, 不算有效指标字段 (否则旧版报告只凭它会顶掉有统计的旧报告)
        if any(v is not None for k, v in rep.items() if k != "total_imgs"):
            return p, rep
    return None


def ratio_name(method: str, cfg: dict) -> str:
    """"当前 reduction 口径对应的压缩率字段名 (中文, 用于文本校验表)。"""
    if cfg["nonbase"]:
        return "非Base压缩率"
    if method == "pxdedup":
        return "整体压缩率(无索引)" if cfg["no_index"] else "整体压缩率(含指纹索引)"
    return "整体压缩率"


def ratio_title(method: str, cfg: dict) -> str:
    """当前 reduction 口径的英文简写 (用于图标题)。"""
    if cfg["nonbase"]:
        return "1 - non-base ratio"
    if method == "pxdedup":
        return "1 - overall ratio, w/o index" if cfg["no_index"] else "1 - overall ratio, incl. index"
    return "1 - overall ratio"


def compute_value(key: str, method: str, rep: dict, denom: float, cfg: dict):
    """按指标口径计算数值; 返回 (数值 or nan, 缺失原因 or None)。"""
    if key == "recall":
        if rep["nonbase_imgs"] is None:
            return np.nan, "报告缺 '非Base图片数' 字段"
        if not np.isfinite(denom):
            return np.nan, "报告缺 '总图片数' 字段 (目标图像数 = 总图片数/2, 可用 --recall-denom 指定)"
        return 100.0 * rep["nonbase_imgs"] / denom, None
    if key == "reduction":
        if cfg["nonbase"]:
            ratio = rep["ratio_nonbase"]
        elif method == "pxdedup" and cfg["no_index"]:
            ratio = rep["ratio_overall_noindex"]
        else:
            ratio = rep["ratio_overall"]
        if ratio is None:
            return np.nan, f"报告缺 '{ratio_name(method, cfg)}' 字段"
        return 100.0 - ratio, None            # reduction率 = 1 - 压缩率
    if key == "dedup_rate":
        if rep["dup_rate"] is None:
            return np.nan, "报告缺 '冗余率' 字段 (旧版报告无块去重统计)"
        return rep["dup_rate"], None
    raise KeyError(f"未知指标: {key}")


def resolve_denom(ds: str, base: str, overrides: dict, total_imgs) -> float:
    """解析召回率分母 (目标图像数)。

    优先级: --recall-denom 指定的 <数据集全名> -> <数据集基础名> ->
    报告"总图片数" / TARGET_DENOM_DIV (原图池与移入的 target 各占一半, 不再扫数据集目录)。
    """
    for k in (ds, base):
        if k in overrides:
            return float(overrides[k])
    return float(total_imgs) / TARGET_DENOM_DIV if total_imgs else np.nan


def load_mode(results_dir: Path, pass_dir: str, suffix: str, label: str,
              denom_ovr: dict, cfg: dict):
    """读入一个趟 (fixed/rot) 的全部报告, 返回 ({指标 id: 4x4 矩阵}, {数据集: 图片数})。"""
    shape = (len(ROW_Q), len(CROPS))
    mats = {m["id"]: np.full(shape, np.nan) for m in METRICS}
    denoms: dict[str, float] = {}

    for i, q in enumerate(ROW_Q):
        for j, (_disp, crop) in enumerate(CROPS):
            base = DATASET_FMT.format(q=q, crop=crop)
            ds = f"{base}{suffix}"
            for method, _mlabel in METHODS:
                rep_dir = results_dir / COMPRESS_ROOT / method / pass_dir / ds
                found = find_report(rep_dir, method)
                if found is None:
                    print(f"[警告] {label}/{method}/{ds}: 缺少可解析的压缩报告: {rep_dir}",
                          file=sys.stderr)
                    continue
                rep_p, rep = found

                # 召回率分母: 目标图像数 = 报告"总图片数" / TARGET_DENOM_DIV (compass 的 recall 用)
                denom = np.nan
                if method == "compass":
                    denom = resolve_denom(ds, base, denom_ovr, rep["total_imgs"])
                    denoms[ds] = denom

                for m in METRICS:
                    if m["method"] != method:
                        continue
                    v, why = compute_value(m["key"], method, rep, denom, cfg)
                    if np.isfinite(v):
                        mats[m["id"]][i, j] = v
                    else:
                        print(f"[警告] {label}/{method}/{ds}: {m['label']} 置 N/A ({why}), "
                              f"报告: {rep_p.name}", file=sys.stderr)
    return mats, denoms


# ============================================================================
# 四、绘图
# ============================================================================

def apply_rc():
    """应用全局样式。"""
    matplotlib.rcParams["font.family"] = FONT_FAMILY
    matplotlib.rcParams["font.size"] = fs(FONT_SIZE)
    matplotlib.rcParams["axes.unicode_minus"] = AXES_UNICODE_MINUS
    matplotlib.rcParams["axes.linewidth"] = SPINE_LINEWIDTH
    matplotlib.rcParams["figure.dpi"] = FIG_DPI
    matplotlib.rcParams["savefig.dpi"] = FIG_DPI
    matplotlib.rcParams["pdf.fonttype"] = PDF_FONT_TYPE   # pdf 字体嵌入 (TrueType)
    matplotlib.rcParams["ps.fonttype"] = PDF_FONT_TYPE


def fs(size: float) -> float:
    """字号缩放: 图内全部文字统一乘 FONT_SCALE (由 --font-size 相对 FONT_SIZE 换算)。"""
    return size * FONT_SCALE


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


def merge_mats_range(mats: list[np.ndarray]):
    """合并若干 4x4 矩阵取 colorbar 范围 (含余量; 百分数指标限制在 [0, 100])。"""
    vals = [m[np.isfinite(m)] for m in mats]
    vals = np.concatenate(vals) if vals else np.array([])
    if vals.size == 0:
        return 0.0, 100.0
    vmin, vmax = float(vals.min()), float(vals.max())
    pad = RANGE_PAD_FRAC * (vmax - vmin) if vmax > vmin else 1.0
    vmin, vmax = vmin - pad, vmax + pad
    if CLAMP_PCT_TO_100:
        vmin, vmax = max(0.0, vmin), min(100.0, vmax)
    return vmin, vmax


def draw_heatmap(ax, mat, title, vmin, vmax, show_xlabel: bool = True,
                 show_ylabel: bool = True):
    """在 ax 上画 4x4 热力图 (格子为正方形, 格子内标注数值), 返回 imshow 句柄。

    show_xlabel/show_ylabel=False 供 panels 拼图共享轴标签时使用 (标签只在其中一张上画)。
    """
    xlabels = [disp for disp, _ in CROPS]
    ylabels = [str(q) for q in ROW_Q]

    im = ax.imshow(mat, cmap=CMAP_NAME, vmin=vmin, vmax=vmax, aspect="equal")
    ax.set_xticks(range(len(xlabels)))
    ax.set_xticklabels(xlabels, fontsize=fs(TICK_FONTSIZE))
    ax.set_yticks(range(len(ylabels)))
    ax.set_yticklabels(ylabels, fontsize=fs(TICK_FONTSIZE))
    if show_xlabel:
        ax.set_xlabel(XLABEL, fontsize=fs(XLABEL_FONTSIZE))
    if show_ylabel:
        ax.set_ylabel(YLABEL, fontsize=fs(YLABEL_FONTSIZE))
    if TITLE_ENABLE:
        ax.set_title(title, fontsize=fs(TITLE_FONTSIZE), pad=TITLE_PAD)
    if INVERT_Y:
        ax.invert_yaxis()      # 纵轴自下而上递增: q=0 在底部, q=20 在顶部
    ax.tick_params(which="major", labelsize=fs(TICK_FONTSIZE), length=TICK_LENGTH,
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
                            color=VALUE_NA_COLOR, fontsize=fs(VALUE_NA_FONTSIZE))
                    continue
                r, g, b, _ = cmap(norm(v))
                lum = 0.299 * r + 0.587 * g + 0.114 * b
                if lum < VALUE_DARK_LUM:      # 深色背景用白字 + 深描边
                    t = ax.text(j, i, fmt_value(v), ha="center", va="center",
                                fontsize=fs(VALUE_FONTSIZE), color="white",
                                fontweight="bold")
                    t.set_path_effects([pe.withStroke(linewidth=VALUE_STROKE_LW,
                                                      foreground="black")])
                else:                          # 浅色背景用黑字
                    ax.text(j, i, fmt_value(v), ha="center", va="center",
                            fontsize=fs(VALUE_FONTSIZE), color="black")
    return im


def panel_layout():
    """由单格边长推算单张热力图的画布尺寸与 subplots_adjust 边距。

    热力图区 = (列数 x CELL_SIZE) x (行数 x CELL_SIZE), 与数据行列比一致,
    故 imshow(aspect="equal") 恰好铺满绘图区, 不留水平/垂直空白。
    """
    w_data = len(CROPS) * CELL_SIZE
    h_data = len(ROW_Q) * CELL_SIZE
    fig_w = PAD_LEFT_IN + w_data + PAD_RIGHT_IN
    fig_h = PAD_BOTTOM_IN + h_data + PAD_TOP_IN
    margins = dict(left=PAD_LEFT_IN / fig_w,
                   right=(PAD_LEFT_IN + w_data) / fig_w,
                   bottom=PAD_BOTTOM_IN / fig_h,
                   top=(PAD_BOTTOM_IN + h_data) / fig_h)
    return (fig_w, fig_h), margins


def plot_figure(mat, title, out_base: Path, vmin: float, vmax: float, show: bool):
    """单指标单部分一张热力图 (不含 colorbar / 标题), 按 FIG_EXTS 保存 (同名不同后缀)。"""
    figsize, margins = panel_layout()
    fig, ax = plt.subplots(figsize=figsize)
    draw_heatmap(ax, mat, title, vmin, vmax)
    fig.subplots_adjust(**margins)
    save_fig(fig, out_base, show)


def build_colorbar_fig(cbar_label: str, vmin: float, vmax: float):
    """构建一张只含 colorbar 的图 (与对应的热力图组共用同一 vmin/vmax)。

    色条轴铺满画布, 故色条长度恒为 CBAR_FIG['bar_length'] (各图等长);
    刻度/标签画在色条外侧, 由 savefig 的紧包围盒 (见 plot_colorbars) 兜住。
    """
    horizontal = CBAR_FIG["orientation"] == "horizontal"
    figsize = ((CBAR_FIG["bar_length"], CBAR_FIG["bar_thickness"]) if horizontal else
               (CBAR_FIG["bar_thickness"], CBAR_FIG["bar_length"]))
    fig = plt.figure(figsize=figsize)
    cax = fig.add_axes((0.0, 0.0, 1.0, 1.0))       # 色条铺满画布 => 各图色条等长
    sm = plt.cm.ScalarMappable(norm=Normalize(vmin=vmin, vmax=vmax), cmap=CMAP_NAME)
    cbar = fig.colorbar(sm, cax=cax, orientation=CBAR_FIG["orientation"])
    cbar.set_label(cbar_label, fontsize=fs(CBAR_LABEL_FONTSIZE))
    cbar.ax.tick_params(labelsize=fs(CBAR_TICK_FONTSIZE))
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


def panels_layout(n_panels: int):
    """panels 拼图的画布尺寸与 subplots_adjust 边距。

    各子图与单张热力图同尺寸 (4 x 4 格, 格边长 = CELL_SIZE), 之间只留 PANELS_GAP_IN,
    故整幅图与单图一样紧凑; 顶部标题、底部共享 x 标签由紧包围盒兜住。
    """
    w_data = len(CROPS) * CELL_SIZE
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

    各子图标题取同一缩放比 (而非各自缩放), 保证字号一致、看起来齐整。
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
            ax.set_title(title, fontsize=fs(PANELS_TITLE_FONTSIZE), pad=PANELS_TITLE_PAD)
    fig.subplots_adjust(**margins)
    if PANELS_TITLE_ENABLE:                     # 标题过宽时整体缩字号 (相邻标题不相碰)
        fit_panels_titles(fig, np.atleast_1d(axes))
    fig.supxlabel(XLABEL, fontsize=fs(XLABEL_FONTSIZE))         # 共享 x 轴标签 (整幅居中)
    save_fig(fig, out_base, show)


# ============================================================================
# 五、文本校验表
# ============================================================================

def fmt_cell(v, width: int = 20) -> str:
    return f"{fmt_value(v):>{width}}" if np.isfinite(v) else f"{'N/A':>{width}}"


def print_table(title: str, mat: np.ndarray, width: int = 20):
    """行 = 质量下降 q, 列 = 裁剪比例 (表头附带数据集名片段, 便于核对)。

    数值文本与图内标注同一套规则 (见 fmt_value / VALUE_COMPACT)。
    """
    xlabels = [f"{disp} ({name})" for disp, name in CROPS]
    row_head = "q \\ crop"
    print(f"--- {title} ---")
    print(f"{row_head:<20}" + "".join(f"{c:>{width}}" for c in xlabels))
    for i, q in enumerate(ROW_Q):
        row = "".join(fmt_cell(mat[i, j], width) for j in range(len(CROPS)))
        print(f"{q:<20}{row}")
    print()


# ============================================================================
# 六、主流程
# ============================================================================

def parse_denom_arg(raw: str, all_datasets: list[str]) -> dict:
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
            sys.exit(f"错误: --recall-denom 数量应为整数, 实际为 '{item}'")
    return out


def list_style():
    """打印当前生效的样式配置 (便于对照调试)。"""
    for name in ("FONT_FAMILY", "FONT_SIZE", "FONT_SCALE", "FIG_DPI", "FIG_EXTS",
                 "PDF_FONT_TYPE",
                 "SAVE_TRANSPARENT", "SAVE_PAD_INCHES", "SHOW_AFTER_SAVE", "OUT_DIRNAME",
                 "AXES_UNICODE_MINUS", "CELL_SIZE", "PAD_LEFT_IN", "PAD_BOTTOM_IN",
                 "PAD_RIGHT_IN", "PAD_TOP_IN", "CMAP_NAME",
                 "RANGE_SCOPE", "CLAMP_PCT_TO_100", "RANGE_PAD_FRAC", "INVERT_Y",
                 "CELL_GRID_COLOR", "CELL_GRID_LW", "XLABEL", "YLABEL",
                 "XLABEL_FONTSIZE", "YLABEL_FONTSIZE", "TITLE_ENABLE", "TITLE_FONTSIZE",
                 "TITLE_PAD", "TICK_FONTSIZE", "TICK_LENGTH", "TICK_WIDTH",
                 "SPINE_LINEWIDTH", "CBAR_FIG", "CBAR_LABEL_FONTSIZE", "CBAR_TICK_FONTSIZE",
                 "PANELS", "PANELS_NAME", "PANELS_TITLE_FMT", "PANELS_TITLE_ENABLE",
                 "PANELS_TITLE_FONTSIZE", "PANELS_TITLE_PAD", "PANELS_GAP_IN",
                 "VALUE_SHOW", "VALUE_COMPACT", "VALUE_FMT", "VALUE_FONTSIZE",
                 "VALUE_DARK_LUM", "VALUE_STROKE_LW", "VALUE_NA", "VALUE_NA_COLOR",
                 "VALUE_NA_FONTSIZE",
                 "COMPRESS_ROOT", "TARGET_DENOM_DIV", "METHODS", "MODES", "ROW_Q",
                 "CROPS", "DATASET_FMT", "METRICS", "GROUP_META"):
        print(f"{name}: {globals().get(name)}")


def main():
    global FIG_DPI, FIG_EXTS, RANGE_SCOPE, FONT_SCALE
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(
        description="syn_oi (pixel) 压缩实验热力图绘制 "
                    "(compass / pxdedup x 16 数据集 x fixed/rot 两部分)",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default=str(here),
                    help=f"实验结果根目录, 内含 {COMPRESS_ROOT}/<方法>/<趟>/<数据集>/ "
                         f"(默认: 脚本同级目录 {here})")
    ap.add_argument("--out", default=str(here / OUT_DIRNAME),
                    help=f"图片输出目录 (默认: 脚本同级 {OUT_DIRNAME}/)")
    ap.add_argument("--format", default="",
                    help=f"输出格式, 逗号分隔 (默认 {','.join(FIG_EXTS)}; 如 png,pdf / pdf / svg)")
    ap.add_argument("--modes", default="",
                    help="只画指定部分 (逗号分隔; 默认全部 fixed,rot)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率)")
    ap.add_argument("--pxd-no-index", action="store_true",
                    help="pxdedup 整体口径去掉指纹索引 ('整体压缩率(无索引)', 仅对照用)")
    ap.add_argument("--range-scope", default="", choices=["", "group", "panel", "off"],
                    help="colorbar 范围分组: group = 同指标族跨方法/部分统一 (默认); "
                         "panel = 每个 (方法, 指标) 面板跨部分统一; off = 每图自适应")
    ap.add_argument("--recall-denom", default="",
                    help="召回率分母(目标图像数)覆写: 单个整数 = 全部数据集, "
                         "或 <数据集>=<数量> 列表 (如 0_1-32=20700,0_1-32_fixed=20700); "
                         f"默认 = 报告'总图片数' / {TARGET_DENOM_DIV}")
    ap.add_argument("--dpi", type=int, default=None, help=f"png 分辨率 (默认 {FIG_DPI})")
    ap.add_argument("--font-size", type=float, default=None,
                    help=f"全局字体大小 (pt; 图内全部文字等比缩放到该基准, 默认 {FONT_SIZE}; "
                         f"等价于 配置区 FONT_SIZE={FONT_SIZE} 的 {1.0:.2f} 倍, 数值 / {FONT_SIZE} 即缩放系数)")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    ap.add_argument("--list-style", action="store_true", help="打印当前样式配置后退出")
    args = ap.parse_args()

    if args.list_style:
        list_style()
        return

    if args.dpi:
        FIG_DPI = args.dpi
    if args.font_size:
        FONT_SCALE = args.font_size / FONT_SIZE      # 相对基准字号等比缩放全部文字
    if args.range_scope:
        RANGE_SCOPE = args.range_scope
    if args.format:
        FIG_EXTS = [e.strip().lower().lstrip(".") for e in args.format.split(",") if e.strip()]
        if not FIG_EXTS:
            sys.exit("错误: --format 未给出有效格式 (示例: --format png,pdf)")
    apply_rc()

    results_dir = Path(args.results).expanduser()
    out_dir = Path(args.out).expanduser()
    cfg = dict(nonbase=args.nonbase, no_index=args.pxd_no_index)

    # 选择要画的部分 (默认 fixed + rot)
    want = [m.strip() for m in args.modes.split(",") if m.strip()]
    modes = [m for m in MODES if not want or m[0] in want]
    if not modes:
        sys.exit(f"错误: 没有匹配的部分 (--modes 可选: {', '.join(m[0] for m in MODES)})")
    if not results_dir.is_dir():
        sys.exit(f"错误: 结果根目录不存在: {results_dir}")

    # 全部数据集名 (两趟 x 16), 供 --recall-denom 单个整数形式使用
    all_datasets = [f"{DATASET_FMT.format(q=q, crop=crop)}{sfx}"
                    for _k, _p, sfx, _l in MODES for q in ROW_Q for _d, crop in CROPS]
    denom_ovr = parse_denom_arg(args.recall_denom, all_datasets)

    print(f"[结果根目录] {results_dir}")
    print(f"[输出目录]   {out_dir}")
    print(f"[部分] " + " | ".join(f"{l}[{k}]" for k, _p, _s, l in modes))
    scope_desc = {"group": "同指标族跨方法/部分统一",
                  "panel": "每个 (方法, 指标) 面板跨部分统一",
                  "off": "每图自适应"}[RANGE_SCOPE]
    print(f"[口径] reduction = 1 - "
          + ("非Base压缩率" if cfg["nonbase"]
             else ("整体压缩率(pxdedup 含指纹索引, --pxd-no-index 可去索引)" if not cfg["no_index"]
                   else "整体压缩率(pxdedup 无索引)"))
          + "; 相似块检测率 = 冗余块数/总块数"
          + f"; 召回率分母 = 报告总图片数/{TARGET_DENOM_DIV}"
          + f"; colorbar 范围 = {scope_desc}")
    print(f"[字号] 基准 {FONT_SIZE} pt x 缩放 {FONT_SCALE:.3g} = 有效 "
          f"{fs(FONT_SIZE):.2f} pt (CLI --font-size 可调)")
    print()

    # ---- 读入各部分数据 ----
    data = {}                 # {趟键: (矩阵集合, 分母表, 显示名)}
    for mode_key, pass_dir, suffix, label in modes:
        mats, denoms = load_mode(results_dir, pass_dir, suffix, label,
                                 denom_ovr, cfg)
        data[mode_key] = (mats, denoms, label)
        for m in METRICS:
            n_ok = int(np.sum(np.isfinite(mats[m["id"]])))
            print(f"[{label}] {m['label']:<12} 有效格子: {n_ok} / {len(ROW_Q) * len(CROPS)}")
        vals = sorted(set(v for v in denoms.values() if np.isfinite(v)))
        print(f"[{label}] 目标图像数: {vals or '未知'}")
    print()

    # ---- colorbar 范围: 按 RANGE_SCOPE 分组, 组内共用一套范围 ----
    mode_keys = [mk for mk, *_ in modes]
    buckets = {}                  # 范围键 -> [(指标, 趟键)]
    for mk in mode_keys:
        for m in METRICS:
            key = (m["group"] if RANGE_SCOPE == "group"
                   else m["id"] if RANGE_SCOPE == "panel" else (m["id"], mk))
            buckets.setdefault(key, []).append((m, mk))
    ranges = {}                   # {(指标 id, 趟键): (lo, hi)}
    cbar_specs = {}               # 范围键 -> (colorbar 标签, lo, hi); 每个分组单独出一张 colorbar 图
    for key, items in buckets.items():
        lo, hi = merge_mats_range([data[mk][0][m["id"]] for m, mk in items])
        for m, mk in items:
            ranges[(m["id"], mk)] = (lo, hi)
        # 组名 (group 口径) 用 GROUP_META 的 tag/label; panel/off 口径用指标自身的 cbar 标签
        meta = GROUP_META.get(key, {}) if isinstance(key, str) else {}
        tag = meta.get("tag", key if isinstance(key, str) else "_".join(str(k) for k in key))
        cbar_specs[tag] = (meta.get("cbar", items[0][0]["cbar"]), lo, hi)
        print(f"[colorbar 范围] {key} ({' + '.join(sorted({m['label'] for m, _ in items}))}) "
              f"∈ ({lo:.2f}, {hi:.2f}) -> colorbar_{tag}")
    print()

    # ---- 出图: 每部分 x 每指标一张热力图 (文件名 <指标>_<部分>; 不含 colorbar 与标题) ----
    for mode_key, _pass_dir, _suffix, label in modes:
        mats = data[mode_key][0]
        for m in METRICS:
            vmin, vmax = ranges[(m["id"], mode_key)]
            title = m["title"].format(mode=label,
                                      ratio=ratio_title(m["method"], cfg))
            plot_figure(mats[m["id"]], title,
                        out_dir / f"{m['fname']}_{mode_key}", vmin, vmax, args.show)

    # ---- 每个范围分组单独一张 colorbar 图 (与对应热力图共用 vmin/vmax);
    #      统一画布出图 (各色条等长、整图像素尺寸一致, 排版对齐用) ----
    plot_colorbars([(cbar_label, lo, hi, out_dir / CBAR_FIG["name"].format(tag=tag))
                    for tag, (cbar_label, lo, hi) in cbar_specs.items()], args.show)

    # ---- panels 拼图: 按 PANELS 指定次序把热力图并排成一张 (共享 y 轴刻度与两轴标签);
    #      范围口径与同一张单图一致 (取该 (指标, 趟) 所在分组的 vmin/vmax) ----
    if PANELS:
        jobs = []
        for mode_key, method_key, metric_id in PANELS:
            m = next((x for x in METRICS if x["id"] == metric_id), None)
            mlab = next((lb for k, lb in METHODS if k == method_key), None)
            if mode_key not in data:
                print(f"[警告] panels: 跳过未绘制的部分 '{mode_key}' (可用 --modes 打开)",
                      file=sys.stderr)
                continue
            if m is None or mlab is None or m["method"] != method_key:
                print(f"[警告] panels: 跳过无效子图 ({mode_key}, {method_key}, {metric_id})",
                      file=sys.stderr)
                continue
            vmin, vmax = ranges[(metric_id, mode_key)]
            jobs.append((PANELS_TITLE_FMT.format(method=mlab,
                                                 metric=m.get("panel_label", m["cbar"])),
                         data[mode_key][0][metric_id], vmin, vmax))
        if jobs:
            plot_panels(jobs, out_dir / PANELS_NAME, args.show)
        else:
            print("[警告] panels: 没有可画的子图", file=sys.stderr)

    # ---- 文本校验表 ----
    for mode_key, _pass_dir, _suffix, label in modes:
        mats, _denoms, _l = data[mode_key]
        print(f"===== {label} 部分 =====")
        for m in METRICS:
            desc = (f"reduction率 (%) = 1 - {ratio_name(m['method'], cfg)}"
                    if m["key"] == "reduction" else m["desc"])
            print_table(f"{m['label']} — {m['method']} ({label}): {desc}, 越高越好",
                        mats[m["id"]])
    print(f"图已输出到 {out_dir} (格式: {', '.join(FIG_EXTS)})")


if __name__ == "__main__":
    main()
