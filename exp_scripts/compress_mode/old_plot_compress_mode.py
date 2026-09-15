#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_compress_mode.py — compress_mode (dct/pixel/auto 三压缩模式) 实验绘图

数据来源 (结果根目录, 与 compress_mode.sh 的 EXP_DIR 布局一致):
    compress_results/<mode>/<数据集>/*.txt   压缩实验报告 (CRLF 行尾)
    restore_results/<mode>/<数据集>.txt      bench 恢复时延箱线图统计 summary
    iqa_results/<mode>/<数据集>.txt          iqa 评估输出
    mode = dct | pixel | auto
    数据集默认 mix (自恰完整数据集: 顶层原图 + edit/ 派生图)

出图 (输出到 plot/):
    1) bar_metrics.png   柱状图 1x3 子图: 召回率 | reduction率 | 压缩吞吐 (三模式对比)
         召回率      = 报告"非Base图片数" / 数据集编辑图总数
                       (编辑图位于 <input>/<数据集>/edit/, 理论 100%, 未达即有编辑图漏检为 base)
         reduction率 = 1 - 报告压缩率 (默认基于"整体压缩率"; --nonbase 基于非Base压缩率)
         压缩吞吐    = 报告"总吞吐" (MB/s)
    2) box_quality.png   箱线图: 恢复质量 (iqa 非失真统计 5 数概括 + 平均值标记,
                         下须叠加 1%/10% 分位刻度, 失真值明细若有则以散点叠加)
    3) box_latency.png   箱线图: 恢复时延 (bench summary: min/q1/median/q3/max + mean,
                         上须叠加 90%/99% 分位刻度), y 轴截断 (broken axis):
                         主轴覆盖全部箱体, 上方矮轴显示须线延伸至 max 的极值段,
                         并标注 max 数值

说明: iqa 与 bench 结果仅有汇总统计 (无逐样本明细), 箱线图用 matplotlib bxp
按 5 数概括绘制 (须线 = min/max), 须外极值即数据集真实 min/max。

用法:
    python3 plot_compress_mode.py                  # 全部默认路径
    python3 plot_compress_mode.py --nonbase        # reduction 改用非Base压缩率
    python3 plot_compress_mode.py --results <结果根目录> --input <数据集根目录> \
        --dataset <数据集名> --out <png输出目录>
"""

import argparse
import re
import sys
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt

# ==================== 实验参数配置 ====================

# (模式键, 显示名); 结果根目录下按模式分一级子目录
MODES = [
    ("dct",   "DCT"),
    ("pixel", "Pixel"),
    ("auto",  "Auto"),
]

# 三档蓝色 (Blues 系, 与 syn_oi 热力图配色一致)
COLORS = ["#9ecae1", "#4292c6", "#08519c"]

# 箱线图分位刻度色 (质量 1%/10%, 时延 90%/99%)
PCT_COLOR = "#d62728"

# 柱状图指标: (矩阵键, 色条/y轴标签, 子图标题, 数值格式)
BAR_METRICS = [
    ("recall",     "Recall (%)",      "Recall",                      "{:.2f}"),
    ("reduction",  "Reduction (%)",   "Reduction (1 - ratio)",       "{:.2f}"),
    ("throughput", "Throughput (MB/s)", "Compression Throughput",    "{:.2f}"),
]

# 报告字段 (行首锚定, 避免误匹配; 报告为 CRLF 行尾, 不锚定行尾)
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_TOTAL_IMG = re.compile(r"^总图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)

# bench summary 字段
RE_BENCH = re.compile(r"^(count|fail|mean|min|p1|p10|q1|median|q3|p90|p99|max|iqr)"
                      r"=([\d.eE+-]+)", re.M)

# iqa 报告字段
RE_IQA_MEAN = re.compile(r"^\s*均值\s*\(全部[^)]*\):\s*([\d.]+)", re.M)
RE_IQA_METHOD = re.compile(r"^\s*方法:\s*(\S+)", re.M)
RE_IQA_STAT = re.compile(r"(最大值|最小值|10%分位|1%分位|25%分位|中位值|75%分位"
                         r"|90%分位|99%分位|平均值)\s*:\s*([\d.]+)")
RE_IQA_DISTORT = re.compile(r"失真值明细[^\n:]*:\s*\n((?:\s+[-+0-9.eE]+\s*\n)+)")
STAT_KEY = {"最大值": "max", "最小值": "min", "1%分位": "p1", "10%分位": "p10",
            "25%分位": "q1", "中位值": "median", "75%分位": "q3",
            "90%分位": "p90", "99%分位": "p99", "平均值": "mean"}


# ==================== 报告解析 ====================

def parse_compress_report(path: Path):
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
        throughput=float(m.group(1)) if (m := RE_THROUGHPUT.search(text)) else None,
    )


def parse_restore_summary(path: Path):
    """解析 bench 时延 summary, 返回统计 dict, 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    stats = {k: float(v) for k, v in RE_BENCH.findall(text)}
    return stats or None


def parse_iqa_report(path: Path):
    """解析 iqa 评估输出, 返回 (方法名, 全部均值, 非失真 5 数统计, 失真值明细)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_mean = RE_IQA_MEAN.search(text)
    if m_mean is None:
        return None
    method = RE_IQA_METHOD.search(text)
    mean_all = float(m_mean.group(1))

    # 非失真统计块 (箱线图数据段)
    stats = {}
    m_blk = re.search(r"非失真统计:\s*\n(.*?)(?=\n\s*\n|\Z)", text, re.S)
    if m_blk:
        for name, val in RE_IQA_STAT.findall(m_blk.group(1)):
            stats[STAT_KEY[name]] = float(val)

    # 失真值明细 (失真样本全部分值, 升序; "失真值明细: 无" 时不匹配)
    m_d = RE_IQA_DISTORT.search(text)
    distort = [float(v) for v in re.findall(r"[-+]?\d*\.?\d+(?:[eE][-+]?\d+)?", m_d.group(1))] \
        if m_d else []
    return (method.group(1) if method else None), mean_all, stats, distort


def count_images(folder: Path):
    """递归统计目录下图片数量 (jpg/jpeg), 目录不存在返回 None。"""
    if not folder.is_dir():
        return None
    return sum(1 for p in folder.rglob("*")
               if p.is_file() and p.suffix.lower() in (".jpg", ".jpeg"))


def load_mode(results_dir: Path, mode: str, input_dir: Path, ds: str, use_nonbase: bool):
    """读入一个模式的全部报告, 返回指标 dict。"""
    out = dict(recall=np.nan, reduction=np.nan, throughput=np.nan,
               bar=None, quality=None, latency=None)

    # ---- 压缩报告: 召回率 / reduction / 吞吐 ----
    rep_dir = results_dir / "compress_results" / mode / ds
    txts = sorted(rep_dir.glob("*.txt"))
    if not txts:
        print(f"[警告] 缺少压缩实验报告: {rep_dir}", file=sys.stderr)
    else:
        rep = parse_compress_report(txts[-1])
        if rep is None:
            print(f"[警告] 压缩报告解析失败: {txts[-1].name}", file=sys.stderr)
        else:
            ratio_pct = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
            if ratio_pct is not None:
                out["reduction"] = 100.0 - ratio_pct  # reduction率 = 1 - 压缩率
            else:
                print(f"[警告] 报告缺少压缩率字段: {txts[-1].name}", file=sys.stderr)
            if rep["throughput"] is not None:
                out["throughput"] = rep["throughput"]
            else:
                print(f"[警告] 报告缺少吞吐字段: {txts[-1].name}", file=sys.stderr)

            # 召回率分母: 数据集编辑图总数 (<input>/<ds>/edit 递归图片数)
            n_edit = count_images(input_dir / ds / "edit")
            if n_edit:
                out["recall"] = 100.0 * rep["nonbase"] / n_edit
            else:
                print(f"[警告] 编辑图目录不存在, 召回率置 N/A: {input_dir / ds / 'edit'}",
                      file=sys.stderr)
            out["bar"] = rep  # 保留原始报告字段供校验表输出

    # ---- 恢复时延 summary: 箱线图 5 数 ----
    lat_path = results_dir / "restore_results" / mode / f"{ds}.txt"
    if lat_path.is_file():
        out["latency"] = parse_restore_summary(lat_path)
        if out["latency"] is None:
            print(f"[警告] 恢复 summary 解析失败: {lat_path}", file=sys.stderr)
    else:
        print(f"[警告] 缺少恢复时延 summary: {lat_path}", file=sys.stderr)

    # ---- iqa 报告: 恢复质量箱线图 5 数 ----
    iqa_path = results_dir / "iqa_results" / mode / f"{ds}.txt"
    if iqa_path.is_file():
        out["quality"] = parse_iqa_report(iqa_path)
        if out["quality"] is None:
            print(f"[警告] iqa 报告解析失败: {iqa_path}", file=sys.stderr)
    else:
        print(f"[警告] 缺少 iqa 报告: {iqa_path}", file=sys.stderr)

    return out


# ==================== 画图 ====================

def plot_bars(data, labels, out_png: Path, dpi: int, show: bool, ratio_label_en: str):
    """柱状图 1x3 子图: 召回率 / reduction / 压缩吞吐, 三模式对比。"""
    fig, axes = plt.subplots(1, 3, figsize=(12.8, 4.3))
    x = np.arange(len(labels))
    for ax, (key, ylab, title, fmt) in zip(axes, BAR_METRICS):
        vals = [data[m][key] if not np.isnan(data[m][key]) else np.nan
                for m, _ in MODES]
        bars = ax.bar(x, vals, width=0.55, color=COLORS,
                      edgecolor="black", linewidth=0.6)
        if key == "reduction":
            title = f"Reduction (1 - {ratio_label_en})"
        ax.set_xticks(x)
        ax.set_xticklabels(labels, fontsize=11)
        ax.set_ylabel(ylab, fontsize=11)
        ax.set_title(title, fontsize=12, pad=8)
        ax.set_ylim(0, np.nanmax(vals) * 1.15 if np.isfinite(np.nanmax(vals)) else 1.0)
        ax.grid(axis="y", linestyle="--", alpha=0.4)
        ax.set_axisbelow(True)
        for xi, v in zip(x, vals):  # 数值标注
            if np.isnan(v):
                ax.text(xi, 0.02, "N/A", ha="center", va="bottom",
                        fontsize=10, color="0.35", transform=ax.get_xaxis_transform())
            else:
                ax.text(xi, v, fmt.format(v), ha="center", va="bottom", fontsize=10)
    fig.tight_layout()
    fig.savefig(out_png, dpi=dpi, bbox_inches="tight")
    print(f"[已保存] {out_png}")
    if show:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


def _bxp_stats(entries):
    """把 (显示名, 统计 dict, 失真明细) 列表转成 ax.bxp 所需格式。"""
    stats = []
    for label, s, fliers in entries:
        stats.append(dict(
            label=label,
            med=s["median"], q1=s["q1"], q3=s["q3"],
            whislo=s["min"], whishi=s["max"],
            mean=s.get("mean"), fliers=fliers,
        ))
    return stats


def _pct_tick(axes, x, v, color, above, label):
    """在箱体 x 位置为分位值 v 画短横线刻度并标注分位名 (如 P99)。

    axes: 候选坐标轴列表 (断轴图传入下/上两轴), 只在 v 落于其 y 范围内的
    轴上绘制 (避免 hlines 漏出断口)。v 缺失时跳过。
    """
    if v is None or not np.isfinite(v):
        return
    for ax in axes:
        lo, hi = ax.get_ylim()
        if lo <= v <= hi:
            ax.hlines(v, x - 0.21, x + 0.21, color=color, linewidth=1.6, zorder=4)
            ax.text(x + 0.06, v, label, fontsize=8, color=color,
                    ha="left", va="bottom" if above else "top", zorder=5)
            return


def _add_pct_marks(axes, entries, pct_keys):
    """为各箱体叠加 pct_keys 两个分位的刻度并标注分位名 (缺字段时告警跳过)。

    低分位 (k_lo, 如 P1/P90) 标注放刻度线下方, 高分位 (k_hi, 如 P10/P99)
    放上方, 两个标注相互远离避免重叠。
    """
    k_lo, k_hi = pct_keys
    for i, (label, s, _) in enumerate(entries):
        _pct_tick(axes, i + 1, s.get(k_lo), PCT_COLOR, above=False,
                  label=k_lo.upper())
        _pct_tick(axes, i + 1, s.get(k_hi), PCT_COLOR, above=True,
                  label=k_hi.upper())
    missing = [lbl for lbl, s, _ in entries if k_lo not in s or k_hi not in s]
    if missing:
        print(f"[警告] {'/'.join(missing)} 报告缺少 {'/'.join(pct_keys)} 统计, "
              f"对应分位刻度未标注", file=sys.stderr)


def plot_box(entries, ylabel, title, out_png: Path, dpi: int, show: bool,
             pct_keys=("p1", "p10")):
    """三模式并排箱线图 (bxp 按 5 数概括绘制, 平均值用菱形标记,
    下须叠加 pct_keys 分位刻度)。"""
    fig, ax = plt.subplots(figsize=(6.6, 4.8))
    bp = ax.bxp(_bxp_stats(entries), showmeans=True, patch_artist=True, widths=0.5,
                meanprops=dict(marker="D", markerfacecolor="white",
                               markeredgecolor="black", markersize=6),
                medianprops=dict(color="black", linewidth=1.5),
                flierprops=dict(marker="o", markersize=3, markerfacecolor="0.4",
                                markeredgecolor="0.4", alpha=0.5))
    for patch, color in zip(bp["boxes"], COLORS):
        patch.set_facecolor(color)
        patch.set_alpha(0.85)
        patch.set_edgecolor("black")
    if pct_keys:
        _add_pct_marks([ax], entries, pct_keys)
    ax.set_ylabel(ylabel, fontsize=11)
    ax.set_title(title, fontsize=12, pad=8)
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.set_axisbelow(True)
    fig.tight_layout()
    fig.savefig(out_png, dpi=dpi, bbox_inches="tight")
    print(f"[已保存] {out_png}")
    if show:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


def plot_box_broken(entries, ylabel, title, out_png: Path, dpi: int, show: bool,
                    pct_keys=("p90", "p99")):
    """三模式并排箱线图, y 轴截断 (broken axis) 处理极值须线。

    下轴 (主轴, 高) 覆盖全部箱体与下须; 上轴 (矮) 只显示上须延伸至 max 的
    极值段, 断口两侧加斜线标记。上须叠加 pct_keys 分位刻度 (高分位可能
    落在断轴上段, 刻度画在下/上两轴按各自 ylim 裁剪)。
    """
    q3_max = max(s["q3"] for _, s, _ in entries)
    vmax = max(s["max"] for _, s, _ in entries)
    p99_max = max(s.get("p99", s["q3"]) for _, s, _ in entries)
    top_hi = vmax * 1.06          # 上轴上限
    # 断点: 下轴上限, 需覆盖全部箱体与 P99 刻度 (避免 P99 跑到断轴上段):
    # P99 上方留 18% 余量, 箱体上方至少留 25% 余量
    brk = max(p99_max * 1.18, q3_max * 1.25)
    if brk >= top_hi:             # 尾部极重 (P99 贴近 max) 时退回原口径
        brk = q3_max * 1.7

    fig, (ax_top, ax_bot) = plt.subplots(
        2, 1, sharex=True, figsize=(6.6, 5.4),
        gridspec_kw=dict(height_ratios=[1, 4], hspace=0.08))

    stats = _bxp_stats(entries)
    common = dict(showmeans=True, patch_artist=True, widths=0.5,
                  meanprops=dict(marker="D", markerfacecolor="white",
                                 markeredgecolor="black", markersize=6),
                  medianprops=dict(color="black", linewidth=1.5),
                  flierprops=dict(marker="o", markersize=3, markerfacecolor="0.4",
                                  markeredgecolor="0.4", alpha=0.5))
    bp_top = ax_top.bxp(stats, **common)
    bp_bot = ax_bot.bxp(stats, **common)
    for bp, ax in ((bp_top, ax_top), (bp_bot, ax_bot)):
        for patch, color in zip(bp["boxes"], COLORS):
            patch.set_facecolor(color)
            patch.set_alpha(0.85)
            patch.set_edgecolor("black")
        ax.grid(axis="y", linestyle="--", alpha=0.4)
        ax.set_axisbelow(True)
    # 上轴的 mean marker 数据点位于断点之下 (主轴范围), 紧贴上轴 clip 下边界时
    # 会被部分渲染成三角伪影, 隐藏之 (mean 仅在下轴显示)
    for m in bp_top["means"]:
        m.set_visible(False)

    ax_bot.set_ylim(0, brk)
    ax_top.set_ylim(brk, top_hi)

    # P90/P99 分位刻度: 断点已保证在 P99 之上, 传两轴防御性兜底
    if pct_keys:
        _add_pct_marks([ax_bot, ax_top], entries, pct_keys)

    # 断口处理: 隐藏对接 spine, 两侧画斜线断轴标记
    ax_top.spines["bottom"].set_visible(False)
    ax_bot.spines["top"].set_visible(False)
    # sharex 下上轴的 x 刻度线仍会绘制 (labels 已隐), 需一并关闭,
    # 否则须线穿过断口处会残留朝下的刻度短线
    ax_top.tick_params(top=False, bottom=False, labeltop=False, labelbottom=False)
    d = 0.5
    kw = dict(marker=[(-1, -d), (1, d)], markersize=11, linestyle="none",
              color="k", mec="k", mew=1, clip_on=False)
    ax_bot.plot([0, 1], [1, 1], transform=ax_bot.transAxes, **kw)
    ax_top.plot([0, 1], [0, 0], transform=ax_top.transAxes, **kw)

    ax_top.set_title(title, fontsize=12, pad=8)
    # 断轴图手动布局 (tight_layout 对该组合Axes 报不兼容警告),
    # 左边距留出 fig.text 放置的 y 轴标签
    fig.subplots_adjust(left=0.14, right=0.97, top=0.91, bottom=0.10, hspace=0.08)
    fig.text(0.015, 0.55, ylabel, rotation=90, va="center", ha="center", fontsize=11)
    fig.savefig(out_png, dpi=dpi, bbox_inches="tight")
    print(f"[已保存] {out_png}")
    if show:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


# ==================== 主流程 ====================

def fmt_cell(v, width, spec=".2f"):
    """定宽数值单元格, NaN 显示 N/A。"""
    return f"{v:>{width}{spec}}" if np.isfinite(v) else f"{'N/A':>{width}}"


def print_bar_table(data):
    """stdout 打印柱状图指标校验表。"""
    print("--- 柱状图指标 ---")
    print(f"{'mode':<8}{'recall%':>10}{'reduction%':>12}{'throughput(MB/s)':>18}"
          f"{'非Base图片数':>14}{'总图片数':>12}")
    for mode, label in MODES:
        d = data[mode]
        bar = d["bar"] or {}
        print(f"{label:<8}"
              f"{fmt_cell(d['recall'], 10)}"
              f"{fmt_cell(d['reduction'], 12)}"
              f"{fmt_cell(d['throughput'], 18)}"
              f"{str(bar.get('nonbase', '-')):>14}"
              f"{str(bar.get('total', '-')):>12}")
    print()


# 校验表列 (老报告缺 p1/p10/p90/p99 字段时显示 N/A)
BOX_COLS = ["min", "p1", "p10", "q1", "median", "q3", "p90", "p99", "max", "mean"]


def print_box_table(data, key, unit):
    """stdout 打印箱线图分位统计校验表。"""
    print(f"--- {key} 箱线图统计 ({unit}) ---")
    print(f"{'mode':<8}" + "".join(f"{c:>10}" for c in BOX_COLS) + f"{'n_distort':>10}")
    for mode, label in MODES:
        d = data[mode][key]
        if d is None:
            print(f"{label:<8}{'N/A':>10}")
            continue
        if key == "quality":
            _, _, s, distort = d
        else:
            s, distort = d, []
        print(f"{label:<8}"
              + "".join(fmt_cell(s.get(c, float('nan')), 10, '.3f') for c in BOX_COLS)
              + f"{len(distort):>10}")
    print()


def main():
    ap = argparse.ArgumentParser(description="compress_mode (dct/pixel/auto) 实验绘图")
    here = Path(__file__).resolve().parent
    ap.add_argument("--results", default=str(here),
                    help="实验结果根目录, 内含 compress_results/ restore_results/ "
                         "iqa_results/ (默认: 脚本同级目录)")
    ap.add_argument("--input", default=str(Path.home() / "data" / "syn_oi"),
                    help="数据集根目录 (默认: ~/data/syn_oi), 召回率分母统计其下 "
                         "<数据集>/edit/ 的图片数")
    ap.add_argument("--dataset", default="mix",
                    help="数据集名, 即各结果目录下的子目录名 (默认: mix)")
    ap.add_argument("--out", default=str(here / "plot"),
                    help="png 输出目录 (默认: 脚本同级 plot/)")
    ap.add_argument("--nonbase", action="store_true",
                    help="reduction 基于非Base压缩率 (默认基于整体压缩率, 含 base 图)")
    ap.add_argument("--dpi", type=int, default=200, help="png 分辨率 (默认 200)")
    ap.add_argument("--show", action="store_true", help="保存后弹窗显示")
    args = ap.parse_args()

    results_dir = Path(args.results)
    input_dir = Path(args.input)
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    ratio_key = "非Base压缩率" if args.nonbase else "整体压缩率"
    ratio_label_en = "non-base ratio" if args.nonbase else "overall ratio"
    labels = [label for _, label in MODES]

    # ---- 读入三种模式 ----
    data = {}
    for mode, label in MODES:
        data[mode] = load_mode(results_dir, mode, input_dir, args.dataset, args.nonbase)
        ok = sum(1 for k in ("recall", "reduction", "throughput")
                 if not np.isnan(data[mode][k]))
        n_full = ok + (data[mode]["quality"] is not None) + (data[mode]["latency"] is not None)
        print(f"[{label}] 有效数据项: {n_full} / 5")

    # ---- 1) 柱状图: 召回率 / reduction / 压缩吞吐 ----
    plot_bars(data, labels, out_dir / "bar_metrics.png", args.dpi, args.show,
              ratio_label_en)

    # ---- 2) 箱线图: 恢复质量 (iqa 5 数 + 失真散点) ----
    entries_q, iqa_method = [], None
    for mode, label in MODES:
        q = data[mode]["quality"]
        if q is None:
            print(f"[警告] {label} 缺少 iqa 数据, 恢复质量箱线图跳过该模式", file=sys.stderr)
            continue
        method, _, stats, distort = q
        iqa_method = iqa_method or method
        if not {"min", "q1", "median", "q3", "max"} <= stats.keys():
            print(f"[警告] {label} iqa 报告缺少非失真统计, 跳过该模式", file=sys.stderr)
            continue
        entries_q.append((label, stats, distort))
    if entries_q:
        unit = "dB" if (iqa_method or "").lower() in ("psnr",) else ""
        plot_box(entries_q,
                 ylabel=f"{(iqa_method or 'IQA').upper()} ({unit})".replace(" ()", ""),
                 title="Restore Quality — dct / pixel / auto",
                 out_png=out_dir / "box_quality.png", dpi=args.dpi, show=args.show)

    # ---- 3) 箱线图: 恢复时延 (bench summary 5 数) ----
    entries_l = []
    for mode, label in MODES:
        s = data[mode]["latency"]
        if s is None:
            print(f"[警告] {label} 缺少恢复时延 summary, 箱线图跳过该模式", file=sys.stderr)
            continue
        entries_l.append((label, s, []))
    if entries_l:
        plot_box_broken(entries_l,
                        ylabel="Latency (ms)",
                        title="Restore Latency (bench) — dct / pixel / auto",
                        out_png=out_dir / "box_latency.png",
                        dpi=args.dpi, show=args.show)

    # ---- 文本校验表 ----
    print_bar_table(data)
    print_box_table(data, "quality", iqa_method or "iqa")
    print_box_table(data, "latency", "ms")


if __name__ == "__main__":
    main()
