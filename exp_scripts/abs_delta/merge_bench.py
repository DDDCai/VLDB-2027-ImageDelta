#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""合并 jls.sh -j 并行分片的 bench_abs_delta_jpegls 输出为全局结果。

统计口径严格复刻 bench_abs_delta_jpegls.c 的 C 实现:
  - 像素级 |Δ|: 从合并后的 256-bin 直方图重算 (hist_pct_lin 线性插值分位,
    与 abs_pix_stats_from_hist / save_pix_block 逐位一致)
  - 按图箱线图 / 恢复时延: 从 per_image.csv 逐行重算 (bench_pct_lin 线性
    插值分位, 与 bench_box_compute / iqa_arr_pct 一致)
  - iqa 分值: psnr 统计口径 cap 100 (与 iqa.sh 一致); 打分样本 = csv
    score 列非空行 (JPLS 被压缩图); base = 总图片数 - JPLS 恢复图片数,
    含 base 口径按无损常量计入 (同 save_iqa_file)
  - 计数键 (cmp_total/restored_ok/restore_fail/fallback_count/compare_ok/
    compare_fail/wall_s) 各分片求和; JPLS 恢复图片数取各分片 restore
    summary 的 jpls_images (旧分片无该键时按 CSV 非回退行数)
  - 恢复时延三段: [含 base] = 全部实测 (JPLS + 回退文件), [不含 base]
    = JPLS, [仅 fallback] = 回退文件; 回退行 restore_ms 为实测 JPEG
    解码到像素的耗时 (不再 0ms)
用法:
  merge_bench.py --parts D1 D2 ... --methods none|psnr[,ssim] --near <n> \
                 --total-imgs <N> --cmp-dir <显示用> --orig-dir <显示用> \
                 --out-summary S --out-restore R --out-csv C --out-hist H \
                 [--iqa-tpl "<模板,%s=方法名>"]
"""
import argparse
import csv
import math
import os

METHOD_CFG = {
    "psnr": {"perfect": 100.0, "cap100": True,  "distort_thr": 20.0,
             "distort_disp": "20 dB", "mid_thr": 30.0, "good_thr": 40.0,
             "perfect_disp": "100 dB", "unit": " dB"},
    "ssim": {"perfect": 1.0, "cap100": False, "distort_thr": 0.8,
             "distort_disp": "0.8", "mid_thr": 0.9, "good_thr": 0.95,
             "perfect_disp": "1", "unit": ""},
}
SUM_INT_KEYS = ["cmp_total", "restored_ok", "restore_fail",
                "fallback_count", "compare_ok", "compare_fail"]


# ---- 线性插值分位 (复刻 bench_pct_lin / iqa_arr_pct: numpy type-7) ----
def pct_lin(sorted_v, q):
    n = len(sorted_v)
    if n == 1:
        return sorted_v[0]
    pos = (n - 1) * q
    i = int(pos)
    if i + 1 >= n:
        return sorted_v[n - 1]
    frac = pos - i
    return sorted_v[i] + frac * (sorted_v[i + 1] - sorted_v[i])


# ---- 像素级统计 (复刻 abs_pix_stats_from_hist + hist_value_at_rank) ----
def hist_value_at_rank(hist, rank):
    cum = 0
    for v in range(256):
        cum += hist[v]
        if cum > rank:
            return v
    return 255


def hist_pct_lin(hist, n, q):
    if n == 0:
        return 0.0
    if n == 1:
        return float(hist_value_at_rank(hist, 0))
    pos = (n - 1) * q
    i = int(pos)
    if i + 1 >= n:
        return float(hist_value_at_rank(hist, n - 1))
    frac = pos - i
    vi = float(hist_value_at_rank(hist, i))
    vi1 = float(hist_value_at_rank(hist, i + 1))
    return vi + frac * (vi1 - vi)


def delta_block(hist, n):
    """|Δ| 像素级统计 (键/精度对应 save_pix_block)。"""
    total = sum(v * c for v, c in enumerate(hist))
    zero = hist[0]
    nz = n - zero
    q = {t: hist_pct_lin(hist, n, p) for t, p in
         [("p1", 0.01), ("p10", 0.10), ("q1", 0.25), ("median", 0.50),
          ("q3", 0.75), ("p90", 0.90), ("p99", 0.99), ("p999", 0.999)]}
    return {
        "pixels": n,
        "mean": total / n,
        "min": float(hist_value_at_rank(hist, 0)),
        "p1": q["p1"], "p10": q["p10"], "q1": q["q1"],
        "median": q["median"], "q3": q["q3"], "p90": q["p90"],
        "p99": q["p99"], "p999": q["p999"],
        "max": float(hist_value_at_rank(hist, n - 1)),
        "iqr": q["q3"] - q["q1"],
        "zero_ratio": zero / n,
        "nonzero_ratio": 1.0 - zero / n,
        "nonzero_mean": (total / nz) if nz else 0.0,
    }


def box_stats(values):
    """箱线图统计 (复刻 bench_box_compute)。"""
    s = sorted(values)
    n = len(s)
    q = {t: pct_lin(s, p) for t, p in
         [("p1", 0.01), ("p10", 0.10), ("q1", 0.25), ("median", 0.50),
          ("q3", 0.75), ("p90", 0.90), ("p99", 0.99)]}
    return {
        "count": n, "mean": sum(s) / n, "min": s[0], "max": s[n - 1],
        "p1": q["p1"], "p10": q["p10"], "q1": q["q1"],
        "median": q["median"], "q3": q["q3"], "p90": q["p90"], "p99": q["p99"],
        "iqr": q["q3"] - q["q1"],
    }


def load_kv(path):
    """读 key=value 文本 (忽略 # 注释/空行), 返回 dict。"""
    kv = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            kv[k.strip()] = v.strip()
    return kv


def load_csv(parts):
    """拼接各分片 per_image.csv (表头取第一片)。返回表头 + 行 dict 列表。"""
    header, rows = None, []
    for p in parts:
        pf = os.path.join(p, "per_image.csv")
        if not os.path.exists(pf):
            continue
        with open(pf, newline="") as f:
            r = csv.reader(f)
            h = next(r)
            if header is None:
                header = h
            for row in r:
                if not row:
                    continue
                rows.append(dict(zip(h, row)))
    return header, rows


def load_hist(parts):
    """聚合各分片 hist.csv (0..255 全行)。"""
    hy = [0] * 256
    ha = [0] * 256
    seen = False
    for p in parts:
        pf = os.path.join(p, "hist.csv")
        if not os.path.exists(pf):
            continue
        seen = True
        with open(pf, newline="") as f:
            r = csv.reader(f)
            next(r)
            for row in r:
                if not row:
                    continue
                d = int(row[0])
                hy[d] += int(row[1])
                ha[d] += int(row[2])
    return (hy, ha) if seen else ([0] * 256, [0] * 256)


def fmt_pix_block(f, prefix, s):
    """复刻 save_pix_block 的键序与精度。"""
    f.write("%spixels=%d\n" % (prefix, s["pixels"]))
    f.write("%smean=%.6f\n" % (prefix, s["mean"]))
    f.write("%smin=%.0f\n" % (prefix, s["min"]))
    for k in ["p1", "p10", "q1", "median", "q3", "p90", "p99", "p999"]:
        f.write("%s%s=%.4f\n" % (prefix, k, s[k]))
    f.write("%smax=%.0f\n" % (prefix, s["max"]))
    f.write("%siqr=%.4f\n" % (prefix, s["iqr"]))
    f.write("%szero_ratio=%.8f\n" % (prefix, s["zero_ratio"]))
    f.write("%snonzero_ratio=%.8f\n" % (prefix, s["nonzero_ratio"]))
    f.write("%snonzero_mean=%.6f\n" % (prefix, s["nonzero_mean"]))


def fmt_img_block(f, prefix, b):
    """复刻 save_img_block 的键序与精度 (仅统计键, 不含 fail/wall_s)。"""
    f.write("%scount=%d\n" % (prefix, b["count"]))
    f.write("%smean=%.6f\n" % (prefix, b["mean"]))
    f.write("%smin=%.6f\n" % (prefix, b["min"]))
    for k in ["p1", "p10", "q1", "median", "q3", "p90", "p99"]:
        f.write("%s%s=%.6f\n" % (prefix, k, b[k]))
    f.write("%smax=%.6f\n" % (prefix, b["max"]))
    f.write("%siqr=%.6f\n" % (prefix, b["iqr"]))


def fmt_box_block(f, prefix, b, fail, wall_s):
    """复刻 bench_box_save_block 的键序与精度 (含 fail/wall_s)。"""
    f.write("%scount=%d\n" % (prefix, b["count"]))
    f.write("%sfail=%d\n" % (prefix, fail))
    f.write("%swall_s=%.2f\n" % (prefix, wall_s))
    f.write("%smean=%.6f\n" % (prefix, b["mean"]))
    f.write("%smin=%.6f\n" % (prefix, b["min"]))
    for k in ["p1", "p10", "q1", "median", "q3", "p90", "p99"]:
        f.write("%s%s=%.6f\n" % (prefix, k, b[k]))
    f.write("%smax=%.6f\n" % (prefix, b["max"]))
    f.write("%siqr=%.6f\n" % (prefix, b["iqr"]))


def fmt_time_s(wall_s):
    """复刻 save_iqa_file 尾段的总运行时间格式。"""
    if wall_s < 60.0:
        return "  总运行时间  : %.2f 秒\n" % wall_s
    return "  总运行时间  : %d 分 %.1f 秒\n" % (int(wall_s / 60.0),
                                              math.fmod(wall_s, 60.0))


def iqa_stats_block(f, values, nb, bv, unit, label):
    """复刻 iqa_stats_block (升序样本, nb>0 时并入无损常量后统计)。

    标签逐行字面复刻 C 的 fprintf 格式串 (中文全角对齐用固定空格,
    不做通用格式化, 保证与单实例输出逐字节一致)。"""
    m = list(values)
    if nb > 0:
        m.extend([bv] * nb)
    m.sort()
    nt = len(m)
    f.write("%s\n" % label)
    if nt == 0:
        f.write("  无非失真样本, 无法计算箱线图统计\n")
        return
    f.write("    最大值    : %.4f%s\n" % (m[nt - 1], unit))
    f.write("    最小值    : %.4f%s\n" % (m[0], unit))
    f.write("    1%%分位    : %.4f%s\n" % (pct_lin(m, 0.01), unit))
    f.write("    10%%分位   : %.4f%s\n" % (pct_lin(m, 0.10), unit))
    f.write("    25%%分位   : %.4f%s\n" % (pct_lin(m, 0.25), unit))
    f.write("    中位值    : %.4f%s\n" % (pct_lin(m, 0.50), unit))
    f.write("    75%%分位   : %.4f%s\n" % (pct_lin(m, 0.75), unit))
    f.write("    90%%分位   : %.4f%s\n" % (pct_lin(m, 0.90), unit))
    f.write("    99%%分位   : %.4f%s\n" % (pct_lin(m, 0.99), unit))
    f.write("    平均值    : %.4f%s\n" % (sum(m) / nt, unit))


def save_iqa_report(path, mi_name, cfg, scores_raw, jpls_ok, base_n,
                    total_imgs, cmp_dir, orig_dir, wall_s):
    """复刻 save_iqa_file 的报告式文本 (格式与 iqa.sh 汇总一致)。

    scores_raw: 原值分值样本 (未封顶); psnr 统计口径 >100 封顶 100。
    """
    ns_all = len(scores_raw)
    scores = [min(s, 100.0) if cfg["cap100"] else s for s in scores_raw]
    scores.sort()
    k = 0                            # 失真样本数 (升序前缀段)
    while k < ns_all and scores[k] < cfg["distort_thr"]:
        k += 1
    nd = ns_all - k                  # 非失真样本数
    distorted = scores[:k]

    sum_all = sum(scores_raw)
    np_vals = [s for s in scores_raw
               if abs(s - cfg["perfect"]) > 1e-9]
    bad = sum(1 for s in scores_raw if s < cfg["mid_thr"])
    mid_cnt = sum(1 for s in scores_raw if cfg["mid_thr"] <= s < cfg["good_thr"])
    good_cnt = sum(1 for s in scores_raw if s >= cfg["good_thr"])
    perfect_cnt = ns_all - len(np_vals)

    out_dir = os.path.dirname(os.path.abspath(path))
    os.makedirs(out_dir, exist_ok=True)

    with open(path, "w") as f:
        f.write("\n")
        f.write("============================================================\n")
        f.write("  IQA 评估 (重编码前解码还原像素直评, 不落盘恢复图)\n")
        f.write("============================================================\n")
        f.write("  方法:        %s\n" % mi_name)
        f.write("  input 目录:  %s (jls 数据集; 解码还原像素直接评估)\n" % cmp_dir)
        f.write("  original 目录: %s\n" % orig_dir)
        f.write("  文件数量:    %d\n" % jpls_ok)
        if total_imgs > 0:
            f.write("  base 图数:   %d (仅作 base 的回退图 (保留原 JPEG 字节) 与未压缩图,\n"
                    % base_n)
            f.write("               按无损计入含 base 口径; 来源: -t %d (总图片数) - "
                    "%d (JPLS 恢复图片数) = %d)\n"
                    % (total_imgs, jpls_ok, base_n))
        else:
            f.write("  base 图数:   未指定总图片数 (-t), 按 base 0 张计 (两节箱线图数据相同)\n")
        f.write("============================================================\n")
        f.write("\n\n")

        if ns_all > 0:
            f.write("  均值 (全部 %d 文件): %.4f%s\n"
                    % (ns_all, sum_all / ns_all, cfg["unit"]))
            if np_vals:
                f.write("  均值 (排除 %d 张完全一致, %d 文件): %.4f%s\n"
                        % (perfect_cnt, len(np_vals),
                           sum(np_vals) / len(np_vals), cfg["unit"]))
            else:
                f.write("  排除完全一致后无差异样本\n")
        else:
            f.write("  均值 (全部 0 文件): N/A (无打分样本: 全部 .jls 为回退文件"
                    " —— 未真正压缩, 无失真)\n")
            f.write("  排除完全一致后无差异样本\n")
        f.write("  质量分段:\n")
        f.write("    较差 (%s < %.2f)          : %d 张\n"
                % (mi_name, cfg["mid_thr"], bad))
        f.write("    中等 (%.2f ≤ %s < %.2f) : %d 张\n"
                % (cfg["mid_thr"], mi_name, cfg["good_thr"], mid_cnt))
        f.write("    达标 (%s ≥ %.2f)         : %d 张\n"
                % (mi_name, cfg["good_thr"], good_cnt))
        f.write("  完全一致 (等于 %.2f): %d 张\n"
                % (cfg["perfect"], perfect_cnt))

        # ---- 口径一: 仅被压缩 (JPLS) 图 ----
        f.write("\n")
        f.write("============================================================\n")
        f.write("  箱线图数据 (失真区域按固定阈值划分, 非离群点算法)\n")
        f.write("============================================================\n")
        if cfg["cap100"]:
            f.write("  注: psnr > 100 dB 的样本按 100 dB 计入统计\n")
        f.write("  失真值 (%s < %s) : %d 张\n"
                % (mi_name, cfg["distort_disp"], k))
        if k > 0:
            f.write("  失真值明细 (共 %d 张, 升序, 供作图标记):\n" % k)
            for v in distorted:
                f.write("    %.4f\n" % v)
        else:
            f.write("  失真值明细: 无\n")
        if nd > 0:
            f.write("  非失真样本: %d 张\n" % nd)
            iqa_stats_block(f, scores[k:], 0, 0.0, cfg["unit"],
                            "  非失真统计:")
        else:
            f.write("  无非失真样本, 无法计算箱线图统计\n")

        # ---- 口径二: 另计 base 图 (base 完全无损, 按无损常量计入) ----
        f.write("\n")
        f.write("============================================================\n")
        f.write("  箱线图数据 (含 base 口径: base 图按无损计入)\n")
        f.write("============================================================\n")
        if base_n > 0:
            if cfg["cap100"]:
                f.write("  注: psnr > 100 dB 的样本按 100 dB 计入统计 (base 图无损, 不受影响)\n")
            f.write("  注: base 图 %d 张按无损计入: %s = %s\n"
                    % (base_n, mi_name, cfg["perfect_disp"]))
        else:
            f.write("  注: base 图 0 张, 本节统计与上一节相同\n")
        if total_imgs > 0:
            f.write("  base 图数来源: -t %d (总图片数) - %d (JPLS 恢复图片数) = %d\n"
                    % (total_imgs, jpls_ok, base_n))
        else:
            f.write("  base 图数来源: 未指定总图片数 (-t), 按 base 0 张计\n")
        f.write("  失真值 (%s < %s) : %d 张 (与上一节相同, base 无损不计失真)\n"
                % (mi_name, cfg["distort_disp"], k))
        if nd + base_n > 0:
            f.write("  非失真样本: %d 张 (非base %d 张 + base %d 张)\n"
                    % (nd + base_n, nd, base_n))
            iqa_stats_block(f, scores[k:], base_n, cfg["perfect"],
                            cfg["unit"], "  含 base 统计:")
        else:
            f.write("  无非失真样本, 无法计算箱线图统计\n")

        # ---- 总运行时间 (iqa.sh 尾段格式) ----
        f.write("\n")
        f.write(fmt_time_s(wall_s))
        f.write("\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--parts", nargs="+", required=True)
    ap.add_argument("--methods", default="none")
    ap.add_argument("--near", default="")
    ap.add_argument("--total-imgs", type=int, default=0)
    ap.add_argument("--cmp-dir", default="")
    ap.add_argument("--orig-dir", default="")
    ap.add_argument("--out-summary", required=True)
    ap.add_argument("--out-restore", required=True)
    ap.add_argument("--out-csv", required=True)
    ap.add_argument("--out-hist", required=True)
    ap.add_argument("--iqa-tpl", default="")
    args = ap.parse_args()

    methods = [m.strip() for m in args.methods.split(",")
               if m.strip() and m.strip() != "none"]
    parts = [p for p in args.parts if p]

    # ---- 分片 summary 计数求和 + restore.txt 的 jpls_images (JPLS 数) ----
    # 注: restore.txt 的 total_images 现在是 "全部实测样本" (JPLS + 回退),
    # iqa 的恢复图片数需取 jpls_images (旧分片无该键时按 CSV 非回退行数回退)
    sums = {k: 0 for k in SUM_INT_KEYS}
    wall_s = 0.0
    jpls_ok = 0
    have_jpls = False
    for p in parts:
        kv = load_kv(os.path.join(p, "summary.txt"))
        for k in SUM_INT_KEYS:
            sums[k] += int(float(kv.get(k, "0").split()[0]))
        wall_s += float(kv.get("wall_s", "0").split()[0])
        rtxt = os.path.join(p, "restore.txt")
        if os.path.exists(rtxt):
            rkv = load_kv(rtxt)
            if "jpls_images" in rkv:
                jpls_ok += int(float(rkv["jpls_images"].split()[0]))
                have_jpls = True

    # ---- per_image.csv ----
    header, rows = load_csv(parts)
    if not have_jpls:
        # 分片未落 -r 或无 jpls_images 时回退: 非回退行数
        jpls_ok = sum(1 for r in rows if r.get("is_fallback", "0") == "0")
    fallback_count = sums["fallback_count"]
    os.makedirs(os.path.dirname(os.path.abspath(args.out_csv)), exist_ok=True)
    with open(args.out_csv, "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(header)
        for r in rows:
            w.writerow([r.get(c, "") for c in header])

    # ---- hist.csv ----
    hy, ha = load_hist(parts)
    with open(args.out_hist, "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(["abs_diff", "count_y", "count_all"])
        for d in range(256):
            w.writerow([d, hy[d], ha[d]])

    # ---- abs_delta summary (复刻 save_summary) ----
    os.makedirs(os.path.dirname(os.path.abspath(args.out_summary)), exist_ok=True)
    with open(args.out_summary, "w") as f:
        f.write("# bench_abs_delta_jpegls 恢复像素绝对差量分布统计\n")
        f.write("# 口径: JPEG-LS 三平面解码还原像素 (原 JPEG head 重编码之前)\n")
        f.write("#       vs 原图 raw YCbCr 解码像素, |Δ|∈[0,255] 整数\n")
        f.write("#       覆盖全部 .jls 产物: 回退文件 (保留原 JPEG 字节) 恢复与\n")
        f.write("#       原图逐位一致, 按全零差量纳入分布 (张数见 fallback_count)\n")
        f.write("#       JPLS 产物恢复像素误差由 JPEG-LS 标准保证 |Δ| <= NEAR,\n")
        f.write("#       本统计实测其在 [0,NEAR] 上的分布形状\n")
        f.write("#       Y 平面 = 主口径; 全平面 = Y+Cb+Cr (色度同样经 JPEG-LS\n")
        f.write("#       近无损编码, 与 compass pixel 模式色度恒零差不同)\n")
        f.write("#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n")
        f.write("#       全部指标按所有样本计算, 不剔除离群点\n")
        f.write("#       (-j 并行分片经 merge_bench.py 精确合并, 口径与单实例一致)\n")
        f.write("method=JPEG-LS (三平面独立编码, CharLS)\n")
        f.write("near=%s\n" % args.near)
        for k in SUM_INT_KEYS:
            f.write("%s=%d\n" % (k, sums[k]))
        f.write("wall_s=%.2f\n" % wall_s)
        if sum(hy) > 0:
            f.write("# [像素级 | Y 平面] (全部成功比较图聚合)\n")
            fmt_pix_block(f, "y_", delta_block(hy, sum(hy)))
            f.write("# [像素级 | 全平面 Y+Cb+Cr]\n")
            fmt_pix_block(f, "all_", delta_block(ha, sum(ha)))
        col_map = [("img_mean_", "mean_abs_y"), ("img_max_", "max_abs_y"),
                   ("img_p99_", "p99_abs_y")]
        # 三列同源 (同一 csv 行写), 非空性一致; 全空 (无成功比较图) 则整段跳过
        have_img = bool(rows) and "mean_abs_y" in (header or []) \
            and any(r.get("mean_abs_y") for r in rows)
        if have_img:
            vals_by_col = {col: [float(r[col]) for r in rows if r.get(col)]
                           for _, col in col_map}
            f.write("# [按图箱线图 | 每图 mean|Δ|_y 为样本]\n")
            fmt_img_block(f, "img_mean_", box_stats(vals_by_col["mean_abs_y"]))
            f.write("# [按图箱线图 | 每图 max|Δ|_y 为样本]\n")
            fmt_img_block(f, "img_max_", box_stats(vals_by_col["max_abs_y"]))
            f.write("# [按图箱线图 | 每图 P99|Δ|_y 为样本]\n")
            fmt_img_block(f, "img_p99_", box_stats(vals_by_col["p99_abs_y"]))

    # ---- restore summary (复刻 restore_summary_save) ----
    def fcol(r, name):
        v = r.get(name, "")
        return float(v) if v not in ("", None) else 0.0

    ms_all = [fcol(r, "restore_ms") for r in rows]
    ms_nb = [fcol(r, "restore_ms") for r in rows
             if r.get("is_fallback", "0") == "0"]
    ms_fb = [fcol(r, "restore_ms") for r in rows
             if r.get("is_fallback", "0") == "1"]
    r_time_s = sum(ms_all) / 1e3
    os.makedirs(os.path.dirname(os.path.abspath(args.out_restore)), exist_ok=True)
    with open(args.out_restore, "w") as f:
        f.write("# bench_abs_delta_jpegls 恢复时延统计 (单位: ms, 全部按所有样本计算)\n")
        f.write("# 统一口径: 每张图实测 \"从该文件得到像素所需时间\" (无重编码与落盘,\n")
        f.write("#   不含原图解码 / |Δ| 统计 / iqa); wall_s/总耗时含统计与 iqa 开销\n")
        if ms_all:
            f.write("# [含 base] 全体 = JPLS 被压缩图 + 回退文件, 全部实测\n")
            fmt_box_block(f, "", box_stats(ms_all), sums["restore_fail"],
                          r_time_s)
            f.write("fallback_count=%d\n" % fallback_count)
        f.write("total_time_s=%.2f\n" % r_time_s)
        f.write("total_images=%d\n" % len(rows))
        f.write("jpls_images=%d\n" % jpls_ok)
        f.write("throughput_imgs_per_s=%.3f\n"
                % (len(rows) / r_time_s if r_time_s > 0 else 0.0))
        if ms_nb:
            f.write("# [不含 base] 仅 JPLS 被压缩图的单图恢复时延 (键名加 nonbase_ 前缀)\n")
            fmt_box_block(f, "nonbase_", box_stats(ms_nb), sums["restore_fail"],
                          r_time_s)
        if ms_fb:
            f.write("# [仅 fallback] 仅回退文件 (内容为原 JPEG 字节) 的 JPEG 解码到像素\n")
            f.write("#   (键名加 fallback_ 前缀; 归因段)\n")
            fmt_box_block(f, "fallback_", box_stats(ms_fb), 0, r_time_s)
            f.write("fallback_images=%d\n" % len(ms_fb))

    # ---- iqa 逐方法输出 (复刻 save_iqa_file, 格式与 iqa.sh 汇总一致) ----
    if not methods:
        return 0
    if not args.iqa_tpl or "%s" not in args.iqa_tpl:
        print("警告: 未给 --iqa-tpl, iqa 结果不输出", flush=True)
        return 0
    col_by_m = {"score_%s" % m: m for m in methods}
    for m in methods:
        col = "score_%s" % m
        if col not in (header or []):
            print("警告: 分片 csv 无 %s 列 (分片未启用 -q?), 跳过 %s"
                  % (col, m), flush=True)
            continue
        cfg = METHOD_CFG[m]
        raw = [float(r[col]) for r in rows if r.get(col)]
        # 零打分样本且无 base (同 save_iqa_file): 跳过输出 (非致命)
        base_n = max(0, args.total_imgs - jpls_ok) if args.total_imgs > 0 else 0
        if len(raw) == 0 and base_n == 0:
            print("警告: iqa (%s): 无打分样本且无 base 图, 跳过输出" % m,
                  flush=True)
            continue
        save_iqa_report(args.iqa_tpl.replace("%s", m), m, cfg, raw,
                        jpls_ok, base_n, args.total_imgs,
                        args.cmp_dir, args.orig_dir, wall_s)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
