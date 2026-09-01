#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
png2jpg.py

批量把输入文件夹（含子目录）下所有 PNG 图片转换为 JPG 文件，输出到指定文件夹。

用法示例：
    python png2jpg.py --input data/images --output data/jpgs --quality 90
    python png2jpg.py -i data/images -o data/jpgs -q 85 --no-recursive
    python png2jpg.py -i data/images -o data/jpgs --skip-existing
    python png2jpg.py -i data/images -o data/jpgs --max-dim 1024 --keep-transparency white

说明：
    - 默认递归处理所有子目录，输出保持相同的相对目录结构。
    - 默认不覆盖已存在的同名 .jpg 文件，除非指定 --force。
    - 透明 PNG 转 JPG 时背景会被填成指定颜色（默认白色）。
    - 可选 --max-dim 在转换时把最长边缩放到该像素数以内。
"""

import argparse
import os
import sys
import time
from pathlib import Path

try:
    from PIL import Image, ImageOps
except ImportError:
    sys.exit("缺少 Pillow 库，请先安装：pip install Pillow")

# 支持的输入格式
INPUT_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff"}


def convert_file(src: Path, dst: Path, quality: int, max_dim: int | None,
                 keep_transparency: str, overwrite: bool) -> bool:
    """转换单张图片，返回是否成功。"""
    if not overwrite and dst.exists():
        return True  # 已存在，跳过

    with Image.open(src) as im:
        # 处理 EXIF 方向，避免转换后旋转
        im = ImageOps.exif_transpose(im)

        if im.mode in ("RGBA", "LA", "P") or (im.mode == "RGB" and "transparency" in im.info):
            rgba = im.convert("RGBA")
            background = Image.new("RGB", rgba.size, keep_transparency)
            background.paste(rgba, mask=rgba.getchannel("A"))
            im = background
        else:
            im = im.convert("RGB")

        if max_dim:
            w, h = im.size
            scale = max_dim / max(w, h)
            if scale < 1.0:
                im = im.resize((max(1, round(w * scale)), max(1, round(h * scale))),
                               Image.LANCZOS)

        dst.parent.mkdir(parents=True, exist_ok=True)
        im.save(dst, "JPEG", quality=quality, optimize=True)
    return True


def main() -> None:
    parser = argparse.ArgumentParser(
        description="批量将 PNG 等图片转换为 JPG",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("-i", "--input", required=True, help="输入文件夹")
    parser.add_argument("-o", "--output", required=True, help="输出文件夹")
    parser.add_argument("-q", "--quality", type=int, default=90, help="JPEG 质量（1-100）")
    parser.add_argument("--recursive", action=argparse.BooleanOptionalAction,
                        default=True, help="是否递归处理子目录")
    parser.add_argument("--skip-existing", action="store_true",
                        help="跳过输出目录中已存在的同名 JPG")
    parser.add_argument("--force", action="store_true",
                        help="覆盖已存在的 JPG 文件（与 --skip-existing 互斥）")
    parser.add_argument("--max-dim", type=int, default=None,
                        help="最长边缩放到该像素数以内（不指定则不缩放）")
    parser.add_argument("--background", default="white",
                        help="透明 PNG 的背景填充色（颜色名或 #RRGGBB）")
    args = parser.parse_args()

    if not 1 <= args.quality <= 100:
        sys.exit("质量参数必须在 1-100 之间")
    if args.force and args.skip_existing:
        sys.exit("--force 与 --skip-existing 不能同时使用")

    src_root = Path(args.input).resolve()
    dst_root = Path(args.output).resolve()
    if not src_root.is_dir():
        sys.exit(f"输入文件夹不存在：{src_root}")
    if src_root == dst_root or dst_root in src_root.parents:
        sys.exit("输出文件夹不能是输入文件夹本身或其子目录")

    # 收集待处理文件
    pattern = "**/*" if args.recursive else "*"
    files = sorted(
        p for p in src_root.glob(pattern)
        if p.is_file() and p.suffix.lower() in INPUT_EXTS
    )
    if not files:
        print("没有找到可转换的图片文件。")
        return

    overwrite = args.force
    skip_existing = args.skip_existing
    ok = skipped = failed = 0
    t0 = time.time()

    for i, src in enumerate(files, 1):
        rel = src.relative_to(src_root)
        dst = dst_root / rel.with_suffix(".jpg")

        if skip_existing and dst.exists():
            skipped += 1
            continue

        try:
            convert_file(src, dst, args.quality, args.max_dim,
                         args.background, overwrite)
            ok += 1
        except Exception as e:  # noqa: BLE001
            failed += 1
            print(f"[失败] {src}: {e}", file=sys.stderr)

        if i % 100 == 0 or i == len(files):
            elapsed = time.time() - t0
            print(f"进度 {i}/{len(files)}  (成功 {ok}, 跳过 {skipped}, 失败 {failed}, 用时 {elapsed:.1f}s)")

    print(f"\n完成：成功 {ok}，跳过 {skipped}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
