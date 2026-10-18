#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""合并并行分片的 recompress 统计报告为一份全局报告 (-j 并行 compress 专用)。

分片报告由 recompress 的 exp_stats 生成 (文本报告)。合并规则:
  - 总耗时 / 各Pipe耗时 / Item数 / 文件数 / 输入输出大小: 求和
  - 吞吐 / 压缩率 / Pipe占比: 由合计值重算
  - 开始/结束时间: 取最早/最晚
  - 输入/输出路径: 以调用方传入的真实路径覆盖 (分片临时路径无意义)
输出格式与 exp_stats.c 原报告同构。
用法:
  merge_recompress_stats.py --input-dir DIR --output-dir DIR \
      --out FILE REPORT1.txt REPORT2.txt ...
"""
import argparse
import os
import re


def parse_report(path):
    txt = open(path, encoding="utf-8").read()
    d = {"pipes": []}

    def s_val(pat):
        m = re.search(pat, txt)
        return m.group(1).strip() if m else None

    d["start_ts"] = s_val(r"开始时间:\s+(\S+)")
    d["end_str"] = s_val(r"结束时间:\s+(.+)")
    d["method"] = s_val(r"方法:\s+(\S+)")
    d["quality"] = s_val(r"质量等级:\s+(\S+)")
    d["program"] = s_val(r"程序路径:\s+(.+)")
    m = re.search(r"总耗时:\s+([\d.]+)\s*秒", txt)
    d["elapsed"] = float(m.group(1)) if m else 0.0
    m = re.search(r"输入总大小:\s+([\d.]+)\s*MB", txt)
    d["in_mb"] = float(m.group(1)) if m else 0.0
    m = re.search(r"输出总大小:\s+([\d.]+)\s*MB", txt)
    d["out_mb"] = float(m.group(1)) if m else 0.0
    for k, pat in [("total", r"总文件数:\s+(\d+)"),
                   ("compressed", r"实际重压缩数:\s+(\d+)"),
                   ("fallback", r"回退保留原文件数:\s+(\d+)")]:
        m = re.search(pat, txt)
        d[k] = int(m.group(1)) if m else 0
    for m in re.finditer(r"^(\S+)\s+([\d.]+)\s+[\d.]+%\s+(\d+)\s*$", txt, re.M):
        d["pipes"].append((m.group(1), float(m.group(2)), int(m.group(3))))
    return d


def ts_to_readable(ts):
    # 20261012_223931 -> 2026-10-12 22:39:31
    if ts and len(ts) == 15 and ts[8] == "_":
        return "%s-%s-%s %s:%s:%s" % (ts[0:4], ts[4:6], ts[6:8],
                                      ts[9:11], ts[11:13], ts[13:15])
    return ts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--input-dir", required=True)
    ap.add_argument("--output-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("reports", nargs="+")
    args = ap.parse_args()

    reps = [parse_report(p) for p in args.reports]
    reps.sort(key=lambda d: d["start_ts"] or "")

    method = next((r["method"] for r in reps if r["method"]), "")
    quality = next((r["quality"] for r in reps if r["quality"]), "")
    program = next((r["program"] for r in reps if r["program"]), "")
    start_ts = min((r["start_ts"] for r in reps if r["start_ts"]), default="")
    end_str = max((r["end_str"] for r in reps if r["end_str"]), default="")
    start_readable = ts_to_readable(start_ts)

    elapsed = sum(r["elapsed"] for r in reps)
    in_mb = sum(r["in_mb"] for r in reps)
    out_mb = sum(r["out_mb"] for r in reps)
    total = sum(r["total"] for r in reps)
    compressed = sum(r["compressed"] for r in reps)
    fallback = sum(r["fallback"] for r in reps)

    # pipe 名按首份报告顺序, 各报告同名求和 (缺失视为 0)
    pipe_order, pipe_acc = [], {}
    for r in reps:
        for name, sec, items in r["pipes"]:
            if name not in pipe_acc:
                pipe_order.append(name)
                pipe_acc[name] = [0.0, 0]
            pipe_acc[name][0] += sec
            pipe_acc[name][1] += items

    in_bytes = in_mb * 1024.0 * 1024.0
    bps = in_bytes / elapsed if elapsed > 0 else 0.0

    with open(args.out, "w", encoding="utf-8") as f:
        f.write("=== 实验开始: %s ===\n\n" % start_readable)
        f.write("=" * 60 + "\n")
        f.write("  实验结果报告 (recompress)\n")
        f.write("=" * 60 + "\n\n")
        f.write("--- 基本信息 ---\n")
        f.write("开始时间:           %s\n" % start_ts)
        f.write("结束时间:           %s\n" % end_str)
        f.write("输入路径:           %s\n" % args.input_dir)
        f.write("输出路径:           %s\n" % args.output_dir)
        f.write("程序路径:           %s\n" % program)
        f.write("方法:               %s\n" % method)
        f.write("质量等级:           %s\n" % quality)
        f.write("\n")
        f.write("--- 时间统计 ---\n")
        f.write("总耗时:             %.3f 秒\n" % elapsed)
        f.write("\n")
        f.write("--- 吞吐统计 ---\n")
        f.write("总吞吐:             %.2f MB/s (%.0f bytes/s)\n"
                % (bps / (1024.0 * 1024.0), bps))
        f.write("\n")
        f.write("--- 各Pipe耗时 ---\n")
        f.write("%-12s %10s %10s %10s\n" % ("Pipe", "耗时(秒)", "占比", "Item数"))
        f.write("%-12s %10s %10s %10s\n" % ("----", "--------", "----", "-------"))
        for name in pipe_order:
            sec, items = pipe_acc[name]
            pct = 100.0 * sec / elapsed if elapsed > 0 else 0.0
            f.write("%-12s %10.3f %9.1f%% %10d\n" % (name, sec, pct, items))
        f.write("\n")
        f.write("--- 图片统计 ---\n")
        f.write("总文件数:           %d\n" % total)
        f.write("实际重压缩数:       %d\n" % compressed)
        f.write("回退保留原文件数:   %d\n" % fallback)
        f.write("输入总大小:         %.2f MB\n" % in_mb)
        f.write("输出总大小:         %.2f MB\n" % out_mb)
        f.write("\n")
        f.write("--- 压缩率 ---\n")
        if in_mb > 0:
            f.write("整体压缩率:         %.2f%% (输出/输入)\n"
                    % (100.0 * out_mb / in_mb))
        f.write("\n")
        f.write("=" * 60 + "\n")
        f.write("  实验结束: %s\n" % end_str)
        f.write("=" * 60 + "\n")


if __name__ == "__main__":
    main()
