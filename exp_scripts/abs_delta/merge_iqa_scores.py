#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""合并 jpeg_re.sh 并行 IQA 分片的逐图分值，生成可直接交给 iqa.sh -S 的文件。

分片由 iqa.sh -D 产生（C 工具一次解码同时算 psnr/ssim）：
  - 逐图行:  "  <rel>  <method> = <score>[ unit]"
  - 多方法时带 "#METHOD <name>" 分隔的汇总块，其中含
    "  base 图 (与原图逐位一致, 记为 base): N 张"
本脚本按方法收集逐图行、累加各分片 base 张数，并按合并后的分值
重算一段与 C 工具 print_summary 完全一致的汇总块（均值/质量分段/
完全一致），随后由 iqa.sh -S 追加箱线图统计。

只支持 psnr/ssim（C 工具方法）；alex/vgg/squeeze/diff 不走分片合并。

用法:
  merge_iqa_scores.py --parts p0.scores p1.scores ... \
      --methods psnr,ssim --out-dir <目录> [--base-mode 1]
输出: <out-dir>/<method>.scores
"""
import argparse
import os
import re
import sys

CFG = {
    "psnr": {"mid": 30.0, "good": 40.0, "perfect": 100.0, "unit": " dB"},
    "ssim": {"mid": 0.9, "good": 0.95, "perfect": 1.0, "unit": ""},
}

SCORE_RE = re.compile(r" = (-?\d+(?:\.\d+)?)")
BASE_RE = re.compile(r"base 图 .*?: (\d+) 张")


def read_part(path, methods):
    """返回 ({method: [逐图行]}, {method: base 张数})。"""
    scores = {m: [] for m in methods}
    bases = {m: 0 for m in methods}
    has_marker = False
    cur = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("#METHOD "):
                has_marker = True
                cur = line.split(None, 1)[1].strip()
                continue
            for m in methods:
                if "  %s = " % m in line:
                    scores[m].append(line)
                    break
            mb = BASE_RE.search(line)
            if mb:
                n = int(mb.group(1))
                if has_marker:
                    if cur in bases:
                        bases[cur] += n
                elif len(methods) == 1:
                    bases[methods[0]] += n
    return scores, bases


def mean_of(lines):
    """从逐图行提取分值 (浮点)。"""
    vals = []
    for line in lines:
        m = SCORE_RE.search(line)
        if m:
            vals.append(float(m.group(1)))
    return vals


def write_summary(f, method, vals, base_n, base_mode):
    """复刻 iqa/main.c print_summary 的汇总块（不含箱线图统计）。"""
    cfg = CFG[method]
    n = len(vals)
    unit = cfg["unit"]
    perfect = cfg["perfect"]

    f.write("\n")
    if base_mode:
        f.write("  base 图 (与原图逐位一致, 记为 base): %d 张\n" % base_n)

    if n == 0:
        f.write("\n  无有效比较\n")
        return

    total = sum(vals)
    np_vals = [v for v in vals if abs(v - perfect) > 1e-9]
    perfect_cnt = n - len(np_vals)
    bad = sum(1 for v in vals if v < cfg["mid"])
    mid_cnt = sum(1 for v in vals if cfg["mid"] <= v < cfg["good"])
    good_cnt = sum(1 for v in vals if v >= cfg["good"])

    f.write("  均值 (全部 %d%s 文件): %.4f%s\n"
            % (n, " 非base" if base_mode else "", total / n, unit))
    if np_vals:
        f.write("  均值 (排除 %d 张完全一致, %d 文件): %.4f%s\n"
                % (perfect_cnt, len(np_vals), sum(np_vals) / len(np_vals), unit))
    else:
        f.write("  排除完全一致后无差异样本\n")
    f.write("  质量分段:\n")
    f.write("    较差 (%s < %.2f)          : %d 张\n"
            % (method, cfg["mid"], bad))
    f.write("    中等 (%.2f ≤ %s < %.2f) : %d 张\n"
            % (cfg["mid"], method, cfg["good"], mid_cnt))
    f.write("    达标 (%s ≥ %.2f)         : %d 张\n"
            % (method, cfg["good"], good_cnt))
    f.write("  完全一致 (等于 %.2f): %d 张\n" % (perfect, perfect_cnt))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--parts", nargs="+", required=True)
    ap.add_argument("--methods", default="psnr,ssim")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--base-mode", type=int, default=0)
    args = ap.parse_args()

    methods = [m.strip() for m in args.methods.split(",") if m.strip()]
    if not methods:
        print("错误: --methods 为空", file=sys.stderr)
        return 1
    for m in methods:
        if m not in CFG:
            print("错误: 分片合并仅支持 psnr/ssim，收到 '%s'" % m,
                  file=sys.stderr)
            return 1

    parts = [p for p in args.parts if p]
    if not parts:
        print("错误: --parts 为空", file=sys.stderr)
        return 1

    all_scores = {m: [] for m in methods}
    all_bases = {m: 0 for m in methods}
    for p in parts:
        if not os.path.exists(p):
            print("错误: 分片分值文件不存在: %s" % p, file=sys.stderr)
            return 1
        scores, bases = read_part(p, methods)
        for m in methods:
            all_scores[m].extend(scores[m])
            all_bases[m] += bases[m]

    os.makedirs(args.out_dir, exist_ok=True)
    for m in methods:
        out = os.path.join(args.out_dir, "%s.scores" % m)
        with open(out, "w", encoding="utf-8") as f:
            for line in all_scores[m]:
                f.write(line + "\n")
            write_summary(f, m, mean_of(all_scores[m]),
                          all_bases[m], args.base_mode == 1)
        print("  合并 %-4s: %d 个分值, base=%d -> %s"
              % (m, len(all_scores[m]), all_bases[m], out), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
