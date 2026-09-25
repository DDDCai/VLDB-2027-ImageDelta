#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mlic_bound_sim.py — 模拟 mlic 在 error bound 下的"选择性压缩" (纯离线, 不跑压缩/恢复)

背景
----
mlic 没有 error bound 参数 (只有质量档 q1~q6, 且 q6 已是最高质量档: 同一 1000 张
同一数据集 q1 压缩率 3.24% / q6 20.49%, q 越大质量越高)。为把它放到"误差上界"维度
与 compass/jls/dlpr 对比, 按如下规则模拟:

    若某图在 mlic q6 下的最大绝对误差 max_abs 超过给定 bound q, 则"放弃压缩"
    (保留原图 → 误差 0 / PSNR 无损 100 dB), 否则采用 q6 的压缩结果。

逐图判定与统计全部离线完成:
    per_image.csv     逐图误差 (pixels / mean_abs_* / max_abs_*)  → bound 判定与误差和
    compress_info.csv 逐图原始字节与压缩字节 (orig_bytes/mlic_bytes) → reduction
    恢复图备份         backup/restore_backup/mlic/<ds> (kept 图即取自这里)
    原图              data/tiny_datasets/<ds>

计算口径
--------
    reduction(q) = 100 x (1 - [Σ_kept mlic_bytes + Σ_dropped orig_bytes] / Σ_all orig_bytes)
    Σ|Δ|(q)      = Σ_kept (mean_abs_all x 3 x pixels)      [全平面 Y+Cb+Cr, 等权]
    平均每像素误差 = Σ|Δ|(q) / 数据集总像素数 (tiny 分母, 与 statistic 汇总一致)
    PSNR         = 用项目 iqa 工具对"模拟恢复目录"打分 (kept → 恢复图备份, dropped →
                   原图, 逐位一致者被 -B 识别为 base); 非 base 口径 = 仅 kept 图,
                   含 base 口径 = 再按无损计入 dropped 图

注意: 恢复图备份是 JPEG 重编码产物 (含重编码误差), 与 per_image.csv 的
"重编码前像素" 口径略有差异; PSNR 因此与 abs_delta 报告不完全相同, 但口径
与项目 iqa 评估完全一致。

已知边界: bound <= 9 时三数据集的 kept 图数均为 0~2 张 (mlic q6 已是最高质量档,
逐图 max_abs 最小值 mix=11 / imagepulsev2=2 / seed-data-edit=18), 即 "mlic 无法
满足严格误差上界", 结果如实输出 (reduction=0, 全部无损)。

用法
----
    python3 mlic_bound_sim.py                            # 默认 bound 1,2,3,4,5,9
    python3 mlic_bound_sim.py --bounds 1,5,11,20,30      # 自定义 bound
    python3 mlic_bound_sim.py --no-iqa                   # 跳过 PSNR (快速)
    python3 mlic_bound_sim.py --clean                    # 只清理符号链接目录后退出

输出 (默认本目录, 前缀 sim_out/ 之外直接落盘):
    mlic_bound_sim.txt              人类可读汇总
    mlic_bound_sim.csv              长表 (行 = 数据集 x bound)
    sim_per_image/<数据集>.csv      逐图模拟状态 (各 bound 下是否被压缩)
    sim_restore/<数据集>/q<N>/      模拟恢复目录 (符号链接, 供 iqa 复查)
"""

from __future__ import annotations

import argparse
import csv
import math
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_SCRIPTS = _HERE.parents[1]                        # exp_scripts/

DATASETS = ["seed-data-edit", "imagepulsev2", "mix"]
BOUNDS_DEFAULT = [1, 2, 3, 4, 5, 9]

# tiny 数据集总像素数 (分母; 与 statistic/summarize_abs_delta.py 口径一致)
DATASET_PIXELS = {
    "mix": 1_266_042_246,
    "imagepulsev2": 1_545_582_861,
    "seed-data-edit": 2_576_351_232,
}

DEFAULT_BACKUP = _SCRIPTS / "backup"               # exp_scripts/backup
DEFAULT_ORIG_ROOT = Path("/home/dc/data/tiny_datasets")
DEFAULT_IQA_SH = _SCRIPTS / "iqa.sh"

# iqa 报告解析 (与项目 iqa.sh 输出格式一致)
RE_NONBASE_BLOCK = re.compile(r"非失真统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_BASE_BLOCK = re.compile(r"含 base 统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_STAT = re.compile(r"(最大值|最小值|1%分位|10%分位|25%分位|中位值|75%分位"
                     r"|90%分位|99%分位|平均值)\s*:\s*([\d.]+)")
IQA_STAT_KEY = {"最大值": "max", "最小值": "min", "1%分位": "p1", "10%分位": "p10",
                "25%分位": "q1", "中位值": "median", "75%分位": "q3",
                "90%分位": "p90", "99%分位": "p99", "平均值": "mean"}
RE_NONBASE_COUNT = re.compile(r"非失真样本:\s*(\d+)\s*张")
RE_BASE_COUNT = re.compile(r"base 图数:\s*(\d+)\s*\(")

BOX_KEYS = ("min", "p1", "p10", "q1", "median", "q3", "p90", "p99", "max", "mean")


# ============================================================================
# 一、数据读取
# ============================================================================

@dataclass
class ImgRec:
    """一张图的模拟输入 (误差 + 大小)。"""
    rel: str                 # 相对路径 (xxx.jpg / edit/xxx.jpg)
    pixels: int
    mean_abs_all: float
    max_abs_y: int
    max_abs_all: int
    orig_bytes: int
    mlic_bytes: int


def load_images(ds: str, backup: Path) -> tuple[list[ImgRec], list[str]]:
    """读 per_image.csv + compress_info.csv 并按图合并 (返回 记录列表, 告警列表)。"""
    base = backup / "abs_delta_backup" / ds / "mlic"
    per_p = base / "abs_delta_results" / "q6" / "per_image.csv"
    info_p = base / "compress_info.csv"
    warns: list[str] = []
    if not per_p.is_file():
        return [], [f"缺少 {per_p}"]
    if not info_p.is_file():
        return [], [f"缺少 {info_p}"]

    per = {}
    for r in csv.DictReader(per_p.open(newline="", encoding="utf-8")):
        key = Path(str(r["rel"])).with_suffix("").as_posix()   # 去 .mlic
        per[key] = r
    recs: list[ImgRec] = []
    miss = 0
    mismatch = 0
    for r in csv.DictReader(info_p.open(newline="", encoding="utf-8")):
        key = Path(str(r["rel"])).with_suffix("").as_posix()   # 去 .jpg
        p = per.get(key)
        if p is None:
            miss += 1
            continue
        if int(float(p["max_abs_all"])) != int(r["max_abs_all"]):
            mismatch += 1
        recs.append(ImgRec(
            rel=str(r["rel"]),
            pixels=int(p["pixels"]),
            mean_abs_all=float(p["mean_abs_all"]),
            max_abs_y=int(float(p["max_abs_y"])),
            max_abs_all=int(r["max_abs_all"]),
            orig_bytes=int(r["orig_bytes"]),
            mlic_bytes=int(r["mlic_bytes"]),
        ))
    if miss:
        warns.append(f"per_image.csv 缺 {miss} 张图 (compress_info 有而 per_image 无)")
    if mismatch:
        warns.append(f"{mismatch} 张图的 max_abs_all 在两份 csv 间不一致")
    return recs, warns


# ============================================================================
# 二、模拟计算
# ============================================================================

def simulate(ds: str, recs: list[ImgRec], bound: int) -> tuple[dict, list[ImgRec]]:
    """给定 bound: 保留 max_abs_all <= bound 的图为"压缩", 其余按未压缩 (原图) 计。

    返回 (该 bound 的汇总读数, 被压缩图列表)。
    """
    kept = [r for r in recs if r.max_abs_all <= bound]
    tot_o = sum(r.orig_bytes for r in recs)
    tot_c = sum(r.mlic_bytes for r in recs)
    kept_o = sum(r.orig_bytes for r in kept)
    kept_c = sum(r.mlic_bytes for r in kept)
    out_bytes = kept_c + (tot_o - kept_o)          # 压缩图用码流 + 未压缩图用原图
    abs_sum = sum(r.mean_abs_all * 3 * r.pixels for r in kept)
    row = dict(
        dataset=ds, bound=bound, n_total=len(recs), n_kept=len(kept),
        kept_ratio=(len(kept) / len(recs)) if recs else math.nan,
        out_bytes=out_bytes, orig_bytes=tot_o,
        reduction=100.0 * (1.0 - out_bytes / tot_o) if tot_o else math.nan,
        reduction_baseline=100.0 * (1.0 - tot_c / tot_o) if tot_o else math.nan,
        abs_sum_all=abs_sum,
        mae_per_pixel=(abs_sum / DATASET_PIXELS[ds]) if ds in DATASET_PIXELS else math.nan,
        note="",
    )
    return row, kept


# ============================================================================
# 三、iqa (PSNR): 构造模拟恢复目录并调用项目 iqa 工具
# ============================================================================

def build_sim_dir(ds: str, bound: int, recs: list[ImgRec], kept: list[ImgRec],
                  orig_root: Path, rest_root: Path, out_dir: Path) -> tuple[Path, int]:
    """构造模拟恢复目录: kept → 恢复图备份, dropped → 原图 (全部符号链接)。

    返回 (目录, 符号链接数)。已存在时先清空重建。
    """
    kept_set = {r.rel for r in kept}
    sim = out_dir / "sim_restore" / ds / f"q{bound}"
    if sim.exists():
        shutil.rmtree(sim)
    sim.mkdir(parents=True)
    n = 0
    for r in recs:
        src = (rest_root / ds / r.rel) if r.rel in kept_set else (orig_root / ds / r.rel)
        if not src.is_file():
            continue
        dst = sim / r.rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        os.symlink(src, dst)
        n += 1
    return sim, n


def run_iqa(sim_dir: Path, orig_dir: Path, iqa_sh: Path, report: Path) -> dict | None:
    """调用 iqa.sh (psnr, -B 逐位识别 base), 解析返回 {"nonbase":..., "base":...}。"""
    cmd = ["bash", str(iqa_sh), "-i", str(sim_dir), "-o", str(orig_dir), "-m", "psnr", "-B"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=7200)
    except subprocess.TimeoutExpired:
        return None
    report.write_text(proc.stdout + ("\n[stderr]\n" + proc.stderr if proc.stderr else ""),
                      encoding="utf-8")
    text = proc.stdout
    out: dict[str, dict] = {}
    if (m := RE_NONBASE_BLOCK.search(text)):
        blk = m.group(1)
        st = {IQA_STAT_KEY[k]: float(v) for k, v in RE_STAT.findall(blk)}
        if st:
            st["count"] = float(mm.group(1)) if (mm := RE_NONBASE_COUNT.search(text)) else math.nan
            out["nonbase"] = st
    if (m := RE_BASE_BLOCK.search(text)):
        blk = m.group(1)
        st = {IQA_STAT_KEY[k]: float(v) for k, v in RE_STAT.findall(blk)}
        if st:
            st["count"] = (float(mm.group(1)) if (mm := RE_NONBASE_COUNT.search(text))
                           else math.nan)
            out["base"] = st
    return out or None


# ============================================================================
# 四、输出
# ============================================================================

def _fnum(v, spec=".4f") -> str:
    return f"{v:{spec}}" if isinstance(v, (int, float)) and math.isfinite(v) else "N/A"


def _csvnum(v, spec=".4f") -> str:
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float) and math.isfinite(v):
        return f"{v:{spec}}"
    return ""


def write_per_image(out: Path, ds: str, recs: list[ImgRec], bounds: list[int]) -> None:
    """逐图模拟状态: 各 bound 下是否被压缩 (1/0)。"""
    p = out / "sim_per_image" / f"{ds}.csv"
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(["rel", "pixels", "max_abs_y", "max_abs_all", "mean_abs_all",
                     "orig_bytes", "mlic_bytes"]
                    + [f"kept_q{q}" for q in bounds])
        for r in recs:
            wr.writerow([r.rel, r.pixels, r.max_abs_y, r.max_abs_all,
                         f"{r.mean_abs_all:.6f}", r.orig_bytes, r.mlic_bytes]
                        + [int(r.max_abs_all <= q) for q in bounds])


def write_outputs(out: Path, rows: list[dict], bounds: list[int],
                  backup: Path, orig_root: Path, rest_root: Path) -> None:
    data_cols = (["dataset", "bound", "n_total", "n_kept", "kept_ratio",
                  "reduction_pct", "reduction_baseline_pct", "out_bytes", "orig_bytes",
                  "abs_sum_all", "mae_per_pixel"]
                 + [f"psnr_nb_{k}" for k in BOX_KEYS] + ["psnr_nb_count"]
                 + [f"psnr_base_{k}" for k in BOX_KEYS] + ["psnr_base_count"])
    with (out / "mlic_bound_sim.csv").open("w", encoding="utf-8", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(data_cols + ["note"])
        for r in rows:
            nb = r.get("psnr_nonbase") or {}
            ba = r.get("psnr_base") or {}
            wr.writerow(
                [r["dataset"], r["bound"], r["n_total"], r["n_kept"],
                 _csvnum(r["kept_ratio"]), _csvnum(r["reduction"], ".4f"),
                 _csvnum(r["reduction_baseline"], ".4f"),
                 _csvnum(r["out_bytes"], ".0f"), _csvnum(r["orig_bytes"], ".0f"),
                 _csvnum(r["abs_sum_all"], ".0f"), _csvnum(r["mae_per_pixel"], ".6f")]
                + [_csvnum(nb.get(k)) for k in BOX_KEYS] + [_csvnum(nb.get("count"), ".0f")]
                + [_csvnum(ba.get(k)) for k in BOX_KEYS] + [_csvnum(ba.get("count"), ".0f")]
                + [r.get("note", "")])

    # ---- 可读汇总 ----
    L: list[str] = []
    W = 110
    L.append("=" * W)
    L.append("mlic error-bound 选择性压缩模拟 (基于 mlic q6 逐图结果, 不跑压缩/恢复)")
    L.append("规则: 若某图 max_abs_all > bound 则放弃压缩 (保留原图, 误差 0, PSNR=100 dB)")
    L.append("数据: per_image.csv (误差) + compress_info.csv (orig/mlic 字节) + "
             "恢复图备份 (PSNR)")
    L.append(f"bound: {bounds}    dataset: {DATASETS}")
    L.append("=" * W)
    L.append("")
    L.append("背景: mlic 质量档 q 越大质量越高 (q6 = 最高质量档), 无 error bound; 各数据集")
    L.append("      q6 逐图 max_abs_all 最小值见末节, 决定 bound 的有效范围。")
    L.append("")
    L.append("[1] 逐 bound 汇总 (reduction 精确值, 基于 compress_info.csv 真实字节)")
    L.append("-" * W)
    L.append(f"   {'dataset':<15}{'bound':>6}{'压缩图数':>10}{'比例':>9}"
             f"{'reduction':>12}{'全保留基线':>12}{'Σ|Δ|_all':>16}{'平均误差/像素':>14}")
    for r in rows:
        L.append(f"   {r['dataset']:<15}{r['bound']:>6}{r['n_kept']:>7}/{r['n_total']:<4}"
                 f"{_fnum(r['kept_ratio'] * 100, '.1f') + '%':>9}"
                 f"{_fnum(r['reduction'], '.2f') + '%':>12}"
                 f"{_fnum(r['reduction_baseline'], '.2f') + '%':>12}"
                 f"{r['abs_sum_all']:>16,.0f}{_fnum(r['mae_per_pixel'], '.6f'):>14}")
    L.append("")
    L.append("[2] 模拟 PSNR (dB) — 非 base 口径 = 仅被压缩图; 含 base 口径 = 未压缩图按 100 dB 计入")
    L.append("-" * W)
    if not any(r.get("psnr_nonbase") or r.get("psnr_base") for r in rows):
        L.append("   (本次运行跳过 PSNR: --no-iqa)")
    else:
        L.append(f"   {'dataset':<15}{'bound':>6}{'口径':>10}"
                 + "".join(f"{k:>9}" for k in BOX_KEYS) + f"{'样本数':>9}")
        for r in rows:
            for scope, key in (("nonbase", "psnr_nonbase"), ("base", "psnr_base")):
                st = r.get(key) or {}
                if not st:
                    if scope == "nonbase" and r["n_kept"] == 0:
                        L.append(f"   {r['dataset']:<15}{r['bound']:>6}{'nonbase':>10}"
                                 + "".join(f"{'--':>9}" for _ in BOX_KEYS) + f"{0:>9}"
                                 + "   (无被压缩图, 全部无损)")
                    continue
                cnt = st.get("count", math.nan)
                L.append(f"   {r['dataset']:<15}{r['bound']:>6}{scope:>10}"
                         + "".join(f"{_fnum(st.get(k), '.2f'):>9}" for k in BOX_KEYS)
                         + f"{int(cnt) if math.isfinite(cnt) else '-':>9}")
    L.append("")
    L.append("[3] 各数据集 mlic q6 的能力边界 (决定 bound 有效范围)")
    L.append("-" * W)
    L.append(f"   {'dataset':<15}{'图数':>7}{'max_abs_all 最小':>18}{'中位':>8}{'最大':>8}"
             f"{'≤9 张数':>10}")
    for r in rows:
        if r["bound"] != bounds[0]:
            continue
        info = r["_dist"]
        L.append(f"   {r['dataset']:<15}{info['n']:>7}{info['min']:>18}{info['median']:>8}"
                 f"{info['max']:>8}{info['le9']:>10}")
    L.append("   (bound ≤ 9 时 kept 仅 0~2 张: mlic q6 已是最高质量档, 仍无法满足严格误差上界)")
    L.append("")
    L.append("[4] 说明")
    L.append("-" * W)
    L.append("   1) reduction = 100 x (1 - (Σ_kept mlic_bytes + Σ_dropped orig_bytes)/Σ_all orig_bytes),")
    L.append("      字节取自 compress_info.csv (真实逐图大小); 全保留基线 = 100 x (1 - Σmlic/Σorig)。")
    L.append("   2) 平均误差/像素 = Σ_kept(mean_abs_all x 3 x pixels) / 数据集总像素数")
    L.append(f"      (tiny 分母: mix {DATASET_PIXELS['mix']:,} / imagepulsev2 "
             f"{DATASET_PIXELS['imagepulsev2']:,} / seed-data-edit {DATASET_PIXELS['seed-data-edit']:,})。")
    L.append("   3) PSNR 由项目 iqa 工具对模拟恢复目录打分: 被压缩图取恢复图备份")
    L.append("      (含 JPEG 重编码误差, 与 abs_delta 的'重编码前'口径略有差异),")
    L.append("      未压缩图用原图 (逐位一致, 由 -B 识别为 base)。")
    L.append("   4) bound ≤ 9 时 kept ≈ 0: 此时 reduction = 0, Σ|Δ| = 0, PSNR 全无损 (100 dB)。")
    L.append("")
    (out / "mlic_bound_sim.txt").write_text("\n".join(L) + "\n", encoding="utf-8")


# ============================================================================
# 五、主流程
# ============================================================================

def main() -> None:
    ap = argparse.ArgumentParser(
        description="mlic error-bound 选择性压缩模拟 (离线, 不跑压缩/恢复)")
    ap.add_argument("--bounds", default=",".join(str(b) for b in BOUNDS_DEFAULT),
                    help=f"bound 列表 (逗号分隔, 默认 {BOUNDS_DEFAULT})")
    ap.add_argument("--datasets", default="", help="只处理指定数据集 (逗号分隔)")
    ap.add_argument("--backup", default=str(DEFAULT_BACKUP),
                    help=f"backup 根目录 (默认 {DEFAULT_BACKUP})")
    ap.add_argument("--orig-root", default=str(DEFAULT_ORIG_ROOT),
                    help=f"原图根目录 (默认 {DEFAULT_ORIG_ROOT})")
    ap.add_argument("--iqa-sh", default=str(DEFAULT_IQA_SH),
                    help=f"iqa 脚本路径 (默认 {DEFAULT_IQA_SH})")
    ap.add_argument("--out", default=str(_HERE), help=f"输出目录 (默认 {_HERE})")
    ap.add_argument("--no-iqa", action="store_true", help="跳过 PSNR 计算 (快速模式)")
    ap.add_argument("--clean", action="store_true", help="只清理 sim_restore/ 符号链接目录后退出")
    args = ap.parse_args()

    out = Path(args.out).expanduser().resolve()
    backup = Path(args.backup).expanduser().resolve()
    orig_root = Path(args.orig_root).expanduser().resolve()
    rest_root = backup / "restore_backup" / "mlic"
    iqa_sh = Path(args.iqa_sh).expanduser().resolve()

    if args.clean:
        d = out / "sim_restore"
        if d.exists():
            shutil.rmtree(d)
            print(f"[清理] 已删除 {d}")
        else:
            print(f"[清理] 无需清理 ({d} 不存在)")
        return

    bounds = [int(x) for x in args.bounds.split(",") if x.strip()]
    datasets = [d.strip() for d in args.datasets.split(",") if d.strip()] or DATASETS
    out.mkdir(parents=True, exist_ok=True)

    print(f"[backup] {backup}")
    print(f"[原图]   {orig_root}")
    print(f"[恢复图] {rest_root}")
    print(f"[iqa]    {iqa_sh}  ({'跳过 PSNR' if args.no_iqa else 'psnr + -B'})")
    print(f"[bound]  {bounds}")
    print()

    rows: list[dict] = []
    for ds in datasets:
        recs, warns = load_images(ds, backup)
        for w in warns:
            print(f"[警告] {ds}: {w}", file=sys.stderr)
        if not recs:
            print(f"[跳过] {ds}: 无可用数据", file=sys.stderr)
            continue
        mx = sorted(r.max_abs_all for r in recs)
        n = len(mx)
        dist = dict(n=n, min=mx[0], median=mx[n // 2], max=mx[-1],
                    le9=sum(1 for v in mx if v <= 9))
        write_per_image(out, ds, recs, bounds)

        for q in bounds:
            row, kept = simulate(ds, recs, q)
            row["_dist"] = dist
            # ---- PSNR ----
            if not args.no_iqa:
                if not kept:
                    row["psnr_nonbase"] = {}
                    row["psnr_base"] = dict({k: 100.0 for k in BOX_KEYS}, count=float(n))
                    row["note"] = "全部图超限放弃压缩 → 全部无损 (PSNR=100 dB)"
                else:
                    sim_dir, nlink = build_sim_dir(ds, q, recs, kept, orig_root,
                                                   rest_root, out)
                    rep = out / "sim_restore" / ds / f"q{q}_iqa.txt"
                    st = run_iqa(sim_dir, orig_root / ds, iqa_sh, rep)
                    row["psnr_nonbase"] = (st or {}).get("nonbase", {})
                    row["psnr_base"] = (st or {}).get("base", {})
                    if nlink != n:
                        row["note"] = f"符号链接 {nlink}/{n} (部分图片备份缺失)"
                    if st is None:
                        row["note"] = (row["note"] + "; " if row["note"] else "") + \
                                      "iqa 无有效输出"
            rows.append(row)
            print(f"  {ds:<15} bound={q:<3} kept={len(kept):>4}/{n:<5} "
                  f"reduction={row['reduction']:>7.2f}%  "
                  f"PSNR(nb)中位={_fnum((row.get('psnr_nonbase') or {}).get('median'), '.2f')}")
        print()

    write_outputs(out, rows, bounds, backup, orig_root, rest_root)
    print(f"已写出: mlic_bound_sim.txt / mlic_bound_sim.csv / "
          f"sim_per_image/*.csv / sim_restore/**  ({out})")


if __name__ == "__main__":
    main()
