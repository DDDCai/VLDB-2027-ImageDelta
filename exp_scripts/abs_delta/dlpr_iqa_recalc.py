#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dlpr_iqa_recalc.py - 重算 dlpr 实验的 iqa 统计 (修正 "带/不带 base" 口径)

背景:
    dlpr 实验的 restore 输出包含数据集全部图片: 真正压缩 (.dlpr) 的恢复图 +
    反压缩回退保留的原 JPEG (未压缩, 恢复后位相同). 而 iqa.sh 按
    "base 图数 = 总图片数 - 恢复图片数" 推算 base, 在 dlpr 实验里恒为 0 —
    回退图被错误计入 "仅被压缩 (非base)" 口径, 其大量 psnr=100 dB 样本
    拉高了不带 base 口径的均值与分位.

修正口径:
    真正被压缩的图片集合取 abs_delta_results/q<Q>/per_image.csv (逐 .dlpr
    登记); 恢复输出中不在该集合的图即回退未压缩图, 视作 base (按无损
    100 dB 计入 "含 base" 口径). 分值直接复用同一 iqa 二进制 (libjpeg
    灰度解码 + iqa_psnr), 与原报告计算路径逐位同源.

用法:
    python3 dlpr_iqa_recalc.py <数据集结果根目录> [选项]
      例: python3 dlpr_iqa_recalc.py ../abs_delta/seed-data-edit

    数据集结果根目录需含 (dlpr.sh 的产出布局):
      dlpr/abs_delta_results/q<Q>/per_image.csv   真正压缩图清单 (.dlpr rel)
      restore_<Q>/                                各质量档恢复 jpg (逐档保留)
      dlpr/iqa_results/<方法>/q<Q>.txt            待修正的旧报告 (覆写前备份)

选项:
    -i, --orig-dir <目录>   原始数据集目录 (默认: ~/data/tiny_datasets/<根目录名>)
    -m, --methods <列表>    iqa 方法, 逗号分隔 (默认: psnr; 支持 psnr|ssim)
    -q, --qualities <列表>  质量档, 逗号分隔 (默认: 自动发现既有档位)
        --iqa-bin <路径>    iqa 二进制 (默认: <项目根>/iqa/bin/iqa)
        --dry-run           只打印统计, 不覆写报告
    -h, --help              帮助

输出:
    覆写 dlpr/iqa_results/<方法>/q<Q>.txt 为修正口径报告 (段落头与
    plot_realworld.py 的解析正则保持兼容); 旧报告整体备份到同目录
    .bak-<时间戳>/ 下.
"""

import argparse
import csv
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

# 脚本位于 exp_scripts/abs_delta/, 项目根为其上两级 (同 dlpr.sh 的推导)
PROJECT_ROOT = Path(__file__).resolve().parents[2]

# 方法相关常量 (同 iqa.sh / iqa/main.c 的口径表)
METHODS = {
    "psnr": {"perfect": 100.0, "mid": 30.0, "good": 40.0,
             "distort_mode": "lt", "distort_thr": 20.0, "unit": " dB",
             "base_val": 100.0, "cap": 100.0},
    "ssim": {"perfect": 1.0, "mid": 0.9, "good": 0.95,
             "distort_mode": "lt", "distort_thr": 0.8, "unit": "",
             "base_val": 1.0, "cap": None},
}

# iqa 二进制逐文件行 (IQA_DEBUG_PER_IMAGE): "  <rel>  <method> = <value>[ unit]"
# 分值用 (?=\s|$) 前瞻收尾: 避免可选单位组回退吞掉小数部分 (如 48.1234 -> 48)
RE_PER_FILE = re.compile(r"^\s+(.+?)\s{2,}(\w+) = (-?[0-9][0-9.eE+-]*)(?=\s|$)")


def find_iqa_bin(arg: str) -> Path:
    p = Path(arg)
    if p.is_file():
        return p
    sys.exit(f"错误: iqa 二进制不存在: {p} (先跑一次 exp_scripts/iqa.sh 或 make)")


def run_iqa_per_file(iqa_bin: Path, orig_dir: Path, restore_dir: Path,
                     method: str) -> dict[str, str]:
    """跑 iqa 二进制, 返回 {恢复图 rel: 分值原始字符串}; 跳过 stderr."""
    proc = subprocess.run(
        [str(iqa_bin), str(orig_dir), str(restore_dir), method],
        capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit(f"错误: iqa 运行失败 (exit={proc.returncode}):\n{proc.stderr[-2000:]}")
    scores = {}
    for line in proc.stdout.splitlines():
        m = RE_PER_FILE.match(line)
        if not m:
            continue
        rel, mname, val = m.group(1), m.group(2), m.group(3)
        if mname != method:
            continue
        if rel in scores:
            sys.exit(f"错误: iqa 输出重复文件行: {rel}")
        scores[rel] = val
    if proc.stderr.strip():
        print(f"  警告: iqa stderr 有输出 (跳过类信息, 前 5 行):")
        for ln in proc.stderr.strip().splitlines()[:5]:
            print(f"    {ln}")
    return scores


def load_compressed_rels(per_image_csv: Path) -> set[str]:
    """per_image.csv 的 rel (xxx.dlpr) -> 恢复图 rel (xxx.jpg)."""
    rels = set()
    with open(per_image_csv, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            rel = (row.get("rel") or "").strip()
            if not rel:
                continue
            if not rel.endswith(".dlpr"):
                sys.exit(f"错误: per_image.csv 中非 .dlpr rel: {rel}")
            rels.add(rel[: -len(".dlpr")] + ".jpg")
    return rels


def pct(vals: list[float], p: float) -> float:
    """线性插值分位数 (同 numpy 默认 / iqa.sh awk 实现)."""
    n = len(vals)
    if n <= 1:
        return vals[0]
    idx = (n - 1) * p
    lo = int(idx)
    frac = idx - lo
    if lo + 1 >= n:
        return vals[-1]
    return vals[lo] + frac * (vals[lo + 1] - vals[lo])


def disp_pad(key: str, width: int = 10) -> str:
    """按显示列宽补空格 (CJK 记 2 列), 对齐 iqa.sh awk 输出的冒号位置."""
    cols = sum(2 if ord(ch) > 0x2E80 else 1 for ch in key)
    return key + " " * max(0, width - cols)


def render_report(method: str, restore_dir: Path, orig_dir: Path,
                  total: int, comp_n: int, base_n: int,
                  all_vals: list[float], comp_vals: list[float],
                  base_val: float, cfg: dict, elapsed: float,
                  missing_n: int = 0) -> str:
    """渲染修正口径报告 (段落头与旧格式兼容, 供 plot_realworld.py 解析)."""
    unit = cfg["unit"]
    thr = cfg["distort_thr"]
    perfect = cfg["perfect"]
    mid, good = cfg["mid"], cfg["good"]

    # ---- 逐口径样本集合 (封顶后升序) ----
    def capped(vals: list[float]) -> list[float]:
        if cfg["cap"] is None:
            return sorted(vals)
        return sorted(min(v, cfg["cap"]) for v in vals)

    comp_all = list(comp_vals)                              # 口径一: 仅真正压缩图
    withbase_all = comp_vals + [base_val] * base_n          # 口径二: 另计 base (无损常量)
    comp_c = capped(comp_all)
    wb_c = capped(withbase_all)

    def split_distort(vals_c: list[float]):
        nd = [v for v in vals_c if not (v < thr)]
        bad = [v for v in vals_c if v < thr]
        return nd, bad

    comp_nd, comp_bad = split_distort(comp_c)
    wb_nd, wb_bad = split_distort(wb_c)

    # ---- 顶部汇总 (全部恢复图实测, 同原 main.c 口径) ----
    all_c = capped(all_vals)
    mean_all = sum(all_c) / len(all_c)
    mean_comp = (sum(comp_all) / len(comp_all)) if comp_all else float("nan")
    bad_seg = sum(1 for v in all_c if v < mid)
    mid_seg = sum(1 for v in all_c if mid <= v < good)
    good_seg = sum(1 for v in all_c if v >= good)
    perfect_cnt = sum(1 for v in all_c if abs(v - perfect) < 1e-9)

    def stats_lines(vals_c: list[float]) -> str:
        s = sum(vals_c) / len(vals_c)
        rows = [("最大值", vals_c[-1]), ("最小值", vals_c[0]),
                ("1%分位", pct(vals_c, 0.01)), ("10%分位", pct(vals_c, 0.10)),
                ("25%分位", pct(vals_c, 0.25)), ("中位值", pct(vals_c, 0.50)),
                ("75%分位", pct(vals_c, 0.75)), ("90%分位", pct(vals_c, 0.90)),
                ("99%分位", pct(vals_c, 0.99)), ("平均值", s)]
        return "".join(f"    {disp_pad(k)}: {v:.4f}{unit}\n" for k, v in rows)

    cap_note = (f"  注: {method} > {cfg['cap']:g}{unit} 的样本按"
                f" {cfg['cap']:g}{unit} 计入统计\n") if cfg["cap"] is not None else ""

    L = []
    L.append("")
    L.append("=" * 60)
    L.append("  IQA 评估")
    L.append("=" * 60)
    L.append(f"  方法:        {method}")
    L.append(f"  input 目录:  {restore_dir}")
    L.append(f"  original 目录: {orig_dir}")
    L.append(f"  文件数量:    {total}")
    if missing_n > 0:
        L.append(f"  缺失恢复图:  {missing_n} (per_image.csv 登记的压缩图无对应恢复"
                 f" jpg, 两套口径均未计入)")
    L.append(f"  真正压缩图:  {comp_n} (abs_delta_results per_image.csv 登记的"
             f" .dlpr 图, 非base)")
    L.append(f"  base 图数:   {base_n} (反压缩回退保留原 JPEG 的未压缩图,"
             f" 按无损计入含 base 口径;")
    L.append(f"               来源: {total} (恢复图片数) - {comp_n}"
             f" (真正压缩图数) = {base_n})")
    L.append("=" * 60)
    L.append("")
    L.append("")
    L.append(f"  均值 (全部 {total} 文件): {mean_all:.4f}{unit}")
    L.append(f"  均值 (仅 {comp_n} 张真正压缩图, 不带 base): {mean_comp:.4f}{unit}")
    L.append(f"  质量分段 (全部 {total} 张):")
    L.append(f"    较差 ({method} < {mid:.2f})          : {bad_seg} 张")
    L.append(f"    中等 ({mid:.2f} ≤ {method} < {good:.2f}) : {mid_seg} 张")
    L.append(f"    达标 ({method} ≥ {good:.2f})         : {good_seg} 张")
    L.append(f"  完全一致 (等于 {perfect:.2f}): {perfect_cnt} 张")
    L.append("")

    # ---- 口径一: 不带 base (仅真正压缩图) ----
    L.append("=" * 60)
    L.append("  箱线图数据 (不带 base 口径: 仅真正压缩图)")
    L.append("=" * 60)
    L.append(cap_note.rstrip("\n"))
    L.append(f"  失真值 ({method} < {thr:g}{unit}) : {len(comp_bad)} 张")
    if comp_bad:
        L.append(f"  失真值明细 (共 {len(comp_bad)} 张, 升序, 供作图标记):")
        L.extend(f"    {v:.4f}" for v in comp_bad)
    else:
        L.append("  失真值明细: 无")
    L.append(f"  非失真样本: {len(comp_nd)} 张")
    if comp_nd:
        L.append("  非失真统计:")
        L.append(stats_lines(comp_nd).rstrip("\n"))
    else:
        L.append("  无非失真样本, 无法计算箱线图统计")
    L.append("")

    # ---- 口径二: 含 base (回退未压缩图按无损计入) ----
    L.append("=" * 60)
    L.append("  箱线图数据 (含 base 口径: 回退未压缩图按无损计入)")
    L.append("=" * 60)
    if cfg["cap"] is not None:
        L.append(f"  注: {method} > {cfg['cap']:g}{unit} 的样本按"
                 f" {cfg['cap']:g}{unit} 计入统计 (base 图无损, 不受影响)")
    L.append(f"  注: base 图 {base_n} 张按无损计入: {method} = {cfg['base_val']:g}{unit}")
    L.append(f"  base 图数来源: {total} (恢复图片数) - {comp_n}"
             f" (真正压缩图数, per_image.csv) = {base_n}")
    L.append(f"  失真值 ({method} < {thr:g}{unit}) : {len(wb_bad)} 张"
             f" (仅真正压缩图可能失真, base 无损不计失真)")
    L.append(f"  非失真样本: {len(wb_nd)} 张 (非base {len(comp_nd)} 张 +"
             f" base {base_n} 张)")
    if wb_nd:
        L.append("  含 base 统计:")
        L.append(stats_lines(wb_nd).rstrip("\n"))
    else:
        L.append("  无非失真样本, 无法计算箱线图统计")
    L.append("")
    if elapsed < 60:
        L.append(f"  总运行时间  : {elapsed:.2f} 秒")
    else:
        L.append(f"  总运行时间  : {int(elapsed // 60)} 分 {elapsed % 60:.1f} 秒")
    L.append("")
    return "\n".join(L)


def process_q(iqa_bin: Path, root: Path, orig_dir: Path, method: str, q: int,
              dry_run: bool) -> bool:
    cfg = METHODS[method]
    per_image = root / "dlpr" / "abs_delta_results" / f"q{q}" / "per_image.csv"
    restore_dir = root / f"restore_{q}"
    out_path = root / "dlpr" / "iqa_results" / method / f"q{q}.txt"
    if not per_image.is_file():
        print(f"  跳过 q{q}: 缺 {per_image}")
        return False
    if not restore_dir.is_dir():
        print(f"  跳过 q{q}: 缺恢复目录 {restore_dir}")
        return False

    t0 = time.time()
    comp_rels = load_compressed_rels(per_image)
    scores = run_iqa_per_file(iqa_bin, orig_dir, restore_dir, method)
    total = len(scores)
    if total == 0:
        sys.exit(f"错误: q{q} iqa 未产出任何逐文件分值")

    missing = sorted(rel for rel in comp_rels if rel not in scores)
    if missing:
        print(f"  警告: q{q} 有 {len(missing)} 张登记压缩图缺恢复 jpg, 未计入统计"
              f" (例: {missing[0]})")
    avail_rels = comp_rels.difference(missing)
    if not avail_rels:
        sys.exit(f"错误: q{q} 清单内压缩图全部缺恢复 jpg")
    comp_scores = {rel: scores[rel] for rel in avail_rels}
    base_scores = {rel: v for rel, v in scores.items() if rel not in comp_rels}

    # 一致性核验: 回退图必须无损 (位相同 -> 分值 = base_val)
    bad_base = [(rel, v) for rel, v in base_scores.items()
                if abs(float(v) - cfg["base_val"]) > 1e-9]
    if bad_base:
        sys.exit(f"错误: q{q} 有 {len(bad_base)} 张未登记图片的分值非无损"
                 f" ({cfg['base_val']}), 例: {bad_base[:3]}; per_image.csv 可能与"
                 f" restore_{q} 不同轮次")

    comp_vals = [float(v) for v in comp_scores.values()]
    base_n, comp_n = len(base_scores), len(comp_scores)

    # 旧报告交叉核对: 旧 "排除完全一致" 均值 应等于 新不带 base 均值 (若
    # 压缩集与旧报告的非完全一致集重合)
    old_note = ""
    if out_path.is_file():
        text = out_path.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"均值 \(排除 (\d+) 张完全一致, (\d+) 文件\):\s*([\d.]+)", text)
        if m:
            mean_comp = sum(comp_vals) / len(comp_vals)
            tag = "一致" if abs(float(m.group(3)) - mean_comp) < 5e-5 else "不一致"
            miss_note = f" (新口径少 {len(missing)} 张缺恢复图)" if missing else ""
            old_note = (f" (旧报告排除 {m.group(1)} 张完全一致后的均值"
                        f" {m.group(3)} 与新口径{tag}{miss_note})")

    report = render_report(method, restore_dir, orig_dir, total, comp_n, base_n,
                           [float(v) for v in scores.values()], comp_vals,
                           cfg["base_val"], cfg, time.time() - t0,
                           missing_n=len(missing))

    miss_txt = f" + 缺恢复 {len(missing)}" if missing else ""
    print(f"  q{q}: 共 {total} 张 = 真正压缩 {comp_n} + 回退 base {base_n}{miss_txt};"
          f" 不带 base 均值 {sum(comp_vals) / len(comp_vals):.4f}{cfg['unit']},"
          f" 含 base 均值 {(sum(comp_vals) + base_n * cfg['base_val']) / total:.4f}{cfg['unit']}"
          f"{old_note}")
    if dry_run:
        print(f"  [dry-run] 不覆写 {out_path}")
        return True

    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.is_file():
        bak = out_path.parent / f".bak-{time.strftime('%Y%m%d-%H%M%S')}"
        bak.mkdir(exist_ok=True)
        shutil.copy2(out_path, bak / out_path.name)
        print(f"  旧报告已备份: {bak / out_path.name}")
    out_path.write_text(report, encoding="utf-8")
    print(f"  结果: {out_path}")
    return True


def main():
    ap = argparse.ArgumentParser(
        description="重算 dlpr 实验 iqa 统计 (按 per_image.csv 修正 带/不带 base 口径)")
    ap.add_argument("root", help="数据集结果根目录 (含 dlpr/ 与 restore_<Q>/)")
    ap.add_argument("-i", "--orig-dir", default=None,
                    help="原始数据集目录 (默认: ~/data/tiny_datasets/<根目录名>)")
    ap.add_argument("-m", "--methods", default="psnr", help="iqa 方法, 逗号分隔 (默认: psnr)")
    ap.add_argument("-q", "--qualities", default="",
                    help="质量档, 逗号分隔 (默认: 自动发现既有档位)")
    ap.add_argument("--iqa-bin", default=str(PROJECT_ROOT / "iqa" / "bin" / "iqa"),
                    help="iqa 二进制路径")
    ap.add_argument("--dry-run", action="store_true", help="只打印统计不覆写报告")
    args = ap.parse_args()

    root = Path(args.root).expanduser().resolve()
    if not root.is_dir():
        sys.exit(f"错误: 结果根目录不存在: {root}")
    orig_dir = (Path(args.orig_dir).expanduser().resolve() if args.orig_dir
                else Path.home() / "data" / "tiny_datasets" / root.name)
    if not orig_dir.is_dir():
        sys.exit(f"错误: 原始数据集目录不存在: {orig_dir} (用 -i 指定)")

    methods = [m.strip() for m in args.methods.split(",") if m.strip()]
    for m in methods:
        if m not in METHODS:
            sys.exit(f"错误: 暂不支持方法 '{m}' (支持: {', '.join(METHODS)})")

    if args.qualities:
        qualities = [int(x) for x in args.qualities.split(",") if x.strip()]
    else:
        qualities = sorted(int(p.name[1:]) for p in
                           (root / "dlpr" / "abs_delta_results").glob("q*")
                           if p.is_dir() and (root / f"restore_{p.name[1:]}").is_dir())
    if not qualities:
        sys.exit("错误: 未发现任何可重算的质量档 (缺 abs_delta_results/q<Q> 或 restore_<Q>)")

    iqa_bin = find_iqa_bin(args.iqa_bin)
    print(f"数据集根: {root}")
    print(f"原图目录: {orig_dir}")
    print(f"方法: {', '.join(methods)}  质量档: {qualities}")
    print(f"iqa 二进制: {iqa_bin}")
    for m in methods:
        for q in qualities:
            print(f"[{m} q{q}]")
            process_q(iqa_bin, root, orig_dir, m, q, args.dry_run)
    print("完成!")


if __name__ == "__main__":
    main()
