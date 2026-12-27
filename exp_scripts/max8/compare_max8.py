#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""对比 Compass 原版 (COMPASS_HASH_MODE=0) 与 max-8 (COMPASS_HASH_MODE=1)
在相同数据集/参数下的压缩统计。

默认基线根目录: exp_scripts/abs_delta
默认 max8 根目录: exp_scripts/max8 (本脚本所在目录)
两侧目录结构完全一致: <root>/<dataset>/compass/{compress_results/q10,abs_delta_results/q10}

用法:
    python3 compare_max8.py [-d tiny-imagepulsev2,mix] [--qdiv 10]
"""
from __future__ import annotations

import argparse
import csv
import re
from pathlib import Path

FIELDS = [
    "dataset", "mode", "hash_mode", "total_s", "s5_hash_s",
    "avg_bucket_entries", "avg_candidates",
    "base_images", "nonbase_images", "lossless_images", "lossy_images",
    "abandon_images", "overall_reduction_pct", "nonbase_reduction_pct",
    "all_mean_abs", "all_max_abs", "all_zero_ratio",
]


def _latest_compress_txt(root: Path, ds: str, qdiv: int) -> Path | None:
    d = root / ds / "compass" / "compress_results" / f"q{qdiv}"
    if not d.is_dir():
        return None
    files = sorted(d.glob("*.txt"))
    return files[-1] if files else None


def _summary_path(root: Path, ds: str, qdiv: int) -> Path | None:
    p = root / ds / "compass" / "abs_delta_results" / f"q{qdiv}" / "summary.txt"
    return p if p.is_file() else None


def _f(pattern: str, text: str, default: float = float("nan")) -> float:
    m = re.search(pattern, text, re.MULTILINE)
    return float(m.group(1)) if m else default


def _i(pattern: str, text: str, default: int = 0) -> int:
    m = re.search(pattern, text, re.MULTILINE)
    return int(m.group(1)) if m else default


def parse_one(root: Path, ds: str, qdiv: int, mode: str) -> dict | None:
    ct = _latest_compress_txt(root, ds, qdiv)
    if ct is None:
        return None
    t = ct.read_text(encoding="utf-8", errors="replace")
    row = {
        "dataset": ds,
        "mode": mode,
        "hash_mode": _i(r"COMPASS_HASH_MODE:\s*(\d+)", t),
        "total_s": _f(r"总耗时:\s*([0-9.]+)\s*秒", t),
        "s5_hash_s": _f(r"S5 拼装hash\s+([0-9.]+)", t),
        "avg_bucket_entries": _f(r"平均扫桶条目:\s*([0-9.]+)", t),
        "avg_candidates": _f(r"平均候选数:\s*([0-9.]+)", t),
        "base_images": _i(r"Base图片数:\s*(\d+)", t),
        "nonbase_images": _i(r"非Base图片数:\s*(\d+)", t),
        "lossless_images": _i(r"无损压缩图片数:\s*(\d+)", t),
        "lossy_images": _i(r"有损压缩图片数:\s*(\d+)", t),
        "abandon_images": _i(r"放弃压缩图片数:\s*(\d+)", t),
        "overall_reduction_pct": _f(r"整体压缩率:\s*([0-9.]+)%", t),
        "nonbase_reduction_pct": _f(r"非Base压缩率:\s*([0-9.]+)%", t),
    }
    sp = _summary_path(root, ds, qdiv)
    if sp:
        s = sp.read_text(encoding="utf-8", errors="replace")
        row["all_mean_abs"] = _f(r"^all_mean=([0-9.]+)", s)
        row["all_max_abs"] = _f(r"^all_max=([0-9.]+)", s)
        row["all_zero_ratio"] = _f(r"^all_zero_ratio=([0-9.]+)", s)
    else:
        row["all_mean_abs"] = float("nan")
        row["all_max_abs"] = float("nan")
        row["all_zero_ratio"] = float("nan")
    return row


def main() -> None:
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(description="对比 Compass 原版 vs max-8")
    ap.add_argument("--baseline-root", default=str(here.parent / "abs_delta"))
    ap.add_argument("--max8-root", default=str(here))
    ap.add_argument("-d", "--datasets", default="tiny-imagepulsev2",
                    help="逗号分隔数据集名 (默认 tiny-imagepulsev2)")
    ap.add_argument("--qdiv", type=int, default=10)
    ap.add_argument("--out-dir", default=str(here))
    args = ap.parse_args()

    base_root = Path(args.baseline_root).expanduser()
    max_root = Path(args.max8_root).expanduser()
    datasets = [d.strip() for d in args.datasets.split(",") if d.strip()]

    rows: list[dict] = []
    for ds in datasets:
        for mode, root in (("compass", base_root), ("max8", max_root)):
            r = parse_one(root, ds, args.qdiv, mode)
            if r is not None:
                rows.append(r)

    if not rows:
        print("[警告] 没有找到可对比的结果")
        return

    out_csv = Path(args.out_dir) / "compare_max8.csv"
    with out_csv.open("w", encoding="utf-8", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow(r)

    print(f"{'dataset':<18} {'mode':<8} {'hash':>4} {'total_s':>8} {'S5_s':>7} "
          f"{'bucket':>7} {'cand':>7} {'base':>5} {'nonbase':>7} "
          f"{'overall%':>9} {'nonbase%':>9} {'MAE':>8} {'max':>4}")
    print("-" * 124)
    for r in rows:
        print(f"{r['dataset']:<18} {r['mode']:<8} {r['hash_mode']:>4} "
              f"{r['total_s']:>8.2f} {r['s5_hash_s']:>7.2f} "
              f"{r['avg_bucket_entries']:>7.1f} {r['avg_candidates']:>7.1f} "
              f"{r['base_images']:>5} {r['nonbase_images']:>7} "
              f"{r['overall_reduction_pct']:>9.2f} {r['nonbase_reduction_pct']:>9.2f} "
              f"{r['all_mean_abs']:>8.4f} {r['all_max_abs']:>4.0f}")
    print(f"\nCSV: {out_csv}")


if __name__ == "__main__":
    main()
