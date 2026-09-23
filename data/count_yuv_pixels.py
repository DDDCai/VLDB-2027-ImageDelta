#!/usr/bin/env python3
"""统计目录下所有图片的总像素数（YUV 帧尺寸口径）。

- JPEG: 解析 SOF marker 获取宽高，不解码像素
- PNG : 解析 IHDR
- GIF : 解析 Logical Screen Descriptor，并统计帧数（多帧动图按帧累计）
- 其它: 用 PIL 兜底

输出: 文件数、总 YUV 帧数(GIF按帧数)、Sigma(W*H) 即 Y 分量样本数、
      YUV420 总样本数 = 1.5 * Sigma(W*H)、YUV444 = 3 * Sigma(W*H)
"""
import os
import sys
import struct
from concurrent.futures import ProcessPoolExecutor

SOF_MARKERS = set(range(0xC0, 0xD0)) - {0xC4, 0xC8, 0xCC}

EXTS = {".jpg", ".jpeg", ".png", ".gif", ".bmp", ".webp", ".tif", ".tiff"}


def jpeg_size(f):
    if f.read(2) != b"\xff\xd8":
        return None
    while True:
        b = f.read(1)
        if not b:
            return None
        if b != b"\xff":
            continue
        marker = f.read(1)
        while marker == b"\xff":
            marker = f.read(1)
        if not marker:
            return None
        m = marker[0]
        if m in SOF_MARKERS:
            seg = f.read(7)
            if len(seg) < 7:
                return None
            # seg = [len_hi, len_lo, precision, h_hi, h_lo, w_hi, w_lo]
            h, w = struct.unpack(">HH", seg[3:7])
            return (w, h, 1)
        if m in (0x01, 0xD8, 0xD9) or 0xD0 <= m <= 0xD7:
            continue
        ln = f.read(2)
        if len(ln) < 2:
            return None
        f.seek(struct.unpack(">H", ln)[0] - 2, 1)


def png_size(f):
    if f.read(8) != b"\x89PNG\r\n\x1a\n":
        return None
    if f.read(4) != b"\x00\x00\x00\x0d" or f.read(4) != b"IHDR":
        return None
    w, h = struct.unpack(">II", f.read(8))
    return (w, h, 1)


def gif_size(f):
    head = f.read(6)
    if head[:3] not in (b"GIF",):
        return None
    t = f.read(7)
    if len(t) < 7:
        return None
    w, h = struct.unpack("<HH", t[:4])
    # 跳过全局颜色表
    if t[4] & 0x80:
        f.seek(3 * (2 ** ((t[4] & 0x07) + 1)), 1)
    # 统计帧数: 扫 Image Descriptor(0x2C) 顶层块
    frames = 0
    b = f.read(1)
    while b:
        c = b[0]
        if c == 0x2C:
            frames += 1
            desc = f.read(9)
            if len(desc) < 9:
                break
            flags = desc[8]
            if flags & 0x80:
                f.seek(3 * (2 ** ((flags & 0x07) + 1)), 1)
            f.seek(1, 1)  # LZW min code size
            b = f.read(1)
            while b and b[0] != 0:  # sub-blocks
                f.seek(b[0], 1)
                b = f.read(1)
        elif c == 0x21:  # extension
            label = f.read(1)
            if not label:
                break
            if label[0] == 0xF9:
                f.seek(1, 1)
                b = f.read(1)
                if not b:
                    break
                f.seek(b[0], 1)
                f.read(1)  # block terminator
            else:
                b = f.read(1)
                while b and b[0] != 0:
                    f.seek(b[0], 1)
                    b = f.read(1)
        elif c == 0x3B:  # trailer
            break
        b = f.read(1)
    return (w, h, max(frames, 1))


def pil_size(path):
    from PIL import Image
    with Image.open(path) as im:
        w, h = im.size
        n = getattr(im, "n_frames", 1)
    return (w, h, n)


def probe(path):
    try:
        with open(path, "rb") as f:
            head = f.read(8)
            f.seek(0)
            if head[:2] == b"\xff\xd8":
                r = jpeg_size(f)
            elif head[:8] == b"\x89PNG\r\n\x1a\n":
                r = png_size(f)
            elif head[:3] == b"GIF":
                r = gif_size(f)
            else:
                r = None
        if r is None:
            r = pil_size(path)
        return (r[0], r[1], r[2], None)
    except Exception as e:
        return (0, 0, 0, f"{path}: {e}")


def collect(root):
    files = []
    for dirpath, _, names in os.walk(root):
        for n in names:
            if os.path.splitext(n)[1].lower() in EXTS:
                files.append(os.path.join(dirpath, n))
    return files


def main():
    roots = sys.argv[1:]
    for root in roots:
        files = collect(root)
        n_files = len(files)
        n_frames = 0
        total_px = 0
        errs = []
        # 大文件优先，减少尾部长尾
        with ProcessPoolExecutor(
            max_workers=int(os.environ.get("YUV_WORKERS", min(64, os.cpu_count() or 8)))
        ) as ex:
            for i, (w, h, fr, err) in enumerate(
                ex.map(probe, files, chunksize=64), 1
            ):
                n_frames += fr
                total_px += w * h
                if err:
                    errs.append(err)
                if i % 50000 == 0:
                    print(f"  [{root}] {i}/{n_files} ...", file=sys.stderr, flush=True)
        print(f"== {root}")
        print(f"   文件数      : {n_files}")
        print(f"   帧数(GIF累计): {n_frames}")
        print(f"   Σ(W*H)  (Y) : {total_px:,}  px  = {total_px/1e12:.6f} T")
        print(f"   YUV420 样本 : {int(total_px*1.5):,}   = {total_px*1.5/1e12:.6f} T")
        print(f"   YUV444 样本 : {total_px*3:,}   = {total_px*3/1e12:.6f} T")
        if errs:
            print(f"   错误 {len(errs)} 个, 前5:")
            for e in errs[:5]:
                print(f"     {e}")


if __name__ == "__main__":
    main()
