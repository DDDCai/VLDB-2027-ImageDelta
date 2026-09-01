#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
synthesize_overlay.py

在原始图像集上叠加文字水印 / 图案，合成"被修改图像"数据集。
用于测试去重 / 重压缩方法对"在图片上加东西"这类改动的鲁棒性。

四种模式（四种"加东西"的方式）：
  none    —— 什么都不加（0%），直接复制原图（逐字节一致）
  corner3 —— 3% 面积的小角标：右下角半透明文字水印
  small10 —— 10% 面积的小面积图案：随机位置半透明徽标（圆角块 + 斜纹 + 字母）
  large25 —— 25% 面积的大面积图案：随机位置半透明斜纹 + 大文字

面积的含义：图案外接框面积占整张图面积的百分比。
  目标边长 s = sqrt(area_frac * W * H)
  例：1024x683 的图上，3% -> s≈145px，10% -> s≈264px，25% -> s≈418px。
  所有图案（含斜纹、文字）都被严格裁剪到 s×s 范围内，不会溢出。
  位置：corner3 固定在右下角；small10 / large25 随机放置（完整落在图像内，
  由 --seed 控制，可复现）。

保存质量：先估计原图 JPEG 质量 Q，再以 new_q = clamp(Q - delta, 1, 100) 重编码
  （delta 由 --delta 指定，默认 0 即保持原质量）；统一使用 4:2:0 色度采样。

输出结构与命名（保持与输入一致的相对路径，方便后续逐模式比对）：
  <output>/<mode>/<相对路径>/<q>_<mode>_<原名>.jpg
  例：<output>/corner3/high/20_corner3_80019faf06336a3f.jpg
  q 为下降的质量（即 --delta 的值）；none 模式不降质量时 q=0。

命令行参数（所有支持的参数）：
--------------------------------------------------------------------------------
位置/必填：
  -i, --input PATH        原始图像文件夹（递归处理其下所有子目录中的图片）。
  -o, --output PATH       输出根文件夹。

可选：
  --modes M [M ...]       要生成的模式，可多选（空格分隔），可选值：
                            none    什么都不加（0%），逐字节复制原图
                            corner3 3% 面积的小角标（右下角半透明文字水印）
                            small10 10% 面积的小面积图案（随机位置半透明徽标）
                            large25 25% 面积的大面积图案（随机位置半透明填充块+斜纹+大字）
                          默认：全部四种。
  --text STR              水印/图案里用的文字，默认 "SAMPLE"。
                          corner3 整段文字作为角标；small10 取首字母；
                          large25 整段文字居中显示。
  --color R,G,B           图案主色（RGB，各分量 0-255），默认 220,30,30（红）。
  --alpha INT             叠加透明度 0-255，越大越不透明，默认 140。
  -d, --delta INT         质量偏移量：生成图质量 = 原图质量 Q - delta，
                          自动 clamp 到 [1,100]。默认 0（即保持原质量）。
                          例如 --delta 10 表示把每张图在 Q 基础上再降 10 个质量档。
                          （保存统一使用 4:2:0 色度采样）
  --reencode-none         none 模式不做逐字节复制，而是做一次"解码->重编码"
                          （不加任何东西），用于把重编码损失与水印效果隔离开。
                          默认关闭（none 即纯原图）。
  --font PATH             自定义 TrueType 字体文件路径。不指定则自动在系统常见
                          路径中查找（DejaVu/Liberation 等）。
  --seed INT              随机位置种子，默认 0。随机位置由"种子+文件名+模式"决定，
                          保证同一张图每次运行位置一致（可复现）。
  --limit N               只处理前 N 张图（用于试跑验证），默认处理全部。

用法示例：
  # 全量生成（四种模式）
  python3 synthesize_overlay.py \
      -i /home/dc/data/openimages_validation \
      -o /home/dc/data/openimages_overlay

  # 只生成某几种模式 / 先试跑 50 张
  python3 synthesize_overlay.py -i ... -o ... --modes corner3 small10 --limit 50

  # 自定义水印文字、颜色、透明度
  python3 synthesize_overlay.py -i ... -o ... \
      --text "COPYRIGHT" --color 0,0,0 --alpha 120

  # none 也重编码，隔离重编码损失
  python3 synthesize_overlay.py -i ... -o ... --reencode-none

  # 指定质量偏移：生成质量 = 原图质量 Q - 20
  python3 synthesize_overlay.py -i ... -o ... --delta 20
"""

import argparse
import os
import random
import sys
import time
from pathlib import Path

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("缺少 Pillow 库，请先安装：pip install Pillow")

# 复用同目录 jpeg_recompress.py 的质量估计逻辑（解析 DQT 表估算 JPEG 质量 Q）
try:
    from jpeg_recompress import estimate_quality, parse_jpeg_header
except ImportError:  # 单独运行且缺少同目录依赖时，退化为固定质量
    estimate_quality = None
    parse_jpeg_header = None

INPUT_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}

# 模式 -> 面积占比
MODES = {
    "none":    0.00,
    "corner3": 0.03,
    "small10": 0.10,
    "large25": 0.25,
}

# 常见可用的 TrueType 字体路径（用于绘制文字）
FONT_CANDIDATES = [
    "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]


def load_font(size: int, font_path: str | None):
    """按优先级加载一个可用的字体，找不到则回退到默认位图字体。"""
    if font_path:
        try:
            return ImageFont.truetype(font_path, size)
        except OSError:
            pass
    for cand in FONT_CANDIDATES:
        try:
            return ImageFont.truetype(cand, size)
        except OSError:
            continue
    try:
        return ImageFont.load_default(size=size)
    except TypeError:
        return ImageFont.load_default()


def _fit_text_font(text: str, box_side: int, font_path) -> int:
    """二分求最大字号，使 text 的外接框能塞进 box_side×box_side。"""
    lo, hi, best = 4, box_side, 8
    while lo <= hi:
        mid = (lo + hi) // 2
        f = load_font(mid, font_path)
        bb = f.getbbox(text)
        tw, th = bb[2] - bb[0], bb[3] - bb[1]
        if tw <= box_side and th <= box_side:
            best = mid
            lo = mid + 1
        else:
            hi = mid - 1
    return max(8, best)


def _text_font_for_area(text: str, target_area: int, font_path) -> int:
    """二分求最大字号，使 text 外接框面积不超过 target_area（尽量贴近）。"""
    lo, hi, best = 8, 1024, 8
    while lo <= hi:
        mid = (lo + hi) // 2
        f = load_font(mid, font_path)
        bb = f.getbbox(text)
        area = (bb[2] - bb[0]) * (bb[3] - bb[1])
        if area <= target_area:
            best = mid
            lo = mid + 1
        else:
            hi = mid - 1
    return max(8, best)


def _draw_stripes(d: ImageDraw.ImageDraw, box, color, spacing: int):
    """在 box 内绘制 45° 斜纹，斜线端点严格裁剪到 box 内部。"""
    x0, y0, x1, y1 = box
    if x1 <= x0 or y1 <= y0:
        return
    step = max(4, spacing)
    width = max(2, step // 4)
    c = x0 + y0
    c_max = x1 + y1
    while c <= c_max:
        xs = max(x0, c - y1)
        xe = min(x1, c - y0)
        if xs <= xe:
            d.line([(xs, c - xs), (xe, c - xe)], fill=color, width=width)
        c += step


def _draw_text_corner(d, w, h, s, text, color, alpha, font_path):
    """右下角文字角标：文字外接框面积约等于 s×s（即 3% 面积）。"""
    font = load_font(_text_font_for_area(text, s * s, font_path), font_path)
    bbox = d.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    margin = max(4, int(min(w, h) * 0.02))
    x = w - tw - margin
    y = h - th - margin
    d.text((x, y), text, font=font, fill=(*color, alpha))


def _draw_badge(d, w, h, s, text, color, alpha, font_path, rng):
    """随机位置徽标：圆角块 + 斜纹 + 首字母，边长 s，完整落在图像内。"""
    x0 = rng.randint(0, max(0, w - s))
    y0 = rng.randint(0, max(0, h - s))
    x1, y1 = x0 + s, y0 + s
    cx, cy = x0 + s // 2, y0 + s // 2
    radius = max(4, s // 6)
    d.rounded_rectangle([x0, y0, x1, y1], radius=radius, fill=(*color, alpha))
    _draw_stripes(d, (x0, y0, x1, y1), (255, 255, 255, alpha), spacing=max(8, s // 10))
    d.rounded_rectangle([x0, y0, x1, y1], radius=radius,
                        outline=(*color, 255), width=max(2, s // 60))
    letter = (text[:1] or "A").upper()
    font = load_font(max(8, int(s * 0.5)), font_path)
    d.text((cx, cy), letter, font=font, fill=(255, 255, 255, 255), anchor="mm")


def _draw_large_pattern(d, w, h, s, text, color, alpha, font_path, rng):
    """随机位置大面积图案：半透明填充块 + 斜纹 + 大文字，区域边长约 s。"""
    x0 = rng.randint(0, max(0, w - s))
    y0 = rng.randint(0, max(0, h - s))
    x1 = min(w, x0 + s)
    y1 = min(h, y0 + s)
    cx, cy = (x0 + x1) // 2, (y0 + y1) // 2
    radius = max(4, s // 10)
    d.rounded_rectangle([x0, y0, x1, y1], radius=radius, fill=(*color, alpha))
    _draw_stripes(d, (x0, y0, x1, y1), (255, 255, 255, alpha), spacing=max(10, s // 8))
    font = load_font(_fit_text_font(text, s, font_path), font_path)
    d.text((cx, cy), text, font=font, fill=(*color, alpha), anchor="mm")


def render_overlay(w, h, mode, text, color, alpha, font_path, rng):
    """生成一张与图片同尺寸、其余部分透明的 RGBA 叠加层。"""
    overlay = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(overlay)
    area = w * h * MODES[mode]
    s = max(1, int(round(area ** 0.5)))
    if mode == "corner3":
        _draw_text_corner(d, w, h, s, text, color, alpha, font_path)
    elif mode == "small10":
        _draw_badge(d, w, h, s, text, color, alpha, font_path, rng)
    elif mode == "large25":
        _draw_large_pattern(d, w, h, s, text, color, alpha, font_path, rng)
    return overlay


def estimate_source_quality(src: Path) -> int:
    """估计 JPEG 原图的质量 Q；非 JPEG 或解析失败时返回默认 100。"""
    if estimate_quality is None or parse_jpeg_header is None:
        return 100
    if src.suffix.lower() not in (".jpg", ".jpeg"):
        return 100
    try:
        qtable, _ = parse_jpeg_header(str(src))
        return estimate_quality(qtable)
    except Exception:  # noqa: BLE001
        return 100


def _save_jpeg(out: Image.Image, src: Path, dst: Path, delta: int):
    """以 原图质量 Q - delta 作为保存质量（4:2:0 采样）保存 JPEG。"""
    q = estimate_source_quality(src)
    new_q = max(1, min(100, q - delta))
    dst.parent.mkdir(parents=True, exist_ok=True)
    out.save(dst, "JPEG", quality=new_q, optimize=True, subsampling=2)


def apply_overlay(src: Path, dst: Path, mode, text, color, alpha,
                  font_path, delta: int, rng: random.Random):
    """读入原图 -> 叠加 -> 按 Q-delta 保存 JPEG。"""
    with Image.open(src) as im:
        im = im.convert("RGB")
        overlay = render_overlay(im.width, im.height, mode, text,
                                 color, alpha, font_path, rng)
        out = Image.alpha_composite(im.convert("RGBA"), overlay).convert("RGB")
        _save_jpeg(out, src, dst, delta)


def reencode_only(src: Path, dst: Path, delta: int):
    """只做"解码 -> 重编码"（按 Q-delta），不加任何东西（none 的可选基线）。"""
    with Image.open(src) as im:
        _save_jpeg(im.convert("RGB"), src, dst, delta)


def parse_color(s: str):
    parts = s.split(",")
    if len(parts) != 3:
        raise argparse.ArgumentTypeError("颜色格式应为 R,G,B，例如 220,30,30")
    try:
        rgb = tuple(int(p) for p in parts)
    except ValueError:
        raise argparse.ArgumentTypeError("颜色分量必须是整数")
    if not all(0 <= v <= 255 for v in rgb):
        raise argparse.ArgumentTypeError("颜色分量必须在 0-255 之间")
    return rgb


def main():
    parser = argparse.ArgumentParser(
        description="在原图上叠加文字水印/图案，合成修改图像数据集",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("-i", "--input", required=True, help="原始图像文件夹")
    parser.add_argument("-o", "--output", required=True, help="输出根文件夹")
    parser.add_argument("--modes", nargs="+", default=list(MODES),
                        choices=list(MODES),
                        help="要生成的模式（默认全部四种）")
    parser.add_argument("--text", default="SAMPLE",
                        help="水印/图案中的文字")
    parser.add_argument("--color", type=parse_color, default=(220, 30, 30),
                        help="图案主色，格式 R,G,B")
    parser.add_argument("--alpha", type=int, default=140,
                        help="叠加透明度（0-255，越大越不透明）")
    parser.add_argument("-d", "--delta", type=int, default=0,
                        help="质量偏移量：生成图质量 = 原图质量 Q - delta"
                             "（自动 clamp 到 1-100）")
    parser.add_argument("--reencode-none", action="store_true",
                        help="none 模式也做一次'解码->重编码'（不加东西），"
                             "用于把重编码损失与加水印的效果隔离开")
    parser.add_argument("--font", default=None, help="自定义字体文件路径（可选）")
    parser.add_argument("--seed", type=int, default=0,
                        help="随机位置种子（配合文件名/mode 生成确定性的随机位置，"
                             "保证同一张图每次运行位置一致）")
    parser.add_argument("--limit", type=int, default=None,
                        help="只处理前 N 张图（用于试跑）")
    args = parser.parse_args()

    if not 0 <= args.alpha <= 255:
        sys.exit("--alpha 必须在 0-255 之间")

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
    print(f"模式：{', '.join(args.modes)}  文字='{args.text}'  "
          f"颜色={args.color} 透明度={args.alpha} 质量=Q-{args.delta} 采样=4:2:0")

    ok = failed = 0
    t0 = time.time()
    for i, src in enumerate(files, 1):
        rel = src.relative_to(src_root)
        for mode in args.modes:
            # 文件名前缀 q = 下降的质量；none 不降质量时为 0
            q = args.delta if (mode != "none" or args.reencode_none) else 0
            dst = dst_root / mode / rel.with_name(f"{q}_{mode}_{rel.stem}.jpg")
            if dst.exists():
                continue
            rng = random.Random(f"{args.seed}:{rel}:{mode}:{args.delta}")
            try:
                if mode == "none":
                    if args.reencode_none:
                        reencode_only(src, dst, args.delta)
                    else:
                        import shutil
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(src, dst)
                else:
                    apply_overlay(src, dst, mode, args.text, args.color,
                                  args.alpha, args.font, args.delta, rng)
                ok += 1
            except Exception as e:  # noqa: BLE001
                failed += 1
                print(f"[失败] {src} ({mode}): {e}", file=sys.stderr)

        if i % 200 == 0 or i == len(files):
            print(f"进度 {i}/{len(files)}  (成功 {ok}, 失败 {failed}, "
                  f"用时 {time.time() - t0:.1f}s)")

    print(f"\n完成：成功 {ok}，失败 {failed}，总用时 {time.time() - t0:.1f}s")
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
