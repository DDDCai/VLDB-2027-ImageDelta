#!/usr/bin/env python3
"""
mlic_helper.py - MLIC++ 持久子进程

MLIC++ 模型只加载一次，后续通过 stdin/stdout 循环处理请求。
大块 RGB 数据经共享内存 (memfd, 由 C 端创建, 通过环境变量
MLIC_SHM_FD / MLIC_SHM_SIZE 告知) 零拷贝传递, 管道只传控制消息。

协议 (stdin/stdout, 二进制, LE):
  通用: 每条请求先读 1 字节操作码
    0x00 = 压缩 (RGB 走管道)
    0x01 = 解压 (RGB 走管道)
    0x02 = 压缩 (RGB 在共享内存 offset 0)
    0x03 = 解压 (结果 RGB 写共享内存 offset 0)

  ---- 压缩 0x00 ----
  C → Python:  [op:1=0x00][w:4][h:4][rgb: w*h*3]
  ---- 压缩 0x02 ----
  C → Python:  [op:1=0x02][w:4][h:4]          (rgb 在 shm)
  Python → C:  [status:1=0x01][w:2][h:2][payload_len:4][payload]
               [status:1=0x00]                                     (失败)

  payload 格式 (version 0x01, 紧凑二进制; 旧文件为 pickle, 以 0x80 开头):
    [ver:1=0x01][n_top:4]{ [n_sub:4]{ [slen:4][str] }* }*
    [ndim:4][int64 * ndim]                  (shape)

  ---- 解压 0x01 ----
  C → Python:  [op:1=0x01][payload_len:4][payload]
  ---- 解压 0x03 ----
  C → Python:  [op:1=0x03][payload_len:4][payload]
  Python → C:  [status:1=0x01][w:2][h:2][rgb_len:4][rgb: rgb_len]  (0x01)
               [status:1=0x01][w:2][h:2][rgb_len:4]                (0x03, rgb 在 shm)
               [status:1=0x00]                                     (失败)

用法: python3 mlic_helper.py <models_dir> <quality>
  models_dir: checkpoint 所在目录
  quality: 1-6, 对应 mlicpp_new_mse_q{quality}.pth.tar
"""
import sys
import os
import struct
import pickle
import mmap
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

# ---- CPU 线程数: 固定值, 严禁变更 ----
# 关键: MLIC++ 的压缩与解压必须在「完全相同」的线程数下运行。
# 不同线程数会使卷积浮点 reduce 顺序不同, 导致熵编码的 cdf 索引错位,
# 进而符号解码错误 → 级联放大 → NaN → 恢复出纯黑图。
# 因此这里【硬编码固定值】, 绝不可改成自动探测或环境变量覆盖!
torch.set_num_threads(8)

# ---- CPU 兼容: 禁用 cuda.synchronize (模型 compress/decompress 内部调用) ----
if not torch.cuda.is_available():
    torch.cuda.synchronize = lambda: None

# ---- Path ----
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(SCRIPT_DIR, 'mlic'))

from models.mlicpp import MLICPlusPlus

PAD = 64
OP_COMPRESS        = 0x00
OP_DECOMPRESS      = 0x01
OP_COMPRESS_SHM    = 0x02
OP_DECOMPRESS_SHM  = 0x03

PAYLOAD_VERSION    = 0x01

# ---- 共享内存 (由 C 端创建, init 时映射; 不可用则所有请求走管道) ----
SHM = None
SHM_SIZE = 0


def init_shm():
    global SHM, SHM_SIZE
    fd_str = os.environ.get('MLIC_SHM_FD')
    size_str = os.environ.get('MLIC_SHM_SIZE')
    if fd_str is None or size_str is None:
        return
    try:
        fd = int(fd_str)
        size = int(size_str)
        if fd < 0 or size <= 0:
            return
        SHM = mmap.mmap(fd, size)   # MAP_SHARED, 可读可写
        SHM_SIZE = size
    except Exception:
        SHM = None
        SHM_SIZE = 0


class Cfg(dict):
    __getattr__ = dict.__getitem__
    __setattr__ = dict.__setitem__


def make_model(models_dir, quality):
    path = os.path.join(models_dir, f"mlicpp_new_mse_q{quality}.pth.tar")
    if not os.path.isfile(path):
        sys.stderr.write(f"Checkpoint not found: {path}\n")
        sys.exit(1)
    config = Cfg({'N': 192, 'M': 320, 'slice_num': 10, 'context_window': 5, 'act': nn.GELU})
    model = MLICPlusPlus(config=config)
    ckpt = torch.load(path, map_location='cpu', weights_only=False)
    # 旧版 CompressAI key 命名 (_matrix/_bias/_factor) → 新版 (.matrices./.)
    sd = {}
    for k, v in ckpt['state_dict'].items():
        nk = k.replace('entropy_bottleneck._matrix', 'entropy_bottleneck.matrices.')
        nk = nk.replace('entropy_bottleneck._bias', 'entropy_bottleneck.biases.')
        nk = nk.replace('entropy_bottleneck._factor', 'entropy_bottleneck.factors.')
        sd[nk] = v
    model.load_state_dict(sd)
    # 有 GPU 则放到 GPU 上推理 (与 pants_helper.py 一致);
    # 放在 update() 之前, 与 compressai 惯例 (.to(device) -> update()) 相同
    if torch.cuda.is_available():
        model = model.cuda()
    model.update()
    model.eval()
    return model


def pad_to_multiple(x, pad):
    _, _, h, w = x.shape
    pad_h = ((h + pad - 1) // pad) * pad - h
    pad_w = ((w + pad - 1) // pad) * pad - w
    if pad_h > 0 or pad_w > 0:
        x = F.pad(x, (0, pad_w, 0, pad_h), mode='reflect')
    return x


# ---- payload 编解码 (替代 pickle; 与旧 pickle 格式双向兼容) ----

def pack_out(out):
    """序列化 model.compress() 结果: strings 为嵌套 list(bytes), shape 为 torch.Size"""
    strings = out["strings"]
    dims = list(out["shape"])
    parts = [struct.pack('<BI', PAYLOAD_VERSION, len(strings))]
    for group in strings:
        parts.append(struct.pack('<I', len(group)))
        for s in group:
            parts.append(struct.pack('<I', len(s)))
            parts.append(s)
    parts.append(struct.pack('<I', len(dims)))
    parts.append(struct.pack(f'<{len(dims)}q', *dims))
    return b''.join(parts)


def unpack_out(payload):
    """还原 model.decompress() 所需的 (strings, shape); 自动识别旧 pickle 格式"""
    if payload[0] == 0x80:      # pickle protocol 2+ 标记 → 旧格式
        return pickle.loads(payload)
    if payload[0] != PAYLOAD_VERSION:
        raise ValueError(f"unknown payload version 0x{payload[0]:02x}")
    off = 1
    (n_top,) = struct.unpack_from('<I', payload, off); off += 4
    strings = []
    for _ in range(n_top):
        (n_sub,) = struct.unpack_from('<I', payload, off); off += 4
        group = []
        for _ in range(n_sub):
            (slen,) = struct.unpack_from('<I', payload, off); off += 4
            group.append(bytes(payload[off:off + slen])); off += slen
        strings.append(group)
    (ndim,) = struct.unpack_from('<I', payload, off); off += 4
    dims = struct.unpack_from(f'<{ndim}q', payload, off)
    return {"strings": strings, "shape": torch.Size(dims)}


# ---- 压缩 ----

def compress_core(model, stdout, arr, w, h):
    """arr: [H, W, 3] uint8 → 推理 → 发送压缩结果"""
    arr = arr.transpose(2, 0, 1).astype(np.float32) / 255.0
    x = torch.from_numpy(arr).unsqueeze(0)
    x = pad_to_multiple(x, PAD)

    # 输入需与模型同设备 (有 GPU 时模型在 GPU 上)
    if torch.cuda.is_available():
        x = x.cuda()

    with torch.no_grad():
        out = model.compress(x)

    payload = pack_out(out)
    stdout.write(struct.pack('<BHH', 0x01, w, h))
    stdout.write(struct.pack('<I', len(payload)))
    stdout.write(payload)
    stdout.flush()


def read_w_h(stdin):
    header = stdin.read(8)
    if len(header) < 8:
        return None
    return struct.unpack('<II', header)


def do_compress(model, stdin, stdout):
    wh = read_w_h(stdin)
    if wh is None:
        return False
    w, h = wh
    npixels = w * h * 3
    rgb_bytes = stdin.read(npixels)
    if len(rgb_bytes) < npixels:
        return False
    arr = np.frombuffer(rgb_bytes, dtype=np.uint8).reshape(h, w, 3)
    compress_core(model, stdout, arr, w, h)
    return True


def do_compress_shm(model, stdin, stdout):
    if SHM is None:
        return False
    wh = read_w_h(stdin)
    if wh is None:
        return False
    w, h = wh
    npixels = w * h * 3
    if npixels > SHM_SIZE:
        return False
    # 零拷贝: 直接在共享内存上建视图 (transpose/astype 时才复制)
    arr = np.frombuffer(SHM, dtype=np.uint8, count=npixels, offset=0).reshape(h, w, 3)
    compress_core(model, stdout, arr, w, h)
    return True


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


def decompress_core(model, stdout, payload, allow_shm):
    out = unpack_out(payload)
    with torch.no_grad():
        result = model.decompress(out["strings"], out["shape"])

    x_hat = result["x_hat"].squeeze(0)  # [3, H, W]
    if x_hat.is_cuda:
        x_hat = x_hat.cpu()

    arr = x_hat.clamp(0, 1).mul(255).byte().numpy()  # [3, H, W]
    rgb = arr.transpose(1, 2, 0)  # [H, W, 3]
    h_full, w_full = rgb.shape[0], rgb.shape[1]
    send_rgb(stdout, rgb.tobytes(), w_full, h_full, allow_shm)


def read_payload(stdin):
    sz_bytes = stdin.read(4)
    if len(sz_bytes) < 4:
        return None
    sz, = struct.unpack('<I', sz_bytes)
    payload = stdin.read(sz)
    if len(payload) < sz:
        return None
    return payload


def do_decompress(model, stdin, stdout):
    payload = read_payload(stdin)
    if payload is None:
        return False
    decompress_core(model, stdout, payload, allow_shm=False)
    return True


def do_decompress_shm(model, stdin, stdout):
    if SHM is None:
        return False
    payload = read_payload(stdin)
    if payload is None:
        return False
    decompress_core(model, stdout, payload, allow_shm=True)
    return True


def main():
    if len(sys.argv) < 3:
        sys.stderr.write("Usage: mlic_helper.py <models_dir> <quality>\n")
        sys.exit(1)

    models_dir = sys.argv[1]
    quality    = int(sys.argv[2])
    if quality < 1 or quality > 6:
        sys.stderr.write(f"quality {quality} out of range (1-6)\n")
        sys.exit(1)

    model = make_model(models_dir, quality)
    sys.stderr.write(f"[mlic_helper] 推理设备: {next(model.parameters()).device}\n")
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
                ok = do_compress(model, stdin, stdout)
            elif op == OP_COMPRESS_SHM:
                ok = do_compress_shm(model, stdin, stdout)
            elif op == OP_DECOMPRESS:
                ok = do_decompress(model, stdin, stdout)
            elif op == OP_DECOMPRESS_SHM:
                ok = do_decompress_shm(model, stdin, stdout)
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
