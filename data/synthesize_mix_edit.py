#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
synthesize_mix_edit.py

遍历 ~/data/syn_oi/mix/ 下的图片，对每张图随机生成 6 张编辑图，
输出到 ~/data/syn_oi/mix/edit/。

每张编辑图独立掷骰（由 --seed + 文件名 + 编辑序号决定，可复现）：
  1. 图案：1/2 概率修改图案；一旦修改，1/3 概率选面积
     corner（3% 角标）/ small（10% 徽标）/ large（25% 大图案）
  2. 裁剪：1/2 概率裁剪；一旦裁剪，1/4 概率选裁剪面积
     1/32、1/16、1/8、1/4（四边各裁 x 像素，被剪掉面积占比 ≈ 该比例）
  3. 几何变换（旋转与翻转合并为一次"变换"）：1/2 概率触发变换；
     一旦触发，必定顺时针旋转（1/3 概率选角度 90/180/270），
     且其中 1/2 概率同时水平翻转
  4. 质量：一定改变，1/3 概率选 delta ∈ 5 / 10 / 20
     （生成质量 = 原图 Q - delta，不含仅重编码 reencode）

处理顺序：叠加图案 -> 裁剪 -> 旋转 -> 水平翻转 -> 按 Q-delta 保存（4:2:0）。

命名：<原名>_<overlay>_<crop>_<rot>_<flip>_<q>.jpg
  原名    = 原图文件名（不含扩展名）
  overlay = none/corner/small/large
  crop    = none/1-32/1-16/1-8/1-4（'/' 写作 '-'）
  rot     = 0/90/180/270（0 表示未触发变换，即未旋转）
  flip    = 0/1
  q       = 实际使用的质量偏移 delta（5/10/20）

注意：输出目录默认是输入目录的子目录（mix/edit/），输入仅按非递归方式
读取 mix/ 顶层的图片文件，因此不会把生成的编辑图再次当作输入。

用法：
  python3 synthesize_mix_edit.py                # 默认输入输出
  python3 synthesize_mix_edit.py --limit 5      # 只处理前 5 张（试跑）
  python3 synthesize_mix_edit.py --seed 42      # 指定随机种子
"""

import argparse
import random
import sys
import time
from pathlib import Path

try:
    from PIL import Image
except ImportError:
    sys.exit("缺少 Pillow 库，请先安装：pip install Pillow")

try:
    from synthesize_overlay import render_overlay, _save_jpeg, INPUT_EXTS
except ImportError:
    sys.exit("找不到同目录的 synthesize_overlay.py，请先 cd 到 data/ 目录再运行")

try:
    from synthesize_crop import compute_crop_x, apply_geom
except ImportError:
    sys.exit("找不到同目录的 synthesize_crop.py，请先 cd 到 data/ 目录再运行")

# 默认输入 / 输出
DEFAULT_INPUT = "~/data/syn_oi/mix"
DEFAULT_OUTPUT = "~/data/syn_oi/mix/edit"

# 每张原图生成的编辑图数量
NUM_EDITS = 6

# 图案面积选项（显示名 -> synthesize_overlay 内部模式）
OVERLAY_CHOICES = ["corner", "small", "large"]
OVERLAY_MODES = {
    "corner": "corner3",
    "small": "small10",
    "large": "large25",
}

# 裁剪面积选项：(文件名用标签, 面积占比)
CROP_CHOICES = [
    ("1-32", 1 / 32),
    ("1-16", 1 / 16),
    ("1-8", 1 / 8),
    ("1-4", 1 / 4),
]

# 质量下降选项（delta：生成质量 = 原图 Q - delta；各 1/3 概率）
QUALITY_DELTAS = [5, 10, 20]

# 叠加参数（与 synthesize_overlay.py / synthesize_oi_dct.py 默认一致）
TEXT = "SAMPLE"
COLOR = (220, 30, 30)
ALPHA = 140
FONT = None


def decide_params(rng: random.Random):
    """按生成规则掷骰，决定一次编辑的全部参数。"""
    # 1. 图案：1/2 概率修改；一旦修改，1/3 概率选 corner/small/large
    overlay = rng.choice(OVERLAY_CHOICES) if rng.random() < 0.5 else None
    # 2. 裁剪：1/2 概率裁剪；一旦裁剪，1/4 概率选面积
    crop_tag, crop_ratio = rng.choice(CROP_CHOICES) if rng.random() < 0.5 else (None, 0.0)
    # 3. 几何变换（旋转/翻转合并）：1/2 概率触发；
    #    一旦触发必定旋转（1/3 概率选 90/180/270），且 1/2 概率再水平翻转
    if rng.random() < 0.5:
        rot = rng.choice([90, 180, 270])
        flip = 1 if rng.random() < 0.5 else 0
    else:
        rot, flip = 0, 0
    # 4. 质量：一定改变，各 1/3 概率选 5/10/20
    delta = rng.choice(QUALITY_DELTAS)
    return overlay, crop_tag, crop_ratio, rot, flip, delta


def process_edit(src: Path, dst: Path, overlay, crop_ratio: float,
                 rot: int, flip: int, delta: int, rng: random.Random):
    """读入原图 -> 叠加图案 -> 裁剪 -> 旋转/翻转 -> 按 Q-delta 保存 JPEG。"""
    with Image.open(src) as im:
        im = im.convert("RGB")
        if overlay is not None:
            ov = render_overlay(im.width, im.height, OVERLAY_MODES[overlay],
                                TEXT, COLOR, ALPHA, FONT, rng)
            im = Image.alpha_composite(im.convert("RGBA"), ov).convert("RGB")
        if crop_ratio > 0:
            w, h = im.size
            x = compute_crop_x(w, h, crop_ratio)
            if x > 0:
                im = im.crop((x, x, w - x, h - x))
        im = apply_geom(im, rot, flip)
        _save_jpeg(im, src, dst, delta)


def main():
    parser = argparse.ArgumentParser(
        description="对 mix 图片集每张图随机生成 6 张编辑图（图案/裁剪/旋转/翻转/质量）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--input", default=DEFAULT_INPUT, help="输入图片目录（非递归）")
    parser.add_argument("--output", default=DEFAULT_OUTPUT, help="输出目录")
    parser.add_argument("-n", "--edits", type=int, default=NUM_EDITS,
                        help="每张原图生成的编辑图数量")
    parser.add_argument("--seed", type=int, default=0,
                        help="随机种子（决定各编辑的参数，可复现）")
    parser.add_argument("--limit", type=int, default=None,
                        help="只处理前 N 张原图（用于试跑）")
    args = parser.parse_args()

    input_dir = Path(args.input).expanduser().resolve()
    output_dir = Path(args.output).expanduser().resolve()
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

    output_dir.mkdir(parents=True, exist_ok=True)

    print(f"输入：{input_dir}（{len(files)} 张图）")
    print(f"输出：{output_dir}")
    print(f"每张图生成 {args.edits} 张编辑图  seed={args.seed}")
    print("-" * 60)

    t0 = time.time()
    ok = failed = 0
    for i, src in enumerate(files, 1):
        for k in range(args.edits):
            rng = random.Random(f"{args.seed}:{src.name}:edit{k}")
            overlay, crop_tag, crop_ratio, rot, flip, delta = decide_params(rng)
            overlay_tag = overlay if overlay else "none"
            crop_s = crop_tag if crop_tag else "none"
            dst = output_dir / f"{src.stem}_{overlay_tag}_{crop_s}_{rot}_{flip}_{delta}.jpg"
            if dst.exists():
                continue
            try:
                process_edit(src, dst, overlay, crop_ratio, rot, flip, delta, rng)
                ok += 1
            except Exception as e:  # noqa: BLE001
                failed += 1
                print(f"  [失败] {src.name} (edit{k}): {e}", file=sys.stderr)

        if i % 200 == 0 or i == len(files):
            print(f"进度 {i}/{len(files)}  (成功 {ok}, 失败 {failed}, "
                  f"用时 {time.time() - t0:.1f}s)")

    print("-" * 60)
    print(f"完成：成功 {ok}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
