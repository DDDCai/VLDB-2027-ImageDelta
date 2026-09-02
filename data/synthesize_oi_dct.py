#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
synthesize_oi_dct.py

对 /home/dc/data/openimages_validation/low/ 下的图片做 16 次转化，
复用同目录 synthesize_overlay.py 的生成逻辑。

16 次 = 质量下降 q ∈ {0, 10, 20, 40} × 模式 mode ∈ {reencode-none, corner, small, large}：
  - reencode-none：只做"解码 -> 重编码"（不加图案），生成质量 = 原图 Q - q
  - corner / small / large：分别对应 3% 角标 / 10% 徽标 / 25% 图案，
    生成质量 = 原图 Q - q

输出：/home/dc/data/oi/dct/<q>_<mode>/ 下，文件名为 <q>_<mode>_<原名>.jpg。

用法：
  python3 synthesize_oi_dct.py                 # 全量 16 次转化
  python3 synthesize_oi_dct.py --limit 5       # 每个组合只处理前 5 张（试跑）
  python3 synthesize_oi_dct.py --seed 42       # 指定随机位置种子
"""

import argparse
import random
import sys
import time
from pathlib import Path

try:
    from synthesize_overlay import apply_overlay, reencode_only, INPUT_EXTS
except ImportError:
    sys.exit("找不到同目录的 synthesize_overlay.py，请先 cd 到 data/ 目录再运行")

# 默认输入 / 输出
DEFAULT_INPUT = "/home/dc/data/syn_oi/dct/exp/openimages_validation_low/"
DEFAULT_OUTPUT = "/home/dc/data/syn_oi/dct"

# 下降的质量
# DELTAS = [0, 10, 20, 40]
DELTAS = [5]

# 模式名 -> synthesize_overlay 内部模式（None 表示 reencode-none）
MODES = {
    "reencode-none": None,
    "corner": "corner3",
    "small": "small10",
    "large": "large25",
}

# 叠加参数（与 synthesize_overlay.py 默认一致）
TEXT = "SAMPLE"
COLOR = (220, 30, 30)
ALPHA = 140
FONT = None


def main():
    parser = argparse.ArgumentParser(
        description="对 openimages_validation/low 做 16 次转化（4 质量 × 4 模式）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--input", default=DEFAULT_INPUT, help="输入目录")
    parser.add_argument("--output", default=DEFAULT_OUTPUT, help="输出根目录")
    parser.add_argument("--seed", type=int, default=0, help="随机位置种子")
    parser.add_argument("--limit", type=int, default=None,
                        help="每个组合只处理前 N 张图（用于试跑）")
    args = parser.parse_args()

    input_dir = Path(args.input)
    output_dir = Path(args.output)
    if not input_dir.is_dir():
        sys.exit(f"输入目录不存在：{input_dir}")

    files = sorted(
        p for p in input_dir.iterdir()
        if p.is_file() and p.suffix.lower() in INPUT_EXTS
    )
    if args.limit:
        files = files[:args.limit]
    if not files:
        sys.exit(f"输入目录下没有图片：{input_dir}")

    total_combos = len(DELTAS) * len(MODES)
    print(f"输入：{input_dir}（{len(files)} 张图）")
    print(f"输出：{output_dir}")
    print(f"组合：{len(DELTAS)} 种质量 × {len(MODES)} 种模式 = {total_combos} 次转化")
    print("-" * 60)

    t0 = time.time()
    ok = failed = 0

    for q in DELTAS:
        for mode_name, mode in MODES.items():
            out_dir = output_dir / f"{q}_{mode_name}"
            out_dir.mkdir(parents=True, exist_ok=True)
            print(f"[{q:>2}_{mode_name:<13}] -> {out_dir}")

            for i, src in enumerate(files, 1):
                dst = out_dir / f"{q}_{mode_name}_{src.name}"
                if dst.exists():
                    continue
                try:
                    if mode is None:  # reencode-none
                        reencode_only(src, dst, q)
                    else:
                        rng = random.Random(f"{args.seed}:{src.name}:{mode}:{q}")
                        apply_overlay(src, dst, mode, TEXT, COLOR, ALPHA,
                                      FONT, q, rng)
                    ok += 1
                except Exception as e:  # noqa: BLE001
                    failed += 1
                    print(f"  [失败] {src.name} ({q}_{mode_name}): {e}",
                          file=sys.stderr)

                if i % 500 == 0 or i == len(files):
                    print(f"  {q}_{mode_name}: {i}/{len(files)} "
                          f"(累计成功 {ok}, 失败 {failed}, 用时 {time.time() - t0:.0f}s)")

    print("-" * 60)
    print(f"完成：成功 {ok}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
