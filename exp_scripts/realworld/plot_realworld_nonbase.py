#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
plot_realworld_nonbase.py — realworld 实验 "不计 base" 口径绘图/统计

与 plot_realworld.py 共用同一套解析、绘图与文本校验代码 (直接导入复用), 只换口径:
    iqa 质量 = "非失真统计" 段 (仅被压缩/恢复出的图, 不计仅作 base 的未压缩图; iqa.sh 的 "口径一")
    恢复时延 = bench summary 的 nonbase_* 分位统计 (仅被压缩 cmp 图的恢复时延)
其余口径 (reduction 含指纹索引 / 压缩吞吐 / 无损方法常数回退) 与主脚本完全一致。

输出与主脚本分开, 不会互相覆盖:
    plot_nonbase/quality_<指标>_<数据集>_nonbase.<ext>        6 张 (psnr/ssim x 3 数据集)
    plot_nonbase/throughput_latency_<数据集>_nonbase.<ext>    3 张
    <ext> 默认 png + pdf (见下方 FIG_EXTS): png 便于预览, pdf 为矢量图可直接用于论文排版;
    只要 pdf 时传 --format pdf。
    以及 stdout 的文本校验表 (表头标注 "不计 base 口径")。

坐标轴: UNIFY_AXES 已开启, 同类图 (同指标质量图 / 吞吐-时延图) 在数据集间共用同一
    x/y 范围与刻度 (联合全部数据集的数据计算), 便于并排对比; 运行时传 --no-unify-axes
    可退回逐数据集自适应。

用法 (参数与 plot_realworld.py 完全一致):
    python3 plot_realworld_nonbase.py                        # 3 数据集 x 全部方法
    python3 plot_realworld_nonbase.py --datasets mix
    python3 plot_realworld_nonbase.py --methods xdelta,jxl
    python3 plot_realworld_nonbase.py --format pdf            # 只出 pdf (默认 png + pdf)
    python3 plot_realworld_nonbase.py --out <图目录> --dpi 300 [--show] [--list-style]

需要混用两种口径时仍可用 CLI 覆写, 例如只把时延切成不计 base:
    python3 plot_realworld_nonbase.py --iqa-scope base
"""

from __future__ import annotations

import sys
from pathlib import Path

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:           # 支持从任意工作目录直接运行
    sys.path.insert(0, str(_HERE))

import plot_realworld as pr  # noqa: E402  (脚本目录需先入 sys.path)

# ---- 口径: iqa 质量与恢复时延均不计 base ----
pr.IQA_SCOPE = "nonbase"
pr.LATENCY_SCOPE = "nonbase"

# ---- 输出: 目录与文件名带 nonbase 标识, 与主脚本的 plot/ 并存 ----
pr.OUT_DIRNAME = "plot_nonbase"
pr.FIG_NAME_SUFFIX = "_nonbase"
pr.FIG_EXTS = ["png", "pdf"]          # png (预览) + pdf (矢量图, 论文排版); --format 可覆写
pr.PDF_FONT_TYPE = 42                 # pdf 字体内嵌 TrueType (投稿系统常见要求)

# ---- 图标题与图例 ----
pr.QUALITY_SHOW_TITLE = False         # 不显示图标题 (质量图)
pr.SCATTER_SHOW_TITLE = False         # 不显示图标题 (吞吐-时延图)
pr.METHOD_LABELS = {                  # 图例/标注显示名: 去掉 (qN) 后缀
    "xdelta":  "XDelta",
    "imdedup": "IMDedup",
    "pxdedup": "PXDedup",
    "compass": "Compass",
    "jxl":     "JXL",
    "mlic":    "MLIC++",
}

# ---- 跨数据集统一坐标: 同类图 (同指标质量图 / 吞吐-时延图) 在数据集间共用同一
#      x/y 范围与刻度 (联合全部数据集的数据计算; 运行时传 --no-unify-axes 关闭) ----
pr.UNIFY_AXES = True

if __name__ == "__main__":
    pr.main()
