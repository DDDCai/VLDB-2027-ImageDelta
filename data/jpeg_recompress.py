#!/usr/bin/env python3
"""
jpeg_recompress.py - 按质量系数偏移量重压缩 JPEG 图片

用法:
    python3 jpeg_recompress.py <输入目录> <输出目录> <质量偏移d>

功能:
    对输入目录下所有 .jpg 图片, 估算原始 JPEG 质量 Q,
    以 Q + d 重新压缩, 输出到目标目录, 文件名为 "原名_d.jpg"。
    d 可为正数或负数, 最终质量 clamp 在 [1, 100]。
"""

import os
import sys
import struct
from PIL import Image

# ---- 标准 IJG 亮度量化表 (quality=50) ----
STD_LUMA_QTABLE = [
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99,
]


def parse_jpeg_header(filepath):
    """
    解析 JPEG 头部的 DQT 和 SOF 段, 返回:
      luma_qtable:  亮度量化表 (64 个 int)
      subsampling:   Pillow subsampling 值 (0=4:4:4, 1=4:2:2, 2=4:2:0)
    """
    with open(filepath, "rb") as f:
        data = f.read()

    if len(data) < 4 or data[0] != 0xFF or data[1] != 0xD8:
        raise ValueError(f"{filepath}: 不是有效的 JPEG 文件")

    luma_qtable  = None
    subsampling  = None
    pos = 2

    while pos + 3 < len(data):
        if data[pos] != 0xFF:
            pos += 1
            continue
        marker = data[pos + 1]
        if marker == 0xFF:
            pos += 1
            continue
        if marker == 0xDA:
            break  # SOS
        if pos + 3 >= len(data):
            break
        seg_len = (data[pos + 2] << 8) | data[pos + 3]
        if seg_len < 2 or pos + 2 + seg_len > len(data):
            break

        if marker == 0xDB:  # DQT
            if luma_qtable is None:
                dqt_pos = pos + 4
                dqt_end = pos + 2 + seg_len
                while dqt_pos < dqt_end and dqt_pos < len(data):
                    info = data[dqt_pos]
                    dqt_pos += 1
                    precision = (info >> 4) & 0x0F
                    if precision != 0:  # 跳过 16-bit
                        dqt_pos += 128
                        continue
                    table = [0] * 64
                    for i in range(64):
                        if dqt_pos >= dqt_end:
                            break
                        table[i] = data[dqt_pos]
                        dqt_pos += 1
                    luma_qtable = table
                    break  # 只取第一个 DQT

        elif marker == 0xC0 and subsampling is None:  # SOF baseline
            seg_end = pos + 2 + seg_len   # seg_len 含自身 2 字节
            d = pos + 4                   # 跳过 marker+length
            d += 1                        # precision
            d += 2                        # height
            d += 2                        # width
            nb = data[d]                  # num_components
            d += 1
            samp = []
            for i in range(min(nb, 3)):
                if d + 2 >= seg_end:      # 至少需要 comp_id + sf + qt = 3 字节
                    break
                d += 1                    # comp_id
                sf = data[d]              # sampling factors
                d += 1
                d += 1                    # q_table_no
                samp.append((sf >> 4, sf & 0x0F))
            if len(samp) >= 3:
                hy, vy = samp[0]
                hc, vc = samp[1]
                if hy == 1 and vy == 1 and hc == 1 and vc == 1:
                    subsampling = 0   # 4:4:4
                elif hy == 2 and vy == 1 and hc == 1 and vc == 1:
                    subsampling = 1   # 4:2:2
                elif hy == 2 and vy == 2 and hc == 1 and vc == 1:
                    subsampling = 2   # 4:2:0

        pos += 2 + seg_len

        if luma_qtable is not None and subsampling is not None:
            break

    if luma_qtable is None:
        raise ValueError(f"{filepath}: 未找到量化表")
    if subsampling is None:
        subsampling = -1  # 未知采样, 让 Pillow 保持原样

    return luma_qtable, subsampling


def estimate_quality(qtable):
    """
    根据量化表估计 JPEG 质量因子。

    基于 IJG 标准表的反向推算:
      - 若 scale >= 100: quality = 5000 / scale
      - 若 scale <  100: quality = (200 - scale) / 2
    """
    ratios = []
    for q_val, std_val in zip(qtable, STD_LUMA_QTABLE):
        if std_val == 0:
            continue
        ratios.append(q_val / float(std_val))

    if not ratios:
        return 75  # 默认

    # 用中位数避免 outlier 干扰
    ratios.sort()
    median_ratio = ratios[len(ratios) // 2]
    scale = median_ratio * 100.0

    if scale >= 100.0:
        quality = 5000.0 / scale
    else:
        quality = (200.0 - scale) / 2.0

    return max(1, min(100, int(round(quality))))


def recompress_jpeg(src_path, dst_path, quality, subsampling):
    """
    以指定 quality 和 subsampling 重新压缩 JPEG。
    subsampling: -1=保持原样, 0=4:4:4, 1=4:2:2, 2=4:2:0
    """
    img = Image.open(src_path)
    exif = img.info.get("exif", None)
    if img.mode in ("RGBA", "P", "LA"):
        img = img.convert("RGB")
    save_kwargs = {"quality": quality, "optimize": True, "subsampling": subsampling}
    if exif:
        save_kwargs["exif"] = exif
    img.save(dst_path, "JPEG", **save_kwargs)


def main():
    if len(sys.argv) != 4:
        print(f"用法: {sys.argv[0]} <输入目录> <输出目录> <质量偏移d>")
        sys.exit(1)

    input_dir  = sys.argv[1]
    output_dir = sys.argv[2]
    try:
        delta = int(sys.argv[3])
    except ValueError:
        print("错误: 质量偏移d 必须是整数")
        sys.exit(1)

    if not os.path.isdir(input_dir):
        print(f"错误: 输入目录不存在: {input_dir}")
        sys.exit(1)

    os.makedirs(output_dir, exist_ok=True)

    jpg_files = sorted(
        f for f in os.listdir(input_dir)
        if f.lower().endswith((".jpg", ".jpeg"))
    )

    if not jpg_files:
        print(f"输入目录中没有找到 .jpg 文件: {input_dir}")
        sys.exit(0)

    print(f"输入目录: {input_dir}")
    print(f"输出目录: {output_dir}")
    print(f"质量偏移: {delta:+d}")
    print(f"找到 {len(jpg_files)} 个 JPG 文件")
    print("-" * 60)

    count = 0
    for fname in jpg_files:
        src  = os.path.join(input_dir, fname)
        name, ext = os.path.splitext(fname)
        dst_name = f"{name}_{delta:+d}{ext}" if delta >= 0 else f"{name}_{delta:d}{ext}"
        dst  = os.path.join(output_dir, dst_name)

        try:
            qtable, subsampling = parse_jpeg_header(src)
            orig_q = estimate_quality(qtable)
            new_q  = max(1, min(100, orig_q + delta))

            subsampling_name = {0: "4:4:4", 1: "4:2:2", 2: "4:2:0", -1: "keep"}[subsampling]

            if new_q == orig_q:
                print(f"  {fname:40s}  Q={orig_q:3d} -> {new_q:3d}  "
                      f"采样={subsampling_name} (不变, 跳过)")
                continue

            recompress_jpeg(src, dst, new_q, subsampling)
            count += 1

            src_size = os.path.getsize(src)
            dst_size = os.path.getsize(dst)
            ratio = 100.0 * dst_size / src_size

            print(f"  {fname:40s}  Q={orig_q:3d} -> {new_q:3d}  "
                  f"采样={subsampling_name}  {src_size:>10,} -> {dst_size:>10,}  ({ratio:5.1f}%)")

        except Exception as e:
            print(f"  {fname}: 错误 - {e}")

    print("-" * 60)
    print(f"完成: {count} 个文件已处理")


if __name__ == "__main__":
    main()
