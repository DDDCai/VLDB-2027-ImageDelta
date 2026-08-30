#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
UltraEdit_Region_Based_100k 下载 + 抽取脚本（Linux / Windows 通用）

功能：
  1. 从 hf-mirror（可用 HF_ENDPOINT 覆盖）断点续传下载 93 个 parquet 分片
  2. 逐分片读取，只抽取 source_image / edited_image 两列的 JPEG bytes 写入磁盘
  3. 其余列（mask / caption / 指标）一概不处理
  4. parquet 文件保留在 --parquet-dir，绝不删除

用法：
  pip install pyarrow            # 唯一依赖
  python3 extract_ultraedit.py --shards all                 # 全量 93 片
  python3 extract_ultraedit.py --shards 00004,00005         # 只下 2 片
  python3 extract_ultraedit.py --shards 00004 --limit 20    # 调试：每片只抽 20 行

输出结构：
  {parquet-dir}/RegionBase-00004-of-00093.parquet           (保留)
  {out-dir}/RegionBase-00004-of-00093/2845135724_0.jpg      (source)
  {out-dir}/RegionBase-00004-of-00093/2845135724_1.jpg      (edited)
  # 文件名沿用 parquet 内 path 字段（_0=source, _1=edited），方便与元数据回链
"""
import argparse
import os
import re
import sys
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

REPO = "BleachNick/UltraEdit_Region_Based_100k"
N_SHARDS = 93
DEFAULT_ENDPOINT = "https://hf-mirror.com"
UA = {"User-Agent": "Mozilla/5.0"}


# ---------- 下载 ----------

def content_length(url, timeout=30):
    req = urllib.request.Request(url, method="HEAD", headers=UA)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return int(r.headers.get("Content-Length", 0))


def download_file(url, dest, timeout=300):
    """断点续传：已有部分用 Range 接着下，完整则跳过。"""
    done = 0
    if os.path.exists(dest):
        done = os.path.getsize(dest)
    try:
        total = content_length(url)
    except Exception:
        total = None
    if total is not None and done >= total:
        return 0  # 已完整
    if done > 0:
        req = urllib.request.Request(url, headers={**UA, "Range": f"bytes={done}-"})
        mode = "ab"
    else:
        req = urllib.request.Request(url, headers=UA)
        mode = "wb"
    t0 = time.time()
    with urllib.request.urlopen(req, timeout=timeout) as r, open(dest, mode) as f:
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            done += len(chunk)
            if total and time.time() - t0 > 5:
                print(f"    {os.path.basename(dest)}: {done/2**30:.2f}/{total/2**30:.2f} GiB", flush=True)
                t0 = time.time()
    return 1


# ---------- 抽取 ----------

def extract_shard(parquet_path, out_dir, limit=None):
    import pyarrow.parquet as pq
    shard = os.path.basename(parquet_path).replace(".parquet", "")
    shard_out = os.path.join(out_dir, shard)
    os.makedirs(shard_out, exist_ok=True)

    pf = pq.ParquetFile(parquet_path)
    n_rows = pf.metadata.num_rows
    n_written = 0
    n_skip = 0
    rows_seen = 0
    for batch in pf.iter_batches(batch_size=1000):
        for row in batch.to_pylist():
            if limit and rows_seen >= limit:
                return n_written, n_skip, n_rows
            rows_seen += 1
            for key, suffix in (("source_image", "_0"), ("edited_image", "_1")):
                img = row.get(key)
                if not img or "bytes" not in img:
                    continue
                fname = img.get("path") or f"{row.get('idx', 'x')}{suffix}.jpg"
                dest = os.path.join(shard_out, os.path.basename(fname))
                if os.path.exists(dest) and os.path.getsize(dest) == len(img["bytes"]):
                    n_skip += 1
                    continue
                with open(dest, "wb") as f:
                    f.write(img["bytes"])
                n_written += 1
    return n_written, n_skip, n_rows


# ---------- 主流程 ----------

def main():
    ap = argparse.ArgumentParser(description="UltraEdit region-100k 下载 + 抽图（只抽 source/edited，保留 parquet）")
    ap.add_argument("--parquet-dir", default="./ultraedit_parquet", help="parquet 保存目录（保留不删）")
    ap.add_argument("--out-dir", default="./ultraedit_imgs", help="图片输出目录")
    ap.add_argument("--shards", default="all", help="all 或逗号分隔序号，如 00004,00005")
    ap.add_argument("--limit", type=int, default=None, help="每片最多抽取行数（调试用）")
    ap.add_argument("--workers", type=int, default=6, help="下载并发数")
    ap.add_argument("--endpoint", default=os.environ.get("HF_ENDPOINT", DEFAULT_ENDPOINT))
    args = ap.parse_args()

    os.makedirs(args.parquet_dir, exist_ok=True)
    os.makedirs(args.out_dir, exist_ok=True)

    if args.shards == "all":
        shard_nums = [f"{i:05d}" for i in range(N_SHARDS)]
    else:
        shard_nums = [s.strip() for s in args.shards.split(",") if s.strip()]

    parquet_files = [f"RegionBase-{n}-of-{N_SHARDS:05d}.parquet" for n in shard_nums]
    urls = {p: f"{args.endpoint}/datasets/{REPO}/resolve/main/data/{p}" for p in parquet_files}

    # 1) 下载（并发 + 断点续传）
    print(f"[1/2] downloading {len(parquet_files)} shards -> {args.parquet_dir}", flush=True)
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = {ex.submit(download_file, u, os.path.join(args.parquet_dir, p)): p for p, u in urls.items()}
        for fut in as_completed(futs):
            p = futs[fut]
            try:
                r = fut.result()
                print(f"  {'ok  ' if r == 0 else 'done'} {p}", flush=True)
            except Exception as e:
                print(f"  FAIL {p}: {e}", flush=True)

    # 2) 抽取
    print(f"[2/2] extracting source/edited images -> {args.out_dir}", flush=True)
    for p in sorted(parquet_files):
        path = os.path.join(args.parquet_dir, p)
        if not os.path.exists(path):
            print(f"  SKIP {p} (parquet missing)", flush=True)
            continue
        try:
            n_w, n_s, n_r = extract_shard(path, args.out_dir, args.limit)
            print(f"  {p}: {n_r} rows, wrote {n_w} images (skipped {n_s} existing)", flush=True)
        except Exception as e:
            print(f"  FAIL {p}: {e}", flush=True)

    print("all done. parquet files kept in", args.parquet_dir)


if __name__ == "__main__":
    main()
