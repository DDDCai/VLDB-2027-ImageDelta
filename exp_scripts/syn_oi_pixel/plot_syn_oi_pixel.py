#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_syn_oi_pixel.py — syn_oi (pixel) 压缩实验热力图绘制

数据来源：compress_results/<mode>/<数据集>/ 下的实验报告 txt
    mode = fixed | rot
      fixed: 固定模式, 数据集名 = <q>_<crop>_fixed (无随机旋转/翻转)
      rot  : 旋转模式, 数据集名 = <q>_<crop>     (随机旋转 + 水平翻转)
    数据集名 <q>_<crop>: q ∈ {0,5,10,20} 质量下降, crop ∈ {1-32,1-16,1-8,1-4} 裁剪比例

对两种模式各画两张 4x4 热力图 (行 = 质量下降 q, 列 = 裁剪比例):
    1) 召回率 = 报告"非Base图片数" / 数据集文件夹图片数
       (数据集位于 ${INPUT_DIR}/<数据集名>, 理论 100%, 未达 100% 即有编辑图漏检为 base)
    2) reduction率 = 1 - 报告压缩率 (输出节省比例, 越高越好)
       默认基于"整体压缩率" (含 base 图); --nonbase 基于非Base压缩率

同一指标 fixed/rot 两张图共用统一 colorbar (vmin/vmax 一致), 蓝色系,
每个数值所在格子为正方形。共 4 张 png, 输出到 plot/ 目录。

用法:
    python3 plot_syn_oi_pixel.py                  # 全部默认路径
    python3 plot_syn_oi_pixel.py --nonbase        # 压缩率改用非Base压缩率
    python3 plot_syn_oi_pixel.py --results <报告根目录> --input <数据集根目录> --out <png输出目录>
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
CROPS = [                        # 横轴: 裁剪比例 (显示名, 数据集名标签)
    ("1/32", "1-32"),
    ("1/16", "1-16"),
    ("1/8",  "1-8"),
    ("1/4",  "1-4"),
]

# (模式键, 结果子目录, 数据集名后缀, 显示名); 顺序即出图顺序
MODES = [
    ("fixed", "fixed", "_fixed", "Fixed"),
    ("rot",   "rot",   "",       "Rot (random rot/flip)"),
]

# 报告字段 (行首锚定, 避免误匹配; 报告为 CRLF 行尾, 不锚定行尾)
RE_NONBASE = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)

CMAP_NAME = "Blues"              # 蓝色系


# ==================== 报告解析 ====================

def parse_report(path: Path):
    """解析单份实验报告, 失败返回 None。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    m_nb = RE_NONBASE.search(text)
    if m_nb is None:
        return None
    return dict(
        nonbase=int(m_nb.group(1)),
        ratio_nonbase=float(m.group(1)) if (m := RE_RATIO_NB.search(text)) else None,
        ratio_overall=float(m.group(1)) if (m := RE_RATIO_ALL.search(text)) else None,
    )


def count_dataset_images(folder: Path):
    """统计数据集文件夹下的图片数量 (平铺文件), 目录不存在返回 None。"""
    if not folder.is_dir():
        return None
    return sum(1 for p in folder.iterdir() if p.is_file())


def load_mode(results_dir: Path, subdir: str, suffix: str, input_dir: Path,
              use_nonbase: bool):
    """读入一个模式的全部报告, 返回 (召回率矩阵, reduction率矩阵, 各数据集图片数)。"""
    recall = np.full((len(ROW_Q), len(CROPS)), np.nan)
    reduction = np.full((len(ROW_Q), len(CROPS)), np.nan)
    totals = {}

    for i, q in enumerate(ROW_Q):
        for j, (_, crop) in enumerate(CROPS):
            ds = f"{q}_{crop}{suffix}"
            rep_dir = results_dir / subdir / ds
            txts = sorted(rep_dir.glob("*.txt"))
            if not txts:
                print(f"[警告] 缺少实验报告: {rep_dir}", file=sys.stderr)
                continue
            rep = parse_report(txts[-1])
            if rep is None:
                print(f"[警告] 报告解析失败: {txts[-1].name}", file=sys.stderr)
                continue

            total = count_dataset_images(input_dir / ds)
            totals[ds] = total
            if total:
                recall[i, j] = 100.0 * rep["nonbase"] / total
            else:
                print(f"[警告] 数据集文件夹不存在, 召回率置 N/A: {input_dir / ds}",
                      file=sys.stderr)

            ratio_pct = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
            if ratio_pct is not None:
                reduction[i, j] = 100.0 - ratio_pct  # reduction率 = 1 - 压缩率
            else:
                print(f"[警告] 报告缺少压缩率字段: {txts[-1].name}", file=sys.stderr)

    return recall, reduction, totals


# ==================== 画图 ====================

def draw_heatmap(ax, mat, title, xlabel, vmin, vmax):
    """在 ax 上画 4x4 热力图, 格子为正方形, 返回 imshow 句柄。"""
    xlabels = [c for c, _ in CROPS]
    ylabels = [str(q) for q in ROW_Q]

    im = ax.imshow(mat, cmap=CMAP_NAME, vmin=vmin, vmax=vmax, aspect="equal")
    ax.set_xticks(range(len(xlabels)))
    ax.set_xticklabels(xlabels, fontsize=11)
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
    fig, ax = plt.subplots(figsize=(7.0, 5.9))
    im = draw_heatmap(ax, mat, title, "Crop Ratio", vmin, vmax)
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
    xlabels = [c for c, _ in CROPS]
    print(f"--- {title} ---")
    row_head = "q \\ crop"
    print(f"{row_head:<10}" + "".join(f"{c:>10}" for c in xlabels))
    for i, q in enumerate(ROW_Q):
        row = "".join(
            f"{mat[i, j]:>10.2f}" if not np.isnan(mat[i, j]) else f"{'N/A':>10}"
            for j in range(len(CROPS))
        )
        print(f"{q:<10}{row}")
    print()


def main():
    ap = argparse.ArgumentParser(description="syn_oi (pixel) 压缩实验热力图绘制")
    here = Path(__file__).resolve().parent
    ap.add_argument("--results", default=str(here / "compress_results"),
                    help="实验报告根目录 (默认: 脚本同级 compress_results/)")
    ap.add_argument("--input", default=os.path.expanduser("~/data/syn_oi/pixel"),
                    help="数据集根目录 (默认: ~/data/syn_oi/pixel)")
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
    for key, subdir, suffix, label in MODES:
        recall, reduction, totals = load_mode(results_dir, subdir, suffix, input_dir,
                                              args.nonbase)
        mode_data[key] = (recall, reduction, totals, label)
        n_ok = int(np.sum(~np.isnan(recall)))
        print(f"[{label}] 有效格子: {n_ok} / 16")

    # ---- 同一指标统一 colorbar 范围 (fixed/rot 合并取 min/max) ----
    def unified(idx):
        vals = [mode_data[k][idx][~np.isnan(mode_data[k][idx])] for k, *_ in MODES]
        vals = np.concatenate(vals) if vals else np.array([])
        if vals.size == 0:
            return 0.0, 1.0
        return float(vals.min()), float(vals.max())

    vmin_r, vmax_r = unified(0)
    vmin_c, vmax_c = unified(1)
    # colorbar 上下各留 2% 余量, 避免极值贴边
    pad_r = 0.02 * (vmax_r - vmin_r) if vmax_r > vmin_r else 1.0
    pad_c = 0.02 * (vmax_c - vmin_c) if vmax_c > vmin_c else 1.0
    vmin_r, vmax_r = max(0.0, vmin_r - pad_r), min(100.0, vmax_r + pad_r)
    vmin_c, vmax_c = vmin_c - pad_c, vmax_c + pad_c

    # ---- 出图: 2 指标 x 2 模式 = 4 张 ----
    for key, _, _, label in MODES:
        recall, reduction, totals, _ = mode_data[key]

        plot_figure(
            recall,
            title=f"Recall — {label} mode: non-base count / dataset total",
            cbar_label="Recall (%)",
            out_png=out_dir / f"recall_{key}.png",
            dpi=args.dpi, show=args.show, vmin=vmin_r, vmax=vmax_r,
        )

        plot_figure(
            reduction,
            title=f"Reduction — {label} mode: 1 - {ratio_label_en}, higher is better",
            cbar_label="Reduction (%)",
            out_png=out_dir / f"reduction_{key}.png",
            dpi=args.dpi, show=args.show, vmin=vmin_c, vmax=vmax_c,
        )

    # ---- 文本校验表 ----
    for key, _, _, label in MODES:
        recall, reduction, totals, _ = mode_data[key]
        print(f"===== {label} (数据集图片数: "
              f"{sorted(set(v for v in totals.values() if v)) or '未知'}) =====")
        print_table(recall, f"召回率% (非Base图片数/数据集总数)")
        print_table(reduction, f"Reduction% (1-{ratio_key}, 越高越好)")


if __name__ == "__main__":
    main()
