#!/usr/bin/env python3
"""
dlpr_helper.py - DLPR (Deep Lossy Plus Residual Coding) 持久子进程

参考: https://github.com/BYchao100/Deep-Lossy-Plus-Residual-Coding (TPAMI'24)
模型源码 vendor 于 dlpr/ 目录 (ll_model_eval.py / nll_model_eval.py 等)。

DLPR = 有损压缩器 (lossy_compressor, CompressAI hyperprior) + 残差压缩器
(masked-conv 上下文 + logistic 混合模型 + torchac 算术编码):
  - variant 1 = DLPR_ll  (ckp_ll/ckp.tar):  纯无损, 仅 tau=0
  - variant 2 = DLPR_nll (ckp_nll/ckp.tar): 可伸缩近无损, tau = 0..5
    (tau>0 走 fusion_cond / residual_compressor_cond 条件分支, tau-1 为条件索引)
tau 为近无损误差界: 重建误差 |x - x_rec| <= tau; tau=0 时逐像素无损。

图像按 64x64 patch 切分 (img2patch, 左/上补零), 每个 patch 独立编码
(patch 间无信息交互), 因此按 patch 分批 (chunk) 推理与逐 patch 全量推理
比特级等价, 仅用于限制峰值显存/内存 (默认 128 patch/批, DLPR_CHUNK 可覆盖)。

与 C 端 (method_dlpr.c / method_dlpr_restore.c) 的协议 (stdin/stdout, 二进制, LE):
  通用: 每条请求先读 1 字节操作码
    0x00 = 压缩 (RGB 走管道)
    0x01 = 解压 (RGB 走管道)
    0x02 = 压缩 (RGB 在共享内存 offset 0)
    0x03 = 解压 (结果 RGB 写共享内存 offset 0)

  ---- 压缩 0x00 ----
  C → Python:  [op:1=0x00][w:4][h:4][tau:1][rgb: w*h*3]
  ---- 压缩 0x02 ----
  C → Python:  [op:1=0x02][w:4][h:4][tau:1]      (rgb 在 shm)
  Python → C:  [status:1=0x01][w:2][h:2][payload_len:4][payload]
               [status:1=0x00]                                     (失败)

  payload (自描述紧凑二进制, C 端不透明):
    [ver:1=0x01][tau:1][img_h:4][img_w:4][hz:4][wz:4][n_chunks:4]
    每 chunk:
      [n_y:4]{ [len:4][bytes] }        lossy y 码流 (1 条)
      [n_z:4]{ [len:4][bytes] }        lossy z 码流 (每 batch 元素 1 条)
      [res_min:2][res_max:2]           残差量化值范围 (int16)
      [n_res:4]{ [len:4][bytes] }      残差码流, 顺序 = COT 步 x 通道

  ---- 解压 0x01 ----
  C → Python:  [op:1=0x01][payload_len:4][payload]      (tau 在 payload 内)
  ---- 解压 0x03 ----
  C → Python:  [op:1=0x03][payload_len:4][payload]
  Python → C:  [status:1=0x01][w:2][h:2][rgb_len:4][rgb: rgb_len]  (0x01)
               [status:1=0x01][w:2][h:2][rgb_len:4]                (0x03, rgb 在 shm)
               [status:1=0x00]                                     (失败)

用法: python3 dlpr_helper.py <models_dir> <variant>
  models_dir: 含 ckp_ll/ 与 ckp_nll/ 的目录
  variant:    1 = DLPR_ll (无损) | 2 = DLPR_nll (近无损)
"""
import sys
import os
import struct
import importlib.util

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

# ---- CPU 线程数: 固定值, 严禁变更 ----
# 关键: 与 mlic_helper.py 相同的原因 —— 压缩与解压必须在「完全相同」的
# 线程数/设备下运行。浮点 reduce 顺序不同会使残差上下文网络输出漂移,
# torchac 的 cdf 索引错位 → 符号解码错误 → 级联放大 → 重建失败。
# 因此这里【硬编码固定值】, 绝不可改成自动探测或环境变量覆盖!
torch.set_num_threads(8)
torch.backends.cudnn.deterministic = True
torch.backends.cudnn.benchmark = False

# ---- CPU 兼容: 禁用 cuda.synchronize (compressai 内部调用) ----
if not torch.cuda.is_available():
    torch.cuda.synchronize = lambda: None

# ---- Path ----
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(SCRIPT_DIR, 'dlpr'))

# ---- torchac 预编译后端直载 ----
# torchac 0.9.x 在 import 时经 torch.utils.cpp_extension JIT 编译后端;
# build.ninja 记录了编译器绝对路径, 一旦构建机器的 CXX 变化就会触发重编
# (系统 gcc < 9 会失败)。因此先尝试直接加载已编译好的缓存 .so, 失败再
# 回退 JIT。压缩/解压两侧加载的是同一 .so, 不影响编解码一致性。
def _patch_torchac_loader():
    import torch.utils.cpp_extension as _cppext
    _orig_load = _cppext.load

    def _load_prebuilt(name, *args, **kwargs):
        try:
            build_dir = _cppext._get_build_directory(name, verbose=False)
            so_path = os.path.join(build_dir, f'{name}.so')
            if os.path.isfile(so_path):
                spec = importlib.util.spec_from_file_location(name, so_path)
                mod = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(mod)
                sys.stderr.write(f"[dlpr_helper] torchac 后端直载: {so_path}\n")
                sys.stderr.flush()
                return mod
        except Exception as e:
            sys.stderr.write(f"[dlpr_helper] torchac 预编译后端加载失败, 回退 JIT: {e}\n")
            sys.stderr.flush()
        return _orig_load(name, *args, **kwargs)

    _cppext.load = _load_prebuilt


_patch_torchac_loader()
import torchac  # noqa: E402

from ll_model_eval import LosslessCompressor          # noqa: E402
from nll_model_eval import NearLosslessCompressor     # noqa: E402
from compressai.models.utils import update_registered_buffers  # noqa: E402

PAD = 64              # patch 尺寸 (与 C 端 DLPR_PAD 一致)
MIX_NUM = 5           # logistic 混合分量数 (残差压缩器 10*MIX_NUM 输出通道)
SPLIT_CH = 15         # mu / log_sigma / coeffs 各 15 通道, weights 5 通道
MAX_TAU = 5           # nll 条件分支数 (cond_num=5, tau>5 时按原实现截断)

OP_COMPRESS        = 0x00
OP_DECOMPRESS      = 0x01
OP_COMPRESS_SHM    = 0x02
OP_DECOMPRESS_SHM  = 0x03

PAYLOAD_VERSION    = 0x01

VARIANT_LL  = 1
VARIANT_NLL = 2

# ---- 共享内存 (由 C 端创建, init 时映射; 不可用则所有请求走管道) ----
SHM = None
SHM_SIZE = 0


def init_shm():
    global SHM, SHM_SIZE
    fd_str = os.environ.get('DLPR_SHM_FD')
    size_str = os.environ.get('DLPR_SHM_SIZE')
    if fd_str is None or size_str is None:
        return
    try:
        fd = int(fd_str)
        size = int(size_str)
        if fd < 0 or size <= 0:
            return
        SHM = __import__('mmap').mmap(fd, size)   # MAP_SHARED, 可读可写
        SHM_SIZE = size
    except Exception:
        SHM = None
        SHM_SIZE = 0


def chunk_size():
    s = os.environ.get('DLPR_CHUNK')
    if s:
        try:
            v = int(s)
            if v > 0:
                return v
        except ValueError:
            pass
    return 128


# ---- 模型加载 ----

def load_model(models_dir, variant):
    """加载指定变体的 DLPR 模型并完成熵编码器 update。"""
    if variant == VARIANT_LL:
        sub, cls = 'ckp_ll', LosslessCompressor
    elif variant == VARIANT_NLL:
        sub, cls = 'ckp_nll', NearLosslessCompressor
    else:
        raise ValueError(f'unknown variant {variant}')

    path = os.path.join(models_dir, sub, 'ckp.tar')
    if not os.path.isfile(path):
        sys.stderr.write(f'Checkpoint not found: {path}\n')
        sys.stderr.flush()
        sys.exit(1)

    model = cls(192, MIX_NUM).eval() if variant == VARIANT_NLL else cls(192).eval()
    ckpt = torch.load(path, map_location='cpu', weights_only=False)
    sd = ckpt['model_state_dict']

    # 注意: 与 mlic_helper.py 不同, 这里【不做】entropy_bottleneck 键名改名 ——
    # vendored 的 dlpr/compression_model.py 自带旧版命名 (_matrix{i}) 的
    # EntropyBottleneck, 与 checkpoint 完全一致, 直接加载即可。

    # checkpoint 的熵模型缓冲 (_quantized_cdf/_offset/_cdf_length) 形状可能
    # 与新版 compressai 不一致, 走官方 update_registered_buffers 对齐
    # (checkpoint 中为训练完的值, update(force=True) 随后会重算覆盖)
    update_registered_buffers(
        model.lossy_compressor.entropy_bottleneck,
        'lossy_compressor.entropy_bottleneck',
        ['_quantized_cdf', '_offset', '_cdf_length'],
        sd,
    )
    update_registered_buffers(
        model.lossy_compressor.gaussian_conditional,
        'lossy_compressor.gaussian_conditional',
        ['_quantized_cdf', '_offset', '_cdf_length', 'scale_table'],
        sd,
    )
    model.load_state_dict(sd)

    # 有 GPU 则放到 GPU 上推理 (与 mlic_helper.py / 官方 encode.py 一致);
    # 放在 update() 之前, 与 compressai 惯例 (.to(device) -> update()) 相同
    if torch.cuda.is_available():
        model = model.cuda()
    model.lossy_compressor.update(force=True)
    return model


# ---- patch 编排 (与官方 encode.py/decode.py 逐行一致) ----

def coding_order_table7x7(patch_sz=64, mask_type='3P'):
    """3P 掩码的编码顺序表: 位置 (i, j) 的编码步 = 2*i + j + 1。"""
    COT = torch.zeros(patch_sz, patch_sz, dtype=torch.int64)
    for i in range(patch_sz):
        start = 2 * i + 1
        COT[i, :] = torch.arange(start, start + patch_sz)
    return COT


def img2patch(img, patch_sz):
    """[H, W, C] → [h_num*w_num, C, patch_sz, patch_sz]; 左/上补零。"""
    h, w, _ = img.shape
    h_num = h // patch_sz - (patch_sz - (h % patch_sz)) // patch_sz + 1
    w_num = w // patch_sz - (patch_sz - (w % patch_sz)) // patch_sz + 1
    img_pad = F.pad(img, (0, 0, (patch_sz - w % patch_sz) % patch_sz, 0,
                          (patch_sz - h % patch_sz) % patch_sz, 0))
    patch_h = torch.chunk(img_pad, h_num, dim=0)
    patch_h = torch.stack(patch_h, dim=0)
    patch_w = torch.chunk(patch_h, w_num, dim=2)
    patch = torch.cat(patch_w, dim=0)
    patch = patch.permute(0, 3, 1, 2)
    return patch


def patch2img(patch, img_sz):
    """img2patch 的逆变换; 裁掉左/上补零, 还原 [H, W, C]。"""
    h, w = img_sz
    patch_sz = patch.shape[2]
    h_num = h // patch_sz - (patch_sz - (h % patch_sz)) // patch_sz + 1
    w_num = w // patch_sz - (patch_sz - (w % patch_sz)) // patch_sz + 1
    patch = patch.permute(0, 2, 3, 1)
    patch_w = torch.chunk(patch, w_num, dim=0)
    patch_h = torch.cat(patch_w, dim=2)
    patch_h = torch.chunk(patch_h, h_num, dim=0)
    img = torch.cat(patch_h, dim=1).squeeze(0)
    return img[-h:, -w:, :]


# ---- 残差编码核心 (官方 encode.py/decode.py 的 COT 循环) ----

def res_quantize(res, tau):
    """残差量化: bin_sz = 2*tau+1, 量化值落在以 tau 为中心的格点上。"""
    bin_sz = 2 * tau + 1
    return torch.where(res >= 0,
                       bin_sz * torch.floor((res + tau) / bin_sz),
                       bin_sz * torch.ceil((res - tau) / bin_sz))


def build_lmm_params(model, variant, tau, rp, ctx):
    """每个 COT 步计算一次 LMM 参数 (mu/log_sigma/coeffs/weights)。
    与官方 encode.py 一致: 这些参数不依赖通道自回归值, 每步只需算一次。"""
    if variant == VARIANT_NLL and tau > 0:
        rp_ctx = model.fusion_cond.run(torch.cat((rp, ctx), 1), tau - 1)
        lmm_params = model.residual_compressor_cond.run(rp_ctx, tau - 1)
    else:
        rp_ctx = model.fusion(torch.cat((rp, ctx), 1))
        lmm_params = model.residual_compressor(rp_ctx)
    mu, log_sigma, coeffs, weights = torch.split(lmm_params, SPLIT_CH, dim=1)
    coeffs = torch.tanh(coeffs)
    return mu, log_sigma, coeffs, weights


def build_channel_cdf(mu, log_sigma, coeffs, weights, c, res_ref, samples,
                      tau, norm_scale, res_q_min, res_q_max):
    """构建通道 c 的 cdf [B, n, S+1] (float32, 已 pad 首列 0)。
    关键: res_ref 必须是【当前】已编码残差 (含本步 c-1 通道刚写入的值) ——
    通道间自回归, 与官方 encode.py/decode.py 的循环顺序严格一致。"""
    mix_num, mix_num2 = MIX_NUM, 2 * MIX_NUM
    half = (0.5 + tau) * norm_scale

    if c == 0:
        mu_c = mu[:, :mix_num, :, :].permute(0, 2, 1, 3)
    elif c == 1:
        mu_c = mu[:, mix_num:mix_num2, :, :] + (res_ref[:, 0:1, :, :] * norm_scale) * coeffs[:, :mix_num, :, :]
        mu_c = mu_c.permute(0, 2, 1, 3)
    else:
        mu_c = mu[:, mix_num2:, :, :] + (res_ref[:, 0:1, :, :] * norm_scale) * coeffs[:, mix_num:mix_num2, :, :] + \
               (res_ref[:, 1:2, :, :] * norm_scale) * coeffs[:, mix_num2:, :, :]
        mu_c = mu_c.permute(0, 2, 1, 3)

    samples_centered = samples - mu_c
    inv_sigma = torch.exp(-log_sigma[:, c * mix_num:(c + 1) * mix_num, :, :].permute(0, 2, 1, 3))
    plus_in = inv_sigma * (samples_centered + half)
    cdf_plus = torch.sigmoid(plus_in)
    min_in = inv_sigma * (samples_centered - half)
    cdf_min = torch.sigmoid(min_in)
    cdf_delta = cdf_plus - cdf_min
    one_minus_cdf_min = torch.exp(-F.softplus(min_in))
    # res_q_max 端
    cdf_plus = torch.exp(plus_in - F.softplus(plus_in))
    # res_q_min / res_q_max 边界处理
    samples2 = samples - torch.zeros_like(mu_c)
    cdf_delta = torch.where(samples2 - half < res_q_min * norm_scale, cdf_plus,
                            torch.where(samples2 + half > res_q_max * norm_scale,
                                        one_minus_cdf_min, cdf_delta))
    weights_c = weights.permute(0, 2, 1, 3)
    m = torch.amax(weights_c, 2, keepdim=True)
    weights_c = torch.exp(weights_c - m - torch.log(torch.sum(torch.exp(weights_c - m), 2, keepdim=True)))
    pmf = torch.sum(cdf_delta * weights_c, dim=2)
    pmf = pmf.clamp_(1. / 64800, 1.)
    pmf = pmf / torch.sum(pmf, dim=2, keepdim=True)
    cdf = torch.cumsum(pmf, dim=2).clamp_(0., 1.)
    cdf = F.pad(cdf, (1, 0))
    return cdf


def compress_chunk(model, variant, tau, x_chunk, COT, max_step):
    """单 chunk (若干 patch) 的完整编码。
    返回 (y_strings, z_strings, hz, wz, res_min, res_max, streams)。"""
    norm_scale = 1 / 255. * 2
    dev = x_chunk.device

    code_lossy = model.lossy_compressor.compress(x_chunk)
    rec_lossy = model.lossy_compressor.decompress(code_lossy['img_strings'], code_lossy['shape'])
    x_hat = rec_lossy['x_hat']
    res_prior = rec_lossy['res_prior']
    _, _, hz, wz = code_lossy['shape']

    res = x_chunk - x_hat
    res_q = res_quantize(res, tau)
    res_q_max = int(torch.max(res_q).item())
    res_q_min = int(torch.min(res_q).item())

    samples = torch.arange(res_q_min, res_q_max + 1, step=2 * tau + 1,
                           dtype=torch.float32, device=dev) * norm_scale

    res_tmp = torch.zeros_like(x_hat)
    ctx_total = model.mask_conv(res_q * norm_scale)

    streams = []
    for i in range(max_step):
        h_idx, w_idx = torch.nonzero(COT == i + 1, as_tuple=True)
        ctx = ctx_total[:, :, h_idx, w_idx].unsqueeze(3)
        rp = res_prior[:, :, h_idx, w_idx].unsqueeze(3)
        res_crop = res_q[:, :, h_idx, w_idx]                       # [B, 3, n]
        res_tmp_crop = res_tmp[:, :, h_idx, w_idx].unsqueeze(3)    # [B, 3, n, 1]

        lmm = build_lmm_params(model, variant, tau, rp, ctx)
        for c in range(3):
            # 通道自回归: 通道 c 的 cdf 必须用「已写入 c-1 编码值」的上下文构建
            cdf = build_channel_cdf(*lmm, c, res_tmp_crop, samples, tau,
                                    norm_scale, res_q_min, res_q_max)
            symbol = torch.div(res_crop[:, c, :].short() - res_q_min, 2 * tau + 1,
                               rounding_mode='floor')
            stream = torchac.encode_float_cdf(cdf.cpu(), symbol.cpu(),
                                              needs_normalization=False,
                                              check_input_bounds=False)
            streams.append(stream)
            res_tmp_crop[:, c, :, 0] = symbol.float() * (2 * tau + 1) + res_q_min
        res_tmp[:, :, h_idx, w_idx] = res_tmp_crop.squeeze(3)

    y_strings, z_strings = code_lossy['img_strings']
    return y_strings, z_strings, hz, wz, res_q_min, res_q_max, streams


def decompress_chunk(model, variant, tau, n_patches, y_strings, z_strings,
                     hz, wz, res_min, res_max, streams, COT, max_step):
    """单 chunk 解码, 返回 (x_hat, res_tmp), 均为 [B, 3, 64, 64]。"""
    norm_scale = 1 / 255. * 2
    dev = next(model.parameters()).device

    channels = model.lossy_compressor.entropy_bottleneck.channels
    rec = model.lossy_compressor.decompress(
        [y_strings, z_strings], (n_patches, channels, hz, wz))
    x_hat = rec['x_hat']
    res_prior = rec['res_prior']

    samples = torch.arange(res_min, res_max + 1, step=2 * tau + 1,
                           dtype=torch.float32, device=dev) * norm_scale

    res_tmp = torch.zeros_like(x_hat)
    j = 0
    for i in range(max_step):
        h_idx, w_idx = torch.nonzero(COT == i + 1, as_tuple=True)
        ctx = model.mask_conv(res_tmp * norm_scale)[:, :, h_idx, w_idx].unsqueeze(3)
        rp = res_prior[:, :, h_idx, w_idx].unsqueeze(3)
        res_crop = res_tmp[:, :, h_idx, w_idx].unsqueeze(3)        # [B, 3, n, 1]

        lmm = build_lmm_params(model, variant, tau, rp, ctx)
        for c in range(3):
            # 通道自回归: 通道 c 的 cdf 必须用「已写入 c-1 解码值」的上下文构建
            cdf = build_channel_cdf(*lmm, c, res_crop, samples, tau,
                                    norm_scale, res_min, res_max)
            symbol_out = torchac.decode_float_cdf(cdf.cpu(), streams[j],
                                                  needs_normalization=False)
            res_crop[:, c, :, 0] = (symbol_out.to(res_crop.device).float()
                                    * (2 * tau + 1) + res_min)
            j += 1
        res_tmp[:, :, h_idx, w_idx] = res_crop.squeeze(3)

    return x_hat, res_tmp


# ---- payload 编解码 ----

def pack_payload(chunks, tau, img_h, img_w, hz, wz):
    """chunks: (n_patches, y_strings, z_strings, res_min, res_max, streams)"""
    parts = [struct.pack('<BBIIIII', PAYLOAD_VERSION, tau, img_h, img_w, hz, wz,
                         len(chunks))]
    for n_patches, y_strings, z_strings, rmin, rmax, streams in chunks:
        parts.append(struct.pack('<I', n_patches))
        parts.append(struct.pack('<I', len(y_strings)))
        for s in y_strings:
            parts.append(struct.pack('<I', len(s)))
            parts.append(s)
        parts.append(struct.pack('<I', len(z_strings)))
        for s in z_strings:
            parts.append(struct.pack('<I', len(s)))
            parts.append(s)
        parts.append(struct.pack('<hh', rmin, rmax))
        parts.append(struct.pack('<I', len(streams)))
        for s in streams:
            parts.append(struct.pack('<I', len(s)))
            parts.append(s)
    return b''.join(parts)


def unpack_payload(payload):
    if payload[0] != PAYLOAD_VERSION:
        raise ValueError(f'unknown payload version 0x{payload[0]:02x}')
    off = 1
    (tau,) = struct.unpack_from('<B', payload, off); off += 1
    img_h, img_w, hz, wz, n_chunks = struct.unpack_from('<IIIII', payload, off); off += 20
    chunks = []
    for _ in range(n_chunks):
        (n_patches,) = struct.unpack_from('<I', payload, off); off += 4
        (n_y,) = struct.unpack_from('<I', payload, off); off += 4
        y_strings = []
        for _ in range(n_y):
            (ln,) = struct.unpack_from('<I', payload, off); off += 4
            y_strings.append(bytes(payload[off:off + ln])); off += ln
        (n_z,) = struct.unpack_from('<I', payload, off); off += 4
        z_strings = []
        for _ in range(n_z):
            (ln,) = struct.unpack_from('<I', payload, off); off += 4
            z_strings.append(bytes(payload[off:off + ln])); off += ln
        rmin, rmax = struct.unpack_from('<hh', payload, off); off += 4
        (n_res,) = struct.unpack_from('<I', payload, off); off += 4
        streams = []
        for _ in range(n_res):
            (ln,) = struct.unpack_from('<I', payload, off); off += 4
            streams.append(bytes(payload[off:off + ln])); off += ln
        chunks.append((n_patches, y_strings, z_strings, rmin, rmax, streams))
    return tau, img_h, img_w, hz, wz, chunks


# ---- 压缩 ----

def compress_core(model, variant, stdout, arr, w, h, tau):
    """arr: [H, W, 3] uint8 → 推理 → 发送压缩结果。"""
    if variant == VARIANT_LL:
        tau = 0
    tau = max(0, min(tau, MAX_TAU))

    patch_sz = PAD
    h_num = h // patch_sz - (patch_sz - (h % patch_sz)) // patch_sz + 1
    w_num = w // patch_sz - (patch_sz - (w % patch_sz)) // patch_sz + 1
    dev = next(model.parameters()).device

    x = img2patch(torch.as_tensor(arr.astype(np.float32)), patch_sz=patch_sz).to(dev)
    COT = coding_order_table7x7().to(dev)
    max_step = int(torch.max(COT).item())

    ck = chunk_size()
    chunks = []
    hz = wz = 1
    with torch.no_grad():
        for beg in range(0, x.shape[0], ck):
            y_strings, z_strings, hz, wz, rmin, rmax, streams = \
                compress_chunk(model, variant, tau, x[beg:beg + ck], COT, max_step)
            chunks.append((x[beg:beg + ck].shape[0], y_strings, z_strings,
                           rmin, rmax, streams))

    payload = pack_payload(chunks, tau, h, w, hz, wz)
    stdout.write(struct.pack('<BHH', 0x01, w, h))
    stdout.write(struct.pack('<I', len(payload)))
    stdout.write(payload)
    stdout.flush()


# ---- 解压 ----

def send_rgb(stdout, rgb_bytes, w_full, h_full, allow_shm):
    """发送 RGB 结果: 优先写共享内存, 否则走管道"""
    if allow_shm and SHM is not None and len(rgb_bytes) <= SHM_SIZE:
        SHM[0:len(rgb_bytes)] = rgb_bytes
        stdout.write(struct.pack('<BHHI', 0x01, w_full, h_full, len(rgb_bytes)))
    else:
        stdout.write(struct.pack('<BHHI', 0x01, w_full, h_full, len(rgb_bytes)))
        stdout.write(rgb_bytes)
    stdout.flush()


def decompress_core(model, variant, stdout, payload, allow_shm):
    tau, img_h, img_w, hz, wz, chunks = unpack_payload(payload)
    if variant == VARIANT_LL:
        tau = 0
    tau = max(0, min(tau, MAX_TAU))

    dev = next(model.parameters()).device
    COT = coding_order_table7x7().to(dev)
    max_step = int(torch.max(COT).item())
    patch_sz = PAD

    h_num = img_h // patch_sz - (patch_sz - (img_h % patch_sz)) // patch_sz + 1
    w_num = img_w // patch_sz - (patch_sz - (img_w % patch_sz)) // patch_sz + 1

    x_hats, res_tmps = [], []
    with torch.no_grad():
        for (n_patches, y_strings, z_strings, rmin, rmax, streams) in chunks:
            x_hat, res_tmp = decompress_chunk(model, variant, tau, n_patches,
                                              y_strings, z_strings, hz, wz,
                                              rmin, rmax, streams, COT, max_step)
            x_hats.append(x_hat)
            res_tmps.append(res_tmp)
        patch = torch.cat(x_hats, dim=0)
        res_patch = torch.cat(res_tmps, dim=0)

    x_lossy = patch2img(patch, (img_h, img_w))
    res = patch2img(res_patch, (img_h, img_w))
    x_rec = (x_lossy + res).clamp_(min=0, max=255)

    rgb = x_rec.cpu().numpy().astype(np.uint8)          # [H, W, 3]
    rgb = np.ascontiguousarray(rgb)
    send_rgb(stdout, rgb.tobytes(), img_w, img_h, allow_shm)


def read_w_h_tau(stdin):
    header = stdin.read(9)
    if len(header) < 9:
        return None
    w, h, tau = struct.unpack('<IIB', header)
    return w, h, tau


def do_compress(model, variant, stdin, stdout):
    wht = read_w_h_tau(stdin)
    if wht is None:
        return False
    w, h, tau = wht
    npixels = w * h * 3
    rgb_bytes = stdin.read(npixels)
    if len(rgb_bytes) < npixels:
        return False
    arr = np.frombuffer(rgb_bytes, dtype=np.uint8).reshape(h, w, 3)
    compress_core(model, variant, stdout, arr, w, h, tau)
    return True


def do_compress_shm(model, variant, stdin, stdout):
    if SHM is None:
        return False
    wht = read_w_h_tau(stdin)
    if wht is None:
        return False
    w, h, tau = wht
    npixels = w * h * 3
    if npixels > SHM_SIZE:
        return False
    # 零拷贝: 直接在共享内存上建视图 (astype 时才复制)
    arr = np.frombuffer(SHM, dtype=np.uint8, count=npixels, offset=0).reshape(h, w, 3)
    compress_core(model, variant, stdout, arr, w, h, tau)
    return True


def read_payload(stdin):
    sz_bytes = stdin.read(4)
    if len(sz_bytes) < 4:
        return None
    sz, = struct.unpack('<I', sz_bytes)
    payload = stdin.read(sz)
    if len(payload) < sz:
        return None
    return payload


def do_decompress(model, variant, stdin, stdout):
    payload = read_payload(stdin)
    if payload is None:
        return False
    decompress_core(model, variant, stdout, payload, allow_shm=False)
    return True


def do_decompress_shm(model, variant, stdin, stdout):
    if SHM is None:
        return False
    payload = read_payload(stdin)
    if payload is None:
        return False
    decompress_core(model, variant, stdout, payload, allow_shm=True)
    return True


def main():
    if len(sys.argv) < 3:
        sys.stderr.write('Usage: dlpr_helper.py <models_dir> <variant>\n')
        sys.exit(1)

    models_dir = sys.argv[1]
    variant = int(sys.argv[2])
    if variant not in (VARIANT_LL, VARIANT_NLL):
        sys.stderr.write(f'variant {variant} invalid (1=ll, 2=nll)\n')
        sys.exit(1)

    model = load_model(models_dir, variant)
    sys.stderr.write(f'[dlpr_helper] 推理设备: {next(model.parameters()).device}\n')
    sys.stderr.flush()
    init_shm()

    # 就绪信号
    sys.stdout.buffer.write(b'\xff')
    sys.stdout.buffer.flush()

    stdin = sys.stdin.buffer
    stdout = sys.stdout.buffer

    while True:
        op_byte = stdin.read(1)
        if len(op_byte) < 1:
            break

        op = op_byte[0]

        try:
            if op == OP_COMPRESS:
                ok = do_compress(model, variant, stdin, stdout)
            elif op == OP_COMPRESS_SHM:
                ok = do_compress_shm(model, variant, stdin, stdout)
            elif op == OP_DECOMPRESS:
                ok = do_decompress(model, variant, stdin, stdout)
            elif op == OP_DECOMPRESS_SHM:
                ok = do_decompress_shm(model, variant, stdin, stdout)
            else:
                stdout.write(b'\x00')
                stdout.flush()
                ok = None

            if ok is False:
                break
        except Exception:
            import traceback
            traceback.print_exc(file=sys.stderr)
            sys.stderr.flush()
            stdout.write(b'\x00')
            stdout.flush()


if __name__ == '__main__':
    main()
