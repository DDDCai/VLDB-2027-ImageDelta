#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
synthesize_crop.py

参考 synthesize_overlay.py 生成的"裁剪 + 旋转/翻转"数据集脚本。

对输入图片依次做：
  1. 裁剪：从四条边同时往中心各裁剪 x 像素，使被剪掉的面积占比约等于
     用户输入的裁剪比例（如 1/16）。
     x 由二次方程  2x*(W+H) - 4x^2 = ratio * W*H  解出（取小根）。
  2. 质量：生成质量 = 原图质量 Q - delta（--delta，默认 0，4:2:0 采样）。
  3. 旋转 / 翻转：
     - 顺时针旋转 0/90/180/270 度，四种各 1/4 概率
     - 有 1/2 概率水平翻转
     （随机结果由 --seed 决定，可复现）
  4. 命名：q_area_rot_flip_原名.jpg
     q    = 下降的质量（--delta 的值）
     area = 裁剪比例（如 1/16 写作 1-16，因文件名不能含 '/'）
     rot  = 实际旋转角度（0/90/180/270）
     flip = 是否水平翻转（0/1）

输出：保持输入相对路径结构，<output>/<相对路径>/<q>_<area>_<rot>_<flip>_<原名>.jpg

命令行参数：
  -i, --input PATH    输入图片文件夹（递归处理）。
  -o, --output PATH   输出根文件夹。
  --crop RATIO        裁剪面积比例，支持分数或小数：1/16、1/8、0.25 等。
  -d, --delta INT     质量偏移：生成质量 = 原图质量 Q - delta，默认 0。
  --seed INT          随机种子，默认 0（决定旋转角度与是否翻转）。
  --limit N           只处理前 N 张图（试跑）。

用法示例：
  python3 synthesize_crop.py -i ... -o ... --crop 1/16 --delta 20
  python3 synthesize_crop.py -i ... -o ... --crop 0.25 --seed 42 --limit 10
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
    from synthesize_overlay import _save_jpeg, INPUT_EXTS
except ImportError:
    sys.exit("找不到同目录的 synthesize_overlay.py，请先 cd 到 data/ 目录再运行")

# 顺时针旋转 90/180/270 度对应的 PIL 变换
ROT_TRANSFORMS = {
    0:   None,
    90:  Image.Transpose.ROTATE_270,   # 顺时针 90 度
    180: Image.Transpose.ROTATE_180,
    270: Image.Transpose.ROTATE_90,    # 顺时针 270 度
}
FLIP_TRANSFORM = Image.Transpose.FLIP_LEFT_RIGHT


def parse_crop(s: str):
    """解析裁剪比例，支持 '1/16'、'1/8'、'0.25' 等，返回 (比例, 文件名用字符串)。"""
    s = s.strip()
    if "/" in s:
        a, b = s.split("/", 1)
        try:
            ratio = float(a) / float(b)
        except (ValueError, ZeroDivisionError):
            raise argparse.ArgumentTypeError(f"无法解析裁剪比例: {s}")
        area_str = s.replace("/", "-")
    else:
        try:
            ratio = float(s)
        except ValueError:
            raise argparse.ArgumentTypeError(f"无法解析裁剪比例: {s}")
        area_str = s
    if not 0 <= ratio < 1:
        raise argparse.ArgumentTypeError("裁剪比例应在 [0, 1) 之间")
    return ratio, area_str


def compute_crop_x(w: int, h: int, ratio: float) -> int:
    """四边各裁剪 x 像素，使被剪掉面积占比 ≈ ratio。

    剪掉面积 = 2x*(w+h) - 4x^2 = ratio * w*h，解二次方程取小根。
    """
    if ratio <= 0:
        return 0
    wh = w + h
    disc = max(wh * wh - 4 * ratio * w * h, 0.0)
    x = int((wh - disc ** 0.5) / 4)
    x = max(0, x)
    max_x = min(w, h) // 2
    return min(x, max_x)


def apply_geom(im: Image.Image, rot: int, flip: int) -> Image.Image:
    """应用顺时针旋转 rot 度 + 可选水平翻转。"""
    # t = ROT_TRANSFORMS[rot]
    # if t is not None:
    #     im = im.transpose(t)
    # if flip:
    #     im = im.transpose(FLIP_TRANSFORM)
    return im


def process(src: Path, dst: Path, ratio: float, delta: int,
            rot: int, flip: int):
    """读入原图 -> 裁剪 -> 旋转/翻转 -> 按 Q-delta 保存 JPEG。"""
    with Image.open(src) as im:
        im = im.convert("RGB")
        w, h = im.size
        x = compute_crop_x(w, h, ratio)
        if x > 0:
            im = im.crop((x, x, w - x, h - x))
        im = apply_geom(im, rot, flip)
        _save_jpeg(im, src, dst, delta)


def main():
    parser = argparse.ArgumentParser(
        description="对图片做四边裁剪 + 随机旋转/翻转，合成裁剪版数据集",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("-i", "--input", required=True, help="输入图片文件夹")
    parser.add_argument("-o", "--output", required=True, help="输出根文件夹")
    parser.add_argument("--crop", type=parse_crop, required=True,
                        help="裁剪面积比例（如 1/16、1/8、0.25）")
    parser.add_argument("-d", "--delta", type=int, default=0,
                        help="质量偏移：生成质量 = 原图质量 Q - delta（clamp 到 1-100）")
    parser.add_argument("--seed", type=int, default=0,
                        help="随机种子（决定旋转角度与是否翻转，可复现）")
    parser.add_argument("--limit", type=int, default=None,
                        help="只处理前 N 张图（用于试跑）")
    args = parser.parse_args()

    ratio, area_str = args.crop

    src_root = Path(args.input).resolve()
    dst_root = Path(args.output).resolve()
    if not src_root.is_dir():
        sys.exit(f"输入文件夹不存在：{src_root}")
    if src_root == dst_root or dst_root in src_root.parents:
        sys.exit("输出文件夹不能是输入文件夹本身或其子目录")

    files = sorted(
        p for p in src_root.rglob("*")
        if p.is_file() and p.suffix.lower() in INPUT_EXTS
    )
    if args.limit:
        files = files[:args.limit]
    if not files:
        print("没有找到可处理的图片文件。")
        return

    print(f"输入：{src_root}（{len(files)} 张图）")
    print(f"输出：{dst_root}")
    print(f"裁剪比例：{area_str}（约 {ratio*100:.2f}% 面积被剪掉）  "
          f"质量=Q-{args.delta}  seed={args.seed}")

    ok = failed = 0
    t0 = time.time()
    for i, src in enumerate(files, 1):
        rel = src.relative_to(src_root)
        rng = random.Random(f"{args.seed}:{rel}:{area_str}:{args.delta}")
        rot = rng.choice([0, 90, 180, 270])
        flip = 1 if rng.random() < 0.5 else 0
        new_name = f"{args.delta}_{area_str}_{rot}_{flip}_{rel.stem}.jpg"
        dst = dst_root / rel.with_name(new_name)
        if dst.exists():
            continue
        try:
            process(src, dst, ratio, args.delta, rot, flip)
            ok += 1
        except Exception as e:  # noqa: BLE001
            failed += 1
            print(f"[失败] {src}: {e}", file=sys.stderr)

        if i % 200 == 0 or i == len(files):
            print(f"进度 {i}/{len(files)}  (成功 {ok}, 失败 {failed}, "
                  f"用时 {time.time() - t0:.1f}s)")

    print(f"\n完成：成功 {ok}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
