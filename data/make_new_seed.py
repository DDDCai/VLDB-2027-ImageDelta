#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_new_seed.py

构建 seed-data-edit 的 ~1000 张代表性子集 (new_seed), 用于替代
tiny_datasets/seed-data-edit 的"整群抽样"版本。

为什么不用旧规则
----------------
旧规则 (make_tiny_dataset.py 的 seed-data-edit) 是"整目录原样复制"一个
session, 属于整群抽样: 只覆盖 90 个 session 中的 1 个, 且完全不含
real_editing (103220 张, 占全集张数一半)。实测 session 级整体压缩率在
34.65%~100% 之间波动 (σ≈20pt), 单 session 无法代表全集, 会让 tiny 的
指标偏移到 70.44% (全集约 60%)。

本脚本的抽样规则
----------------
两个来源, 各自保持源目录的相对路径, 合起来 ~1000 张:

1) multi_turn_editing/images/data/<session>/Data/<组>/
   以"组"(一张原图 + 它的全部 edit)为最小抽样单元, 整组复制, 不拆散
   —— 组是 compass 差量链的天然单元, 拆开会破坏链结构。
   抽样概率 ∝ 组内字节数 (等价于"按图等概率抽 + 取整组"), 因此样本在
   字节口径上对全集无偏; 大 session 的组多, 自然被多抽, 小 session
   也不会被排除。
2) real_editing/images/images/<id>_0.jpg + <id>_1.jpg
   以"对"(id)为单元整对复制, 抽 243 对 = 486 张。
   该部分在全集里占 50.5% 张数但只有 5.4% 字节 (单张仅 ~26KB)。

配额 (总数对齐旧 tiny 子集的 1015 张):
   multi_turn  105 组 = 529 张 ≈ 308 MB
   real_editing 243 对 = 486 张 ≈ 12 MB
   -> 合计 1015 张; real_editing 字节占比 ≈ 3.6% (全集 5.4%),
      张数占比 47.9% (全集 50.5%)

用法示例:
    # 构建 (目标 ~/data/tiny_datasets/new_seed, 已存在且非空需 --force)
    python3 data/make_new_seed.py --force

    # 只看选中清单, 不写盘
    python3 data/make_new_seed.py --dry-run

    # 换随机种子 / 调整配额
    python3 data/make_new_seed.py --force --seed 7 --multi-groups 120 --real-pairs 240

说明:
    - 固定随机种子 (默认 42) 保证结果可复现; 抽样单元先按相对路径排序,
      再在排序后的列表中抽样, 与文件系统遍历顺序无关。
    - 默认复制文件 (保留 mtime); --symlink 改为软链接 (省空间)。
    - 构建记录写到 <输出根>/.sample_info (非图片, 实验脚本扫描时忽略)。
"""

import argparse
import math
import os
import random
import shutil
import sys
import time
from pathlib import Path

DATA_ROOT = Path.home() / "data"
DEFAULT_SRC = DATA_ROOT / "seed-data-edit"
DEFAULT_OUT = DATA_ROOT / "tiny_datasets" / "new_seed"

MT_SUB = Path("multi_turn_editing/images/data")
RE_SUB = Path("real_editing/images/images")
EXTS = {".jpg", ".jpeg"}
INFO_NAME = ".sample_info"

# 默认配额 (按字节构成与全集对齐反推, 见文件头注释)
DEFAULT_MULTI_GROUPS = 105
DEFAULT_REAL_PAIRS = 243
DEFAULT_SEED = 42


# ============================================================
#  抽样单元收集
# ============================================================

def list_multi_groups(src_root: Path):
    """列出 multi_turn_editing 下所有"组"单元。

    返回 [(相对源根的目录, [文件...], 字节数, session名), ...],
    按 (session, 组名) 排序, 保证抽样与遍历顺序无关。
    """
    base = src_root / MT_SUB
    if not base.is_dir():
        sys.exit(f"错误: 找不到 multi_turn_editing 目录: {base}")

    groups = []
    for sess in sorted(p for p in base.iterdir() if p.is_dir()):
        data_dir = sess / "Data"
        if not data_dir.is_dir():
            continue
        for g in sorted(p for p in data_dir.iterdir() if p.is_dir()):
            files = sorted(p for p in g.iterdir()
                           if p.is_file() and p.suffix.lower() in EXTS)
            if not files:
                continue
            size = sum(f.stat().st_size for f in files)
            groups.append((g.relative_to(src_root), files, size, sess.name))
    if not groups:
        sys.exit(f"错误: {base} 下没有可用的图片组")
    return groups


def list_real_pairs(src_root: Path):
    """列出 real_editing 下所有成对的 (id_0, id_1) 单元。

    返回 [(相对源根的目录, [文件...], 字节数, id), ...], 只保留 _0/_1 齐全
    的 id, 按 id 排序。
    """
    base = src_root / RE_SUB
    if not base.is_dir():
        sys.exit(f"错误: 找不到 real_editing 目录: {base}")

    by_id = {}
    for p in base.iterdir():
        if not p.is_file() or p.suffix.lower() not in EXTS:
            continue
        stem = p.stem  # <id>_0 / <id>_1
        if not (stem.endswith("_0") or stem.endswith("_1")):
            continue
        by_id.setdefault(stem[:-2], {}).setdefault(stem[-1], p)

    pairs = []
    for rid in sorted(by_id):
        parts = by_id[rid]
        if "0" not in parts or "1" not in parts:
            continue
        files = [parts["0"], parts["1"]]
        pairs.append((base.relative_to(src_root), files,
                      sum(f.stat().st_size for f in files), rid))
    if not pairs:
        sys.exit(f"错误: {base} 下没有成对的图片")
    return pairs


# ============================================================
#  按权重不放回抽样
# ============================================================

def weighted_sample(rng: random.Random, items: list, weights: list, k: int) -> list:
    """按权重不放回抽 k 个 (Efraimidis-Spirakis: key = u^(1/w), 取 top-k)。

    比逐次累积和 + 重扫快得多 (O(n log n)), 且严格等价于按权重不放回
    概率抽样。权重为字节数。
    """
    if k >= len(items):
        return list(items)
    keyed = []
    for it, w in zip(items, weights):
        # E-S: key = u^(1/w), 取最大的 k 个。取对数 key = log(u)/w, 越大
        # 越优先 (u 越接近 1、w 越大, key 越接近 0)。用对数避免下溢。
        u = max(rng.random(), 1e-12)
        keyed.append((math.log(u) / max(w, 1), it))
    keyed.sort(key=lambda t: t[0], reverse=True)
    return [it for _, it in keyed[:k]]


# ============================================================
#  落盘
# ============================================================

def copy_unit(src_file: Path, src_root: Path, out_root: Path, symlink: bool) -> None:
    rel = src_file.relative_to(src_root)
    dst = out_root / rel
    dst.parent.mkdir(parents=True, exist_ok=True)
    if symlink:
        if dst.is_symlink() or dst.exists():
            dst.unlink()
        os.symlink(src_file, dst)
    else:
        shutil.copy2(src_file, dst)


def write_info(out_root: Path, src_root: Path, args, stats: dict) -> None:
    total_imgs = stats["multi_imgs"] + stats["real_imgs"]
    total_bytes = stats["multi_bytes"] + stats["real_bytes"]
    with (out_root / INFO_NAME).open("w", encoding="utf-8") as f:
        f.write("# make_new_seed.py 构建记录\n")
        f.write("dataset=new_seed (seed-data-edit 代表性子集)\n")
        f.write(f"source={src_root}\n")
        f.write(
            "rule=分层抽样: multi_turn_editing 以'组'为单元按字节加权抽 "
            f"{args.multi_groups} 组 (整组复制, 不拆链); "
            f"real_editing 以'(id_0,id_1)对'为单元随机抽 {args.real_pairs} 对; "
            f"随机种子 {args.seed}\n"
        )
        f.write(f"count={total_imgs}\n")
        f.write(f"count[multi_turn_editing]={stats['multi_imgs']}\n")
        f.write(f"available[multi_turn_editing]={stats['multi_avail_imgs']}\n")
        f.write(f"groups[multi_turn_editing]={args.multi_groups}\n")
        f.write(f"available_groups[multi_turn_editing]={stats['multi_avail_groups']}\n")
        f.write(f"sessions[multi_turn_editing]={stats['multi_sessions']}\n")
        f.write(f"available_sessions[multi_turn_editing]={stats['multi_avail_sessions']}\n")
        f.write(f"count[real_editing]={stats['real_imgs']}\n")
        f.write(f"available[real_editing]={stats['real_avail_imgs']}\n")
        f.write(f"pairs[real_editing]={args.real_pairs}\n")
        f.write(f"available_pairs[real_editing]={stats['real_avail_pairs']}\n")
        f.write(f"bytes_total={total_bytes}\n")
        f.write(f"bytes[multi_turn_editing]={stats['multi_bytes']}\n")
        f.write(f"bytes[real_editing]={stats['real_bytes']}\n")
        f.write(f"byte_share[real_editing]={stats['real_bytes'] / max(total_bytes, 1):.4f}\n")
        f.write(f"seed={args.seed}\n")
        f.write(f"mode={'symlink' if args.symlink else 'copy'}\n")
        f.write(f"created={time.strftime('%Y-%m-%d %H:%M:%S')}\n")
        f.write(
            f"reproduce=python3 data/make_new_seed.py --force --seed {args.seed} "
            f"--multi-groups {args.multi_groups} --real-pairs {args.real_pairs}\n"
        )


def main() -> None:
    parser = argparse.ArgumentParser(
        description="构建 seed-data-edit 的分层抽样代表性子集 (~1000 张)",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("-s", "--source", default=str(DEFAULT_SRC), help="源数据集根目录")
    parser.add_argument("-o", "--output", default=str(DEFAULT_OUT), help="输出目录 (数据集根)")
    parser.add_argument("--multi-groups", type=int, default=DEFAULT_MULTI_GROUPS,
                        help="multi_turn_editing 抽取的组数")
    parser.add_argument("--real-pairs", type=int, default=DEFAULT_REAL_PAIRS,
                        help="real_editing 抽取的 (id_0,id_1) 对数")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help="随机种子")
    parser.add_argument("--symlink", action="store_true", help="用软链接代替复制")
    parser.add_argument("--force", action="store_true",
                        help="输出目录已存在且非空时删除后重建")
    parser.add_argument("--dry-run", action="store_true", help="只统计并打印清单, 不写盘")
    args = parser.parse_args()

    src_root = Path(args.source).expanduser().resolve()
    out_root = Path(args.output).expanduser().resolve()
    if not src_root.is_dir():
        sys.exit(f"错误: 源数据集目录不存在: {src_root}")
    if out_root.parent == out_root or out_root == Path.home().resolve():
        sys.exit(f"错误: 输出目录不安全: {out_root}")

    print(f"源数据集: {src_root}")
    print(f"输出目录: {out_root}")
    print(f"随机种子: {args.seed}  配额: multi {args.multi_groups} 组 + real {args.real_pairs} 对")

    t0 = time.time()
    multi = list_multi_groups(src_root)
    real = list_real_pairs(src_root)
    print(f"  multi_turn: {len(multi)} 组 / {len({m[3] for m in multi})} 个 session / "
          f"{sum(len(m[1]) for m in multi)} 张 / {sum(m[2] for m in multi) / 2**20:.0f} MB")
    print(f"  real_editing: {len(real)} 对 / {sum(len(r[1]) for r in real)} 张 / "
          f"{sum(r[2] for r in real) / 2**20:.0f} MB")

    rng = random.Random(args.seed)
    picked_multi = weighted_sample(rng, multi, [m[2] for m in multi], args.multi_groups)
    picked_real = weighted_sample(rng, real, [1.0] * len(real), args.real_pairs)

    multi_imgs = sum(len(m[1]) for m in picked_multi)
    real_imgs = sum(len(r[1]) for r in picked_real)
    multi_bytes = sum(m[2] for m in picked_multi)
    real_bytes = sum(r[2] for r in picked_real)
    total_imgs = multi_imgs + real_imgs
    total_bytes = multi_bytes + real_bytes
    sess = sorted({m[3] for m in picked_multi})

    print("")
    print(f"抽样结果: {total_imgs} 张 / {total_bytes / 2**20:.1f} MB")
    print(f"  multi_turn:   {len(picked_multi)} 组 ({len(sess)} 个 session) "
          f"{multi_imgs} 张 / {multi_bytes / 2**20:.1f} MB "
          f"({100 * multi_bytes / total_bytes:.1f}% 字节)")
    print(f"  real_editing: {len(picked_real)} 对 "
          f"{real_imgs} 张 / {real_bytes / 2**20:.1f} MB "
          f"({100 * real_bytes / total_bytes:.1f}% 字节)")
    print(f"  张数构成: multi {100 * multi_imgs / total_imgs:.1f}% / "
          f"real {100 * real_imgs / total_imgs:.1f}%  (全集 49.5% / 50.5%)")

    if args.dry_run:
        print("")
        print("[dry-run] 选中的组 (session / 组 / 张数):")
        for rel, files, _size, sname in picked_multi:
            print(f"  {sname:<30} {rel.parts[-1]:>5}  {len(files)} 张")
        print("[dry-run] 已抽 real_editing 对数:", len(picked_real))
        print("[dry-run] 未写盘。")
        return

    if out_root.exists():
        if not out_root.is_dir():
            sys.exit(f"错误: 输出路径已存在且不是目录: {out_root}")
        if any(out_root.iterdir()):
            if not args.force:
                sys.exit(f"错误: 输出目录已存在且非空: {out_root}\n"
                         f"      覆盖请加 --force (会先删除该目录)")
            print(f"  --force: 删除已存在的输出目录 {out_root}")
            shutil.rmtree(out_root)
    out_root.mkdir(parents=True, exist_ok=True)

    ok = failed = 0
    for _rel, files, _size, _n in picked_multi:
        for f in files:
            try:
                copy_unit(f, src_root, out_root, args.symlink)
                ok += 1
            except OSError as e:
                failed += 1
                print(f"[失败] {f}: {e}", file=sys.stderr)
    for _rel, files, _size, _n in picked_real:
        for f in files:
            try:
                copy_unit(f, src_root, out_root, args.symlink)
                ok += 1
            except OSError as e:
                failed += 1
                print(f"[失败] {f}: {e}", file=sys.stderr)

    stats = {
        "multi_imgs": multi_imgs,
        "real_imgs": real_imgs,
        "multi_bytes": multi_bytes,
        "real_bytes": real_bytes,
        "multi_sessions": len(sess),
        "multi_avail_sessions": len({m[3] for m in multi}),
        "multi_avail_groups": len(multi),
        "multi_avail_imgs": sum(len(m[1]) for m in multi),
        "real_avail_pairs": len(real),
        "real_avail_imgs": sum(len(r[1]) for r in real),
    }
    write_info(out_root, src_root, args, stats)

    print(f"  完成: {ok} 张 (失败 {failed}, 用时 {time.time() - t0:.1f}s)")
    print(f"  构建记录: {out_root / INFO_NAME}")
    print(f"  复现: python3 data/make_new_seed.py --force --seed {args.seed} "
          f"--multi-groups {args.multi_groups} --real-pairs {args.real_pairs}")


if __name__ == "__main__":
    main()
