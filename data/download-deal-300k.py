#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从国内镜像下载 HuggingFace 数据集 DEAL-300K (FlyHorseJ/DEAL-300K)

实现说明:
  本脚本用纯 Python 标准库（无第三方依赖）+ 完整跟随 HTTP 重定向 + Range 断点续传。
  原因: 新版 huggingface_hub 只跟随"相对重定向"，而 hf-mirror.com 的 /resolve 端点现在
  对 LFS 文件返回 308 裸重定向到 huggingface.co（不带 X-Repo-Commit 头），
  导致 hf_hub_download() 取不到 commit hash 而报错。直接用 urllib 跟随完整重定向链
  (hf-mirror -> huggingface.co -> CDN) 即可正常下载。

特性:
  - 默认走国内镜像 https://hf-mirror.com（--endpoint 可改）
  - 断点续传：中断后重跑，已下载部分保留（.part 临时文件 + HTTP Range 请求）
  - 多线程并发下载
  - 跨平台（Windows / Linux / macOS 通用，无第三方依赖）

数据集构成（共约 12.07 GB，74 个文件）:
  train-00000-of-00067.parquet ... train-00066-of-00067.parquet  训练集（67 个分片，约 178 MB/个）
  val-00000-of-00001.parquet                                     验证集
  test-00000-of-00002.parquet / test-00001-of-00002.parquet     测试集
  human-verifed-data.zip / train_manual.zip                      人工标注数据（注意原文件名拼写就是 verifed）

用法示例:
  python download_deal300k.py --dry-run                              # 只看文件清单，不下载
  python download_deal300k.py                                        # 下载全部文件
  python download_deal300k.py --include train --max-workers 8        # 只下训练集
  python download_deal300k.py --include .zip                         # 只下 zip 标注文件
  python download_deal300k.py --exclude train                        # 只下 train 之外的文件
  python download_deal300k.py --output D:/data/deal300k              # 指定输出目录
"""

import argparse
import json
import os
import sys
import threading
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

DEFAULT_ENDPOINT = "https://hf-mirror.com"
REPO_ID = "FlyHorseJ/DEAL-300K"
IGNORE_FILES = {".gitattributes", "README.md"}
CHUNK_SIZE = 256 * 1024  # 256 KB
UA = "DEAL-300K-downloader/1.0"


def http_get(url, headers=None, timeout=180):
    """发 GET 请求，返回 response。urllib 会自动跟随完整重定向链。"""
    req = urllib.request.Request(url, headers=headers or {})
    req.add_header("User-Agent", UA)
    return urllib.request.urlopen(req, timeout=timeout)


def list_files(endpoint, repo):
    """从镜像 API 获取仓库文件清单及大小，返回 [(path, size), ...]。"""
    api = f"{endpoint}/api/datasets/{repo}/tree/main?recursive=true"
    with http_get(api, timeout=60) as r:
        data = json.loads(r.read().decode("utf-8"))
    files = []
    for item in data:
        path = item.get("path")
        if path and path not in IGNORE_FILES:
            files.append((path, int(item.get("size") or 0)))
    return files


def human_size(num):
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if num < 1024 or unit == "TB":
            return f"{num:.1f} {unit}"
        num /= 1024.0
    return f"{num:.1f} TB"


def filter_files(files, include, exclude):
    if include:
        files = [f for f in files if any(k in f[0] for k in include)]
    if exclude:
        files = [f for f in files if not any(k in f[0] for k in exclude)]
    return files


def is_done(relpath, size, output_dir):
    target = os.path.join(output_dir, relpath)
    if not os.path.exists(target):
        return False
    return (not size) or os.path.getsize(target) == size


def download_file(endpoint, repo, relpath, size, output_dir):
    """下载单个文件，支持断点续传。返回 (relpath, ok, msg)。"""
    target = os.path.join(output_dir, relpath)
    part = target + ".part"

    # 已完整存在 -> 跳过
    if is_done(relpath, size, output_dir):
        return relpath, True, "已存在，跳过"

    # 目标文件存在但大小不符 -> 视为损坏，删除后重下
    if os.path.exists(target):
        os.remove(target)

    url = f"{endpoint}/datasets/{repo}/resolve/main/{urllib.parse.quote(relpath)}"
    existing = os.path.getsize(part) if os.path.exists(part) else 0
    headers = {"Range": f"bytes={existing}-"} if existing else {}

    try:
        with http_get(url, headers=headers) as r:
            status = r.status
            if status == 206:
                mode = "ab"  # 断点续传，追加
            elif status == 200:
                mode = "wb"  # 服务器忽略 Range，从头写
            elif status == 416:
                # Range 超出文件末尾，说明 .part 已完整
                os.replace(part, target)
                return relpath, True, "续传完成"
            else:
                return relpath, False, f"HTTP {status}"

            parent = os.path.dirname(target)
            if parent:
                os.makedirs(parent, exist_ok=True)
            with open(part, mode) as f:
                while True:
                    chunk = r.read(CHUNK_SIZE)
                    if not chunk:
                        break
                    f.write(chunk)
    except Exception as e:  # noqa: BLE001
        return relpath, False, str(e)

    # 校验最终大小
    if size and os.path.getsize(part) != size:
        return relpath, False, f"大小不符(本地 {os.path.getsize(part)} vs 预期 {size})"

    os.replace(part, target)
    return relpath, True, "完成"


def main():
    parser = argparse.ArgumentParser(
        description="从国内镜像下载 DEAL-300K 数据集（默认 https://hf-mirror.com）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--repo", default=REPO_ID, help="HuggingFace 数据集 ID")
    parser.add_argument(
        "--output",
        default=os.path.join(os.getcwd(), "DEAL-300K"),
        help="下载输出目录",
    )
    parser.add_argument(
        "--endpoint", default=DEFAULT_ENDPOINT, help="镜像端点（默认 hf-mirror.com）"
    )
    parser.add_argument(
        "--include",
        nargs="*",
        default=[],
        help="只下载文件名包含这些子串的文件（可多个，如 train .zip）",
    )
    parser.add_argument(
        "--exclude", nargs="*", default=[], help="跳过文件名包含这些子串的文件"
    )
    parser.add_argument("--max-workers", type=int, default=4, help="并发下载线程数")
    parser.add_argument("--dry-run", action="store_true", help="只列出文件清单，不下载")
    args = parser.parse_args()

    os.makedirs(args.output, exist_ok=True)

    print(f"[镜像端点] {args.endpoint}")
    print(f"[仓库] {args.repo}")
    print(f"[输出目录] {args.output}")

    try:
        files = list_files(args.endpoint, args.repo)
    except Exception as e:  # noqa: BLE001
        sys.exit(f"获取文件清单失败: {e}（请确认镜像可达，或改用 --endpoint）")

    files = filter_files(files, args.include, args.exclude)
    if not files:
        print("没有匹配的文件，请检查 --include / --exclude 参数。")
        return

    total = sum(s for _, s in files)
    print(f"\n待下载 {len(files)} 个文件，总大小约 {human_size(total)}\n")
    for p, s in files:
        mark = "[已存在]" if is_done(p, s, args.output) else "        "
        print(f"  {mark} {p}  ({human_size(s)})")

    if args.dry_run:
        print("\n[dry-run] 仅列出清单，未实际下载。")
        return

    todo = [
        f for f in files if not is_done(f[0], f[1], args.output)
    ]
    if not todo:
        print("\n所有文件均已下载完成。")
        return

    print(f"\n开始下载 {len(todo)} 个文件（支持断点续传，中断后重跑即可）...\n")

    # 可选进度条：装了 tqdm 就用，没有就用简单计数
    try:
        from tqdm import tqdm

        bar = tqdm(total=len(todo), unit="file", desc="下载")
    except ImportError:
        tqdm = None
        bar = None

    failed = []
    lock = threading.Lock()
    completed = 0

    def run(item):
        return download_file(args.endpoint, args.repo, item[0], item[1], args.output)

    if args.max_workers <= 1:
        for item in todo:
            relpath, ok, msg = run(item)
            with lock:
                completed += 1
                if bar is not None:
                    bar.update(1)
                    bar.set_postfix_str(relpath)
                else:
                    print(f"  [{completed}/{len(todo)}] {relpath}: {msg}")
            if not ok:
                failed.append(relpath)
    else:
        with ThreadPoolExecutor(max_workers=args.max_workers) as pool:
            futures = {pool.submit(run, item): item for item in todo}
            for fut in as_completed(futures):
                relpath, ok, msg = fut.result()
                with lock:
                    completed += 1
                    if bar is not None:
                        bar.update(1)
                        bar.set_postfix_str(relpath)
                    else:
                        print(f"  [{completed}/{len(todo)}] {relpath}: {msg}")
                if not ok:
                    failed.append(relpath)

    if bar is not None:
        bar.close()

    print("\n===== 下载完成 =====")
    if failed:
        print(f"以下 {len(failed)} 个文件失败（重跑脚本即可续传）：")
        for p in failed:
            print(f"  - {p}")
        sys.exit(1)
    else:
        print(f"全部 {len(todo)} 个文件已保存到: {args.output}")


if __name__ == "__main__":
    main()
