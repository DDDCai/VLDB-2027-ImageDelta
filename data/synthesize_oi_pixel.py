#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
synthesize_oi_pixel.py

参考 synthesize_oi_dct.py，对 /home/dc/data/openimages_validation/high/ 下的图片
做 16 次转化，复用同目录 synthesize_crop.py 的裁剪 + 旋转/翻转逻辑。

共执行两遍生成，每遍 = 质量下降 q × 裁剪比例 area 的所有组合（见 DELTAS / AREAS）：
  - 裁剪：四边各裁 x 像素，使被剪掉面积占比 ≈ area
  - 质量：生成质量 = 原图 Q - q（4:2:0 采样）
  - 第 1 遍（正常）：顺时针 0/90/180/270 度等概率旋转 + 1/2 概率水平翻转（由 --seed 决定）
  - 第 2 遍（固定）：不旋转不翻转，文件名保持原名，输出目录名加后缀 "_fixed"

输出：<output>/<q>_<area>[_fixed]/ 下，
文件名 <q>_<area>_<rot>_<flip>_<原名>.jpg（area 中的 '/' 写作 '-'，如 1-32；固定遍恒为 rot=0, flip=0）。

用法：
  python3 synthesize_oi_pixel.py                 # 全量 16 次转化
  python3 synthesize_oi_pixel.py --limit 5       # 每个组合只处理前 5 张（试跑）
  python3 synthesize_oi_pixel.py --seed 42       # 指定随机位置种子
"""

import argparse
import random
import sys
import time
from pathlib import Path

try:
    from synthesize_crop import process, INPUT_EXTS
except ImportError:
    sys.exit("找不到同目录的 synthesize_crop.py，请先 cd 到 data/ 目录再运行")

# 默认输入 / 输出
DEFAULT_INPUT = "/home/dc/data/syn_oi/pixel/openimages_validation_high/"
DEFAULT_OUTPUT = "/home/dc/data/syn_oi/pixel"

# 下降的质量
DELTAS = [0, 5, 10, 20]
# DELTAS = [5]

# 裁剪比例（面积占比）：(显示名, 数值)
AREAS = [
    ("1/32", 1 / 32),
    ("1/16", 1 / 16),
    ("1/8", 1 / 8),
    ("1/4", 1 / 4),
]


def main():
    parser = argparse.ArgumentParser(
        description="对 openimages_validation/high 做 16 次转化（4 质量 × 4 裁剪比例）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--input", default=DEFAULT_INPUT, help="输入目录")
    parser.add_argument("--output", default=DEFAULT_OUTPUT, help="输出根目录")
    parser.add_argument("--seed", type=int, default=0, help="随机种子（旋转角度与是否翻转）")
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

    # 两遍生成: 第 1 遍正常 (旋转/翻转由 seed 决定), 第 2 遍固定不旋转不翻转,
    # 输出目录名追加后缀 "_fixed" 以示区分
    passes = [
        (False, ""),         # 正常生成
        (True, "_fixed"),    # 无旋转/翻转
    ]

    print(f"输入：{input_dir}（{len(files)} 张图）")
    print(f"输出：{output_dir}")
    print(f"共 2 遍 × {len(DELTAS)} 种质量 × {len(AREAS)} 种裁剪比例 = "
          f"{2 * len(DELTAS) * len(AREAS)} 个输出目录")
    print("-" * 60)

    t0 = time.time()
    ok = failed = 0

    for fixed, dir_suffix in passes:
        desc = "无旋转/翻转 (输出目录名加 _fixed)" if fixed else "正常 (含旋转/翻转)"
        print("=" * 60)
        print(f"开始生成: {desc}")
        print("=" * 60)

        for q in DELTAS:
            for area_str, ratio in AREAS:
                area_tag = area_str.replace("/", "-")
                out_dir = output_dir / f"{q}_{area_tag}{dir_suffix}"
                out_dir.mkdir(parents=True, exist_ok=True)
                print(f"[{q:>2}_{area_tag:<4}] -> {out_dir}")

                for i, src in enumerate(files, 1):
                    if fixed:
                        # 固定遍: 不旋转不翻转 (rot=0, flip=0), 文件名格式与正常遍一致
                        rot = flip = 0
                    else:
                        rng = random.Random(f"{args.seed}:{src.name}:{area_str}:{q}")
                        rot = rng.choice([0, 90, 180, 270])
                        flip = 1 if rng.random() < 0.5 else 0
                    dst = out_dir / f"{q}_{area_tag}_{rot}_{flip}_{src.name}"
                    if dst.exists():
                        continue
                    try:
                        process(src, dst, ratio, q, rot, flip)
                        ok += 1
                    except Exception as e:  # noqa: BLE001
                        failed += 1
                        print(f"  [失败] {src.name} ({q}_{area_str}{dir_suffix}): {e}",
                              file=sys.stderr)

                    if i % 500 == 0 or i == len(files):
                        print(f"  {q}_{area_tag}{dir_suffix}: {i}/{len(files)} "
                              f"(累计成功 {ok}, 失败 {failed}, 用时 {time.time() - t0:.0f}s)")

    print("-" * 60)
    print(f"完成：成功 {ok}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
