#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_feature_num.py — feature_num (NUM_FEATURES) 压缩实验折线图绘制

数据来源：compress_results/f<特征数>/<数据集>/ 下的实验报告 txt
    (由 feature_num.sh 生成: 特征数 = 编译期宏 NUM_FEATURES, 每轮全量重编后压缩)

对三个指标各画一张折线图 (横轴 = 每张图特征个数):
    1) recall     = 报告"非Base图片数" / <数据集>/edit/ 下图像数
                    (edit 为派生/编辑图目录, 未达 100% 即有编辑图漏检为 base)
    2) reduction  = 100 - 压缩率 (输出节省比例, 越高越好)
                    默认基于"整体压缩率" (含 base 图); --nonbase 基于非Base压缩率
    3) throughput = 报告"总吞吐" (MB/s, 越高越好)

共 3 张 png, 输出到 plot/ 目录。

用法:
    python3 plot_feature_num.py                  # 全部默认路径
    python3 plot_feature_num.py --nonbase        # reduction 改用非Base压缩率
    python3 plot_feature_num.py --results <报告根目录> --input <数据集根目录> --out <png输出目录>
"""

import argparse
import os
import re
import sys
from pathlib import Path

import numpy as np
import matplotlib.pyplot as plt

# ==================== 实验参数配置 ====================

# 报告字段 (行首锚定, 避免误匹配; 报告为 CRLF 行尾, 不锚定行尾)
RE_NONBASE    = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_RATIO_NB   = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_RATIO_ALL  = re.compile(r"^整体压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)

RE_FDIR = re.compile(r"^f(\d+)$")     # 特征数结果目录: f8 / f12 / ...
LINE_COLOR = "#1f77b4"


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
        throughput=float(m.group(1)) if (m := RE_THROUGHPUT.search(text)) else None,
    )


def count_dataset_images(folder: Path):
    """统计数据集文件夹下的图片数量 (平铺文件), 目录不存在返回 None。"""
    if not folder.is_dir():
        return None
    return sum(1 for p in folder.iterdir() if p.is_file())


def discover_features(results_dir: Path):
    """扫描结果根目录, 返回按特征数升序的 (特征数, f目录) 列表。"""
    feats = []
    for d in sorted(results_dir.iterdir()):
        m = RE_FDIR.match(d.name)
        if d.is_dir() and m:
            feats.append((int(m.group(1)), d))
    feats.sort(key=lambda t: t[0])
    return feats


def find_report_dir(fdir: Path, ds_name: str):
    """定位 f<num> 下的报告目录: 优先 <数据集名>, 否则取唯一/第一个子目录。"""
    cand = fdir / ds_name
    if cand.is_dir():
        return cand
    subs = sorted(d for d in fdir.iterdir() if d.is_dir())
    return subs[0] if subs else None


def load_data(results_dir: Path, input_dir: Path, use_nonbase: bool):
    """读入全部特征数的报告。

    返回 (特征数列表, recall/reduction/throughput 数组, edit 图片数)。
    """
    feats = discover_features(results_dir)
    if not feats:
        print(f"[错误] 结果根目录下无 f<特征数> 目录: {results_dir}", file=sys.stderr)
        sys.exit(1)

    edit_total = count_dataset_images(input_dir / "edit")
    if not edit_total:
        print(f"[警告] edit 目录不存在或为空, 召回率置 N/A: {input_dir / 'edit'}",
              file=sys.stderr)

    n = len(feats)
    recall = np.full(n, np.nan)
    reduction = np.full(n, np.nan)
    throughput = np.full(n, np.nan)
    ds_name = input_dir.name

    for i, (num, fdir) in enumerate(feats):
        rep_dir = find_report_dir(fdir, ds_name)
        if rep_dir is None:
            print(f"[警告] f{num} 下无数据集报告目录", file=sys.stderr)
            continue
        txts = sorted(rep_dir.glob("*.txt"))
        if not txts:
            print(f"[警告] 缺少实验报告: {rep_dir}", file=sys.stderr)
            continue
        rep = parse_report(txts[-1])
        if rep is None:
            print(f"[警告] 报告解析失败: {txts[-1].name}", file=sys.stderr)
            continue

        if edit_total:
            recall[i] = 100.0 * rep["nonbase"] / edit_total
        else:
            print(f"[警告] 无法计算 f{num} 召回率 (分母缺失)", file=sys.stderr)

        ratio_pct = rep["ratio_nonbase"] if use_nonbase else rep["ratio_overall"]
        if ratio_pct is not None:
            reduction[i] = 100.0 - ratio_pct  # reduction率 = 1 - 压缩率
        else:
            print(f"[警告] 报告缺少压缩率字段: {txts[-1].name}", file=sys.stderr)

        if rep["throughput"] is not None:
            throughput[i] = rep["throughput"]
        else:
            print(f"[警告] 报告缺少吞吐字段: {txts[-1].name}", file=sys.stderr)

    return [num for num, _ in feats], recall, reduction, throughput, edit_total


# ==================== 画图 ====================

def plot_line(x, y, title, ylabel, out_png: Path, dpi: int, show: bool,
              unit: str = ""):
    """单指标一张折线图, 横轴 = 特征数, 保存 png。"""
    fig, ax = plt.subplots(figsize=(7.0, 4.8))

    mask = ~np.isnan(y)
    if mask.any():
        ax.plot(np.asarray(x)[mask], y[mask], marker="o", markersize=7,
                linewidth=2.0, color=LINE_COLOR)
        # 数值标注
        for xv, yv in zip(np.asarray(x)[mask], y[mask]):
            ax.annotate(f"{yv:.2f}{unit}", (xv, yv), textcoords="offset points",
                        xytext=(0, 9), ha="center", fontsize=10)

    ax.set_xticks(x)
    ax.set_xticklabels([str(v) for v in x], fontsize=11)
    ax.set_xlabel("Features per Image (NUM_FEATURES)", fontsize=12)
    ax.set_ylabel(ylabel, fontsize=12)
    ax.set_title(title, fontsize=12, pad=10)
    ax.grid(True, linestyle="--", alpha=0.4)

    # 纵轴上下各留 8% 余量, 避免极值贴边
    vals = y[mask]
    if vals.size:
        lo, hi = float(vals.min()), float(vals.max())
        if hi > lo:
            pad = 0.08 * (hi - lo)
            ax.set_ylim(lo - pad, hi + pad)
        else:
            ax.set_ylim(max(0.0, lo - 1.0), hi + 1.0)

    fig.savefig(out_png, dpi=dpi, bbox_inches="tight")
    print(f"[已保存] {out_png}")
    if show:
        try:
            plt.show()
        except Exception:
            pass
    plt.close(fig)


# ==================== 主流程 ====================

def print_table(nums, recall, reduction, throughput, edit_total):
    """stdout 打印数值校验表。"""
    head = f"{'特征数':<8}" + "".join(f"{n:>10}" for n in nums)
    print(f"--- 数值校验 (recall 分母 = edit 目录图片数: "
          f"{edit_total if edit_total else '未知'}) ---")
    print(head)
    for name, arr in (("recall%", recall),
                      ("reduction%", reduction),
                      ("throughput", throughput)):
        row = "".join(
            f"{v:>10.2f}" if not np.isnan(v) else f"{'N/A':>10}"
            for v in arr
        )
        print(f"{name:<8}{row}")
    print()


def main():
    ap = argparse.ArgumentParser(description="feature_num (NUM_FEATURES) 压缩实验折线图绘制")
    here = Path(__file__).resolve().parent
    ap.add_argument("--results", default=str(here / "compress_results"),
                    help="实验报告根目录 (默认: 脚本同级 compress_results/)")
    ap.add_argument("--input", default=os.path.expanduser("~/data/syn_oi/mix"),
                    help="数据集根目录, recall 分母取其下 edit/ 图片数 "
                         "(默认: ~/data/syn_oi/mix)")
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

    nums, recall, reduction, throughput, edit_total = load_data(
        results_dir, input_dir, args.nonbase)
    n_ok = int(np.sum(~np.isnan(recall)))
    print(f"[数据] 特征数: {nums}, 有效召回率: {n_ok} / {len(nums)}")

    plot_line(
        nums, recall,
        title=f"Recall vs Feature Num: non-base count / edit total ({edit_total})",
        ylabel="Recall (%)",
        out_png=out_dir / "recall.png",
        dpi=args.dpi, show=args.show, unit="%",
    )
    plot_line(
        nums, reduction,
        title=f"Reduction vs Feature Num: 1 - {ratio_label_en}, higher is better",
        ylabel="Reduction (%)",
        out_png=out_dir / "reduction.png",
        dpi=args.dpi, show=args.show, unit="%",
    )
    plot_line(
        nums, throughput,
        title="Compression Throughput vs Feature Num",
        ylabel="Throughput (MB/s)",
        out_png=out_dir / "throughput.png",
        dpi=args.dpi, show=args.show, unit="",
    )

    print_table(nums, recall, reduction, throughput, edit_total)
    print(f"reduction 口径: 1 - {ratio_key}")


if __name__ == "__main__":
    main()
