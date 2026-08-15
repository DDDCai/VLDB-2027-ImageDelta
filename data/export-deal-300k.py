#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
一次性把 DEAL-300K 所有 parquet 分片导出成 jpg，并按 label 分开存放。

输出结构:
  <out-dir>/
    real/            label=0（真实图）的 jpg
    fake/            label=1（篡改图）的 jpg
    manifest.csv     image_name,label,split,shard

依赖: pyarrow + Pillow（可选 tqdm 显示进度）
  pip install pyarrow Pillow -i https://pypi.tuna.tsinghua.edu.cn/simple

用法:
  # 数据目录下所有 *.parquet 一次性导出（默认串行）
  python export_all.py --data-dir ./DEAL-300K --out-dir ./exported

  # 分片级并发，加速
  python export_all.py --data-dir ./DEAL-300K --out-dir ./exported --max-workers 8
"""

import argparse
import csv
import glob
import io
import os
import re
import sys
import threading
from concurrent.futures import ThreadPoolExecutor, as_completed

import pyarrow.parquet as pq
from PIL import Image

SPLIT_RE = re.compile(r"^(train|val|test)")


def detect_split(fname):
    m = SPLIT_RE.match(fname)
    return m.group(1) if m else "unknown"


def load_table(path):
    """用 pyarrow 读取 parquet 为 pandas DataFrame。"""
    return pq.read_table(path).to_pandas()


def decode_image(row):
    """把一行样本的 image 解码成 PIL Image (RGB)。"""
    img = row["image"]
    if isinstance(img, dict):
        b = img.get("bytes")
    else:
        b = img
    return Image.open(io.BytesIO(b)).convert("RGB")


def export_shard(path, out_dir, manifest_path, lock):
    """导出单个分片，返回 (shard, n_real, n_fake)。"""
    df = load_table(path)
    shard = os.path.basename(path)
    split = detect_split(shard)
    n_real = n_fake = 0
    rows = []
    for _, row in df.iterrows():
        name = str(row["image_name"])
        label = int(row["label"])
        sub = "real" if label == 0 else "fake"
        if label == 0:
            n_real += 1
        else:
            n_fake += 1
        target = os.path.join(out_dir, sub, f"{name}.jpg")
        # 防跨分片重名覆盖：同名已存在则加分片前缀
        if os.path.exists(target):
            target = os.path.join(out_dir, sub, f"{shard}_{name}.jpg")
        decode_image(row).save(target, quality=95)
        rows.append([name, label, split, shard])

    with lock:
        with open(manifest_path, "a", newline="", encoding="utf-8") as f:
            csv.writer(f).writerows(rows)
    return shard, n_real, n_fake


def main():
    parser = argparse.ArgumentParser(
        description="批量导出 DEAL-300K parquet 为 jpg，按 label 分 real/fake",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--data-dir", default=os.getcwd(), help="parquet 所在目录")
    parser.add_argument(
        "--out-dir", default=os.path.join(os.getcwd(), "exported"), help="输出目录"
    )
    parser.add_argument("--max-workers", type=int, default=1, help="分片级并发数")
    args = parser.parse_args()

    shards = sorted(glob.glob(os.path.join(args.data_dir, "*.parquet")))
    if not shards:
        sys.exit(f"在 {args.data_dir} 下没找到 parquet 文件，请确认 --data-dir")

    os.makedirs(os.path.join(args.out_dir, "real"), exist_ok=True)
    os.makedirs(os.path.join(args.out_dir, "fake"), exist_ok=True)
    manifest_path = os.path.join(args.out_dir, "manifest.csv")
    with open(manifest_path, "w", newline="", encoding="utf-8") as f:
        csv.writer(f).writerow(["image_name", "label", "split", "shard"])

    print(f"[分片数] {len(shards)}")
    print(f"[输出] {args.out_dir}")

    lock = threading.Lock()
    total_real = total_fake = 0

    try:
        from tqdm import tqdm

        bar = tqdm(total=len(shards), unit="shard", desc="导出")
    except ImportError:
        bar = None

    if args.max_workers <= 1:
        for p in shards:
            shard, r, f = export_shard(p, args.out_dir, manifest_path, lock)
            total_real += r
            total_fake += f
            if bar is not None:
                bar.update(1)
                bar.set_postfix_str(shard)
            else:
                print(f"  {shard}: real={r}, fake={f}")
    else:
        with ThreadPoolExecutor(max_workers=args.max_workers) as pool:
            futs = {
                pool.submit(export_shard, p, args.out_dir, manifest_path, lock): p
                for p in shards
            }
            for fut in as_completed(futs):
                shard, r, f = fut.result()
                total_real += r
                total_fake += f
                if bar is not None:
                    bar.update(1)
                    bar.set_postfix_str(shard)
                else:
                    print(f"  {shard}: real={r}, fake={f}")

    if bar is not None:
        bar.close()

    print(f"\n===== 完成 =====")
    print(f"real={total_real}, fake={total_fake}, 共 {total_real + total_fake} 张")
    print(f"manifest: {manifest_path}")


if __name__ == "__main__":
    main()
