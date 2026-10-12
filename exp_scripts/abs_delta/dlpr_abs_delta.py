#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dlpr_abs_delta.py - dlpr (DLPR) 恢复像素绝对差量分布统计 (YCbCr 口径)

语义:
  逐 .dlpr 解压出 "JPEG 重编码前" 的 RGB 像素, 按 JPEG 编码器的 RGB→YCbCr
  转换 (libjpeg-turbo jccolor.c 的定点表) 转成 YCbCr, 再与原图同一转换得到的
  YCbCr 逐平面比较 |Δ|。

  重编码前 = 恢复端 method_dlpr_restore_process 里送进 jpeg_encode_from_rgb*
  之前的 rgb (dlpr_helper.decompress_core 输出的 x_rec). 恢复端之后还会做一次
  JPEG 编码, 会造成像素二次损失, 统计绝不能在重编码后的 jpg 上做。
  本脚本直接 import dlpr_helper (恢复端 Python 子进程用的同一份实现), 走同一个
  DLPR 模型、同一套 unpack_payload/decompress_chunk/patch2img 解码路径与同一个
  (x_lossy + res).clamp(0,255) -> uint8 像素转换, 得到的 RGB 与恢复端内存像素
  逐位一致; 只是省掉 JPEG 编码与落盘。

  RGB→YCbCr 转换与 mlic_abs_delta.py / bench_abs_delta (compass pixel 模式)
  完全同源 (libjpeg rgb_ycc_convert 定点表逐行移植), 主口径为亮度 Y 平面
  (y_, 与 compass/mlic 的 y_ 同义), 另有 Cb/Cr 与 Y+Cb+Cr 合并 (all_) 三段。

  误差界解读: DLPR_nll 压缩时保证 RGB 域 |x - x_rec| <= tau; RGB→YCbCr 为
  线性变换且三行系数绝对值之和均为 1 (0.299+0.587+0.114 = 0.16874+0.33126+0.5
  = 0.41869+0.08131+0.5 = 1), 故三平面 |Δ| 理论上同样 <= tau (定点舍入可能 +1),
  summary 的 max 可直接核验该误差界; q=0 (DLPR_ll) 应全零差, 作 sanity check。

  子目录递归: .dlpr 的相对路径 (rel, 保留数据集子目录结构) 直接映射到
  <原图根>/<rel 去 .dlpr>.jpg, 任意深度的嵌套目录全部覆盖。
  (bench_abs_delta 的单文件入口会把 rel 退化成 basename, 子目录里的样本会静默
   丢比较, 本脚本与 mlic_abs_delta.py 一致地修正该瑕疵。)

统计 (全部指标按所有成功比较图计算, 不做离群点检测与剔除; 键名与
mlic_abs_delta.py / bench_abs_delta 完全同款):
  [像素级] Y / Cb / Cr 三平面各一份 256-bin 精确直方图 + 三平面合并直方图;
           分位数由直方图直接求得 (0 基秩查直方图 + 线性插值, 与
           numpy.percentile / R type-7 一致, 无需存储逐像素样本):
             y_  = 亮度平面 (主口径);
             cb_/cr_ = 色度平面 (DLPR 在 RGB 域压缩, 色度同样有损失);
             all_ = Y+Cb+Cr 合并 (三平面等权, 均为全分辨率)。
           每段含: pixels/mean/min/P1/P10/Q1/中位/Q3/P90/P99/P99.9/max/IQR/
           zero_ratio/nonzero_ratio/nonzero_mean。
  [按图级] 每图 mean|Δ| / max|Δ| / P99|Δ| (均为 Y+Cb+Cr 总口径) 为样本的箱线图。
  [PSNR]   与 iqa.sh 的 psnr 同定义 (iqa_psnr.c: MSE=Σ(a-b)²/N, MAX=255,
           mse=0 按 100 dB 封顶), 但作用在重编码前像素上 (不含恢复端 JPEG
           重编码的二次损失): psnr_rgb = RGB 全通道, psnr_y = 亮度 Y 平面
           (iqa 的 psnr 为 JCS_GRAYSCALE 灰度口径, psnr_y 与其同域可对照;
           两者数值差异来自本实验跳过了重编码二次损失)。

输出:
  -s summary: key=value 统计 (y_/cb_/cr_/all_ 四段像素级 + img_* 三段按图)
  -c csv:     逐图明细 "rel,width,height,pixels,mean_abs_y,max_abs_y,p99_abs_y,
              mean_abs_cb,max_abs_cb,p99_abs_cb,mean_abs_cr,max_abs_cr,p99_abs_cr,
              mean_abs_all,max_abs_all,p99_abs_all,nonzero_ratio_all"
              (pixels = w*h 单平面像素数; 总口径样本数 = 3*pixels)
  -g csv:     直方图 "abs_diff,count_y,count_cb,count_cr,count_all" (0..255 全行)

用法:
  python3 dlpr_abs_delta.py -d <dlpr目录|单个.dlpr> -i <原图数据集根目录> \
      -q <质量等级 0-5> [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] \
      [--limit N] [--progress N]

  质量等级 -q 与 (variant, tau) 映射 (与 C 端 method_dlpr_quality_map / dlpr.sh
  一致): q = 0 -> DLPR_ll (纯无损, tau=0); q = 1..5 -> DLPR_nll (近无损, tau=q)。
  文件头 variant/tau 与 -q 映射不一致的样本按垃圾解码跳过 (quality_skip)。
  单文件输入 (-d 指向某个 .dlpr) 时 rel 取 basename, 原图须能用
  <原图根>/<basename>.jpg 命中 (即 -i 传该文件所在的数据集子目录)。

环境变量:
  CUDA_VISIBLE_DEVICES  未设置时自动选空闲显存最多的卡 (与 realworld/dlpr.sh
                        同款策略; 必须在 import torch 之前设置, 脚本内处理)
"""
import argparse
import math
import os
import struct
import sys
import time

import numpy as np
from PIL import Image

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, os.pardir, os.pardir))
RECOMPRESS_DIR = os.path.join(PROJECT_ROOT, "recompress")
MODELS_DIR = os.path.join(RECOMPRESS_DIR, "models", "DLPR")

DLPR_MAGIC = b"DLPR"
DLPR_HEADER_SIZE = 17
DLPR_EXT = ".dlpr"
# 原图后缀回退顺序 (与 bench_abs_delta resolve_orig_path / iqa.sh 一致;
# .png 供 PNG 模式 (--png) 数据集使用)
ORIG_EXTS = (".jpg", ".jpeg", ".JPG", ".JPEG", ".png", ".PNG")

HIST_LEN = 256
PLANES = ("y", "cb", "cr")
# summary 像素级段的键顺序 (与 bench_abs_delta save_pix_block 一致)
PIX_KEYS_INT = ("pixels", "min", "max")
PIX_KEYS = ("pixels", "mean", "min", "p1", "p10", "q1", "median", "q3",
            "p90", "p99", "p999", "max", "iqr")
# summary 按图箱线图段的键顺序 (与 bench_abs_delta save_img_block 一致)
BOX_KEYS = ("count", "mean", "min", "p1", "p10", "q1", "median", "q3",
            "p90", "p99", "max", "iqr")

# ---- DLPR 变体 (与 dlpr_helper.py / method_dlpr.c 一致) ----
VARIANT_LL = 1      # DLPR_ll  (纯无损, tau=0)
VARIANT_NLL = 2     # DLPR_nll (近无损, tau=0..5)
MAX_TAU = 5
VARIANT_NAMES = {VARIANT_LL: "ll", VARIANT_NLL: "nll"}


def quality_map(quality):
    """-q -> (variant, tau), 与 C 端 method_dlpr_quality_map 同款:
    q<=0 -> (ll, 0); q>=1 -> (nll, min(q, MAX_TAU))。"""
    if quality <= 0:
        return VARIANT_LL, 0
    return VARIANT_NLL, min(quality, MAX_TAU)


# ============================================================
#  GPU 自动选卡 (必须先于 import torch 执行)
# ============================================================

def pick_free_gpu():
    """未显式指定 CUDA_VISIBLE_DEVICES 时选空闲显存最多的卡。

    本机为多用户共享, 各卡占用随时变化, 写死卡号不可靠。
    返回提示字符串; 已指定或探测失败时不改动环境变量。
    """
    if os.environ.get("CUDA_VISIBLE_DEVICES"):
        return ""
    try:
        import subprocess
        out = subprocess.run(
            ["nvidia-smi", "--query-gpu=index,memory.free",
             "--format=csv,noheader,nounits"],
            capture_output=True, text=True, check=True).stdout
    except Exception:                                            # noqa: BLE001
        return "未找到 nvidia-smi, 不指定"

    best_idx, best_free = None, -1
    for line in out.splitlines():
        parts = [p.strip() for p in line.split(",")]
        if len(parts) < 2:
            continue
        try:
            idx, free = int(parts[0]), int(parts[1])
        except ValueError:
            continue
        if free > best_free:
            best_idx, best_free = idx, free
    if best_idx is None:
        return "无法解析 nvidia-smi 输出, 不指定"

    os.environ["CUDA_VISIBLE_DEVICES"] = str(best_idx)
    warn = ""
    if best_free < 8192:   # DLPR 1080p 推理峰值约 4 GiB (res_prior/上下文), 留一倍余量
        warn = f", 警告: 仅 {best_free} MiB 空闲, 可能 OOM"
    return f"GPU {best_idx} ({best_free} MiB 空闲){warn}"


# ============================================================
#  RGB → YCbCr (逐行移植 libjpeg-turbo 1.5.2 jccolor.c / jccolext.c)
#
#  与 mlic_abs_delta.py 完全同源 (两边口径必须逐位一致, 比较结果才可与
#  compass/mlic 的 y_/all_ 直接对照), 实现细节见该脚本同段注释:
#    SCALEBITS = 16, ONE_HALF = 1<<15, CBCR_OFFSET = 128<<16,
#    FIX(x) = (int32)(x * 65536 + 0.5)
#    Y  = (tY_r[r]  + tY_g[g]  + tY_b[b])  >> 16
#    Cb = (tCb_r[r] + tCb_g[g] + tCb_b[b]) >> 16
#    Cr = (tCb_b[r] + tCr_g[g] + tCr_b[b]) >> 16   (tCr_r = tCb_b 共用)
# ============================================================

def _fix(x):
    """C: FIX(x) = (JLONG)(x * (1L<<16) + 0.5) (正数截断即四舍五入)。"""
    return int(x * 65536 + 0.5)


def _build_ycc_tables():
    i = np.arange(HIST_LEN, dtype=np.int32)
    one_half = np.int32(1 << 15)
    cbcr_offset = np.int32(128 << 16)
    llong = np.int32
    return (
        (llong(_fix(0.29900)) * i).astype(np.int32),                        # tY_r
        (llong(_fix(0.58700)) * i).astype(np.int32),                        # tY_g
        (llong(_fix(0.11400)) * i + one_half).astype(np.int32),             # tY_b
        (llong(-_fix(0.16874)) * i).astype(np.int32),                       # tCb_r
        (llong(-_fix(0.33126)) * i).astype(np.int32),                       # tCb_g
        (llong(_fix(0.50000)) * i + cbcr_offset + one_half - 1).astype(np.int32),  # tCb_b / tCr_r
        (llong(-_fix(0.41869)) * i).astype(np.int32),                       # tCr_g
        (llong(-_fix(0.08131)) * i).astype(np.int32),                       # tCr_b
    )


_YCC_T = _build_ycc_tables()


def rgb_to_ycbcr(rgb):
    """[h,w,3] uint8 RGB → [h,w,3] uint8 YCbCr (Y, Cb, Cr), 与 libjpeg 编码器一致。"""
    tY_r, tY_g, tY_b, tCb_r, tCb_g, tCb_b, tCr_g, tCr_b = _YCC_T
    r = rgb[:, :, 0].astype(np.int32)
    g = rgb[:, :, 1].astype(np.int32)
    b = rgb[:, :, 2].astype(np.int32)
    y  = (tY_r[r]  + tY_g[g]  + tY_b[b])  >> 16
    cb = (tCb_r[r] + tCb_g[g] + tCb_b[b]) >> 16
    cr = (tCb_b[r] + tCr_g[g] + tCr_b[b]) >> 16
    out = np.empty(rgb.shape, dtype=np.uint8)
    out[:, :, 0] = y
    out[:, :, 1] = cb
    out[:, :, 2] = cr
    return out


# ============================================================
#  条目收集 / 原图解析
# ============================================================

def collect_dlpr(input_path, limit=0):
    """递归收集 .dlpr: 返回 [(abs_path, rel_path)] (rel 保留子目录结构, 按 rel 排序)。

    单文件输入时 rel = basename (与 bench_abs_delta 单文件语义一致)。
    limit > 0 时只取前 limit 条 (快速试跑用)。
    """
    if os.path.isfile(input_path):
        if not input_path.lower().endswith(DLPR_EXT):
            raise SystemExit(f"[abs_delta] 单文件输入必须是 {DLPR_EXT}: {input_path}")
        ents = [(input_path, os.path.basename(input_path))]
    elif os.path.isdir(input_path):
        ents = []
        for root, dirs, files in os.walk(input_path):
            dirs.sort()
            for name in sorted(files):
                if not name.lower().endswith(DLPR_EXT):
                    continue
                abs_p = os.path.join(root, name)
                rel = os.path.relpath(abs_p, input_path).replace(os.sep, "/")
                ents.append((abs_p, rel))
        ents.sort(key=lambda e: e[1])
    else:
        raise SystemExit(f"[abs_delta] 输入不可访问: {input_path}")

    if limit > 0:
        ents = ents[:limit]
    return ents


def resolve_orig_path(orig_root, rel):
    """rel ("sub/x.dlpr") → <orig_root>/sub/x + 后缀回退 (.jpg/.jpeg/.JPG/.JPEG)。"""
    stem = rel[:-len(DLPR_EXT)] if rel.lower().endswith(DLPR_EXT) else rel
    for ext in ORIG_EXTS:
        p = os.path.join(orig_root, stem + ext)
        if os.path.isfile(p):
            return p
    return None


def parse_dlpr_header(data):
    """解析 .dlpr 头:

    [magic:"DLPR":4][variant:1][tau:1][reserved:2][jpeg_q:1][w:2][h:2][payload_len:4]
    [payload][jpeg_head (可选, 本脚本忽略)]

    头部共 17 字节, LE。返回 dict 或 None (格式非法)。
    """
    if len(data) < DLPR_HEADER_SIZE or data[:4] != DLPR_MAGIC:
        return None
    variant = data[4]
    tau = data[5]
    jpeg_q = data[8]
    w, h = struct.unpack_from("<HH", data, 9)
    plen, = struct.unpack_from("<I", data, 13)
    if (DLPR_HEADER_SIZE + plen > len(data) or w == 0 or h == 0
            or variant not in (VARIANT_LL, VARIANT_NLL)):
        return None
    return {
        "variant": variant,
        "tau": tau,
        "jpeg_q": jpeg_q,
        "width": w,
        "height": h,
        "payload": data[DLPR_HEADER_SIZE:DLPR_HEADER_SIZE + plen],
    }


# ============================================================
#  DLPR 解码 (与恢复端 dlpr_helper.decompress_core 的解压路径逐行一致,
#  仅省掉 stdin/stdout 协议与 shm 发送 —— 全部构件 import 自 dlpr_helper)
# ============================================================

def dlpr_decode(dh, model, variant, payload):
    """payload (dlpr_helper 不透明码流) -> (rgb [H,W,3] uint8, 实际 tau)。

    与 dlpr_helper.decompress_core 逐行一致:
      unpack_payload -> 逐 chunk decompress_chunk -> cat -> patch2img x2 ->
      x_rec = (x_lossy + res).clamp(0,255) -> uint8。
    tau 以 payload 内的为准 (与恢复端 "tau 以文件为准" 一致); ll 变体强制 0。
    """
    tau, img_h, img_w, hz, wz, chunks = dh.unpack_payload(payload)
    if variant == VARIANT_LL:
        tau = 0
    tau = max(0, min(tau, MAX_TAU))

    dev = next(model.parameters()).device
    COT = dh.coding_order_table7x7().to(dev)
    max_step = int(torch.max(COT).item())

    x_hats, res_tmps = [], []
    with torch.no_grad():
        for (n_patches, y_strings, z_strings, rmin, rmax, streams) in chunks:
            x_hat, res_tmp = dh.decompress_chunk(model, variant, tau, n_patches,
                                                 y_strings, z_strings, hz, wz,
                                                 rmin, rmax, streams, COT, max_step)
            x_hats.append(x_hat)
            res_tmps.append(res_tmp)
        patch = torch.cat(x_hats, dim=0)
        res_patch = torch.cat(res_tmps, dim=0)

    x_lossy = dh.patch2img(patch, (img_h, img_w))
    res = dh.patch2img(res_patch, (img_h, img_w))
    x_rec = (x_lossy + res).clamp_(min=0, max=255)

    rgb = x_rec.cpu().numpy().astype(np.uint8)          # [H, W, 3]
    return np.ascontiguousarray(rgb), tau


# ============================================================
#  直方图统计 (与 bench_abs_delta / mlic_abs_delta 同款: 0 基秩查表 + 线性插值)
# ============================================================

def hist_value_at_rank(hist, cum, rank):
    """0 基秩 rank 处的值 = 累计计数首次 > rank 的最小 v。"""
    v = int(np.searchsorted(cum, rank, side="right"))
    return v if v < HIST_LEN else HIST_LEN - 1


def hist_percentile(hist, cum, n, q):
    """直方图精确分位数 (numpy.percentile / R type-7 等价的线性插值)。"""
    if n == 0:
        return float("nan")
    if n == 1:
        return float(hist_value_at_rank(hist, cum, 0))
    pos = (n - 1) * q
    i = int(pos)
    if i + 1 >= n:
        return float(hist_value_at_rank(hist, cum, n - 1))
    frac = pos - i
    vi = float(hist_value_at_rank(hist, cum, i))
    vi1 = float(hist_value_at_rank(hist, cum, i + 1))
    return vi + frac * (vi1 - vi)


def hist_mean(hist, n):
    """直方图均值 (零差无贡献, 从 1 起算)。n == 0 时返回 0。"""
    if n == 0:
        return 0.0
    return float(hist[1:].dot(np.arange(1, HIST_LEN))) / n


def hist_max_value(hist, cum, n):
    return float(hist_value_at_rank(hist, cum, n - 1))


def pix_stats(hist, n, zero_cnt):
    """像素级统计 (由直方图直接导出), 键名与 bench_abs_delta 同款。"""
    if n == 0:
        return None
    cum = np.cumsum(hist)
    total = float(hist[1:].dot(np.arange(1, HIST_LEN)))
    q1 = hist_percentile(hist, cum, n, 0.25)
    q3 = hist_percentile(hist, cum, n, 0.75)
    nz = n - zero_cnt
    return {
        "pixels": int(n),
        "mean": total / n,
        "min": float(hist_value_at_rank(hist, cum, 0)),
        "p1": hist_percentile(hist, cum, n, 0.01),
        "p10": hist_percentile(hist, cum, n, 0.10),
        "q1": q1,
        "median": hist_percentile(hist, cum, n, 0.50),
        "q3": q3,
        "p90": hist_percentile(hist, cum, n, 0.90),
        "p99": hist_percentile(hist, cum, n, 0.99),
        "p999": hist_percentile(hist, cum, n, 0.999),
        "max": float(hist_value_at_rank(hist, cum, n - 1)),
        "iqr": q3 - q1,
        "zero_ratio": float(zero_cnt) / n,
        "nonzero_ratio": 1.0 - float(zero_cnt) / n,
        "nonzero_mean": (total / nz) if nz else 0.0,
    }


def pct_lin(sorted_vals, q):
    """升序数组的线性插值分位数 (bench_pct_lin 同款)。"""
    n = len(sorted_vals)
    if n == 1:
        return float(sorted_vals[0])
    pos = (n - 1) * q
    i = int(pos)
    if i + 1 >= n:
        return float(sorted_vals[n - 1])
    frac = pos - i
    return float(sorted_vals[i] + frac * (sorted_vals[i + 1] - sorted_vals[i]))


def box_stats(values):
    """跨图箱线图统计 (n > 0)。"""
    a = np.sort(np.asarray(values, dtype=np.float64))
    n = a.size
    if n == 0:
        return None
    q1 = pct_lin(a, 0.25)
    q3 = pct_lin(a, 0.75)
    return {
        "count": int(n),
        "mean": float(a.mean()),
        "min": float(a[0]),
        "p1": pct_lin(a, 0.01),
        "p10": pct_lin(a, 0.10),
        "q1": q1,
        "median": pct_lin(a, 0.50),
        "q3": q3,
        "p90": pct_lin(a, 0.90),
        "p99": pct_lin(a, 0.99),
        "max": float(a[-1]),
        "iqr": q3 - q1,
    }


def fmt_pix_block(prefix, s):
    lines = []
    for k in PIX_KEYS:
        if k in PIX_KEYS_INT:
            lines.append(f"{prefix}{k}={int(s[k])}\n")
        else:
            lines.append(f"{prefix}{k}={s[k]:.4f}\n")
    lines.append(f"{prefix}zero_ratio={s['zero_ratio']:.8f}\n")
    lines.append(f"{prefix}nonzero_ratio={s['nonzero_ratio']:.8f}\n")
    lines.append(f"{prefix}nonzero_mean={s['nonzero_mean']:.6f}\n")
    return "".join(lines)


def fmt_img_block(prefix, b):
    lines = []
    for k in BOX_KEYS:
        if k == "count":
            lines.append(f"{prefix}count={int(b[k])}\n")
        else:
            lines.append(f"{prefix}{k}={b[k]:.6f}\n")
    return "".join(lines)


# ============================================================
#  主逻辑
# ============================================================

def usage_text(prog):
    return (f"用法: {prog} -d <dlpr目录|单个.dlpr> -i <原图数据集根目录> "
            f"-q <质量等级0-5>\n"
            f"          [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] "
            f"[--limit N] [--progress N]\n"
            f"  逐 .dlpr 解压出 JPEG 重编码前的 RGB 像素 (与恢复端 dlpr_helper\n"
            f"  同源), 按 libjpeg 编码器的 RGB→YCbCr 转换转成 YCbCr 后与原图逐\n"
            f"  平面比较 |Δ|; 原图按 .dlpr 的相对路径递归解析 (子目录全覆盖),\n"
            f"  不产出恢复 jpg; -q: 0=DLPR_ll 无损, 1-5=DLPR_nll (tau=q)\n")


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument("-d", dest="input")
    ap.add_argument("-i", dest="orig")
    ap.add_argument("-q", dest="quality", type=int, default=5)
    ap.add_argument("-s", dest="summary")
    ap.add_argument("-c", dest="csv")
    ap.add_argument("-g", dest="hist")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--progress", type=int, default=200)
    ap.add_argument("-h", "--help", action="store_true")
    args = ap.parse_args()
    if args.help:
        sys.stdout.write(usage_text(sys.argv[0]))
        return 0
    if not args.input or not args.orig:
        sys.stderr.write(usage_text(sys.argv[0]))
        return 1
    quality = args.quality
    if quality < 0 or quality > MAX_TAU:
        print(f"[abs_delta] 质量等级必须在 0-{MAX_TAU} "
              f"(0=ll 无损, 1-5=nll tau=q): {quality}", file=sys.stderr)
        return 1
    if not os.path.isdir(args.orig):
        print(f"[abs_delta] 原图目录不可访问: {args.orig}", file=sys.stderr)
        return 1

    # ---- GPU 自动选卡 (须在 import torch / dlpr_helper 之前) ----
    gpu_hint = pick_free_gpu()

    sys.path.insert(0, RECOMPRESS_DIR)
    # torch 声明为模块全局: dlpr_decode 里也用到 (no_grad / COT.max),
    # 函数内 import 默认只绑定 main 的局部名, 不加 global 会 NameError
    global torch
    import dlpr_helper as dh              # noqa: E402  (恢复端同一份实现)
    import torch                          # noqa: E402

    exp_variant, exp_tau = quality_map(quality)
    ents = collect_dlpr(args.input, args.limit)
    if not ents:
        print(f"[abs_delta] 未找到 {DLPR_EXT}: {args.input}", file=sys.stderr)
        return 1

    # 回退统计: compress 目录里反压缩回退保留的原 JPEG/PNG (与
    # .dlpr 混布; .png 供 PNG 模式数据集)。这些图未经过 DLPR 解码,
    # 不参与 |Δ| 统计 (否则会把无损副本混入条件分布), 仅计数供解读
    # dlpr_total 与数据集规模的差
    n_fallback = 0
    if os.path.isdir(args.input):
        for root, dirs, files in os.walk(args.input):
            for name in files:
                if name.lower().endswith((".jpg", ".jpeg", ".png")):
                    n_fallback += 1

    if torch.cuda.is_available():
        dev_desc = "CUDA_VISIBLE_DEVICES=" + os.environ.get("CUDA_VISIBLE_DEVICES", "<未设置>")
    else:
        dev_desc = "CPU"
    print(f"[abs_delta] 质量等级: q={quality} -> variant={exp_variant}"
          f" (DLPR_{VARIANT_NAMES[exp_variant]}), tau={exp_tau}; "
          f"推理设备: {dev_desc}" + (f" ({gpu_hint})" if gpu_hint else ""))
    print(f"[abs_delta] dlpr 目录: {args.input} ({len(ents)} 个), "
          f"原图目录: {args.orig}")
    print("[abs_delta] 口径: JPEG 重编码前像素 → RGB→YCbCr (libjpeg 编码器同款"
          "转换) vs 原图 YCbCr |Δ|")

    # ---- 模型加载 (只加载一次, 不进统计; 与恢复端子进程同一入口) ----
    t_load = time.time()
    model = dh.load_model(MODELS_DIR, exp_variant)
    print(f"[abs_delta] DLPR_{VARIANT_NAMES[exp_variant]} 模型加载完成 "
          f"({time.time() - t_load:.1f}s)", flush=True)

    # ---- 聚合直方图 / 累计量 ----
    hist = {p: np.zeros(HIST_LEN, dtype=np.int64) for p in PLANES}
    hist_all = np.zeros(HIST_LEN, dtype=np.int64)
    n_pix = {p: 0 for p in PLANES}
    zero = {p: 0 for p in PLANES}
    n_all = 0
    zero_all = 0
    sse_rgb = 0    # RGB 全通道平方误差和 (PSNR 用, 精确整数累加)
    sse_y = 0      # Y 平面平方误差和

    img_mean_all, img_max_all, img_p99_all = [], [], []

    n_total = len(ents)
    n_decode_ok = n_decode_fail = 0
    n_compare_ok = n_compare_fail = 0
    n_q_skip = 0

    csvf = None
    if args.csv:
        csvf = open(args.csv, "w", encoding="utf-8")
        csvf.write("rel,width,height,pixels,mean_abs_y,max_abs_y,p99_abs_y,"
                   "mean_abs_cb,max_abs_cb,p99_abs_cb,"
                   "mean_abs_cr,max_abs_cr,p99_abs_cr,"
                   "mean_abs_all,max_abs_all,p99_abs_all,nonzero_ratio_all\n")

    t0 = time.time()
    for i, (abs_path, rel) in enumerate(ents, 1):
        if args.progress > 0 and (i == 1 or i % args.progress == 0 or i == n_total):
            print(f"[abs_delta] 进度 {i}/{n_total} ({time.time() - t0:.0f}s)",
                  flush=True)

        try:
            with open(abs_path, "rb") as f:
                data = f.read()
        except OSError as e:
            print(f"[abs_delta] 读取失败, 跳过: {abs_path} ({e})", file=sys.stderr)
            n_decode_fail += 1
            continue

        hdr = parse_dlpr_header(data)
        if hdr is None:
            print(f"[abs_delta] 头部非法, 跳过: {abs_path}", file=sys.stderr)
            n_decode_fail += 1
            continue

        # 质量/变体一致性: variant 或 tau 与 -q 映射不一致时, 要么解不出
        # (variant 错模型) 要么不是本轮 -q 的压缩产物 (tau 不同 = 比特率/
        # 分布口径不同), 均按垃圾跳过并告警
        if hdr["variant"] != exp_variant or hdr["tau"] != exp_tau:
            print(f"[abs_delta] 质量不匹配 (文件 variant={hdr['variant']},"
                  f"tau={hdr['tau']}; 期望 variant={exp_variant},"
                  f"tau={exp_tau}), 跳过: {rel}", file=sys.stderr)
            n_q_skip += 1
            continue

        try:
            restored_rgb, dec_tau = dlpr_decode(dh, model, exp_variant, hdr["payload"])
            # payload 内 tau 应与文件头一致 (不一致说明文件损坏, 防御性告警)
            if dec_tau != hdr["tau"]:
                print(f"[abs_delta] payload tau={dec_tau} 与头部 tau={hdr['tau']} "
                      f"不一致: {rel}", file=sys.stderr)
        except Exception as e:                                   # noqa: BLE001
            print(f"[abs_delta] 解压失败, 跳过: {rel} ({type(e).__name__}: {e})",
                  file=sys.stderr)
            n_decode_fail += 1
            continue
        n_decode_ok += 1

        # .dlpr 解码输出即原始尺寸 (patch2img 已裁剪), 与头部 w/h 校验
        w, h = hdr["width"], hdr["height"]
        if restored_rgb.shape[0] != h or restored_rgb.shape[1] != w:
            print(f"[abs_delta] 还原尺寸异常 (解码 {restored_rgb.shape[1]}x"
                  f"{restored_rgb.shape[0]} vs 头部 {w}x{h}), 跳过: {rel}",
                  file=sys.stderr)
            n_decode_fail += 1
            continue

        orig_path = resolve_orig_path(args.orig, rel)
        if orig_path is None:
            print(f"[abs_delta] 原图缺失, 跳过比较: {rel}", file=sys.stderr)
            n_compare_fail += 1
            continue
        try:
            orig = np.asarray(Image.open(orig_path).convert("RGB"))
        except Exception as e:                                   # noqa: BLE001
            print(f"[abs_delta] 原图解码失败, 跳过比较: {orig_path} "
                  f"({type(e).__name__}: {e})", file=sys.stderr)
            n_compare_fail += 1
            continue
        if orig.shape[0] != h or orig.shape[1] != w:
            print(f"[abs_delta] 像素维度不匹配 (还原 {w}x{h} vs 原图 "
                  f"{orig.shape[1]}x{orig.shape[0]}), 跳过比较: {rel}", file=sys.stderr)
            n_compare_fail += 1
            continue

        # RGB 域平方误差和 (PSNR 用, 精确整数累加, 无浮点舍入)
        rgb_diff = restored_rgb.astype(np.int32) - orig.astype(np.int32)
        sse_rgb += int((rgb_diff * rgb_diff).sum())

        # RGB → YCbCr (两侧同一转换) → 逐平面 |Δ|
        ycc_restored = rgb_to_ycbcr(restored_rgb)
        ycc_orig = rgb_to_ycbcr(orig)
        diff = np.abs(ycc_restored.astype(np.int16) - ycc_orig.astype(np.int16))
        pixels = int(w) * int(h)
        sse_y += int((diff.astype(np.int64) ** 2).sum())

        # 逐平面: 直方图 (同时供逐图 CSV 与全局聚合)
        per_img = {}
        hc_list = []
        for pi, p in enumerate(PLANES):
            hc = np.bincount(diff[:, :, pi].ravel(), minlength=HIST_LEN)
            hist[p] += hc
            n_pix[p] += pixels
            zero[p] += int(hc[0])
            per_img[p] = hc
            hc_list.append(hc)

        hc_all = np.bincount(diff.ravel(), minlength=HIST_LEN)
        hist_all += hc_all
        n_all += 3 * pixels
        zero_all += int(hc_all[0])

        # ---- 按图样本 (Y+Cb+Cr 总口径) ----
        cum_all = np.cumsum(hc_all)
        mean_all = hist_mean(hc_all, 3 * pixels)
        max_all = max(hist_max_value(hc, np.cumsum(hc), pixels) for hc in hc_list)
        p99_all = hist_percentile(hc_all, cum_all, 3 * pixels, 0.99)
        img_mean_all.append(mean_all)
        img_max_all.append(max_all)
        img_p99_all.append(p99_all)

        if csvf:
            cols = [rel, str(w), str(h), str(pixels)]
            for p in PLANES:
                hc = per_img[p]
                cum = np.cumsum(hc)
                cols += ["%.6f" % hist_mean(hc, pixels),
                         "%d" % int(hist_max_value(hc, cum, pixels)),
                         "%.6f" % hist_percentile(hc, cum, pixels, 0.99)]
            cols += ["%.6f" % mean_all, "%d" % int(max_all), "%.6f" % p99_all,
                     "%.8f" % (1.0 - hc_all[0] / (3.0 * pixels))]
            csvf.write(",".join(cols) + "\n")

        n_compare_ok += 1

    wall_s = time.time() - t0
    if csvf:
        csvf.close()
        print(f"[abs_delta] 逐图明细: {args.csv}")

    # ---- 直方图 csv (0..255 全行) ----
    if args.hist:
        with open(args.hist, "w", encoding="utf-8") as hf:
            hf.write("abs_diff,count_y,count_cb,count_cr,count_all\n")
            for v in range(HIST_LEN):
                hf.write("%d,%d,%d,%d,%d\n" % (v, hist["y"][v], hist["cb"][v],
                                               hist["cr"][v], hist_all[v]))
        print(f"[abs_delta] 直方图: {args.hist}")

    # ---- 汇总 ----
    pix = {
        "y": pix_stats(hist["y"], n_pix["y"], zero["y"]),
        "cb": pix_stats(hist["cb"], n_pix["cb"], zero["cb"]),
        "cr": pix_stats(hist["cr"], n_pix["cr"], zero["cr"]),
        "all": pix_stats(hist_all, n_all, zero_all),
    }
    box_mean = box_stats(img_mean_all)
    box_max = box_stats(img_max_all)
    box_p99 = box_stats(img_p99_all)

    print(f"[abs_delta] 解压 ok {n_decode_ok} / fail {n_decode_fail}; "
          f"比较 ok {n_compare_ok} / fail {n_compare_fail}; "
          f"质量不匹配跳过 {n_q_skip}; "
          f"回退透传 (未参与统计) {n_fallback}; 总耗时 {wall_s:.1f}s")

    have_pix = pix["all"] is not None
    if have_pix:
        for p in ("y", "cb", "cr", "all"):
            s = pix[p]
            if s is None:
                continue
            print(f"[abs_delta] |Δ| ({p.upper()}): 像素={s['pixels']} "
                  f"均值={s['mean']:.4f} 最小={s['min']:.0f} Q1={s['q1']:.2f} "
                  f"中位={s['median']:.2f} Q3={s['q3']:.2f} P99={s['p99']:.2f} "
                  f"最大={s['max']:.0f} 零差占比={s['zero_ratio']:.4f}")
    else:
        print("[abs_delta] 无成功比较样本, 分布统计为空", file=sys.stderr)

    if box_mean:
        print(f"[abs_delta] 按图箱线图 (mean|Δ|_all, {box_mean['count']} 图): "
              f"均值={box_mean['mean']:.4f} 最小={box_mean['min']:.4f} "
              f"Q1={box_mean['q1']:.4f} 中位={box_mean['median']:.4f} "
              f"Q3={box_mean['q3']:.4f} 最大={box_mean['max']:.4f}")

    # ---- PSNR (口径与 iqa_psnr.c 一致: MAX=255, mse=0 按 100 dB 封顶) ----
    # RGB 样本数与 all 口径同为 3*pixels/图; Y 平面为 pixels/图 (n_all/3)
    psnr_rgb = psnr_y = None
    if n_all > 0:
        mse_rgb = sse_rgb / n_all
        mse_y = sse_y / (n_all // 3)
        psnr_rgb = 100.0 if mse_rgb == 0 else 10.0 * math.log10(255.0 * 255.0 / mse_rgb)
        psnr_y = 100.0 if mse_y == 0 else 10.0 * math.log10(255.0 * 255.0 / mse_y)
        print(f"[abs_delta] PSNR (重编码前像素): RGB={psnr_rgb:.2f} dB, "
              f"Y={psnr_y:.2f} dB")

    if args.summary:
        with open(args.summary, "w", encoding="utf-8") as f:
            f.write("# dlpr_abs_delta 恢复像素绝对差量分布统计 (YCbCr 口径)\n")
            f.write("# 口径: JPEG 重编码前内存还原 RGB 像素 (与恢复端\n")
            f.write("#       dlpr_helper.decompress_core 同源, (x_lossy + res)\n")
            f.write("#       clamp(0,255) -> uint8) 经 libjpeg 编码器的 RGB→YCbCr\n")
            f.write("#       转换 (jccolor.c 定点表, 与 mlic_abs_delta.py /\n")
            f.write("#       bench_abs_delta 同源) 转成 YCbCr, 与原图 RGB 同一\n")
            f.write("#       转换后的 YCbCr 逐平面比较, |Δ|∈[0,255]\n")
            f.write("#       y_ = 亮度平面 (主口径, 同 compass/mlic 的 y_);\n")
            f.write("#       cb_/cr_ = 色度平面; all_ = Y+Cb+Cr 合并 (等权, 均全分辨率)\n")
            f.write("#       误差界: DLPR_nll RGB 域 |err|<=tau, YCbCr 三行系数绝对\n")
            f.write("#       值和均为 1, 故三平面 |Δ| 理论上 <=tau (定点舍入可 +1);\n")
            f.write("#       q=0 (DLPR_ll) 应全零差\n")
            f.write("#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n")
            f.write("#       全部指标按所有样本计算, 不剔除离群点\n")
            f.write("method=dlpr\n")
            f.write(f"model_quality={quality}\n")
            f.write(f"variant={exp_variant}\n")
            f.write(f"tau={exp_tau}\n")
            f.write(f"dlpr_total={n_total}\n")
            f.write(f"fallback_total={n_fallback}\n")
            f.write(f"decode_ok={n_decode_ok}\n")
            f.write(f"decode_fail={n_decode_fail}\n")
            f.write(f"compare_ok={n_compare_ok}\n")
            f.write(f"compare_fail={n_compare_fail}\n")
            f.write(f"quality_skip={n_q_skip}\n")
            f.write(f"wall_s={wall_s:.2f}\n")
            if psnr_rgb is not None:
                f.write(f"psnr_rgb={psnr_rgb:.4f}\n")
                f.write(f"psnr_y={psnr_y:.4f}\n")
            for p in ("y", "cb", "cr", "all"):
                f.write(f"# [像素级 | {p.upper()} 平面]\n")
                if pix[p] is not None:
                    f.write(fmt_pix_block(f"{p}_", pix[p]))
            if box_mean:
                f.write("# [按图箱线图 | 每图 mean|Δ|_all 为样本]\n")
                f.write(fmt_img_block("img_mean_", box_mean))
                f.write("# [按图箱线图 | 每图 max|Δ|_all 为样本]\n")
                f.write(fmt_img_block("img_max_", box_max))
                f.write("# [按图箱线图 | 每图 P99|Δ|_all 为样本]\n")
                f.write(fmt_img_block("img_p99_", box_p99))
        print(f"[abs_delta] 分布统计: {args.summary}")

    # 有失败样本或无有效样本时非 0 退出 (实验脚本 set -e 感知, 与
    # bench_abs_delta / mlic_abs_delta 一致)
    return 0 if (have_pix and n_decode_fail == 0 and n_compare_fail == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
