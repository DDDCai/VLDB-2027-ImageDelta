#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""汇总 tie_break 实验各数据集的 summary.txt -> 横向 txt / csv。

用法:
    python3 summarize_tie_break.py --root <EXP_DIR> --datasets ds1 ds2 ...

读取 <root>/<ds>/compass/tie_break_results/summary.txt (key=value), 输出:
    <root>/summary_all_datasets.csv
    <root>/summary_all_datasets.txt
"""
from __future__ import annotations

import argparse
import csv
from pathlib import Path

COLUMNS = [
    "dataset",
    "total_files",
    "decoded_images",
    "failed_images",
    "images_with_windows",
    "images_small",
    "total_windows",
    "kept_windows",
    "start_tie_windows",
    "dir_tie_windows",
    "discarded_windows",
    "kept_pct",
    "start_tie_pct",
    "dir_tie_pct",
    "discard_pct",
    "windows_per_image_mean",
    "windows_per_image_median",
    "image_discard_rate_pct_mean",
    "image_discard_rate_pct_median",
    "image_discard_rate_pct_p10",
    "image_discard_rate_pct_p90",
    "threads",
    "wall_s",
]


def parse_summary(path: Path) -> dict:
    out: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = line.strip()
        if not s or s.startswith("#") or "=" not in s:
            continue
        k, v = s.split("=", 1)
        out[k.strip()] = v.strip()
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description="汇总 tie_break 各数据集 summary")
    ap.add_argument("--root", required=True, help="实验结果根目录 (EXP_DIR)")
    ap.add_argument("--datasets", nargs="+", required=True, help="数据集名列表")
    args = ap.parse_args()

    root = Path(args.root).expanduser()
    rows: list[dict] = []
    for ds in args.datasets:
        sp = root / ds / "compass" / "tie_break_results" / "summary.txt"
        if not sp.is_file():
            print(f"[警告] 缺 summary, 跳过: {sp}")
            continue
        d = parse_summary(sp)
        d["dataset"] = ds
        rows.append(d)

    if not rows:
        print("[警告] 没有可汇总的数据集结果")
        return

    csv_path = root / "summary_all_datasets.csv"
    with csv_path.open("w", encoding="utf-8", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(COLUMNS)
        for d in rows:
            wr.writerow([d.get(c, "") for c in COLUMNS])

    # 文本表格 (主要指标)
    lines: list[str] = []
    lines.append("tie_break 各数据集汇总")
    lines.append("=" * 100)
    hdr = (f"{'dataset':<18} {'windows':>14} {'kept%':>9} {'start_tie%':>11} "
           f"{'dir_tie%':>10} {'discard%':>10} {'img_discard_mean%':>18}")
    lines.append(hdr)
    lines.append("-" * 100)
    for d in rows:
        def _f(k, spec=".3f"):
            try:
                return format(float(d.get(k, "nan")), spec)
            except (TypeError, ValueError):
                return "N/A"
        lines.append(
            f"{d['dataset']:<18} {d.get('total_windows', 'N/A'):>14} "
            f"{_f('kept_pct'):>9} {_f('start_tie_pct'):>11} "
            f"{_f('dir_tie_pct'):>10} {_f('discard_pct'):>10} "
            f"{_f('image_discard_rate_pct_mean'):>18}"
        )
    lines.append("")
    lines.append(f"完整字段: {csv_path}")
    txt = "\n".join(lines) + "\n"
    txt_path = root / "summary_all_datasets.txt"
    txt_path.write_text(txt, encoding="utf-8")
    print(txt, end="")


if __name__ == "__main__":
    main()
