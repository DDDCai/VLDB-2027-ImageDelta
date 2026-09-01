#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
download_imagepulsev2.py

从 hf-mirror 下载 DiffSynth-Studio / ImagePulseV2-Edit-<Name> 系列数据集，
并自动从每个分片压缩包中仅提取图片文件（png/jpg/jpeg/webp/bmp/gif/tif）到指定文件夹。

用法示例：
    python download_imagepulsev2.py HumanFace
    python download_imagepulsev2.py HumanFace --out D:/data/humanface_images --yes
    python download_imagepulsev2.py HumanFace --list          # 只列出分片，不下载
    python download_imagepulsev2.py Style --resume --max-shards 3

数据集结构（以 ImagePulseV2-Edit-<Name> 为准）：
    data/<shard_id>.tar.gz      # 每个分片一个 tar.gz，内部含图片与 json 元数据
    metadata/<shard_id>.jsonl   # 每张图的编辑指令等元数据（本脚本不下载）
    内部图片路径形如 <shard_id>/<image_id>.png

仅提取图片：脚本只落地图片文件，忽略 json 元数据，避免冗余磁盘占用。
"""

import argparse
import json
import os
import shutil
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

# --------------------------------------------------------------------------- #
# 常量配置
# --------------------------------------------------------------------------- #
DEFAULT_BASE = os.environ.get("HF_ENDPOINT", "https://hf-mirror.com")
REPO_ORG = "DiffSynth-Studio"
REPO_PREFIX = "ImagePulseV2-Edit"

# ImagePulseV2 的 Edit 系列已知子集（用于报错提示）
KNOWN_EDIT_SUBSETS = [
    "HumanFace", "Style", "AddRemove", "Change", "Clothes", "Inpaint",
    "Crop", "Light", "Structure", "Angle", "Merge", "Background",
    "Pose", "Upscale",
]

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".gif", ".tif", ".tiff"}

UA = "imagepulsev2-downloader/1.0"

CHUNK = 1 << 20  # 1 MiB


# --------------------------------------------------------------------------- #
# 工具函数
# --------------------------------------------------------------------------- #
def eprint(*args, **kwargs):
    print(*args, **kwargs, file=sys.stderr, flush=True)


def human_size(n: int) -> str:
    n = float(n)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or unit == "TB":
            return f"{n:.2f}{unit}" if unit != "B" else f"{int(n)}B"
        n /= 1024
    return f"{n:.2f}TB"


def build_repo(name: str) -> str:
    return f"{REPO_ORG}/{REPO_PREFIX}-{name}"


def api_tree_url(repo: str, path: str) -> str:
    return f"{DEFAULT_BASE}/api/datasets/{repo}/tree/main/{path}"


def resolve_url(repo: str, path: str) -> str:
    return f"{DEFAULT_BASE}/datasets/{repo}/resolve/main/{path}"


def http_json(url: str):
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=60) as resp:
        return json.load(resp)


def is_image(name: str) -> bool:
    return Path(name).suffix.lower() in IMAGE_EXTS


def is_archive(name: str) -> bool:
    low = name.lower()
    return low.endswith((".tar.gz", ".tgz", ".tar", ".zip"))


# --------------------------------------------------------------------------- #
# 分片列表
# --------------------------------------------------------------------------- #
def list_shards(repo: str):
    """返回 data/ 目录下的压缩包分片列表，按文件名排序。"""
    entries = http_json(api_tree_url(repo, "data"))
    shards = []
    for e in entries:
        if e.get("type") != "file":
            continue
        path = e["path"]
        if is_archive(path):
            shards.append({"path": path, "size": int(e.get("size", 0))})
    shards.sort(key=lambda x: x["path"])
    return shards


# --------------------------------------------------------------------------- #
# 下载（HTTP Range 断点续传 + 进度 + 重试）
# --------------------------------------------------------------------------- #
def download_file(url: str, dest: str, size_hint: int, retries: int = 5) -> bool:
    """下载到 dest，支持断点续传。

    数据先写入 dest + '.part'，全部完成后改名 dest；中断后重试或重跑
    会自动从已下载部分继续，避免整片重下。
    """
    part = dest + ".part"
    for attempt in range(1, retries + 1):
        try:
            done = os.path.getsize(part) if os.path.exists(part) else 0
            headers = {"User-Agent": UA}
            if done > 0:
                headers["Range"] = f"bytes={done}-"
            req = urllib.request.Request(url, headers=headers)
            with urllib.request.urlopen(req, timeout=120) as resp:
                if done > 0 and resp.status != 206:
                    # 服务器不支持 Range，从零重新下载
                    done = 0
                total = done + int(resp.headers.get("Content-Length")
                                   or size_hint or 0)
                last = 0.0
                with open(part, "wb" if done == 0 else "ab") as f:
                    while True:
                        chunk = resp.read(CHUNK)
                        if not chunk:
                            break
                        f.write(chunk)
                        done += len(chunk)
                        now = time.time()
                        if total and now - last >= 1.0:
                            last = now
                            pct = done / total * 100
                            eprint(f"\r    下载中 {done / 1048576:8.1f}MB / "
                                   f"{total / 1048576:8.1f}MB ({pct:5.1f}%)",
                                   end="")
                if total and done != total:
                    raise OSError(f"下载字节数不匹配：{done} != {total}")
            if total:
                eprint("\r    " + " " * 60, end="")
                eprint(f"\r    已下载 {done / 1048576:.1f}MB", end="")
            os.replace(part, dest)
            return True
        except (urllib.error.URLError, urllib.error.HTTPError,
                ConnectionError, TimeoutError, OSError) as exc:
            eprint(f"\n    下载失败（第 {attempt}/{retries} 次）：{exc}")
            if attempt < retries:
                time.sleep(2 * attempt)
            else:
                return False
    return False


# --------------------------------------------------------------------------- #
# 提取图片
# --------------------------------------------------------------------------- #
def extract_images(archive_path: str, out_dir: str, shard_id: str,
                   keep_structure: bool):
    """从 archive 中仅提取图片，返回 (提取数, 写入字节, 冲突数)。

    优先按 tar 处理（r:* 自动识别 gzip/bz2/xz 压缩），失败则回退 zip。
    按内容识别而非扩展名，因此临时文件改名也不会导致识别失败。
    """
    count = 0
    written = 0
    collisions = 0
    os.makedirs(out_dir, exist_ok=True)

    tar_based = True
    try:
        handle = tarfile.open(archive_path, "r:*")
    except (tarfile.ReadError, tarfile.CompressionError, OSError):
        try:
            handle = zipfile.ZipFile(archive_path, "r")
            tar_based = False
        except (zipfile.BadZipFile, OSError) as exc:
            eprint(f"    无法识别压缩格式 {Path(archive_path).name}：{exc}")
            return 0, 0, 0

    try:
        if tar_based:
            members = (m for m in handle if m.isfile())
        else:
            members = (m for m in handle.infolist() if not m.is_dir())

        for member in members:
            name = member.name if tar_based else member.filename
            if not is_image(name):
                continue

            fname = Path(name).name
            if keep_structure:
                rel = name.replace("\\", "/")
            else:
                rel = fname

            dest = os.path.join(out_dir, rel)
            if os.path.exists(dest):
                collisions += 1
                stem, ext = os.path.splitext(fname)
                dest = os.path.join(out_dir, f"{shard_id}_{stem}{ext}")

            parent = os.path.dirname(dest)
            if parent:
                os.makedirs(parent, exist_ok=True)

            src = handle.extractfile(member) if tar_based \
                else handle.open(member, "r")
            if src is None:
                continue
            try:
                with open(dest, "wb") as f:
                    shutil.copyfileobj(src, f)
            finally:
                src.close()

            written += os.path.getsize(dest)
            count += 1
    finally:
        handle.close()

    return count, written, collisions


# --------------------------------------------------------------------------- #
# 主流程
# --------------------------------------------------------------------------- #
def main():
    global DEFAULT_BASE
    ap = argparse.ArgumentParser(
        description="从 hf-mirror 下载 ImagePulseV2-Edit 数据集并仅提取图片。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("dataset", nargs="?", default=None,
                    help=f"数据集名称，如 HumanFace。可选值：{', '.join(KNOWN_EDIT_SUBSETS)}")
    ap.add_argument("--out", default=None, help="图片输出文件夹（默认 ./images_<Name>）")
    ap.add_argument("--list", action="store_true", help="只列出分片与总大小，不下载")
    ap.add_argument("--yes", "-y", action="store_true", help="跳过下载确认")
    ap.add_argument("--resume", action="store_true", help="跳过已处理的分片")
    ap.add_argument("--max-shards", type=int, default=0, help="最多处理 N 个分片（0=全部）")
    ap.add_argument("--keep-structure", action="store_true",
                    help="保留 <shard_id>/<image_id>.png 层级；默认拍平到单一文件夹")
    ap.add_argument("--base", default=DEFAULT_BASE,
                    help="镜像地址（默认 https://hf-mirror.com）")
    args = ap.parse_args()

    DEFAULT_BASE = args.base.rstrip("/")

    # 交互式询问数据集名
    name = args.dataset
    if not name:
        name = input("请输入要下载的数据集名称（如 HumanFace）：").strip()
    if not name:
        eprint("未指定数据集名称，退出。")
        sys.exit(1)

    repo = build_repo(name)

    # 列分片
    eprint(f"正在查询数据集 {repo} 的分片列表 ...")
    try:
        shards = list_shards(repo)
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            eprint(f"未找到数据集 {repo}。")
            eprint("ImagePulseV2-Edit 系列已知子集：")
            eprint("  " + ", ".join(KNOWN_EDIT_SUBSETS))
            sys.exit(1)
        raise

    if not shards:
        eprint("data/ 目录下没有找到压缩包分片。")
        sys.exit(1)

    total_size = sum(s["size"] for s in shards)
    eprint(f"共 {len(shards)} 个分片，总大小约 {human_size(total_size)}。")

    if args.list:
        for s in shards:
            eprint(f"  {s['path']:<45} {human_size(s['size']):>10}")
        eprint("仅列出分片，未下载（去掉 --list 即可开始下载）。")
        return

    if args.max_shards > 0:
        shards = shards[: args.max_shards]
        eprint(f"按 --max-shards 只处理前 {len(shards)} 个分片。")

    # 输出目录
    out_dir = args.out or os.path.join(os.getcwd(), f"images_{name}")
    os.makedirs(out_dir, exist_ok=True)
    done_dir = os.path.join(out_dir, ".done")
    tmp_dir = os.path.join(out_dir, ".tmp")

    eprint(f"图片将输出到：{out_dir}")
    eprint(f"预计下载 {len(shards)} 个分片，共约 {human_size(sum(s['size'] for s in shards))}。")

    if not args.yes:
        ans = input("是否继续下载？[Y/n] ").strip().lower()
        if ans and ans not in ("y", "yes"):
            eprint("已取消。")
            return

    os.makedirs(done_dir, exist_ok=True)
    os.makedirs(tmp_dir, exist_ok=True)
    # 清理上次中断运行遗留的临时文件
    for f in os.listdir(tmp_dir):
        try:
            os.remove(os.path.join(tmp_dir, f))
        except OSError:
            pass

    grand_images = 0
    grand_bytes = 0
    grand_collisions = 0
    failed = []

    for i, shard in enumerate(shards, 1):
        path = shard["path"]
        orig_name = Path(path).name          # 如 1770727528474713020.tar.gz
        shard_id = orig_name
        for suf in (".tar.gz", ".tgz", ".tar", ".zip"):  # 去掉完整压缩包后缀
            if orig_name.lower().endswith(suf):
                shard_id = orig_name[: -len(suf)]
                break
        marker = os.path.join(done_dir, shard_id + ".done")

        if args.resume and os.path.exists(marker):
            eprint(f"[{i}/{len(shards)}] 跳过已处理分片 {shard_id}")
            continue

        eprint(f"[{i}/{len(shards)}] 分片 {shard_id} "
               f"({human_size(shard['size'])})")

        # 磁盘空间检查
        free = shutil.disk_usage(out_dir).free
        need = shard["size"] * 2.5
        if free < need:
            eprint(f"    磁盘空间不足：需要约 {human_size(int(need))}，"
                   f"可用 {human_size(free)}。")
            failed.append(shard_id)
            continue

        # 下载到临时文件（保留原扩展名，便于 tarfile/zipfile 识别）
        tmp_file = os.path.join(tmp_dir, orig_name)
        url = resolve_url(repo, path)
        if not download_file(url, tmp_file, shard["size"]):
            eprint(f"\n    分片 {shard_id} 下载失败，跳过。")
            failed.append(shard_id)
            continue

        # 提取图片
        try:
            n, nb, nc = extract_images(tmp_file, out_dir, shard_id,
                                       args.keep_structure)
        except (tarfile.TarError, zipfile.BadZipFile, OSError) as exc:
            eprint(f"    解压失败：{exc}")
            failed.append(shard_id)
            n = nb = nc = 0

        # 清理临时文件
        try:
            os.remove(tmp_file)
        except OSError:
            pass

        grand_images += n
        grand_bytes += nb
        grand_collisions += nc
        eprint(f"\n    提取 {n} 张图片（{human_size(nb)}）")
        if nc:
            eprint(f"    （{nc} 个重名文件已加 shard 前缀）")
        if n > 0:
            with open(marker, "w", encoding="utf-8") as f:
                f.write(f"{shard_id}\t{n}\t{nb}\n")

    # 清理临时目录
    try:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    except OSError:
        pass

    eprint("\n" + "=" * 60)
    eprint(f"完成。共提取 {grand_images} 张图片，"
           f"占用 {human_size(grand_bytes)}。")
    eprint(f"输出目录：{out_dir}")
    if grand_collisions:
        eprint(f"重名冲突：{grand_collisions}（已自动加 shard 前缀）")
    if failed:
        eprint(f"失败分片（{len(failed)} 个）：{', '.join(failed)}")
        eprint("可使用 --resume 重跑以补下这些分片。")
    eprint("=" * 60)


if __name__ == "__main__":
    main()
