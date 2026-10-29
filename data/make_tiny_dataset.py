#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_tiny_dataset.py

按固定规则构建"小数据集"（默认落在 ~/data/tiny_datasets/<数据集名>），供
exp_scripts/realworld/ 下的实验脚本以较小规模快速跑通全流程。

构建规则（按文件修改时间确定性选样，无随机性，结果可复现）：
    mix            源 ~/data/syn_oi/mix：把 mix 目录（顶层）与 edit 目录的文件
                   各自按修改时间升序排列，每轮"mix 取 1 张 + edit 取 6 张"，
                   如此循环直到取满 1000 张
    imagepulsev2   源 ~/data/imagepulsev2：各子目录文件按修改时间升序，
                   Crop / AddRemove / Change / HumanFace 分别取 500/300/100/100 张
    seed-data-edit 源 ~/data/seed-data-edit：直接把
                   multi_turn_editing/images/data/20240319_207P_807turns
                   整个文件夹复制过来（相对路径保持不变）
    new_seed       源 ~/data/seed-data-edit：委托 data/make_new_seed.py 做分层
                   抽样（multi_turn_editing 按整组抽 105 组 + real_editing
                   按对抽 243 对 = 1015 张，固定种子 42）。该规则本身是随机
                   加权抽样，详见 make_new_seed.py 文件头；本脚本只负责转调，
                   配额与种子固定写在这里以保证复现。
    tb             不再构建

用法示例：
    # 构建全部四个数据集（--force 先删除旧的 tiny 数据集再重建）
    python3 data/make_tiny_dataset.py --force

    # 只构建 new_seed（复现 1015 张的分层抽样版本）
    python3 data/make_tiny_dataset.py --force new_seed

    # 只构建其中一个
    python3 data/make_tiny_dataset.py --force mix

    # 软链接省空间
    python3 data/make_tiny_dataset.py --force --symlink

    # 只列出会选中的文件，不写盘
    python3 data/make_tiny_dataset.py --dry-run

说明：
    - 递归扫描源目录，保留相对子目录结构（与 iqa 按相对路径配对一致）。
    - 选样顺序完全由文件修改时间决定（mtime 相同则按相对路径兜底排序）。
    - 默认复制文件（保留 mtime）；--symlink 改为创建软链接（省空间，但依赖
      源文件保持原位）。
    - 目标目录已存在且非空时需 --force 覆盖（会先删除该目录后重建）。
"""

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

# 源数据根目录 / 小数据集输出根目录
DATA_ROOT = Path.home() / "data"
TINY_ROOT = DATA_ROOT / "tiny_datasets"

# 参与选样的图片扩展名、构建记录文件名（非图片，实验脚本扫描时会忽略）
DEFAULT_EXTS = ("jpg", "jpeg")
INFO_NAME = ".sample_info"

# ---- 构建规则常量（改这里即可调整样本规模） ----
MIX_TOTAL = 1000                        # mix 目标总张数
MIX_PATTERN = (("", 1), ("edit", 6))    # 每轮: mix 目录 1 张 + edit 目录 6 张
IMAGEPULSEV2_QUOTAS = (                 # imagepulsev2 各子目录抽取张数
    ("Crop", 500),
    ("AddRemove", 300),
    ("Change", 100),
    ("HumanFace", 100),
)
# seed-data-edit 直接复制的子树（相对该数据集源根目录）
SEED_SUBTREE = "multi_turn_editing/images/data/20240319_207P_807turns"

# new_seed: 委托给独立的分层抽样脚本（与本脚本同目录），配额与种子固定写死
# 以保证复现（与 make_new_seed.py 的默认值一致，改动需两边同步）
NEW_SEED_SCRIPT = Path(__file__).resolve().parent / "make_new_seed.py"
NEW_SEED_SEED = 42
NEW_SEED_MULTI_GROUPS = 105     # multi_turn_editing 抽取的"组"数（整组复制）
NEW_SEED_REAL_PAIRS = 243       # real_editing 抽取的 (id_0,id_1) 对数
NEW_SEED_NAME = "new_seed"

# 支持构建的数据集名称（顺序即默认执行顺序，tb 已不再构建）
DATASET_NAMES = ("mix", "imagepulsev2", "seed-data-edit", NEW_SEED_NAME)
# 各数据集源根目录（相对 DATA_ROOT）
DATASET_SRC_REL = {
    "mix": Path("syn_oi") / "mix",
    "imagepulsev2": Path("imagepulsev2"),
    "seed-data-edit": Path("seed-data-edit"),
    NEW_SEED_NAME: Path("seed-data-edit"),
}


def source_root(name: str, data_root: Path) -> Path:
    """数据集名 -> 源根目录。"""
    return data_root / DATASET_SRC_REL[name]


def sort_by_mtime(files: list) -> list:
    """按 (修改时间, 相对路径) 升序排序（mtime 作主序，路径兜底保证确定性）。"""
    stamped = []
    for p in files:
        try:
            stamped.append((p.stat().st_mtime, p.as_posix(), p))
        except OSError as e:  # 文件消失 / 权限不足等，跳过并提示
            print(f"[跳过] 无法读取文件信息: {p} ({e})", file=sys.stderr)
    stamped.sort(key=lambda t: (t[0], t[1]))
    return [p for _, _, p in stamped]


def collect_images(directory: Path, exts: set, exclude_dirs: tuple = ()) -> list:
    """递归收集目录下指定扩展名的图片，按修改时间升序返回。

    exclude_dirs 下的内容（含其本身）会被排除，用于 mix 场景下把 edit 目录
    从 mix 目录的扫描结果中剔除。
    """
    files = []
    for p in directory.rglob("*"):
        if any(p == e or e in p.parents for e in exclude_dirs):
            continue
        if p.is_file() and p.suffix.lower().lstrip(".") in exts:
            files.append(p)
    return sort_by_mtime(files)


def interleave(groups: list, target: int):
    """按"每组每轮取 take 张"的节拍轮流取，直到凑满 target 张。

    groups: [(已按修改时间排序的文件列表, 每轮取几张), ...]
    某一组取尽后跳过该组、继续从其余组取；全部取尽则提前结束。
    返回 (选中文件列表, 各组实际选中张数列表)。
    """
    picked = []
    idx = [0] * len(groups)
    while len(picked) < target:
        progressed = False
        for gi, (files, take) in enumerate(groups):
            for _ in range(take):
                if len(picked) >= target or idx[gi] >= len(files):
                    break
                picked.append(files[idx[gi]])
                idx[gi] += 1
                progressed = True
            if len(picked) >= target:
                break
        if not progressed:
            break
    return picked, idx


def plan_mix(src_root: Path, exts: set):
    """mix 规则: 每轮 mix 目录 1 张 + edit 目录 6 张，直到取满 MIX_TOTAL 张。

    返回 (plan, 分组统计)；分组统计为 {组名: (选中张数, 源可用张数)}。
    """
    subdirs = {sub for sub, _ in MIX_PATTERN if sub}
    groups = []
    for sub, take in MIX_PATTERN:
        if sub:
            directory, exclude_dirs = src_root / sub, ()
        else:  # 顶层目录，需排除其它组（edit）子目录，避免重复计入
            directory = src_root
            exclude_dirs = tuple(src_root / s for s in subdirs)
        groups.append((collect_images(directory, exts, exclude_dirs), take))

    picked, taken = interleave(groups, MIX_TOTAL)
    if len(picked) < MIX_TOTAL:
        print(f"警告: 源图片不足，mix 仅取到 {len(picked)}/{MIX_TOTAL} 张", file=sys.stderr)
    summary = {(sub or "mix"): (taken[gi], len(groups[gi][0]))
               for gi, (sub, _) in enumerate(MIX_PATTERN)}
    return [(p, p.relative_to(src_root)) for p in picked], summary


def plan_imagepulsev2(src_root: Path, exts: set):
    """imagepulsev2 规则: 各子目录按修改时间升序，分别取固定张数。"""
    plan, summary = [], {}
    for sub, quota in IMAGEPULSEV2_QUOTAS:
        directory = src_root / sub
        if not directory.is_dir():
            sys.exit(f"错误: imagepulsev2 缺少子目录: {directory}")
        files = collect_images(directory, exts)
        if len(files) < quota:
            sys.exit(f"错误: {directory} 只有 {len(files)} 张图片，不足 {quota} 张")
        for p in files[:quota]:
            plan.append((p, p.relative_to(src_root)))
        summary[sub] = (quota, len(files))
    return plan, summary


def plan_seed_data_edit(src_root: Path):
    """seed-data-edit 规则: 整个子树原样复制（相对路径保持不变）。"""
    subtree = src_root / SEED_SUBTREE
    if not subtree.is_dir():
        sys.exit(f"错误: 找不到待复制的目录: {subtree}")
    plan = [(p, p.relative_to(src_root))
            for p in subtree.rglob("*") if p.is_file()]
    plan.sort(key=lambda t: t[1].as_posix())
    return plan, {"seed-data-edit": (len(plan), len(plan))}


def build_plan(name: str, data_root: Path, exts: set):
    """返回 (源根目录, plan, 分组统计)；plan 为 [(源文件, 相对输出根目录), ...]。"""
    src_root = source_root(name, data_root)
    if not src_root.is_dir():
        sys.exit(f"错误: 源数据集目录不存在: {src_root}")

    if name == "mix":
        plan, summary = plan_mix(src_root, exts)
    elif name == "imagepulsev2":
        plan, summary = plan_imagepulsev2(src_root, exts)
    elif name == "seed-data-edit":
        plan, summary = plan_seed_data_edit(src_root)
    else:
        sys.exit(f"错误: 未知数据集 '{name}'（可选: {' '.join(DATASET_NAMES)}）")
    return src_root, plan, summary


def rule_text(name: str) -> str:
    """构建规则的可读描述（写进 .sample_info）。"""
    if name == "mix":
        return ("按修改时间升序, 每轮 mix 目录 1 张 + edit 目录 6 张, "
                f"循环取满 {MIX_TOTAL} 张")
    if name == "imagepulsev2":
        parts = ", ".join(f"{sub} {quota} 张" for sub, quota in IMAGEPULSEV2_QUOTAS)
        return f"按修改时间升序, 各子目录分别取: {parts}"
    if name == "seed-data-edit":
        return f"整目录原样复制: {SEED_SUBTREE}"
    if name == NEW_SEED_NAME:
        return (f"委托 make_new_seed.py 分层抽样: multi_turn_editing 按字节加权抽 "
                f"{NEW_SEED_MULTI_GROUPS} 组 (整组不拆链) + real_editing 抽 "
                f"{NEW_SEED_REAL_PAIRS} 对 = 1015 张, 随机种子 {NEW_SEED_SEED}")
    return ""


def write_info(path: Path, name: str, src_root: Path, summary: dict,
               count: int, symlink: bool) -> None:
    """写入构建记录（非图片文件，实验脚本按扩展名扫描时会忽略）。"""
    with path.open("w", encoding="utf-8") as f:
        f.write("# make_tiny_dataset.py 构建记录\n")
        f.write(f"dataset={name}\n")
        f.write(f"source={src_root}\n")
        f.write(f"rule={rule_text(name)}\n")
        f.write(f"count={count}\n")
        for k, (sel, avail) in summary.items():
            f.write(f"count[{k}]={sel}\n")
            f.write(f"available[{k}]={avail}\n")
        f.write(f"mode={'symlink' if symlink else 'copy'}\n")
        f.write(f"created={time.strftime('%Y-%m-%d %H:%M:%S')}\n")


def check_output_root(out_root: Path) -> None:
    """安全校验: 输出根下会按数据集名建/删子目录, 禁止指向危险路径。"""
    if out_root.parent == out_root:
        sys.exit(f"错误: 输出目录不能是文件系统根目录: {out_root}")
    if out_root == Path.home().resolve():
        sys.exit(f"错误: 输出目录不能是家目录: {out_root}（请指定具体的子目录）")


def build_new_seed(args, data_root: Path, out_root_base: Path) -> None:
    """new_seed: 转调 make_new_seed.py 做分层抽样。

    该数据集的规则（按组/对整单元复制 + 按字节加权随机抽样）与上面三个
    "按修改时间确定性选样"的数据集不同, 因此不复用 plan/copy 流程, 直接
    以子进程调用独立脚本; 配额与随机种子固定在本文件顶部, 保证复现。
    """
    src_root = source_root(NEW_SEED_NAME, data_root)
    out_root = out_root_base / NEW_SEED_NAME
    if not NEW_SEED_SCRIPT.is_file():
        sys.exit(f"错误: 找不到抽样脚本: {NEW_SEED_SCRIPT}")
    if not src_root.is_dir():
        sys.exit(f"错误: 源数据集目录不存在: {src_root}")

    print("")
    print(f"==== {NEW_SEED_NAME} ====")
    print(f"  源目录: {src_root}")
    print(f"  规则:   {rule_text(NEW_SEED_NAME)}")
    print(f"  抽样脚本: {NEW_SEED_SCRIPT}")
    print(f"  输出:   {out_root}")

    cmd = [sys.executable, str(NEW_SEED_SCRIPT),
           "-s", str(src_root), "-o", str(out_root),
           "--seed", str(NEW_SEED_SEED),
           "--multi-groups", str(NEW_SEED_MULTI_GROUPS),
           "--real-pairs", str(NEW_SEED_REAL_PAIRS)]
    if args.symlink:
        cmd.append("--symlink")
    if args.force:
        cmd.append("--force")
    if args.dry_run:
        cmd.append("--dry-run")

    if subprocess.run(cmd).returncode != 0:
        sys.exit(f"错误: make_new_seed.py 执行失败（命令: {' '.join(cmd)}）")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="按固定规则构建小数据集（默认输出到 ~/data/tiny_datasets/<数据集名>）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("datasets", nargs="*", default=None,
                        help=f"要构建的数据集（默认: 全部 = {' '.join(DATASET_NAMES)}）")
    parser.add_argument("--data-root", default=str(DATA_ROOT),
                        help="源数据根目录（各数据集源路径相对它解析）")
    parser.add_argument("-o", "--output-root", default=str(TINY_ROOT),
                        help="小数据集输出根目录（每个数据集一个子目录）")
    parser.add_argument("--symlink", action="store_true",
                        help="用软链接代替复制（省空间，但依赖源文件保持原位）")
    parser.add_argument("--force", action="store_true",
                        help="目标目录已存在且非空时，删除后重建")
    parser.add_argument("--dry-run", action="store_true",
                        help="只列出会选中的文件，不写盘")
    parser.add_argument("--ext", default=",".join(DEFAULT_EXTS),
                        help="参与选样的扩展名，逗号分隔（seed-data-edit 整目录复制不受此限）")
    args = parser.parse_args()

    exts = {e.strip().lower().lstrip(".") for e in args.ext.split(",") if e.strip()}
    if not exts:
        sys.exit("错误：--ext 扩展名列表为空")

    data_root = Path(args.data_root).expanduser().resolve()
    out_root_base = Path(args.output_root).expanduser().resolve()
    check_output_root(out_root_base)

    names = args.datasets if args.datasets else list(DATASET_NAMES)
    for name in names:
        if name not in DATASET_NAMES:
            sys.exit(f"错误: 未知数据集 '{name}'（可选: {' '.join(DATASET_NAMES)}）")

    mode = "软链接" if args.symlink else "复制"
    print(f"源数据根: {data_root}")
    print(f"输出根:   {out_root_base}（模式: {mode}）")
    print(f"待构建:   {' '.join(names)}")

    for name in names:
        # new_seed 走独立的加权抽样脚本, 不是"按修改时间确定性选样", 故单独分支
        if name == NEW_SEED_NAME:
            build_new_seed(args, data_root, out_root_base)
            continue

        src_root, plan, summary = build_plan(name, data_root, exts)
        out_root = out_root_base / name
        total = len(plan)

        print("")
        print(f"==== {name} ====")
        print(f"  源目录: {src_root}")
        print(f"  规则:   {rule_text(name)}")
        for k, (sel, avail) in summary.items():
            print(f"  分组 {k}: 选中 {sel} / 源可用 {avail} 张")
        print(f"  本次选中: {total} 张 -> {out_root}")

        if args.dry_run:
            print(f"  [dry-run] 选中文件清单（相对 {out_root}）:")
            for _, rel in plan:
                print(f"    {rel}")
            continue

        # 目标目录处理: 已存在且非空需 --force（删除后重建）
        if out_root.exists():
            if not out_root.is_dir():
                sys.exit(f"错误: 输出路径已存在且不是目录: {out_root}")
            if any(out_root.iterdir()):
                if not args.force:
                    sys.exit(f"错误: 输出目录已存在且非空: {out_root}\n"
                             f"      覆盖请加 --force（会先删除该目录），或用 -o 指定其它目录")
                print(f"  --force: 删除已存在的输出目录 {out_root}")
                shutil.rmtree(out_root)
        out_root.mkdir(parents=True, exist_ok=True)

        t0 = time.time()
        ok = failed = 0
        for i, (src, rel) in enumerate(plan, 1):
            dst = out_root / rel
            try:
                dst.parent.mkdir(parents=True, exist_ok=True)
                if args.symlink:
                    if dst.is_symlink() or dst.exists():
                        dst.unlink()
                    os.symlink(src, dst)
                else:
                    shutil.copy2(src, dst)
                ok += 1
            except OSError as e:  # noqa: BLE001
                failed += 1
                print(f"[失败] {src}: {e}", file=sys.stderr)

            if i % 200 == 0 or i == total:
                print(f"  进度 {i}/{total}（成功 {ok}, 失败 {failed}, "
                      f"用时 {time.time() - t0:.1f}s）")

        write_info(out_root / INFO_NAME, name, src_root, summary, ok, args.symlink)
        print(f"  完成: {out_root} 共 {ok} 张（失败 {failed}，"
              f"总用时 {time.time() - t0:.1f}s）")
        print(f"  构建记录: {out_root / INFO_NAME}")

    print("")
    if args.dry_run:
        print("[dry-run] 未写盘。")
    else:
        print(f"全部完成: {', '.join(names)}")
        print(f"  复现: python3 data/make_tiny_dataset.py --force {' '.join(names)}")
        print(f"  实验脚本用法: 把 DATASET_PATHS 中该数据集路径改为 "
              f"{out_root_base}/<名称> 后按常规 -d <名称> 跑全流程")


if __name__ == "__main__":
    main()
