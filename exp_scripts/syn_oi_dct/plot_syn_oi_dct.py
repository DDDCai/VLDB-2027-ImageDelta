#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_syn_oi_dct.py — syn_oi (dct/pixel 双压缩模式) 实验热力图绘制

数据来源 (结果根目录, 与 syn_oi_dct.sh 的 EXP_DIR 布局一致):
    compress_results/<mode>/<数据集>/*.txt   压缩实验报告 (CRLF 行尾)
    restore_results/<mode>/<数据集>.txt      bench 恢复时延统计 (mean, ms)
    iqa_results/<mode>/<数据集>.txt          iqa 评估输出 (均值, dB)
    mode = dct | pixel
    数据集名 <q>_<edit>: q ∈ {0,5,10,20} 质量下降,
                         edit ∈ {reencode-none, corner, small, large} 编辑类型

每模式各画 4 张 4x4 热力图 (行 = 质量下降 q, 列 = 编辑类型):
    dct:   1) reduction率  = 1 - 压缩率 (输出节省比例, 越高越好)
           2) 召回率       = 报告"非Base图片数" / 数据集文件夹图片数
                             (数据集位于 <input>/<数据集名>, 理论 100%)
           3) 压缩吞吐     = 报告"总吞吐" (MB/s, 越高越好)
           4) 恢复平均时延 = bench_restore mean (ms, 越低越好)
    pixel: 1) reduction    = 1 - 压缩率
           2) 压缩吞吐
           3) 恢复平均质量 = iqa "均值 (全部 N 文件)" (dB, 越高越好)
           4) 恢复平均时延

reduction 默认基于"整体压缩率" (含 base 图); --nonbase 基于非Base压缩率。
两模式共有的指标 (reduction/吞吐/时延) 共用统一 colorbar (vmin/vmax 一致),
蓝色系, 每个数值所在格子为正方形。共 8 张 png, 输出到 plot/ 目录。

用法:
    python3 plot_syn_oi_dct.py                  # 全部默认路径
    python3 plot_syn_oi_dct.py --nonbase        # reduction 改用非Base压缩率
    python3 plot_syn_oi_dct.py --results <结果根目录> --input <数据集根目录> --out <png输出目录>
"""

import argparse
import os
import re
import sys
from pathlib import Path

import numpy as np
import matplotlib
import matplotlib.pyplot as plt
from matplotlib import patheffects as pe
from matplotlib.colors import Normalize

# ==================== 实验参数配置 ====================

ROW_Q = [0, 5, 10, 20]           # 纵轴: 质量下降 delta
EDITS = [                        # 横轴: 编辑类型 (显示名, 数据集名标签)
    ("reencode-none", "reencode-none"),
    ("corner",        "corner"),
    ("small",         "small"),
    ("large",         "large"),
]

# (模式键, 显示名); 结果根目录下按模式分一级子目录
MODES = [
    ("dct",   "DCT"),
    ("pixel", "Pixel"),
]

# 每模式绘制的指标 (顺序即出图顺序)
MODE_METRICS = {
    "dct":   ["reduction", "recall", "throughput", "latency"],
    "pixel": ["reduction", "throughput", "quality", "latency"],
}

# 两模式共有、共用统一 colorbar 的指标
SHARED_METRICS = ["reduction", "throughput", "latency"]

# 指标元信息: 色条标签 / 出图标题模板 (可占位 {label}/{ratio_label_en}/{iqa})
METRIC_META = {
    "reduction":  dict(cbar="Reduction (%)",     title="Reduction — {label} mode: 1 - {ratio_label_en} ratio, higher is better"),
    "recall":     dict(cbar="Recall (%)",        title="Recall — {label} mode: non-base count / dataset total"),
    "throughput": dict(cbar="Throughput (MB/s)", title="Compression Throughput — {label} mode, higher is better"),
    "latency":    dict(cbar="Mean Latency (ms)", title="Restore Latency — {label} mode: bench mean, lower is better"),
    "quality":    dict(cbar="IQA Mean (dB)",     title="Restore Quality — {label} mode: {iqa} mean, higher is better"),
}

# 表格标题 (stdout 校验表用)
TABLE_TITLES = {
    "reduction":  "Reduction% (1-压缩率, 越高越好)",
    "recall":     "召回率% (非Base图片数/数据集总数)",
    "throughput": "压缩吞吐 (MB/s, 越高越好)",
    "latency":    "恢复平均时延 (ms, 越低越好)",
    "quality":    "恢复平均质量 (dB, 越高越好)",
}

# 报告字段 (行首锚定, 避免误匹配; 报告为 CRLF 行尾, 不锚定行尾)
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)
RE_LATENCY = re.compile(r"^mean=([\d.]+)", re.M)
RE_IQA_MEAN = re.compile(r"^\s*均值\s*\(全部[^)]*\):\s*([\d.]+)", re.M)
RE_IQA_METHOD = re.compile(r"^\s*方法:\s*(\S+)", re.M)

CMAP_NAME = "Blues"              # 蓝色系


# ==================== 报告解析 ====================

def parse_compress_report(path: Path):
    """解析单份压缩实验报告, 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_nb = RE_NONBASE.search(text)
    if m_nb is None:
        return None
    return dict(
        nonbase=int(m_nb.group(1)),
        ratio_nonbase=float(m.group(1)) if (m := RE_RATIO_NB.search(text)) else None,
        ratio_overall=float(m.group(1)) if (m := RE_RATIO_ALL.search(text)) else None,
        throughput=float(m.group(1)) if (m := RE_THROUGHPUT.search(text)) else None,
    )


def parse_restore_report(path: Path):
    """解析 bench 恢复时延统计, 返回 mean(ms), 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m = RE_LATENCY.search(text)
    return float(m.group(1)) if m else None


def parse_iqa_report(path: Path):
    """解析 iqa 评估输出, 返回 (方法名, 均值), 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m = RE_IQA_MEAN.search(text)
    if m is None:
        return None
    method = RE_IQA_METHOD.search(text)
    return (method.group(1) if method else None), float(m.group(1))


def count_dataset_images(folder: Path):
    """统计数据集文件夹下的图片数量 (平铺文件), 目录不存在返回 None。"""
    if not folder.is_dir():
        return None
    return sum(1 for p in folder.iterdir() if p.is_file())


def load_mode(results_dir: Path, mode: str, input_dir: Path, use_nonbase: bool):
    """读入一个模式的全部报告, 返回 (指标矩阵 dict, 各数据集图片数, iqa 方法名)。"""
    mats = {k: np.full((len(ROW_Q), len(EDITS)), np.nan)
            for k in ("reduction", "recall", "throughput", "latency", "quality")}
    totals = {}
    iqa_method = None

    for i, q in enumerate(ROW_Q):
        for j, (_, edit) in enumerate(EDITS):
            ds = f"{q}_{edit}"

            # ---- 压缩报告: reduction / throughput / 召回率分子 ----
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
                        mats["reduction"][i, j] = 100.0 - ratio_pct  # reduction率 = 1 - 压缩率
                    else:
                        print(f"[警告] 报告缺少压缩率字段: {txts[-1].name}", file=sys.stderr)

                    if rep["throughput"] is not None:
                        mats["throughput"][i, j] = rep["throughput"]
                    else:
                        print(f"[警告] 报告缺少吞吐字段: {txts[-1].name}", file=sys.stderr)

                    total = count_dataset_images(input_dir / ds)
                    totals[ds] = total
                    if total:
                        mats["recall"][i, j] = 100.0 * rep["nonbase"] / total
                    else:
                        print(f"[警告] 数据集文件夹不存在, 召回率置 N/A: {input_dir / ds}",
                              file=sys.stderr)

            # ---- 恢复时延报告 ----
            lat_path = results_dir / "restore_results" / mode / f"{ds}.txt"
            if lat_path.is_file():
                mean_ms = parse_restore_report(lat_path)
                if mean_ms is not None:
                    mats["latency"][i, j] = mean_ms
                else:
                    print(f"[警告] 恢复报告缺少 mean 字段: {lat_path}", file=sys.stderr)
            else:
                print(f"[警告] 缺少恢复时延报告: {lat_path}", file=sys.stderr)

            # ---- iqa 报告 ----
            iqa_path = results_dir / "iqa_results" / mode / f"{ds}.txt"
            if iqa_path.is_file():
                parsed = parse_iqa_report(iqa_path)
                if parsed is not None:
                    method, mean = parsed
                    mats["quality"][i, j] = mean
                    iqa_method = iqa_method or method
                else:
                    print(f"[警告] iqa 报告缺少均值字段: {iqa_path}", file=sys.stderr)
            else:
                print(f"[警告] 缺少 iqa 报告: {iqa_path}", file=sys.stderr)

    return mats, totals, iqa_method


# ==================== 画图 ====================

def draw_heatmap(ax, mat, title, xlabel, vmin, vmax):
    """在 ax 上画 4x4 热力图, 格子为正方形, 返回 imshow 句柄。"""
    xlabels = [e for e, _ in EDITS]
    ylabels = [str(q) for q in ROW_Q]

    im = ax.imshow(mat, cmap=CMAP_NAME, vmin=vmin, vmax=vmax, aspect="equal")
    ax.set_xticks(range(len(xlabels)))
    ax.set_xticklabels(xlabels, fontsize=10)
    ax.set_yticks(range(len(ylabels)))
    ax.set_yticklabels(ylabels, fontsize=11)
    ax.set_xlabel(xlabel, fontsize=12)
    ax.set_ylabel("Quality Degradation", fontsize=12)
    ax.set_title(title, fontsize=12, pad=10)
    ax.invert_yaxis()  # 纵轴自下而上递增: q=0 在底部, q=20 在顶部

    # 白色网格线分隔格子
    ax.set_xticks(np.arange(-0.5, len(xlabels), 1), minor=True)
    ax.set_yticks(np.arange(-0.5, len(ylabels), 1), minor=True)
    ax.grid(which="minor", color="white", linewidth=1.6)
    ax.tick_params(which="minor", length=0)

    # 数值标注 (按背景亮度选择黑/白字)
    norm = Normalize(vmin=vmin, vmax=vmax)
    cmap = plt.get_cmap(CMAP_NAME)
    for i in range(mat.shape[0]):
        for j in range(mat.shape[1]):
            v = mat[i, j]
            if np.isnan(v):
                ax.text(j, i, "N/A", ha="center", va="center",
                        color="0.35", fontsize=10)
                continue
            r, g, b, _ = cmap(norm(v))
            lum = 0.299 * r + 0.587 * g + 0.114 * b
            if lum < 0.6:  # 深色背景用白字 + 深描边
                t = ax.text(j, i, f"{v:.2f}", ha="center", va="center", fontsize=11,
                            color="white", fontweight="bold")
                t.set_path_effects([pe.withStroke(linewidth=2.2, foreground="black")])
            else:          # 浅色背景用黑字
                ax.text(j, i, f"{v:.2f}", ha="center", va="center", fontsize=11,
                        color="black")
    return im


def plot_figure(mat, title, cbar_label, out_png: Path, dpi: int, show: bool,
                vmin: float, vmax: float):
    """单指标单模式一张图, 保存 png。"""
    fig, ax = plt.subplots(figsize=(7.4, 5.9))
    im = draw_heatmap(ax, mat, title, "Edit Type", vmin, vmax)
    cbar = fig.colorbar(im, ax=ax, fraction=0.046, pad=0.04)
    cbar.set_label(cbar_label, fontsize=10)
    cbar.ax.tick_params(labelsize=9)
    fig.savefig(out_png, dpi=dpi, bbox_inches="tight")
    print(f"[已保存] {out_png}")
    if show:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


# ==================== 主流程 ====================

def print_table(mat, title):
    """stdout 打印数值校验表。"""
    xlabels = [e for e, _ in EDITS]
    print(f"--- {title} ---")
    width = max(10, max(len(c) for c in xlabels) + 2)
    row_head = "q \\ edit"
    print(f"{row_head:<10}" + "".join(f"{c:>{width}}" for c in xlabels))
    for i, q in enumerate(ROW_Q):
        row = "".join(
            f"{mat[i, j]:>{width}.2f}" if not np.isnan(mat[i, j]) else f"{'N/A':>{width}}"
            for j in range(len(EDITS))
        )
        print(f"{q:<10}{row}")
    print()


def unified_range(mode_data, metric, modes):
    """对指定指标在给定模式集合上合并取 colorbar 范围 (含 2% 余量)。"""
    vals = [mode_data[m]["mats"][metric][~np.isnan(mode_data[m]["mats"][metric])]
            for m in modes if m in mode_data]
    vals = np.concatenate(vals) if vals else np.array([])
    if vals.size == 0:
        return 0.0, 1.0
    vmin, vmax = float(vals.min()), float(vals.max())
    pad = 0.02 * (vmax - vmin) if vmax > vmin else 1.0  # 上下各留 2% 余量, 避免极值贴边
    vmin, vmax = vmin - pad, vmax + pad
    if metric == "recall":  # 召回率限制在 [0, 100]
        vmin, vmax = max(0.0, vmin), min(100.0, vmax)
    return vmin, vmax


def main():
    ap = argparse.ArgumentParser(description="syn_oi (dct/pixel 双压缩模式) 实验热力图绘制")
    here = Path(__file__).resolve().parent
    ap.add_argument("--results", default=str(here),
                    help="实验结果根目录, 内含 compress_results/ restore_results/ "
                         "iqa_results/ (默认: 脚本同级目录)")
    ap.add_argument("--input", default=os.path.expanduser("~/data/syn_oi/dct"),
                    help="数据集根目录 (默认: ~/data/syn_oi/dct)")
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
    ratio_label_en = "non-base" if args.nonbase else "overall (incl. base)"

    # ---- 读入两种模式 ----
    mode_data = {}
    for mode, label in MODES:
        mats, totals, iqa_method = load_mode(results_dir, mode, input_dir, args.nonbase)
        mode_data[mode] = dict(mats=mats, totals=totals, label=label, iqa_method=iqa_method)
        n_ok = int(np.sum(~np.isnan(mats["reduction"])))
        print(f"[{label}] reduction 有效格子: {n_ok} / {len(ROW_Q) * len(EDITS)}")

    # ---- colorbar 范围: 共有指标跨模式统一, 独有指标单模式 ----
    ranges = {m: unified_range(mode_data, m, [k for k, _ in MODES])
              for m in SHARED_METRICS}
    ranges["recall"] = unified_range(mode_data, "recall", ["dct"])
    ranges["quality"] = unified_range(mode_data, "quality", ["pixel"])

    # ---- 出图: dct 4 张 + pixel 4 张 = 8 张 ----
    for mode, label in MODES:
        data = mode_data[mode]
        for metric in MODE_METRICS[mode]:
            vmin, vmax = ranges[metric]
            meta = METRIC_META[metric]
            cbar_label = meta["cbar"]
            if metric == "quality" and data["iqa_method"]:
                cbar_label = f"{data['iqa_method'].upper()} {cbar_label}"
            plot_figure(
                data["mats"][metric],
                title=meta["title"].format(
                    label=label, ratio_label_en=ratio_label_en,
                    iqa=data["iqa_method"] or "iqa"),
                cbar_label=cbar_label,
                out_png=out_dir / f"{metric}_{mode}.png",
                dpi=args.dpi, show=args.show, vmin=vmin, vmax=vmax,
            )

    # ---- 文本校验表 ----
    for mode, label in MODES:
        data = mode_data[mode]
        n_img = sorted(set(v for v in data["totals"].values() if v))
        print(f"===== {label} (数据集图片数: {n_img or '未知'}) =====")
        for metric in MODE_METRICS[mode]:
            title = TABLE_TITLES[metric]
            if metric == "reduction":
                title = f"Reduction% (1-{ratio_key}, 越高越好)"
            print_table(data["mats"][metric], title)


if __name__ == "__main__":
    main()
