#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从 MagicBrush 数据集的 parquet 分片中提取 source 图和 target 图，保存为 PNG。

每条样本提取两张图：
  source  → 编辑前的输入图（source_img.bytes）
  target  → 编辑后的结果图（target_img.bytes）

用法：
  # 提取单个分片
  python extract_images.py MagicBrush/data/dev-00000-of-00004-*.parquet -o out/

  # 提取整个目录下所有 parquet 分片
  python extract_images.py MagicBrush/data/ -o out/

  # 额外把编辑区域的 mask 也一并导出
  python extract_images.py MagicBrush/data/ -o out/ --with-mask

输出命名（默认）：
  {img_id}_t{turn_index:02d}_source.png
  {img_id}_t{turn_index:02d}_target.png
  （--with-mask 时另加 {img_id}_t{turn_index:02d}_mask.png）

依赖：pyarrow
"""

import argparse
import os
import sys


def iter_parquet_files(path):
    """把输入解析为 parquet 文件列表（单文件或目录）。"""
    if os.path.isfile(path):
        return [path]
    if os.path.isdir(path):
        files = sorted(
            os.path.join(path, f)
            for f in os.listdir(path)
            if f.endswith(".parquet")
        )
        if not files:
            print(f"目录 {path} 下没有 .parquet 文件", file=sys.stderr)
            sys.exit(1)
        return files
    print(f"路径不存在：{path}", file=sys.stderr)
    sys.exit(1)


def extract_one(parquet_path, out_dir, with_mask):
    import pyarrow.parquet as pq

    pf = pq.ParquetFile(parquet_path)
    total_rows = pf.metadata.num_rows
    print(f"\n== {os.path.basename(parquet_path)}：{total_rows} 行，{pf.num_row_groups} 个 row group ==")

    n = 0
    for rg_idx in range(pf.num_row_groups):
        # 只读需要的列，减少内存占用
        cols = ["img_id", "turn_index", "source_img", "target_img"]
        if with_mask:
            cols.append("mask_img")
        table = pf.read_row_group(rg_idx, columns=cols)

        img_ids = table.column("img_id").to_pylist()
        turns = table.column("turn_index").to_pylist()
        # struct 列 to_pylist() 后是 dict，直接取 bytes / path 字段
        src = table.column("source_img").to_pylist()
        tgt = table.column("target_img").to_pylist()
        src_bytes = [d["bytes"] for d in src]
        tgt_bytes = [d["bytes"] for d in tgt]
        mask_bytes = (
            [d["bytes"] for d in table.column("mask_img").to_pylist()]
            if with_mask else None
        )

        for i in range(len(img_ids)):
            base = f"{img_ids[i]}_t{int(turns[i]):02d}"
            write_png(os.path.join(out_dir, f"{base}_source.png"), src_bytes[i])
            write_png(os.path.join(out_dir, f"{base}_target.png"), tgt_bytes[i])
            if with_mask:
                write_png(os.path.join(out_dir, f"{base}_mask.png"), mask_bytes[i])
            n += 1

    print(f"  已提取 {n} 条样本（source + target" + (" + mask" if with_mask else "") + "）")


def write_png(path, data):
    if data is None:
        print(f"  跳过空数据：{path}", file=sys.stderr)
        return
    with open(path, "wb") as f:
        f.write(data)


def main():
    parser = argparse.ArgumentParser(description="从 MagicBrush parquet 提取 source/target 图片")
    parser.add_argument("input", help="parquet 文件或目录")
    parser.add_argument("-o", "--output", default="images_out", help="输出目录（默认 images_out）")
    parser.add_argument("--with-mask", action="store_true", help="同时导出编辑区域 mask 图")
    args = parser.parse_args()

    try:
        import pyarrow  # noqa: F401
    except ImportError:
        print("缺少依赖 pyarrow，请先安装：", file=sys.stderr)
        print("  pip install pyarrow -i https://pypi.tuna.tsinghua.edu.cn/simple", file=sys.stderr)
        sys.exit(1)

    os.makedirs(args.output, exist_ok=True)

    for fp in iter_parquet_files(args.input):
        extract_one(fp, args.output, args.with_mask)

    print(f"\n全部完成，输出目录：{os.path.abspath(args.output)}")


if __name__ == "__main__":
    main()
