#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""summarize_abs_delta.py — abs_delta 实验统计数据汇总 (3 数据集 x 12 方法)

本脚本自包含: 报告解析与结果发现逻辑全部在本文件内实现 (不 import
realworld/plot_realworld.py, 也不依赖 matplotlib/numpy), 只读 abs_delta
结果目录并汇总以下四类数据:

    1. psnr 箱线图数据 (iqa 不计 base 口径: 仅被压缩/恢复出的图)
    2. reduction 率 (%)      主口径 = 100 x (1 - (输出 + 指纹索引)/输入);
                             另附不含索引对照与报告自带的非Base压缩率
    3. 压缩吞吐 (MB/s)
    4. 恢复时延箱线图数据 (bench 不含 base 口径)
    5. 平均每像素误差      = abs_delta_results/hist.csv 的 Σ|Δ| / 数据集总像素数
                             (分母为该数据集全部图片的 YUV 像素数, 未压缩 base 图
                             误差计 0 参与摊薄; 无损方法无 hist.csv, 误差按 0 计;
                             dlpr/mlic/compass-sift/compass-xfeat 为 tiny 数据集
                             口径, 分母用 tiny 总像素数)
    6. 量化扫描            compass q2-6,10 / jls near1-5,9 / dlpr q1-5 的
                            reduction 率 / 平均每像素误差 / 带 base psnr 1% 分位
    7. psnr 箱线图数据 (含 base 口径: 仅作 base 的未压缩/回退保留图按无损 100 dB
                           计入, 即 iqa 报告 '含 base 统计' 段; 报告无该段时记 N/A)
    8. 恢复时延箱线图数据 (含 base 口径: 仅作 base 的未压缩/回退保留图时延计 0 ms,
                           即 bench summary 的不带前缀键; 报告无该段时记 N/A)
    9. 最大误差值 max|Δ| (hist.csv 实测; 无损方法记 0) 与 非base 图占比
       (= 非base 图数 / 该次运行输入图数; 非base 图数优先取压缩报告的图片统计字段:
        compass/imdedup 的 非Base图片数, 重压缩工具 xdelta/jxl/jls/dlpr 的 实际重压缩数,
        只给 base 时按 总图数 - base 图数 补出; pxdedup/mlic 报告无该字段则退回 iqa
        非base 样本数)。分母 = 报告的 总图片数/总文件数, 缺时用 iqa 含 base 样本数,
        再缺用 DATASET_TOTAL_IMGS。注意这是非base 图数占比, 不是 dedup 的 recall。


方法代表设置 (与 plot/plot_abs_delta.py 一致):
    compass q10 / pxdedup q5 / jxl / imdedup / xdelta / jls near9 / mlic q6 / dlpr q5
    + compass-jxl (compass 的 --jxl-base 变体) 与 compass-jls (compass 的 --jls-base
    变体), 设置同为 q10;
    + compass-sift / compass-xfeat (ImageDelta 换用 SIFT / XFeat 局部特征, HNSW 索引,
    同为 q10), 本轮在 tiny 子集 (~1000 张) 上运行; 见下方布局说明

abs_delta 目录布局 (各方法结果根: <root>/<数据集>/<方法>/):
    compass-jxl   变体方法 (jxl_base.sh, --jxl-base): 结果根目录名是
                  <数据集>/jxl-base/ 而非方法名, 内部布局与 compass 完全相同
                  (compress_results/q10/<时间戳>+compass+auto.txt,
                  restore_results/q10/summary.txt, iqa_results/q10/psnr/summary.txt,
                  abs_delta_results/q10/hist.csv); 变体映射见 METHOD_RESULT_DIRS
    compass-jls   变体方法 (jls_base.sh, --base-codec jpegls): 结果根目录名是
                  <数据集>/jls-base/, 内部布局同 compass-jxl; 区别在 base/放弃压缩图
                  由 JPEG-LS 近无损 (Near=9) 压缩落盘 .jls —— .jls 本身有损, 故与
                  .cmp 同池计入非 base 样本 (hist.csv 里 depth=1), 含 base 段的
                  'base 图按无损' 只指放弃压缩后按原样保留的原图 (通常 0~2000 张)
    compass-sift  变体方法 (ImageDelta + SIFT 局部特征, HNSW 索引): 结果根目录名是
    compass-xfeat <数据集>/sift/hnsw/ 与 <数据集>/xfeat/hnsw/ (比 compass 多一层
                  索引类型目录), 内部布局与 compass 相同 (compress_results/q10/
                  <时间戳>+localfeat+auto.txt, restore_results/q10/summary.txt,
                  iqa_results/q10/psnr/summary.txt, abs_delta_results/q10/hist.csv);
                  报告工具名是 localfeat (本批为 tiny 子集 ~1000 张, 自动带 [tiny])
    compass/jls   量化为一级目录: compress_results/<q10|near9>/*.txt,
                  restore_results/<q10|near9>/summary.txt,
                  iqa_results/<q10|near9>/<指标>/summary.txt
    dlpr/mlic     量化在文件名: compress_results/q<N>/*.txt,
                  restore_results/q<N>.txt, iqa_results/<指标>/q<N>.txt
    pxdedup       压缩报告平铺在 compress_results/ 下 (无子目录);
                  restore/iqa 为 q5.txt
    无量化方法    压缩报告平铺, restore/iqa 为 summary.txt
    无损方法      iqa 只有 diff/summary.txt (字节校验), psnr 按无损常量 100 dB 回退
    压缩报告名    形如 <时间戳>+<工具>.txt, 按各方法工具名过滤后取最新一份

输出 (默认写本目录):
    summary_abs_delta.txt            人类可读汇总 (9 段表 + 注意事项 + 数据源清单;
                                     [7] = 含 base 口径 psnr, [9] = 最大误差值 max|Δ|
                                     与非base 图占比, 供绘图脚本可选读取)
    psnr_box_nonbase.csv             质量箱线图数据 (行 = 数据集,方法; 列 = 分位统计)
    latency_box_nonbase.csv          时延箱线图数据
    reduction.csv                    reduction 率
    throughput.csv                   压缩吞吐
    mean_abs_error_per_pixel.csv     平均每像素误差
    quant_sweep.csv                  量化扫描 (compass/jls/dlpr 各量化等级)

用法:
    python3 summarize_abs_delta.py [--root <abs_delta 根目录>] [--out <输出目录>]
"""

from __future__ import annotations

import argparse
import csv
import math
import re
import sys
import textwrap
from dataclasses import dataclass, field
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_ABS_DELTA = _HERE.parent                        # abs_delta/

# ============================================================================
# 一、配置: 数据集 / 方法代表设置 / 口径
# ============================================================================

DATASETS = ["seed-data-edit", "imagepulsev2", "mix"]
METHODS: list[tuple[str, int | None]] = [
    ("xdelta", None),
    ("imdedup", None),
    ("pxdedup", 5),
    ("compass", 10),
    ("compass-jxl", 10),                     # 变体: 结果目录 jxl-base/ (--jxl-base)
    ("compass-jls", 10),                     # 变体: 结果目录 jls-base/ (--base-codec jpegls)
    ("compass-sift", 10),                    # 变体: 结果目录 sift/hnsw/ (ImageDelta+SIFT)
    ("compass-xfeat", 10),                   # 变体: 结果目录 xfeat/hnsw/ (ImageDelta+XFeat)
    ("jxl", None),
    ("jls", 9),                              # 目录名 near9
    ("dlpr", 5),                             # 文件名 q5.*
    ("mlic", 6),
]

# 变体方法 (方法名与结果目录名 / 报告工具名不一致时登记):
#   compass-jxl = compass 的 --jxl-base 变体 (jxl_base.sh), 结果落在 <数据集>/jxl-base/
#   下 (而非 <数据集>/compass/), 但报告名/量化目录仍沿用基础方法 compass。
#   compass-jls = compass 的 --base-codec jpegls 变体 (jls_base.sh), 同理落在
#   <数据集>/jls-base/ 下, 报告名/量化目录 (q10) 也沿用 compass。
#   compass-sift / compass-xfeat = ImageDelta 换用 SIFT / XFeat 局部特征做指纹 (HNSW 索引):
#   结果落在 <数据集>/sift/hnsw/ 与 <数据集>/xfeat/hnsw/ (比 compass 多一层索引类型目录),
#   报告工具名是 localfeat (METHOD=11), 量化目录同为 q10。
METHOD_RESULT_DIRS = {"compass-jxl": "jxl-base",     # 方法名 -> 结果根目录名 (缺省 = 方法名)
                      "compass-jls": "jls-base",
                      "compass-sift": "sift/hnsw",   # 多一层索引类型目录
                      "compass-xfeat": "xfeat/hnsw"}
METHOD_TOOL_KEYS = {"compass-jxl": "compass",        # 方法名 -> 报告识别/量化命名的工具名
                    "compass-jls": "compass",
                    "compass-sift": "localfeat",
                    "compass-xfeat": "localfeat"}

# 量化扫描: 各方法在多个量化/质量等级下的 reduction / 平均像素误差 / 带 base psnr 1% 分位
SWEEP_METHODS: list[tuple[str, list[int]]] = [
    ("compass", [2, 3, 4, 5, 6, 10]),
    ("jls", [1, 2, 3, 4, 5, 9]),             # 目录名 near<N>
    ("dlpr", [1, 2, 3, 4, 5]),               # 文件名 q<N>.*
]

COMPRESS_DIRNAME = "compress_results"
RESTORE_DIRNAME = "restore_results"
IQA_DIRNAME = "iqa_results"
ABS_DELTA_DIRNAME = "abs_delta_results"      # |Δ| 直方图统计 (hist.csv)
DIFF_DIRNAME = "diff"                        # 无损校验 (diff 方法) 结果目录
SUMMARY_NAME = "summary.txt"
QUALITY_METRIC = "psnr"

# 压缩报告识别 (报告文件名形如 <时间戳>+<工具>.txt; 排除误放的其他方法报告)
REPORT_TOOL_PAT = {
    "xdelta":  r"\+xdelta\b",
    "imdedup": r"\+imdedup\b",
    "pxdedup": r"\+pxdedup\b",
    "compass": r"\+compass\b",
    "jxl":     r"\+jxl\b",
    "jls":     r"\+jpegls\b",
    "dlpr":    r"\+dlpr\b",
    "mlic":    r"\+mlic\b",
    "localfeat": r"\+localfeat\b",           # compass-sift / compass-xfeat (局部特征变体)
}

COUNT_INDEX_BYTES = {"pxdedup": True}        # reduction 主口径计入指纹索引 (恢复端必备)
LOSSLESS_METHODS = {"xdelta", "imdedup", "jxl"}
LOSSLESS_PSNR = 100.0                        # 无损方法 psnr 常量回退 (100 dB 封顶)
REPORT_AGE_WARN_DAYS = 3.0                   # 压缩报告与 restore/iqa 结果的时间差告警阈值

# 平均每像素误差的分母: 数据集全部图片的 YUV 像素总数 (由实验方给定)
DATASET_PIXELS = {                           # 全量数据集
    "mix": 333_785_805_217,
    "imagepulsev2": 343_135_479_951,
    "seed-data-edit": 289_809_323_057,
}
TINY_DATASET_PIXELS = {                      # tiny 子集 (mlic/dlpr 的压缩/评估输入)
    "mix": 1_266_042_246,
    "imagepulsev2": 1_545_582_861,
    "seed-data-edit": 2_576_351_232,
}
# tiny 口径方法 (压缩/恢复/评估输入均为 tiny 子集, 平均像素误差的分母用 tiny 像素数):
#   dlpr / mlic 一直跑 tiny; compass-sift / compass-xfeat 本轮也是在 tiny 子集上跑的
#   (压缩报告的输入路径含 tiny_datasets, 自动打 [tiny] 标记)
TINY_METHODS = {"dlpr", "mlic", "compass-sift", "compass-xfeat"}

# 数据集总图数 (与各实验脚本的 iqa -b / jxl_base.sh 的 DATASET_TOTAL_IMGS 同源):
# 仅作 [9] 段"非base 图占比"分母的兜底 (压缩报告与 iqa 都没给出图数时才用)
DATASET_TOTAL_IMGS = {
    "mix": 285133,
    "imagepulsev2": 226118,
    "seed-data-edit": 204408,
}

BOX_KEYS = ("min", "p1", "p10", "q1", "median", "q3", "p90", "p99", "max", "mean")

# ============================================================================
# 二、报告解析正则 (字段格式与各实验工具输出一致)
# ============================================================================

RE_INPUT_MB = re.compile(r"^(?:输入总大小|原始总大小):\s*([\d.]+)\s*MB", re.M)
RE_OUTPUT_MB = re.compile(r"^输出总大小:\s*([\d.]+)\s*MB", re.M)
RE_OUTPUT_INCL_INDEX_MB = re.compile(r"^输出总大小\(含索引\):\s*([\d.]+)\s*MB", re.M)
RE_INDEX_MB_PAREN = re.compile(r"^索引合计:.*?\(\s*([\d.]+)\s*MB", re.M)   # 旧版: 索引合计: N 条目 (X MB)
RE_INDEX_MB_PLAIN = re.compile(r"^指纹索引大小:\s*([\d.]+)\s*MB", re.M)    # 新版
RE_RATIO_NB = re.compile(r"^非Base压缩率:\s*([\d.]+)%", re.M)
RE_THROUGHPUT = re.compile(r"^总吞吐:\s*([\d.]+)\s*MB/s", re.M)
RE_INPUT_PATH = re.compile(r"^输入路径:\s*(\S+)", re.M)
RE_TOTAL_IMGS = re.compile(r"^(?:总图片数|总文件数):\s*(\d+)", re.M)
# 图片统计段的 base / 非base 图数 (各工具字段名不同, 含义一致: 图被真正压缩了还是原样保留):
#   compass / imdedup : 总图片数 + Base图片数 + 非Base图片数 (+ 未压缩图片数 = Base图片数)
#   重压缩工具 (xdelta/jxl/jls/dlpr): 总文件数 + 实际重压缩数 + 回退保留原文件数
RE_NONBASE_IMGS = re.compile(r"^非Base图片数:\s*(\d+)", re.M)
RE_RECOMPRESSED_IMGS = re.compile(r"^实际重压缩数:\s*(\d+)", re.M)
RE_BASE_IMGS = re.compile(r"^Base图片数:\s*(\d+)", re.M)
RE_FALLBACK_IMGS = re.compile(r"^回退保留原文件?数:\s*(\d+)", re.M)
RE_REPORT_TIME = re.compile(r"^(\d{8})_(\d{6})")

# bench summary: 普通键 = 含 base 口径; nonbase_ 前缀 = 不含 base 口径
RE_BENCH = re.compile(r"^(nonbase_)?(count|fail|mean|min|p1|p10|q1|median|q3|p90|p99"
                      r"|max|iqr)=([\d.eE+-]+)", re.M)

# iqa 报告
RE_IQA_BASE_BLOCK = re.compile(r"含 base 统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_IQA_NONBASE_BLOCK = re.compile(r"非失真统计:\s*\n(.*?)(?=\n\s*\n|\Z)", re.S)
RE_IQA_STAT = re.compile(r"(最大值|最小值|1%分位|10%分位|25%分位|中位值|75%分位"
                         r"|90%分位|99%分位|平均值)\s*:\s*([\d.]+)")
IQA_STAT_KEY = {"最大值": "max", "最小值": "min", "1%分位": "p1", "10%分位": "p10",
                "25%分位": "q1", "中位值": "median", "75%分位": "q3",
                "90%分位": "p90", "99%分位": "p99", "平均值": "mean"}
RE_IQA_COUNT = re.compile(r"非失真样本:\s*(\d+)")
# bench 内置 IQA 格式 (dlpr / mlic 的新版报告: restore+IQA 合并, 逐图分值跟在后面):
#   count=1015 / passthrough=617 / compressed=398 / mean_all=77.87 dB / mean_compressed=43.55 dB
#   box_min=... box_median=... (box_* 只统计被压缩的非 base 图; 含 base 段只给均值)
RE_IQA_KV = re.compile(r"^(count|passthrough|compressed|mean_all|mean_compressed|"
                       r"box_min|box_p1|box_p10|box_q1|box_median|box_q3|box_p90|"
                       r"box_p99|box_max)\s*=\s*([\d.]+)", re.M)
RE_IQA_FILES = re.compile(r"文件数量:\s*(\d+)")
# "含 base" 段的样本数行 (报告用 -b 统计了 base 图时才有):
#   非失真样本: 285133 张 (非base 57012 张 + base 228121 张)
RE_IQA_BASE_COUNT = re.compile(r"非失真样本:\s*(\d+)\s*张\s*"
                               r"\(非base\s*(\d+)\s*张\s*\+\s*base\s*(\d+)\s*张\)")
RE_DIFF_SUMMARY = re.compile(r"汇总:\s*(\d+)\s*文件,\s*(\d+)\s*相同,\s*(\d+)\s*不同"
                             r",\s*(\d+)\s*跳过")


# ============================================================================
# 三、报告解析
# ============================================================================

def parse_compress_report(path: Path) -> dict | None:
    """压缩报告 -> 大小/压缩率/吞吐/图片统计 等原始字段 (缺项为 None)。

    图片统计: total_imgs = 输入图数 (总图片数/总文件数), nonbase_imgs = 非base 图数
    (非Base图片数 / 实际重压缩数), base_imgs = base 图数 (Base图片数 / 回退保留原文件数)。
    只给 base 而不给 nonbase 的报告 (如 xdelta) 由 nonbase = total - base 补出。
    """
    text = path.read_text(encoding="utf-8", errors="replace")

    def g(rx):
        return float(m.group(1)) if (m := rx.search(text)) else None

    def gi(rx):
        return int(m.group(1)) if (m := rx.search(text)) else None

    input_mb = g(RE_INPUT_MB)
    out_mb = g(RE_OUTPUT_MB)
    if input_mb is None or (out_mb is None and g(RE_OUTPUT_INCL_INDEX_MB) is None):
        return None
    total_imgs = gi(RE_TOTAL_IMGS)
    nonbase_imgs = next((v for v in (gi(RE_NONBASE_IMGS), gi(RE_RECOMPRESSED_IMGS))
                         if v is not None), None)
    base_imgs = next((v for v in (gi(RE_BASE_IMGS), gi(RE_FALLBACK_IMGS))
                      if v is not None), None)
    if nonbase_imgs is None and base_imgs is not None and total_imgs is not None:
        nonbase_imgs = total_imgs - base_imgs
    return dict(
        input_mb=input_mb,
        output_mb=out_mb,
        output_incl_index_mb=g(RE_OUTPUT_INCL_INDEX_MB),
        index_mb=(g(RE_INDEX_MB_PLAIN) if g(RE_INDEX_MB_PLAIN) is not None
                  else g(RE_INDEX_MB_PAREN)),
        ratio_nonbase=g(RE_RATIO_NB),
        throughput=g(RE_THROUGHPUT),
        input_path=(m.group(1) if (m := RE_INPUT_PATH.search(text)) else ""),
        total_imgs=total_imgs,
        nonbase_imgs=nonbase_imgs,
        base_imgs=base_imgs,
    )


def parse_restore_summary(path: Path) -> dict:
    """bench summary -> {"all": {...}, "nonbase": {...}} (含/不含 base 两套分位统计)。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    out: dict[str, dict[str, float]] = {"all": {}, "nonbase": {}}
    for prefix, key, val in RE_BENCH.findall(text):
        out["nonbase" if prefix else "all"][key] = float(val)
    return out


def parse_diff_summary(path: Path) -> tuple[int, int, int, int] | None:
    """diff 校验报告 -> (文件数, 相同, 不同, 跳过)。"""
    m = RE_DIFF_SUMMARY.search(path.read_text(encoding="utf-8", errors="replace"))
    return tuple(int(v) for v in m.groups()) if m else None


def parse_abs_delta_hist(path: Path) -> dict:
    """abs_delta hist.csv -> {abs_sum_y, abs_sum_all, pixels_y, pixels_all, max_y, max_all}。

    表头: abs_diff,count_y,count_all; 逐行累加 Σ(|Δ| x 像素数) 与像素数:
        abs_sum_*  = 误差绝对值总和 (Y 平面 / 全平面 Y+Cb+Cr)
        pixels_*   = 该直方图覆盖的像素数 (= 被压缩 cmp 图, 不含未压缩 base 图)
        max_*      = 出现过的最大的 |Δ| (该行计数 > 0 才算; 即误差上界的实测值)
    """
    abs_sum_y = abs_sum_all = pixels_y = pixels_all = 0
    max_y = max_all = 0
    with path.open(newline="", encoding="utf-8") as fh:
        for row in csv.DictReader(fh):
            d = int(row["abs_diff"])
            cy = int(row["count_y"])
            ca = int(row["count_all"])
            abs_sum_y += d * cy
            abs_sum_all += d * ca
            pixels_y += cy
            pixels_all += ca
            if cy:
                max_y = max(max_y, d)
            if ca:
                max_all = max(max_all, d)
    return dict(abs_sum_y=abs_sum_y, abs_sum_all=abs_sum_all,
                pixels_y=pixels_y, pixels_all=pixels_all, max_y=max_y, max_all=max_all)


def _parse_iqa_inline(text: str) -> dict | None:
    """bench 内置 IQA 报告 (key=value 格式, dlpr/mlic 新版) -> 与 parse_iqa_quality 同结构。

    这种格式只有一份 box_* (min/p1/.../max, 只统计被压缩的非 base 图) 与两个均值:
        mean_compressed = 非 base 均值, mean_all = 含 base 均值 (透传原图按无损计入);
    含 base 段没有分位, 故 stats_by_scope["base"] 只填 mean (其余键缺失, 汇总 [7] 记 N/A);
    format="inline" 供调用方补一条口径提示。不是该格式时返回 None。
    """
    kv = {k: float(v) for k, v in RE_IQA_KV.findall(text)}
    if not kv:
        return None
    nonbase = {k: kv[f"box_{k}"] for k in BOX_KEYS if f"box_{k}" in kv}
    if "mean_compressed" in kv:
        nonbase["mean"] = kv["mean_compressed"]
    by_scope: dict[str, dict] = {"nonbase": nonbase} if nonbase else {}
    if "mean_all" in kv:
        by_scope["base"] = {"mean": kv["mean_all"]}
    if not by_scope:
        return None
    count = int(kv["compressed"]) if "compressed" in kv else None
    base_count = int(kv["count"]) if "count" in kv else None
    return dict(stats=by_scope["nonbase"], stats_by_scope=by_scope, scope="nonbase",
                count=count, base_count=base_count, format="inline")


def parse_iqa_quality(path: Path) -> dict | None:
    """psnr 报告 -> {stats, stats_by_scope, scope, count, base_count}。

    stats_by_scope: {"nonbase": {...}, "base": {...}} (报告里有哪段就解析哪段);
    stats/scope 为主口径: 优先 "非失真统计" (仅被压缩/恢复图, 不计 base),
    该段缺失时回退 "含 base 统计" 段 (scope 回显实际采用值);
    stats_by_scope["base"] 供量化扫描取"带 base"的 1% 分位与汇总 [7] 段;
    base_count = "含 base" 段的样本数 (非base + base; 报告无该段时为 None)。
    两种格式: iqa 工具的分段报告 (非失真统计 / 含 base 统计), 以及 bench 内置 IQA 的
    key=value 报告 (见 _parse_iqa_inline; 后者的含 base 段只有均值)。
    """
    text = path.read_text(encoding="utf-8", errors="replace")
    blocks: dict[str, str] = {}
    if (m := RE_IQA_NONBASE_BLOCK.search(text)):
        blocks["nonbase"] = m.group(1)
    if (m := RE_IQA_BASE_BLOCK.search(text)):
        blocks["base"] = m.group(1)
    if not blocks:
        return _parse_iqa_inline(text)
    by_scope: dict[str, dict] = {}
    for sc in ("nonbase", "base"):
        if sc in blocks:
            st = {IQA_STAT_KEY[n]: float(v) for n, v in RE_IQA_STAT.findall(blocks[sc])}
            if st:
                by_scope[sc] = st
    if not by_scope:
        return _parse_iqa_inline(text)
    scope = "nonbase" if "nonbase" in by_scope else "base"
    count = None
    if (m := RE_IQA_COUNT.search(text)):
        count = int(m.group(1))
    elif (m := RE_IQA_FILES.search(text)):
        count = int(m.group(1))
    base_count = None
    if (m := RE_IQA_BASE_COUNT.search(text)):
        base_count = int(m.group(1))
    return dict(stats=by_scope[scope], stats_by_scope=by_scope,
                scope=scope, count=count, base_count=base_count, format="box")


# ============================================================================
# 四、结果发现 (abs_delta 目录布局)
# ============================================================================

def quant_dir(key: str, quant: int | None) -> str:
    """量化目录/文件名段: jls 用 near<N>, 其余带量化的方法用 q<N>。"""
    if quant is None:
        return ""
    return f"near{quant}" if key == "jls" else f"q{quant}"


def method_result_dir(key: str) -> str:
    """方法的结果根目录名 (<root>/<数据集>/<目录名>/): 变体方法覆写, 缺省 = 方法名。"""
    return METHOD_RESULT_DIRS.get(key, key)


def method_tool_key(key: str) -> str:
    """报告名过滤 / 量化目录命名用的工具名: 变体方法沿用其基础方法。"""
    return METHOD_TOOL_KEYS.get(key, key)


def pick_newest(paths, prefer_re) -> Path | None:
    """候选文件里挑名字最大者 (报告名以 <时间戳>+ 开头, 名字序即时间序)。"""
    cand = [p for p in paths if p.is_file() and p.stat().st_size > 0]
    if prefer_re:
        pref = [p for p in cand if prefer_re.search(p.name)]
        if pref:
            cand = pref
    return max(cand, key=lambda p: p.name) if cand else None


def _pick_tool_report(d: Path, key: str) -> Path | None:
    if not d.is_dir():
        return None
    pat = REPORT_TOOL_PAT.get(key)
    return pick_newest(sorted(d.glob("*.txt")), re.compile(pat) if pat else None)


def find_compress_report(root: Path, ds: str, key: str, quant: int | None) -> Path | None:
    """压缩报告: 先试 <量化>/ 子目录 (compass q10/, jls near9/, dlpr q5/, mlic q6/),
    缺该子目录或其中无报告时回退平铺布局 (pxdedup/xdelta/imdedup/jxl)。
    结果目录与报告工具名都经变体映射 (compass-jxl -> jxl-base/ + compass 报告)。"""
    base = root / ds / method_result_dir(key) / COMPRESS_DIRNAME
    tk = method_tool_key(key)
    if quant is not None:
        p = _pick_tool_report(base / quant_dir(tk, quant), tk)
        if p is not None:
            return p
    return _pick_tool_report(base, tk)


def find_restore_summary(root: Path, ds: str, key: str, quant: int | None) -> Path | None:
    """恢复时延 summary: 依次试 <q|near><N>.txt (dlpr/mlic/pxdedup) ->
    <q|near><N>/summary.txt (compass/jls) -> summary.txt (无量化方法)。"""
    base = root / ds / method_result_dir(key) / RESTORE_DIRNAME
    qd = quant_dir(method_tool_key(key), quant)
    cands = [base / f"{qd}.txt", base / qd / SUMMARY_NAME] if quant is not None else []
    cands.append(base / SUMMARY_NAME)
    return next((p for p in cands if p.is_file()), None)


def find_iqa_quality(root: Path, ds: str, key: str, quant: int | None) -> Path | None:
    """psnr 报告: 依次试 <q|near><N>/psnr/summary.txt (compass/jls) ->
    psnr/<q|near><N>.txt (dlpr/mlic/pxdedup) -> psnr/summary.txt (无量化方法)。"""
    iqa_root = root / ds / method_result_dir(key) / IQA_DIRNAME
    qd = quant_dir(method_tool_key(key), quant)
    if quant is not None:
        cands = [iqa_root / qd / QUALITY_METRIC / SUMMARY_NAME,
                 iqa_root / QUALITY_METRIC / f"{qd}.txt"]
    else:
        cands = [iqa_root / QUALITY_METRIC / SUMMARY_NAME]
    return next((p for p in cands if p.is_file()), None)


def find_abs_delta_hist(root: Path, ds: str, key: str, quant: int | None) -> Path | None:
    """|Δ| 直方图: 依次试 <q|near><N>/hist.csv (compass/jls/dlpr/mlic) ->
    hist.csv (pxdedup 平铺); 无损方法无此目录, 返回 None。"""
    base = root / ds / method_result_dir(key) / ABS_DELTA_DIRNAME
    qd = quant_dir(method_tool_key(key), quant)
    cands = [base / qd / "hist.csv"] if quant is not None else []
    cands.append(base / "hist.csv")
    return next((p for p in cands if p.is_file() and p.stat().st_size > 0), None)


def report_age_days(report: Path, others) -> float | None:
    """报告名里的时间戳 与 其他结果文件 mtime 的差 (天, 正 = 报告更早)。"""
    import datetime
    m = RE_REPORT_TIME.match(report.name)
    if not m:
        return None
    try:
        t = datetime.datetime.strptime(m.group(1) + m.group(2), "%Y%m%d%H%M%S").timestamp()
    except ValueError:
        return None
    ref = [p.stat().st_mtime for p in others if p and Path(p).is_file()]
    if not ref:
        return None
    return (min(ref) - t) / 86400.0


# ============================================================================
# 五、单元读取 (一个 (数据集, 方法) 的全部读数与标注)
# ============================================================================

@dataclass
class Cell:
    """一个 (数据集, 方法) 单元的全部读数与数据标注。"""
    dataset: str
    method: str
    quant: int | None = None

    reduction: float = math.nan              # 含指纹索引口径 (主口径)
    reduction_noindex: float = math.nan      # 不含索引口径 (对照)
    index_counted: bool = False
    throughput: float = math.nan
    input_mb: float = math.nan
    output_mb: float = math.nan
    index_mb: float = math.nan
    ratio_nonbase: float = math.nan          # 报告自带字段 (非所有方法都有)

    latency_all: dict = field(default_factory=dict)
    latency_nonbase: dict = field(default_factory=dict)

    psnr_stats: dict = field(default_factory=dict)         # 主口径 (非 base 优先)
    psnr_base_stats: dict = field(default_factory=dict)    # "含 base 统计" 段 ([7] / q 扫描用)
    psnr_scope: str | None = None
    psnr_count: int | None = None
    psnr_base_count: int | None = None                     # "含 base 统计" 段样本数
    lossless: bool = False
    diff: tuple | None = None

    # 平均每像素误差 (hist.csv 总误差和 / 数据集总像素数)
    abs_sum_y: float = math.nan              # Σ|Δ|_y   (Y 平面)
    abs_sum_all: float = math.nan            # Σ|Δ|_all (全平面 Y+Cb+Cr)
    hist_pixels_all: float = math.nan        # hist 覆盖像素数 (仅被压缩 cmp 图)
    total_pixels: float = math.nan           # 分母: 数据集总 YUV 像素数
    mae_per_pixel: float = math.nan          # 主口径 Σ|Δ|_all / 数据集总像素数
    mae_y_per_pixel: float = math.nan        # Y 平面口径 Σ|Δ|_y / 数据集总像素数
    mae_within: float = math.nan             # 对照: Σ|Δ|_all / hist 覆盖像素数

    tiny: bool = False
    # 图片覆盖统计 (非base 图占比用; 详见 [9] 段说明)
    total_imgs: float = math.nan             # 该次运行的输入图数 (报告 总图片数/总文件数)
    nonbase_imgs: float = math.nan           # 非base 图数 (压缩报告; 缺字段时为 nan)
    base_imgs: float = math.nan              # base 图数 (原图保留 / 回退保留原文件)
    nonbase_ratio: float = math.nan          # 非base 图占比 (%) = 非base 图数 / 输入图数
    nonbase_src: str = ""                    # 非base 计数的来源 (compress / iqa)
    # 最大误差值 (hist.csv 实测最大 |Δ|)
    max_abs_all: float = math.nan            # 全平面 Y+Cb+Cr
    max_abs_y: float = math.nan              # Y 平面

    paths: dict = field(default_factory=dict)
    notes: list = field(default_factory=list)   # [(类别, 文本)]; 类别: quality/latency/data

    @property
    def latency(self) -> dict:
        """非 base 口径分位统计; 该口径在 summary 里缺段时回退含 base 段。"""
        return self.latency_nonbase or self.latency_all

    @property
    def note(self) -> str:
        return "; ".join(s for _, s in self.notes)


def load_cell(root: Path, ds: str, key: str, quant: int | None) -> Cell:
    c = Cell(dataset=ds, method=key, quant=quant)

    # ---- 压缩报告: reduction / 吞吐 ----
    rep_p = find_compress_report(root, ds, key, quant)
    c.paths["compress"] = rep_p
    if rep_p is None:
        c.notes.append(("data", f"缺少压缩报告: "
                                f"{root / ds / method_result_dir(key) / COMPRESS_DIRNAME}"))
    elif (rep := parse_compress_report(rep_p)) is None:
        c.notes.append(("data", f"压缩报告解析失败: {rep_p}"))
    else:
        c.input_mb = rep["input_mb"]
        c.output_mb = rep["output_mb"] if rep["output_mb"] else math.nan
        c.index_mb = rep["index_mb"] if rep["index_mb"] else 0.0
        c.ratio_nonbase = (rep["ratio_nonbase"] if rep["ratio_nonbase"] is not None
                           else math.nan)
        c.throughput = (rep["throughput"] if rep["throughput"] is not None
                        else math.nan)
        # 输出分子: 报告已给"含索引"口径则直接用, 否则按配置决定是否补上索引字节
        if rep["output_incl_index_mb"] is not None:
            num_mb, c.index_counted = rep["output_incl_index_mb"], True
        elif COUNT_INDEX_BYTES.get(key, False) and rep["index_mb"]:
            num_mb, c.index_counted = c.output_mb + rep["index_mb"], True
        else:
            num_mb, c.index_counted = c.output_mb, False
        c.reduction = 100.0 * (1.0 - num_mb / rep["input_mb"])
        c.reduction_noindex = 100.0 * (1.0 - c.output_mb / rep["input_mb"])
        # 图片覆盖统计 (压缩报告口径): 非base 图数 / base 图数 / 输入图数 ([9] 段)
        c.total_imgs = (float(rep["total_imgs"]) if rep["total_imgs"] is not None
                        else math.nan)
        c.nonbase_imgs = (float(rep["nonbase_imgs"]) if rep["nonbase_imgs"] is not None
                          else math.nan)
        c.base_imgs = (float(rep["base_imgs"]) if rep["base_imgs"] is not None
                       else math.nan)
        if "tiny_datasets" in (rep["input_path"] or ""):
            c.tiny = True
            c.notes.append(("data", f"压缩输入为 tiny 子集 ({rep['total_imgs']} 张), "
                                    f"reduction/吞吐/质量/时延均仅覆盖该子集"))
    if rep_p is not None and not math.isfinite(c.throughput):
        c.notes.append(("data", f"压缩报告缺吞吐字段: {rep_p.name}"))

    # ---- 恢复时延 summary (非 base 优先, 缺段回退含 base) ----
    lat_p = find_restore_summary(root, ds, key, quant)
    c.paths["restore"] = lat_p
    if lat_p is None:
        c.notes.append(("data", f"缺少恢复时延 summary: "
                                f"{root / ds / method_result_dir(key) / RESTORE_DIRNAME}"))
    else:
        summ = parse_restore_summary(lat_p)
        c.latency_all, c.latency_nonbase = summ["all"], summ["nonbase"]
        if not c.latency_nonbase:
            c.notes.append(("latency", "时延无 nonbase 段, 回退含 base 段 "
                                       "(该目录仅含被压缩图, 实际同非 base 口径)"))

    # ---- 恢复质量 psnr (非 base 口径; 无损方法按常量回退) ----
    q_p = find_iqa_quality(root, ds, key, quant)
    c.paths["iqa"] = q_p
    if q_p is not None and (q := parse_iqa_quality(q_p)) is not None:
        c.psnr_stats = q["stats"]
        c.psnr_base_stats = q["stats_by_scope"].get("base", {})
        c.psnr_scope = q["scope"]
        c.psnr_count = q["count"]
        c.psnr_base_count = q["base_count"]
        if q["scope"] != "nonbase":
            c.notes.append(("quality", "psnr 报告无 '非失真统计' (非 base) 段, "
                                       "采用 '含 base 统计' 段"))
        if q.get("format") == "inline":
            c.notes.append(("quality", "psnr 报告为 bench 内置 IQA 格式 (key=value): "
                                       "非 base 段完整, 含 base 段只有均值 (分位记 N/A)"))
    else:
        diff_p = root / ds / method_result_dir(key) / IQA_DIRNAME / DIFF_DIRNAME / SUMMARY_NAME
        c.diff = parse_diff_summary(diff_p) if diff_p.is_file() else None
        if key not in LOSSLESS_METHODS:
            c.notes.append(("quality", f"缺少 psnr 报告且该方法非无损: "
                                       f"{root / ds / method_result_dir(key) / IQA_DIRNAME / QUALITY_METRIC}"))
        else:
            # 无损方法: 恢复图与原图做字节校验, 无 psnr 报告, 按无损常量 100 dB 回退
            c.psnr_stats = {k: LOSSLESS_PSNR for k in BOX_KEYS}
            c.psnr_scope = "lossless"
            c.lossless = True
            s = f"psnr 无报告, 按无损常量 {LOSSLESS_PSNR:.0f} dB 回退"
            if c.diff:
                n, same, diffn, skip = c.diff
                s += f" (diff 字节校验: {same}/{n} 相同"
                if diffn:
                    s += f", {diffn} 不同 — 字节不一致, 需确认像素是否无损"
                if skip:
                    s += f", {skip} 跳过"
                s += ")"
            c.notes.append(("quality", s))

    # ---- psnr 样本数: iqa 报告优先, 否则取同批恢复图数 (无 iqa 的无损方法) ----
    if c.psnr_count is None:
        cnt = c.latency.get("count")
        if cnt is None and c.diff:
            cnt = c.diff[0]
        c.psnr_count = int(cnt) if cnt is not None else None

    # ---- 非base 图占比 ([9] 段): 非base 图数 / 该次运行的输入图数 ----
    #   分子优先用压缩报告 (非Base图片数 / 实际重压缩数; 只给 base 的报告已在解析里补出),
    #   报告无这些字段 (pxdedup / mlic) 时退回 iqa 的非base 样本数;
    #   分母优先用报告的输入图数 (总图片数 / 总文件数), 否则 iqa 含 base 样本数,
    #   再否则用数据集注册总图数 (与各实验脚本 iqa -b 同源, 仅兜底)。
    if math.isfinite(c.nonbase_imgs):
        c.nonbase_src = "compress"
    elif c.psnr_count is not None:
        c.nonbase_imgs, c.nonbase_src = float(c.psnr_count), "iqa"
    if not math.isfinite(c.total_imgs):
        if c.psnr_base_count is not None:
            c.total_imgs = float(c.psnr_base_count)
        elif ds in DATASET_TOTAL_IMGS:
            c.total_imgs = float(DATASET_TOTAL_IMGS[ds])
    if (math.isfinite(c.nonbase_imgs) and math.isfinite(c.total_imgs)
            and c.total_imgs > 0):
        c.nonbase_ratio = 100.0 * c.nonbase_imgs / c.total_imgs
    else:
        c.notes.append(("data", "缺非base 图数 / 输入图数, [9] 段的非base 图占比记 N/A"))

    # ---- 平均每像素误差: hist.csv 总误差和 / 数据集总像素数 ----
    c.total_pixels = float(TINY_DATASET_PIXELS[ds] if key in TINY_METHODS
                           else DATASET_PIXELS[ds])
    hist_p = find_abs_delta_hist(root, ds, key, quant)
    c.paths["hist"] = hist_p
    if hist_p is not None:
        h = parse_abs_delta_hist(hist_p)
        c.abs_sum_y = float(h["abs_sum_y"])
        c.abs_sum_all = float(h["abs_sum_all"])
        c.hist_pixels_all = float(h["pixels_all"])
        c.mae_per_pixel = c.abs_sum_all / c.total_pixels
        c.mae_y_per_pixel = c.abs_sum_y / c.total_pixels
        c.max_abs_all = float(h["max_all"])          # 实测最大 |Δ| ([9] 段)
        c.max_abs_y = float(h["max_y"])
        if c.hist_pixels_all:
            c.mae_within = c.abs_sum_all / c.hist_pixels_all
    elif key in LOSSLESS_METHODS:
        # 无损方法无 abs_delta_results: 恢复像素与原图逐位一致, 误差按 0 计
        c.abs_sum_y = c.abs_sum_all = 0.0
        c.hist_pixels_all = 0.0
        c.mae_per_pixel = c.mae_y_per_pixel = c.mae_within = 0.0
        c.max_abs_all = c.max_abs_y = 0.0
        c.notes.append(("error", "无 abs_delta_results (无损), 误差按 0 计"))
    else:
        c.notes.append(("error", f"缺少 abs_delta hist.csv: "
                                 f"{root / ds / method_result_dir(key) / ABS_DELTA_DIRNAME}"))

    # ---- 压缩报告与 restore/iqa 结果的时间一致性 ----
    if rep_p is not None and REPORT_AGE_WARN_DAYS > 0:
        age = report_age_days(rep_p, [lat_p, q_p])
        if age is not None and age > REPORT_AGE_WARN_DAYS:
            c.notes.append(("data", f"压缩报告比 restore/iqa 结果早 {age:.1f} 天, "
                                    f"请核对是否同一次运行"))
    return c


def load_all(root: Path) -> list[Cell]:
    return [load_cell(root, ds, key, quant)
            for ds in DATASETS for key, quant in METHODS]


def load_sweep(root: Path) -> list[Cell]:
    """量化扫描单元 (按方法 -> 量化 -> 数据集顺序)。"""
    return [load_cell(root, ds, key, q)
            for key, quants in SWEEP_METHODS
            for q in quants
            for ds in DATASETS]


# ============================================================================
# 六、输出
# ============================================================================

def _fnum(v, spec: str = ".3f") -> str:
    return f"{v:{spec}}" if isinstance(v, (int, float)) and math.isfinite(v) else "N/A"


def _csvnum(v) -> str:
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float) and math.isfinite(v):
        return f"{v:.4f}"
    return ""


def _csvint(v) -> str:
    """整数列 (像素数/误差和): 不带小数。"""
    if isinstance(v, (int, float)) and math.isfinite(v):
        return f"{v:.0f}"
    return ""


def _csvf(v, spec: str = ".6f") -> str:
    """高精度小数列 (平均每像素误差量级 1e-3~1e0)。"""
    if isinstance(v, (int, float)) and math.isfinite(v):
        return f"{v:{spec}}"
    return ""


def _wrap_items(items, indent: int = 5, width: int = 112) -> list[str]:
    """逗号分隔的长列表折行 (注意事项里的单元清单)。"""
    return textwrap.fill(", ".join(items), width=width,
                         initial_indent=" " * indent,
                         subsequent_indent=" " * indent,
                         break_long_words=False, break_on_hyphens=False).splitlines()


def _note_of(c: Cell, kinds) -> str:
    return "; ".join(s for k, s in c.notes if k in kinds)


def write_summary_txt(out: Path, root: Path, cells: list[Cell],
                      sweep: list[Cell] | None = None) -> None:
    sweep = sweep if sweep is not None else []
    L: list[str] = []
    W = 118
    L.append("=" * W)
    L.append("abs_delta 统计数据汇总 (非 base 口径; [7]/[8] 为含 base 口径) — 3 数据集 x 12 方法")
    L.append(f"数据根目录: {root}")
    L.append("方法代表设置: compass q10 / pxdedup q5 / jxl / imdedup / xdelta / "
             "jls near9 / mlic q6 / dlpr q5")
    L.append("            + compass-jxl (ImageDelta+J-XL, compass 的 --jxl-base 变体, 同为 q10; "
             "结果目录 <数据集>/jxl-base/, 口径见 [注意事项] 7)")
    L.append("            + compass-jls (ImageDelta+J-LS, compass 的 --base-codec jpegls 变体, "
             "同为 q10; 结果目录 <数据集>/jls-base/, 口径见 [注意事项] 8)")
    L.append("            + compass-sift / compass-xfeat (ImageDelta+SIFT / ImageDelta+XFeat, "
             "换用 SIFT / XFeat 局部特征 + HNSW 索引, 同为 q10;")
    L.append("              结果目录 <数据集>/sift/hnsw/ 与 <数据集>/xfeat/hnsw/, 报告工具名 "
             "localfeat; 本批为 tiny 子集 ~1000 张, 行尾带 [tiny])")
    L.append("口径: psnr = iqa 非失真统计段 (仅被压缩/恢复图, 不计 base); "
             "含 base 对照见 [7] (base 图按无损计入);")
    L.append("      时延 = bench nonbase 段; 含 base 对照见 [8] (base 图时延计 0 ms);")
    L.append("      reduction = 100 x (1 - (输出总大小 + 指纹索引)/输入总大小), "
             "索引计入: pxdedup")
    L.append("=" * W)

    def of(ds: str) -> list[Cell]:
        return [c for c in cells if c.dataset == ds]

    # ---- 1) psnr 箱线图数据 ----
    L.append("")
    L.append("[1] psnr 箱线图数据 (dB, 非 base 口径) — 每格: "
             + " / ".join(BOX_KEYS) + " [样本数]")
    L.append("-" * W)
    for ds in DATASETS:
        L.append(f"## {ds}")
        for c in of(ds):
            stat = " / ".join(_fnum(c.psnr_stats.get(k), ".2f") for k in BOX_KEYS)
            cnt = c.psnr_count if c.psnr_count is not None else "-"
            tag = (f"  [{cnt}]" + (" [无损]" if c.lossless else "")
                   + (" [tiny]" if c.tiny else ""))
            L.append(f"   {c.method:<14}{stat}{tag}")
            for kind, s in c.notes:
                if kind in ("quality", "data"):
                    L.append(f"      ! {s}")
        L.append("")

    # ---- 2) reduction 率 ----
    L.append("[2] reduction 率 (%) — 主口径含指纹索引; 对照列不含任何索引")
    L.append("-" * W)
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            mark = "*" if (c.index_counted and math.isfinite(c.reduction)) else " "
            row += f"{_fnum(c.reduction, '.2f') + mark:>16}"
        L.append(f"   {key:<14}" + row)
    L.append("   (* = 该格主口径已计入指纹索引)")
    L.append("   参考 — 各方法不含索引 reduction (%):")
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{_fnum(c.reduction_noindex, '.2f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("   参考 — 报告自带 非Base压缩率 (%) (无该字段记 N/A):")
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{_fnum(c.ratio_nonbase, '.2f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("")

    # ---- 3) 压缩吞吐 ----
    L.append("[3] 压缩吞吐 (MB/s)")
    L.append("-" * W)
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{_fnum(c.throughput, '.2f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("")

    # ---- 4) 恢复时延箱线图数据 ----
    L.append("[4] 恢复时延箱线图数据 (ms, 非 base 口径) — 每格: "
             + " / ".join(BOX_KEYS) + " [样本数]")
    L.append("-" * W)
    for ds in DATASETS:
        L.append(f"## {ds}")
        for c in of(ds):
            lat = c.latency
            stat = " / ".join(_fnum(lat.get(k), ".3f") for k in BOX_KEYS)
            cnt = lat.get("count")
            cnt = int(cnt) if cnt is not None else "-"
            tag = f"  [{cnt}]" + (" [tiny]" if c.tiny else "")
            L.append(f"   {c.method:<14}{stat}{tag}")
            for kind, s in c.notes:
                if kind == "latency":
                    L.append(f"      ! {s}")
        L.append("")

    # ---- 5) 平均每像素误差 ----
    L.append("[5] 平均每像素误差 (gray levels/pixel) = Σ|Δ|_all / 数据集总像素数")
    L.append("    分子 = abs_delta_results/hist.csv 全平面 (Y+Cb+Cr) 误差绝对值总和;")
    L.append("    分母 = 数据集全部图片的 YUV 像素总数 (未压缩 base 图误差计 0 参与摊薄);")
    L.append("    dlpr/mlic/compass-sift/compass-xfeat 为 tiny 数据集口径 (分母用 tiny "
             "像素数), 无损方法误差按 0 计。")
    L.append("-" * W)
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{_fnum(c.mae_per_pixel, '.6f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("   参考 — Y 平面口径 (Σ|Δ|_y / 数据集总像素数):")
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{_fnum(c.mae_y_per_pixel, '.6f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("   参考 — 总误差绝对值和 Σ|Δ|_all (hist.csv 全平面, 单位: gray level x pixel):")
    L.append(f"   {'method':<14}" + "".join(f"{d:>20}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            row += f"{(f'{c.abs_sum_all:,.0f}' if math.isfinite(c.abs_sum_all) else 'N/A'):>20}"
        L.append(f"   {key:<14}" + row)
    L.append("   参考 — hist 覆盖率 (hist 覆盖像素数 / 数据集总像素数; 无损方法为 0):")
    L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
    for key, _q in METHODS:
        row = ""
        for ds in DATASETS:
            c = next(x for x in cells if x.dataset == ds and x.method == key)
            cov = (c.hist_pixels_all / c.total_pixels
                   if math.isfinite(c.hist_pixels_all) and c.total_pixels
                   else math.nan)
            row += f"{_fnum(cov, '.4f'):>16}"
        L.append(f"   {key:<14}" + row)
    L.append("")

    # ---- 6) 量化扫描 ----
    if sweep:
        L.append("[6] 量化扫描 — compass q2-6,10 / jls near1-5,9 / dlpr q1-5 (行 = 方法+量化)")
        L.append("    口径: reduction 同 [2] (这三种方法均不计索引); 平均像素误差分母同 [5]")
        L.append("          (dlpr 为 tiny 数据集像素数); psnr 1% 分位取 iqa 报告的"
                 " '含 base 统计' 段")
        L.append("          (base 未压缩图按无损计入, 无该段则记 N/A)。")
        L.append("-" * W)

        def sweep_table(title, getter):
            L.append(f"   {title}")
            L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
            for k, quants in SWEEP_METHODS:
                for q in quants:
                    row = ""
                    for ds in DATASETS:
                        c = next(x for x in sweep
                                 if x.method == k and x.quant == q and x.dataset == ds)
                        row += f"{getter(c):>16}"
                    tag = "  [tiny]" if k in TINY_METHODS else ""
                    L.append(f"   {f'{k} {quant_dir(k, q)}':<14}{row}{tag}")
            L.append("")

        sweep_table("6.1 reduction 率 (%)",
                    lambda c: _fnum(c.reduction, ".2f"))
        sweep_table("6.2 平均每像素误差 (Σ|Δ|_all / 数据集总像素数)",
                    lambda c: _fnum(c.mae_per_pixel, ".6f"))
        sweep_table("6.3 带 base psnr 1% 分位 (dB)",
                    lambda c: _fnum(c.psnr_base_stats.get("p1"), ".2f"))

    # ---- 7) psnr 箱线图数据 (含 base 口径) ----
    L.append("[7] psnr 箱线图数据 (dB, 含 base 口径: base 图按无损计入) — 每格: "
             + " / ".join(BOX_KEYS) + " [样本数]")
    L.append("    口径: 取 iqa 报告 '含 base 统计' 段 = [1] 的非 base 样本 + 仅作 base 的"
             "未压缩/回退保留图")
    L.append("          (base 图按无损 psnr = 100 dB 计入); 报告无该段时该行记 N/A "
             "(无 base 图时含 base 口径即等于非 base 口径)。")
    L.append("-" * W)
    for ds in DATASETS:
        L.append(f"## {ds}")
        for c in of(ds):
            st = c.psnr_base_stats or (c.psnr_stats if c.lossless else {})
            stat = " / ".join(_fnum(st.get(k), ".2f") for k in BOX_KEYS)
            cnt = c.psnr_base_count if c.psnr_base_count is not None else "-"
            tag = (f"  [{cnt}]" + (" [无损]" if c.lossless else "")
                   + (" [tiny]" if c.tiny else ""))
            L.append(f"   {c.method:<14}{stat}{tag}")
            if not c.psnr_base_stats and not c.lossless:
                L.append("      ! psnr 报告无 '含 base 统计' 段 (未用 -b 统计 base 图), "
                         "该行记 N/A")
        L.append("")

    # ---- 8) 恢复时延箱线图数据 (含 base 口径) ----
    L.append("[8] 恢复时延箱线图数据 (ms, 含 base 口径: base 图计 0 ms) — 每格: "
             + " / ".join(BOX_KEYS) + " [样本数]")
    L.append("    口径: 取 bench summary 的不带前缀键 ('[含 base] 时延分位含仅作 base 的"
             "未压缩图 (计 0ms)')")
    L.append("          = [4] 的非 base 样本 + 仅作 base 的未压缩/回退保留图; 报告无该段时"
             "该行记 N/A。")
    L.append("-" * W)
    for ds in DATASETS:
        L.append(f"## {ds}")
        for c in of(ds):
            lat = c.latency_all                       # 含 base 口径 (不带 nonbase_ 前缀)
            stat = " / ".join(_fnum(lat.get(k), ".3f") for k in BOX_KEYS)
            cnt = lat.get("count")
            cnt = int(cnt) if cnt is not None else "-"
            L.append(f"   {c.method:<14}{stat}{f'  [{cnt}]'}"
                     + (" [tiny]" if c.tiny else ""))
            if not lat:
                L.append("      ! bench summary 无 '含 base' 段, 该行记 N/A")
        L.append("")

    # ---- 9) 最大误差值 + 非base 图占比 ----
    L.append("[9] 最大误差值 max|Δ| 与非base图占比 (覆盖度核对用; 每行 = 一个方法)")
    L.append("    最大误差值 = 该方法 hist.csv 里出现过的最大的 |Δ| (仅覆盖被压缩的非base 图;")
    L.append("                 无损方法无直方图, 记为 0); 全平面 (Y+Cb+Cr) 为主口径, Y 平面作参考。")
    L.append("    非base图占比 = 非base 图数 / 该次运行的输入图数 (%): 非base 图 = 真正写进输出并被")
    L.append("                 差量/重压缩的图 (compass 的 cmp/jxl, 重压缩工具的 实际重压缩数);")
    L.append("                 base 图 = 原图保留 (compass/imdedup: Base图片数) 或回退保留原文件")
    L.append("                 (xdelta/jls/jxl/dlpr)。计数优先取压缩报告的图片统计字段, 报告无该")
    L.append("                 字段 (pxdedup/mlic) 时退回 iqa 的非base 样本数, 缺失记 N/A。")
    L.append("                 注意: 这是非base 图数占总图数的比例, 不是 dedup 的 recall (命中率)。")
    L.append("                 dlpr/mlic/compass-sift/compass-xfeat 为 tiny 子集 (~1000 张) "
             "口径, 百分比只在子集内可比。")
    L.append("-" * W)

    def tbl9(title: str, getter, spec: str = ".2f"):
        L.append(f"   9.{title}")
        L.append(f"   {'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
        for key, _q in METHODS:
            row = ""
            for ds in DATASETS:
                c = next(x for x in cells if x.dataset == ds and x.method == key)
                row += f"{getter(c):>16}"
            L.append(f"   {key:<14}{row}")
        L.append("")

    tbl9("1 最大误差值 max|Δ| (gray levels, 全平面 Y+Cb+Cr; 无损方法 = 0)",
         lambda c: _fnum(c.max_abs_all, ".0f"))
    tbl9("2 最大误差值 max|Δ| (gray levels, Y 平面, 参考)",
         lambda c: _fnum(c.max_abs_y, ".0f"))
    tbl9("3 非base图占比 (%) = 非base 图数 / 输入图数",
         lambda c: _fnum(c.nonbase_ratio, ".2f"))
    tbl9("4 参考 — 非base 图数 (压缩报告字段; 缺字段的单元用 iqa 非base 样本数)",
         lambda c: _fnum(c.nonbase_imgs, ".0f"))
    tbl9("5 参考 — 输入图数 (分母: 报告总图片数/总文件数, 缺时用 iqa 含 base 样本数)",
         lambda c: _fnum(c.total_imgs, ".0f"))

    # ---- 注意事项 ----
    L.append("[注意事项]")
    L.append("-" * W)
    tiny_keys = sorted({c.method for c in cells if c.tiny})
    if tiny_keys:
        L.append(f"  1. {'/'.join(tiny_keys)} 的压缩/恢复评估基于 tiny 子集 (~1000 张, "
                 f"见 note),")
        L.append("     其 reduction/吞吐/psnr/时延与全量数据集方法不可直接比较。")
    ll = sorted({c.method for c in cells if c.lossless})
    if ll:
        L.append(f"  2. {'/'.join(ll)} 无 psnr 报告 (恢复图与原图做字节校验), "
                 f"psnr 按无损常量 100 dB 回退;")
        for c in cells:
            if c.lossless and c.diff and c.diff[2]:
                n, same, diffn, skip = c.diff
                L.append(f"     注意 {c.dataset}/{c.method}: diff 字节校验 "
                         f"{same}/{n} 相同, {diffn} 不同 — 需确认像素是否无损。")
    lat_fb = sorted((c.dataset, c.method) for c in cells
                    if any(k == "latency" for k, _ in c.notes))
    if lat_fb:
        L.append("  3. 时延无 nonbase 段的单元 (回退含 base 段, 该目录仅含被压缩图, "
                 "实际同非 base 口径):")
        L.extend(_wrap_items([f"{ds}/{m}" for ds, m in lat_fb]))
    age_units = [(c.dataset, c.method) for c in cells
                 if any("请核对是否同一次运行" in s for _, s in c.notes)]
    if age_units:
        L.append("  4. 压缩报告比 restore/iqa 结果早 3 天以上的单元 (时间一致性请核对):")
        L.extend(_wrap_items([f"{ds}/{m}" for ds, m in age_units]))
    L.append("  5. 平均每像素误差: 分母为数据集全部图片的 YUV 像素总数 (未压缩 base 图误差计 0,")
    L.append("     参与摊薄), 故小于 abs_delta 图标注的 'Σ|Δ|/hist 覆盖像素数' 平均值;")
    L.append(f"     全量数据集分母: mix {DATASET_PIXELS['mix']:,} / "
             f"imagepulsev2 {DATASET_PIXELS['imagepulsev2']:,} / "
             f"seed-data-edit {DATASET_PIXELS['seed-data-edit']:,};")
    L.append(f"     dlpr/mlic/compass-sift/compass-xfeat (tiny) 分母: "
             f"mix {TINY_DATASET_PIXELS['mix']:,} / "
             f"imagepulsev2 {TINY_DATASET_PIXELS['imagepulsev2']:,} / "
             f"seed-data-edit {TINY_DATASET_PIXELS['seed-data-edit']:,};")
    L.append("     无损方法 (xdelta/imdedup/jxl) 无 abs_delta_results, 误差按 0 计。")
    L.append("     注意: dlpr/mlic 的 hist 覆盖像素数与给定 tiny 分母不完全一致 "
             "(coverage 列 >1 的单元),")
    L.append("     数值仍按给定分母计算, 只作口径提示。")
    if sweep:
        L.append("  6. 量化扫描 ([6]): psnr 1% 分位为 '带 base' 口径 (与非 base 口径的 "
                 "[1]/[5] 不同, base 未压缩图")
        L.append("     按无损计入, 故通常明显高于非 base 口径); dlpr 各 q 均为 tiny 口径。")
        missing = []
        for c in sweep:
            lack = []
            if not math.isfinite(c.reduction):
                lack.append("压缩报告")
            if not math.isfinite(c.mae_per_pixel):
                lack.append("hist.csv")
            if not c.psnr_base_stats:
                lack.append("psnr 报告")
            if lack:
                missing.append(f"{c.dataset}/{c.method}-{quant_dir(c.method, c.quant)}"
                               f"(缺 {'+'.join(lack)})")
        if missing:
            L.append("     数据缺失的单元 (表中 N/A): " + "; ".join(missing) + "。")
    if any(c.method == "compass-jxl" for c in cells):
        L.append("  7. compass-jxl (ImageDelta+J-XL) = compass 的 --jxl-base 变体 (jxl_base.sh):")
        L.append("     结果目录为 <数据集>/jxl-base/ (不是 <数据集>/compass/), 压缩/量化设置与 "
                 "compass 相同 (q10, auto);")
        L.append("     差别在 base/放弃压缩图改由 JPEG-XL 无损重压缩落盘 (.jxl), 与被压缩图 (.cmp) "
                 "一并计入输出")
        L.append("     总大小 —— reduction 与 compass 同口径可比 (输出含全部落盘文件);")
        L.append("     恢复时延 = .cmp 冷恢复 + .jxl 解码实测 (回退保留原图 0 张, "
                 "故含 base 与不含 base 口径相同);")
        L.append("     psnr 的 '含 base' 段把 .jxl base 图按无损 100 dB 计入 (与 compass 口径一致),")
        L.append("     而非 base 段 (.jxl 恢复图也计入) 因而同样含这些 100 dB 样本。")
    if any(c.method == "compass-jls" for c in cells):
        L.append("  8. compass-jls (ImageDelta+J-LS) = compass 的 --base-codec jpegls 变体 "
                 "(jls_base.sh):")
        L.append("     结果目录为 <数据集>/jls-base/ (不是 <数据集>/compass/), 压缩/量化设置与 "
                 "compass 相同 (q10, auto);")
        L.append("     差别在 base/放弃压缩图改由 JPEG-LS 近无损 (Near=9) 压缩落盘 .jls, 与被压缩图 "
                 "(.cmp) 一并计入")
        L.append("     输出总大小 —— reduction 与 compass 同口径可比 (输出含全部落盘文件);")
        L.append("     注意 .jls 是有损 base (|Δ| <= Near=9): 它与 .cmp 同池计入非 base 样本 "
                 "(hist.csv 里 .jls 行 depth=1),")
        L.append("     故 [1]/[4]/[5]/[7]/[9] 的非 base 段同样包含这些近无损图, 质量不再像 "
                 "compass-jxl 那样贴近 100 dB;")
        L.append("     含 base 段的 'base 图按无损 100 dB 计入' 只覆盖放弃压缩后按原样保留的原图;")
        L.append("     恢复时延 = .cmp 冷恢复 + .jls 解码实测 (回退保留原图计 0 ms, "
                 "故两者接近时含 base 与不含 base 口径相同)。")
    if any(c.method in ("compass-sift", "compass-xfeat") for c in cells):
        L.append("  9. compass-sift / compass-xfeat (ImageDelta+SIFT / ImageDelta+XFeat) = "
                 "compass 换用")
        L.append("     SIFT / XFeat 局部特征做指纹 (HNSW 索引), 压缩/量化设置仍为 q10 + auto; "
                 "结果目录为")
        L.append("     <数据集>/sift/hnsw/ 与 <数据集>/xfeat/hnsw/ (比 compass 多一层索引类型目录), "
                 "报告工具名")
        L.append("     localfeat。本批在 tiny 子集 (~1015/1000/1000 张) 上运行, 故 reduction/"
                 "吞吐/psnr/时延")
        L.append("     与全量数据集方法不可直接比较 (与 dlpr/mlic 同类); 压缩报告没有索引大小"
                 "字段 (HNSW")
        L.append("     索引在内存里建, 不落盘), 故其 reduction 是不含指纹索引的口径; 其 base 图"
                 "仍是放弃压缩")
        L.append("     后按原样保留的原图, 故 psnr 的含 base 段按无损 100 dB 计入 —— 含 base 均值"
                 "因此明显高于")
        L.append("     非 base 均值 (如 mix: 85.56 / 69.40 dB), 读图时请连同 [tiny] 口径一起看。")
    L.append("")

    # ---- 数据源 ----
    L.append("[数据源] (dataset/method: compress | restore | iqa | hist)")
    L.append("-" * W)

    def rel(p):
        return p.relative_to(root).as_posix() if p else "N/A"

    for ds in DATASETS:
        pad = " " * (3 + len(ds) + 1 + 12)
        for c in of(ds):
            L.append(f"   {ds}/{c.method:<14} "
                     f"compress={rel(c.paths.get('compress')):<52} "
                     f"restore={rel(c.paths.get('restore'))}")
            L.append(f"{pad} iqa={rel(c.paths.get('iqa')):<57} "
                     f"hist={rel(c.paths.get('hist'))}")
    L.append("")
    out.write_text("\n".join(L) + "\n", encoding="utf-8")


def write_csvs(out: Path, cells: list[Cell]) -> None:
    """4 个长表 CSV (标准 csv 转义; note 列只带与该表相关的标注类别)。"""
    tables = [
        ("psnr_box_nonbase.csv",
         ["dataset", "method", "count"] + list(BOX_KEYS)
         + ["lossless_fallback", "note"],
         lambda c: [c.dataset, c.method,
                    c.psnr_count if c.psnr_count is not None else "",
                    *[_csvnum(c.psnr_stats.get(k)) for k in BOX_KEYS],
                    int(c.lossless), _note_of(c, ("quality", "data"))]),
        ("latency_box_nonbase.csv",
         ["dataset", "method", "count"] + list(BOX_KEYS) + ["note"],
         lambda c: [c.dataset, c.method,
                    int(c.latency["count"]) if "count" in c.latency else "",
                    *[_csvnum(c.latency.get(k)) for k in BOX_KEYS],
                    _note_of(c, ("latency", "data"))]),
        ("reduction.csv",
         ["dataset", "method", "reduction_pct", "reduction_noindex_pct",
          "reported_nonbase_pct", "input_mb", "output_mb", "index_mb", "note"],
         lambda c: [c.dataset, c.method, _csvnum(c.reduction),
                    _csvnum(c.reduction_noindex), _csvnum(c.ratio_nonbase),
                    _csvnum(c.input_mb), _csvnum(c.output_mb), _csvnum(c.index_mb),
                    _note_of(c, ("data",))]),
        ("throughput.csv",
         ["dataset", "method", "throughput_mb_s", "note"],
         lambda c: [c.dataset, c.method, _csvnum(c.throughput),
                    _note_of(c, ("data",))]),
        ("mean_abs_error_per_pixel.csv",
         ["dataset", "method", "mae_per_pixel", "mae_y_per_pixel",
          "abs_sum_all", "abs_sum_y", "total_pixels", "hist_pixels_all",
          "coverage", "mae_within_hist", "note"],
         lambda c: [c.dataset, c.method, _csvf(c.mae_per_pixel),
                    _csvf(c.mae_y_per_pixel), _csvint(c.abs_sum_all),
                    _csvint(c.abs_sum_y), _csvint(c.total_pixels),
                    _csvint(c.hist_pixels_all),
                    _csvnum(c.hist_pixels_all / c.total_pixels
                            if math.isfinite(c.hist_pixels_all) and c.total_pixels
                            else math.nan),
                    _csvf(c.mae_within),
                    _note_of(c, ("error", "data"))]),
    ]
    for name, header, line in tables:
        with (out / name).open("w", encoding="utf-8", newline="") as fh:
            wr = csv.writer(fh)
            wr.writerow(header)
            for c in cells:
                wr.writerow(line(c))


def write_sweep_csv(out: Path, sweep: list[Cell]) -> None:
    """量化扫描长表 (行 = 数据集,方法,量化; 便于后续画/取数)。"""
    header = ["dataset", "method", "quant", "label", "reduction_pct",
              "mae_per_pixel", "psnr_p1_base", "psnr_p1_nonbase", "tiny", "note"]
    rows = sorted(sweep, key=lambda c: (c.dataset, c.method,
                                        c.quant if c.quant is not None else 0))
    with (out / "quant_sweep.csv").open("w", encoding="utf-8", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(header)
        for c in rows:
            wr.writerow([
                c.dataset, c.method, c.quant,
                f"{c.method} {quant_dir(c.method, c.quant)}",
                _csvnum(c.reduction), _csvf(c.mae_per_pixel),
                _csvnum(c.psnr_base_stats.get("p1")),
                _csvnum(c.psnr_stats.get("p1")),
                int(c.tiny), _note_of(c, ("error",)),
            ])


def main() -> None:
    ap = argparse.ArgumentParser(description="abs_delta 统计数据汇总 (自包含, 不画图)")
    ap.add_argument("--root", default=str(_ABS_DELTA),
                    help=f"abs_delta 结果根目录 (默认 {_ABS_DELTA})")
    ap.add_argument("--out", default=str(_HERE),
                    help=f"输出目录 (默认 {_HERE})")
    args = ap.parse_args()

    root = Path(args.root).expanduser().resolve()
    out = Path(args.out).expanduser().resolve()
    out.mkdir(parents=True, exist_ok=True)

    print(f"[数据根目录] {root}")
    print(f"[输出目录]   {out}")
    print("[口径] psnr = iqa 非失真统计段 (非 base); 时延 = bench nonbase 段; "
          "reduction 含索引 (pxdedup)")
    print()

    cells = load_all(root)
    sweep = load_sweep(root)
    write_summary_txt(out / "summary_abs_delta.txt", root, cells, sweep)
    write_csvs(out, cells)
    write_sweep_csv(out, sweep)

    # 控制台打印核心表 (psnr 中位数 / reduction / 吞吐 / 时延中位数 / 平均每像素误差)
    print(f"{'dataset':<16}{'method':<10}{'psnr_med':>10}{'red%':>9}"
          f"{'MB/s':>9}{'lat_med_ms':>12}{'mae/px':>10}")
    for c in cells:
        print(f"{c.dataset:<16}{c.method:<14}"
              f"{_fnum(c.psnr_stats.get('median'), '.2f'):>10}"
              f"{_fnum(c.reduction, '.2f'):>9}"
              f"{_fnum(c.throughput, '.2f'):>9}"
              f"{_fnum(c.latency.get('median'), '.3f'):>12}"
              f"{_fnum(c.mae_per_pixel, '.6f'):>10}")

    # 量化扫描 (对应 summary txt 的 [6])
    def sweep_cell(k: str, q: int, ds: str) -> Cell:
        return next(x for x in sweep
                    if x.method == k and x.quant == q and x.dataset == ds)

    for title, getter in (
            ("reduction 率 (%)", lambda c: _fnum(c.reduction, ".2f")),
            ("平均每像素误差 (Σ|Δ|_all / 数据集总像素数)",
             lambda c: _fnum(c.mae_per_pixel, ".6f")),
            ("带 base psnr 1% 分位 (dB)",
             lambda c: _fnum(c.psnr_base_stats.get("p1"), ".2f"))):
        print(f"--- {title} ---")
        print(f"{'method':<14}" + "".join(f"{d:>16}" for d in DATASETS))
        for k, quants in SWEEP_METHODS:
            for q in quants:
                row = "".join(f"{getter(sweep_cell(k, q, ds)):>16}" for ds in DATASETS)
                print(f"{f'{k} {quant_dir(k, q)}':<14}{row}"
                      + ("  [tiny]" if k in TINY_METHODS else ""))
        print()

    # 数据标注 (与 summary txt 的注意事项一致; 量化扫描单元只打印缺数据类)
    for c in cells:
        for kind, s in c.notes:
            print(f"[注意] {c.dataset}/{c.method}: {s}", file=sys.stderr)
    for c in sweep:
        for kind, s in c.notes:
            if kind == "error":
                print(f"[注意] {c.dataset}/{c.method}-{quant_dir(c.method, c.quant)}: {s}",
                      file=sys.stderr)
    print(f"已写出: summary_abs_delta.txt / psnr_box_nonbase.csv / "
          f"latency_box_nonbase.csv / reduction.csv / throughput.csv / "
          f"mean_abs_error_per_pixel.csv / quant_sweep.csv  ({out})")


if __name__ == "__main__":
    main()
