#!/usr/bin/env python3
"""按每张图片实际的色度采样格式精确统计 YUV 样本数。

分类依据:
- JPEG: SOF 段中各分量的 sampling factor (Hi, Vi) 与分量数
- PNG : IHDR color type (灰度/RGB/调色板/带A)
- GIF : 调色板色 (按 RGB 解码计)

每张图给出三个口径:
  y      : Y 分量样本数 = W*H
  valid  : 有效图像区域样本数 = W*H + sum_c ceil(W*Hc/Hmax)*ceil(H*Vc/Vmax)
  mcu    : 解码器 MCU 对齐(含边缘 padding)样本数
           = ceil(W/(8*Hmax))*ceil(H/(8*Vmax)) * sum_c 64*Hc*Vc
"""
import os
import sys
import struct
from collections import defaultdict
from concurrent.futures import ProcessPoolExecutor

SOF_MARKERS = set(range(0xC0, 0xD0)) - {0xC4, 0xC8, 0xCC}
EXTS = {".jpg", ".jpeg", ".png", ".gif", ".bmp", ".webp", ".tif", ".tiff"}


def ceil_div(a, b):
    return -(-a // b)


def classify_jpeg(comps):
    """comps: [(id, h, v), ...] -> 采样格式标签"""
    n = len(comps)
    if n == 1:
        return "gray"
    hs = [c[1] for c in comps]
    vs = [c[2] for c in comps]
    if n == 2:
        return "gray+extra"
    if n == 4:
        return "4comp(cmyk)"
    yh, yv = comps[0][1], comps[0][2]
    ch, cv = comps[1][1], comps[1][2]
    if (yh, yv, ch, cv) == (1, 1, 1, 1):
        return "444"
    if (yh, yv, ch, cv) == (2, 1, 1, 1):
        return "422"
    if (yh, yv, ch, cv) == (2, 2, 1, 1):
        return "420"
    if (yh, yv, ch, cv) == (4, 1, 1, 1):
        return "411"
    if (yh, yv, ch, cv) == (4, 2, 2, 1):
        return "420(16x8mcu)"
    return f"other({yh}x{yv},{ch}x{cv})"


def analyze_jpeg(f):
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
            ln = f.read(2)
            if len(ln) < 2:
                return None
            body = f.read(struct.unpack(">H", ln)[0] - 2)
            if len(body) < 6:
                return None
            # body = [precision, h_hi, h_lo, w_hi, w_lo, ncomp, ...]
            h, w = struct.unpack(">HH", body[1:5])
            ncomp = body[5]
            comps = []
            for i in range(ncomp):
                off = 6 + 3 * i
                if off + 3 > len(body):
                    return None
                samp = body[off + 1]
                comps.append((body[off], samp >> 4, samp & 0x0F))
            Hmax = max(c[1] for c in comps) or 1
            Vmax = max(c[2] for c in comps) or 1
            y = w * h
            valid = y
            for (_, hc, vc) in comps[1:]:
                valid += ceil_div(w * hc, Hmax) * ceil_div(h * vc, Vmax)
            mcu_w, mcu_h = ceil_div(w, 8 * Hmax), ceil_div(h, 8 * Vmax)
            mcu = mcu_w * mcu_h * sum(64 * hc * vc for (_, hc, vc) in comps)
            return (classify_jpeg(comps), w, h, 1, y, valid, mcu)
        if m in (0x01, 0xD8, 0xD9) or 0xD0 <= m <= 0xD7:
            continue
        ln = f.read(2)
        if len(ln) < 2:
            return None
        f.seek(struct.unpack(">H", ln)[0] - 2, 1)


PNG_CT = {0: ("png_gray", 1), 2: ("png_rgb", 3), 3: ("png_pal", 3),
          4: ("png_gray_a", 2), 6: ("png_rgba", 4)}


def analyze_png(f):
    if f.read(8) != b"\x89PNG\r\n\x1a\n":
        return None
    if f.read(4) != b"\x00\x00\x00\x0d" or f.read(4) != b"IHDR":
        return None
    w, h, depth, ct = struct.unpack(">IIBB", f.read(10))
    name, nch = PNG_CT.get(ct, ("png_unknown", 3))
    n_px = w * h
    s = nch * n_px
    return (name, w, h, 1, n_px, s, s)


def analyze_gif(f):
    if f.read(6)[:3] != b"GIF":
        return None
    t = f.read(7)
    if len(t) < 7:
        return None
    w, h = struct.unpack("<HH", t[:4])
    if t[4] & 0x80:
        f.seek(3 * (2 ** ((t[4] & 0x07) + 1)), 1)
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
            f.seek(1, 1)
            b = f.read(1)
            while b and b[0] != 0:
                f.seek(b[0], 1)
                b = f.read(1)
        elif c == 0x21:
            label = f.read(1)
            if not label:
                break
            if label[0] == 0xF9:
                f.seek(1, 1)
                b = f.read(1)
                if not b:
                    break
                f.seek(b[0], 1)
                f.read(1)
            else:
                b = f.read(1)
                while b and b[0] != 0:
                    f.seek(b[0], 1)
                    b = f.read(1)
        elif c == 0x3B:
            break
        b = f.read(1)
    frames = max(frames, 1)
    n_px = frames * w * h
    return ("gif_pal", w, h, frames, n_px, 3 * n_px, 3 * n_px)


def probe(path):
    """-> (cat, w, h, frames, y_samples, valid_samples, mcu_samples, err)"""
    try:
        with open(path, "rb") as f:
            head = f.read(16)
            f.seek(0)
            if head[:2] == b"\xff\xd8":
                r = analyze_jpeg(f)
            elif head[:8] == b"\x89PNG\r\n\x1a\n":
                r = analyze_png(f)
            elif head[:3] == b"GIF":
                r = analyze_gif(f)
            else:
                r = ("unknown", 0, 0, 0, 0, 0, 0)
        if r is None:
            return ("parse_fail", 0, 0, 0, 0, 0, 0, path)
        return (*r, None)
    except Exception as e:
        return ("error", 0, 0, 0, 0, 0, 0, f"{path}: {e}")


def collect(root):
    files = []
    for dirpath, _, names in os.walk(root):
        for n in names:
            if os.path.splitext(n)[1].lower() in EXTS:
                files.append(os.path.join(dirpath, n))
    return files


def main():
    for root in sys.argv[1:]:
        files = collect(root)
        agg = defaultdict(lambda: [0, 0, 0, 0, 0, 0])  # n, frames, y, valid, mcu, bytes
        errs = []
        n = len(files)
        with ProcessPoolExecutor(
            max_workers=int(os.environ.get("YUV_WORKERS", min(64, os.cpu_count() or 8)))
        ) as ex:
            for i, r in enumerate(ex.map(probe, files, chunksize=64), 1):
                cat, w, h, fr, y, valid, mcu, err = r
                a = agg[cat]
                a[0] += 1
                a[1] += fr
                a[2] += y
                a[3] += valid
                a[4] += mcu
                if err:
                    errs.append(err)
                if i % 100000 == 0:
                    print(f"  [{root}] {i}/{n}", file=sys.stderr, flush=True)

        tot = [0, 0, 0, 0, 0, 0]
        print(f"\n===== {root}  ({n} files)")
        print(f"{'format':18s} {'files':>8s} {'frames':>9s} {'Y px(ΣWH)':>18s} "
              f"{'valid YUV':>18s} {'MCU-aligned':>18s} {'avg px/frame':>12s}")
        for cat in sorted(agg, key=lambda c: -agg[c][2]):
            a = agg[cat]
            for j in range(6):
                tot[j] += a[j]
            avg = a[2] / a[1] if a[1] else 0
            print(f"{cat:18s} {a[0]:8d} {a[1]:9d} {a[2]:18,d} {a[3]:18,d} "
                  f"{a[4]:18,d} {avg:12,.0f}")
        print(f"{'TOTAL':18s} {tot[0]:8d} {tot[1]:9d} {tot[2]:18,d} {tot[3]:18,d} "
              f"{tot[4]:18,d} {tot[2]/max(tot[1],1):12,.0f}")
        print(f"  Y px total      = {tot[2]:,}  ({tot[2]/1e12:.6f} T)")
        print(f"  YUV valid total = {tot[3]:,}  ({tot[3]/1e12:.6f} T)")
        print(f"  YUV mcu-aligned = {tot[4]:,}  ({tot[4]/1e12:.6f} T)")
        if errs:
            print(f"  errors: {len(errs)}")
            for e in errs[:5]:
                print("   ", e)


if __name__ == "__main__":
    main()
