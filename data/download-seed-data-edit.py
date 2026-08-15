#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
SEED-Data-Edit 数据集下载脚本（国内镜像版，支持 Part-1/2/3）
=========================================================
- 默认使用国内镜像 hf-mirror.com，无需访问外网（huggingface.co）。
- 纯 Python 实现，兼容 Windows / Linux / macOS。
- 自动通过清华 PyPI 镜像安装依赖（huggingface_hub / hf-transfer）。
- 支持断点续传、按 part 选择性下载、Part-1 分卷自动拼接。

数据集三部分（来自 AILab-CVC 官方 README）
------------------------------------------
  Part-1：大规模自动生成编辑数据（3.5M 对），拆成两个独立仓库：
            - SEED-Data-Edit-Part1-Openimages
            - SEED-Data-Edit-Part1-Unsplash
            （图按 2GB 分卷上传为 *.tar.gz.part-XX，下载后自动 cat 拼接）
  Part-2：真实场景编辑数据（52K 对），在仓库 SEED-Data-Edit-Part2-3 的 real_editing/
  Part-3：多轮人工标注数据（95K 对），在仓库 SEED-Data-Edit-Part2-3 的 multi_turn_editing/

用法示例
--------
# 1) 默认只下载 Part-2 到 ./SEED-Data-Edit
python download_seed_data_edit.py

# 2) 下载 Part-1（两个仓库都会下，分卷自动拼接）
python download_seed_data_edit.py --parts 1

# 3) 同时下载 Part-1 和 Part-2
python download_seed_data_edit.py --parts 1 2

# 4) 下载 Part-2 + Part-3（即整个 Part2-3 仓库，约 90GB）
python download_seed_data_edit.py --all

# 5) 指定根目录 + 拼接后顺便解压 Part-1 的 tar.gz
python download_seed_data_edit.py --parts 1 --local-dir D:/datasets/seed --extract

# 6) 只下载 Part-1 的 Unsplash 图源（跳过 Openimages）
python download_seed_data_edit.py --parts 1 --source unsplash

# 7) 目标目录是网络/并行文件系统(NFS/Lustre/GPFS)时报 EIO 锁错误？
#    先把数据下到本地磁盘，下完再自动搬过去：
python download_seed_data_edit.py --parts 1 --source unsplash \
    --staging-dir /tmp/seed_staging \
    --local-dir /data/compass/seed-data-edit/part-1/

# 8) 镜像频繁掐断大文件连接？让它自动重试、并降低并发提升成功率：
python download_seed_data_edit.py --parts 1 --source unsplash \
    --staging-dir /data/tmp/ \
    --local-dir /data/compass/seed-data-edit/part-1/ \
    --max-workers 2

环境变量（脚本已自动设置，无需手动配置）
----------------------------------------
HF_ENDPOINT                镜像地址（关键，决定走国内镜像）
"""

import os
import re
import sys
import time
import shutil
import argparse
import subprocess
from pathlib import Path
from collections import defaultdict


# ===== 可配置项 =====
DEFAULT_REPO_TYPE = "dataset"
DEFAULT_MIRROR = "https://hf-mirror.com"
DEFAULT_BASE_DIR = "./SEED-Data-Edit"
PYPI_MIRROR = "https://pypi.tuna.tsinghua.edu.cn/simple"

# 每个 part 对应若干 (repo_id, allow_patterns, 是否需要拼接分卷, 图源标签)
# allow_patterns=None 表示下载整个仓库；否则只下载匹配的文件。
# 图源标签仅 Part-1 用，配合 --source 过滤 openimages/unsplash。
PART_DEFS = {
    "1": [
        ("AILab-CVC/SEED-Data-Edit-Part1-Openimages", None, True, "openimages"),
        ("AILab-CVC/SEED-Data-Edit-Part1-Unsplash",   None, True, "unsplash"),
    ],
    "2": [
        ("AILab-CVC/SEED-Data-Edit-Part2-3", ["real_editing/*"], False, None),
    ],
    "3": [
        ("AILab-CVC/SEED-Data-Edit-Part2-3", ["multi_turn_editing/*"], False, None),
    ],
}


def log(msg):
    print(f"[SEED-DOWNLOAD] {msg}", flush=True)


def ensure_dependencies():
    """确保 huggingface_hub 与 hf-transfer 已安装，否则用国内 PyPI 镜像安装。"""
    try:
        import huggingface_hub  # noqa: F401
    except ImportError:
        log("未检测到 huggingface_hub，正在通过清华镜像安装...")
        try:
            subprocess.check_call([
                sys.executable, "-m", "pip", "install",
                "-i", PYPI_MIRROR,
                "huggingface_hub", "hf-transfer",
            ])
        except subprocess.CalledProcessError as e:
            log(f"安装失败：{e}")
            log("请手动执行：pip install -i https://pypi.tuna.tsinghua.edu.cn/simple "
                "huggingface_hub hf-transfer")
            sys.exit(1)
    else:
        try:
            import hf_transfer  # noqa: F401
        except ImportError:
            try:
                subprocess.check_call([
                    sys.executable, "-m", "pip", "install",
                    "-i", PYPI_MIRROR, "hf-transfer",
                ])
            except subprocess.CalledProcessError:
                log("hf-transfer 未安装，将使用普通下载（稍慢，不影响功能）。")


def download(repo_id, repo_type, mirror, local_dir, allow, ignore,
             max_retries, retry_delay, retry_delay_max, max_workers):
    """
    调用 huggingface_hub.snapshot_download 下载仓库。

    关键点：镜像/网络经常在中途掐断大文件连接（httpx.RemoteProtocolError）。
    snapshot_download 自带“续传”——重跑时会跳过已完成的文件、只重下未完成的。
    因此这里把 snapshot_download 包进一个**自动重试循环**，遇到任何下载异常就
    等退避时间后重跑，直到全部下完，无需人工盯着。

    max_retries: 最大重试次数，0 表示无限重试（默认）。
    retry_delay / retry_delay_max: 首退避秒数 / 退避上限秒数（指数退避）。
    max_workers: 并发下载线程数，None 表示交给 huggingface_hub 默认；
                 调小（如 1~2）能显著降低大文件被镜像掐断的概率。
    """
    os.environ["HF_ENDPOINT"] = mirror

    from huggingface_hub import snapshot_download

    local_path = Path(local_dir)
    local_path.mkdir(parents=True, exist_ok=True)

    kwargs = dict(
        repo_id=repo_id,
        repo_type=repo_type,
        local_dir=str(local_path),
    )
    if allow:
        kwargs["allow_patterns"] = allow
    if ignore:
        kwargs["ignore_patterns"] = ignore
    if max_workers is not None:
        kwargs["max_workers"] = max_workers

    log(f"开始从镜像 {mirror} 下载数据集 {repo_id} ...")
    log(f"保存目录：{local_path}")
    if allow:
        log(f"仅下载匹配：{allow}")
    if ignore:
        log(f"跳过：{ignore}")
    if max_workers is not None:
        log(f"并发下载线程数：{max_workers}")

    attempt = 0
    while True:
        try:
            path = snapshot_download(**kwargs)
            log(f"下载完成！文件位于：{path}")
            return path
        except (KeyboardInterrupt, SystemExit):
            # 用户主动中断，不要吞掉，直接退出
            raise
        except Exception as e:
            # 任何下载异常（连接被掐、超时、5xx 等）都视为可重试
            attempt += 1
            if max_retries and attempt > max_retries:
                log(f"[SEED-DOWNLOAD] 已达到最大重试次数 {max_retries}，放弃。")
                log(f"最后一次错误：{type(e).__name__}: {e}")
                raise
            wait = min(retry_delay * (2 ** (attempt - 1)), retry_delay_max)
            log(f"[SEED-DOWNLOAD] 下载被中断（第 {attempt} 次），原因：{type(e).__name__}: {e}")
            log(f"[SEED-DOWNLOAD] {wait:.0f} 秒后自动重试（已下载文件会自动续传，可忽略）...")
            time.sleep(wait)


PART_RE = re.compile(r"^(?P<base>.+)\.part-(?P<idx>[0-9A-Za-z]+)$")


def reassemble_split_files(local_dir, keep_parts=False):
    """
    把 *.tar.gz.part-XX 这类分卷拼接回完整 *.tar.gz。
    跨平台实现（不依赖 cat 命令）。支持数字或字母编号的分卷。
    """
    base_dir = Path(local_dir)
    groups = defaultdict(list)  # 拼接目标路径 -> [(排序key, 分卷路径), ...]
    for p in base_dir.rglob("*.part-*"):
        m = PART_RE.match(p.name)
        if not m:
            continue
        target = p.parent / m.group("base")
        idx = m.group("idx")
        key = int(idx) if idx.isdigit() else idx
        groups[target].append((key, p))

    if not groups:
        return

    log(f"检测到分卷文件，开始拼接（共 {len(groups)} 组）...")
    for target, items in groups.items():
        items.sort(key=lambda x: x[0])
        total = sum(p.stat().st_size for _, p in items)
        log(f"拼接 -> {target}  （{len(items)} 个分卷，约 {total / 1e9:.2f} GB）")
        with open(target, "wb") as out_f:
            for _, p in items:
                with open(p, "rb") as in_f:
                    shutil.copyfileobj(in_f, out_f)
        # 校验大小一致再删除分卷，避免误删
        if target.stat().st_size == total:
            if keep_parts:
                log(f"已保留分卷：{target.name}.part-*")
            else:
                for _, p in items:
                    p.unlink()
                log(f"已删除原始分卷以节省空间：{target.name}.part-*")
        else:
            log(f"[警告] 拼接后大小不匹配，未删除分卷，请手动检查 {target}")


def extract_targz(local_dir):
    """把目录下所有 *.tar.gz 解压（可选，默认关闭）。"""
    import tarfile
    for tgz in sorted(Path(local_dir).rglob("*.tar.gz")):
        out_dir = tgz.parent
        log(f"解压 {tgz} -> {out_dir}")
        with tarfile.open(tgz, "r:gz") as tf:
            tf.extractall(out_dir)


def build_plan(parts, custom_allow, sources=None):
    """根据所选 parts 构建下载计划：repo_id -> {allow, reassemble}。

    sources: 仅对 Part-1 生效，指定要包含的图源（openimages/unsplash）。
    """
    repos = {}
    for p in parts:
        for repo_id, allow, reassemble, source in PART_DEFS[p]:
            # Part-1 按 --source 过滤图源仓库
            if p == "1" and sources and source not in sources:
                continue
            if repo_id not in repos:
                repos[repo_id] = {"allow": set(), "reassemble": False}
            if allow:
                repos[repo_id]["allow"].update(allow)
            repos[repo_id]["reassemble"] = repos[repo_id]["reassemble"] or reassemble
    # 用户自定义 allow 时，统一覆盖所有仓库的过滤规则
    if custom_allow:
        for spec in repos.values():
            spec["allow"] = set(custom_allow)
    return repos


def parse_args():
    p = argparse.ArgumentParser(
        description="通过国内镜像下载 SEED-Data-Edit 数据集（兼容 Windows/Linux）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("--parts", nargs="+", default=["2"],
                   choices=["1", "2", "3"],
                   help="要下载的部分：1=Part-1, 2=Part-2, 3=Part-3；可组合如 '1 2'。默认 2")
    p.add_argument("--all", action="store_true",
                   help="下载 Part-2 + Part-3（即整个 SEED-Data-Edit-Part2-3 仓库，约 90GB）")
    p.add_argument("--source", nargs="+", default=None,
                   choices=["openimages", "unsplash"],
                   help="仅对 Part-1 生效：选择图源仓库 openimages / unsplash（默认两个都下）")
    p.add_argument("--mirror", default=DEFAULT_MIRROR, help="国内镜像地址")
    p.add_argument("--local-dir", default=DEFAULT_BASE_DIR,
                   help="最终根目录，各 part 按仓库名存入子目录")
    p.add_argument("--staging-dir", default=None,
                   help="中转目录（建议放在本地磁盘）。先把数据下到这里，"
                        "完成后再搬到 --local-dir。用于绕过网络/并行文件系统"
                        "上的文件锁 EIO 错误（NFS/Lustre/GPFS 等）。")
    p.add_argument("--allow", nargs="*", default=None,
                   help="自定义仅下载匹配通配符的文件（覆盖按 part 的规则）")
    p.add_argument("--ignore", nargs="*", default=None,
                   help="跳过的文件通配符（可多个）")
    p.add_argument("--no-reassemble", action="store_true",
                   help="关闭 Part-1 分卷自动拼接（默认开启）")
    p.add_argument("--keep-parts", action="store_true",
                   help="拼接后保留原始 .part-* 分卷文件（默认删除以省空间）")
    p.add_argument("--extract", action="store_true",
                   help="拼接完成后自动解压 Part-1 的 .tar.gz（默认关闭）")
    p.add_argument("--max-retries", type=int, default=0,
                   help="下载中断后最大自动重试次数；0=无限重试（默认）。"
                        "镜像常掐断大文件连接，建议保持默认，让其自己续传")
    p.add_argument("--retry-delay", type=int, default=15,
                   help="首次重试前的等待秒数（指数退避起点，默认 15）")
    p.add_argument("--retry-delay-max", type=int, default=600,
                   help="重试等待秒数的上限（默认 600，即最多等 10 分钟）")
    p.add_argument("--max-workers", type=int, default=None,
                   help="并发下载线程数（默认交给 huggingface_hub）。"
                        "大文件频繁被掐断时，可设 1 或 2 降低并发以提升成功率")
    return p.parse_args()


def main():
    args = parse_args()
    ensure_dependencies()

    if args.all:
        parts = ["2", "3"]
    else:
        parts = args.parts

    if args.source and "1" not in parts:
        log("[提示] --source 仅对 Part-1 生效，当前未选择 Part-1，已忽略。")

    plan = build_plan(parts, args.allow, sources=args.source)

    log(f"下载计划：Part-{ '/'.join(parts) }，共 {len(plan)} 个仓库")
    for repo_id, spec in plan.items():
        repo_name = repo_id.split("/")[-1]
        final_dir = os.path.join(args.local_dir, repo_name)
        # 若指定中转目录（通常在本地磁盘），先下到 staging，再搬到最终目录，
        # 避免 HF 在 --local-dir 上建 .cache 锁文件时，在网络/并行文件系统上报 EIO。
        work_dir = os.path.join(args.staging_dir, repo_name) if args.staging_dir else final_dir

        allow = sorted(spec["allow"]) if spec["allow"] else None
        download(
            repo_id=repo_id,
            repo_type=DEFAULT_REPO_TYPE,
            mirror=args.mirror,
            local_dir=work_dir,
            allow=allow,
            ignore=args.ignore,
            max_retries=args.max_retries,
            retry_delay=args.retry_delay,
            retry_delay_max=args.retry_delay_max,
            max_workers=args.max_workers,
        )
        if spec["reassemble"] and not args.no_reassemble:
            reassemble_split_files(work_dir, keep_parts=args.keep_parts)
            if args.extract:
                extract_targz(work_dir)

        if args.staging_dir:
            log(f"将 {work_dir} 搬运到 {final_dir} ...")
            os.makedirs(os.path.dirname(final_dir), exist_ok=True)
            if os.path.exists(final_dir):
                shutil.rmtree(final_dir)
            shutil.move(work_dir, final_dir)
            log(f"搬运完成：{final_dir}")

    log("全部完成。")


if __name__ == "__main__":
    main()
