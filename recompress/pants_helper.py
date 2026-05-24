#!/usr/bin/env python3
"""
pants_helper.py - CompressAI Cheng2020Attention 持久子进程

支持压缩/解压双模式。
模型只加载一次，后续通过 stdin/stdout 循环处理请求。

协议 (stdin/stdout, 二进制, LE):
  通用: 每条请求先读 1 字节操作码
    0x00 = 压缩
    0x01 = 解压

  ---- 压缩 ----
  C → Python:  [op:1=0x00][w:4][h:4][rgb: w*h*3]
  Python → C:  [status:1=0x01][w:2][h:2][pickle_len:4][pickled_out_dict]
               [status:1=0x00]                                     (失败)

  ---- 解压 ----
  C → Python:  [op:1=0x01][pickle_len:4][pickled_out_dict]
  Python → C:  [status:1=0x01][w:2][h:2][rgb_len:4][rgb: rgb_len]
               [status:1=0x00]                                     (失败)

用法: python3 pants_helper.py <quality>
  quality ∈ [1,6], 对应 cheng2020_attn-mse-{quality}.pth.tar
"""
import sys
import struct
import pickle
import numpy as np
import torch
import torch.nn.functional as F
from compressai.zoo import cheng2020_attn

PAD = 64
OP_COMPRESS   = 0x00
OP_DECOMPRESS = 0x01


def pad_to_multiple(x, pad):
    """Reflection-pad HW 到 pad 的倍数."""
    _, _, h, w = x.shape
    pad_h = ((h + pad - 1) // pad) * pad - h
    pad_w = ((w + pad - 1) // pad) * pad - w
    if pad_h > 0 or pad_w > 0:
        x = F.pad(x, (0, pad_w, 0, pad_h), mode='reflect')
    return x


def serialize_out(out):
    """pickle 完整 compress 输出 (strings + shape)."""
    return pickle.dumps(out, protocol=pickle.HIGHEST_PROTOCOL)


def deserialize_out(data):
    """unpickle 完整 compress 输出."""
    return pickle.loads(data)


def do_compress(model, stdin, stdout):
    """读取 w,h,rgb → 压缩 → 返回 pickled out dict."""
    # 读取 w(4) + h(4)
    header = stdin.read(8)
    if len(header) < 8:
        return False

    w, h = struct.unpack('<II', header)
    npixels = w * h * 3
    rgb_bytes = stdin.read(npixels)
    if len(rgb_bytes) < npixels:
        return False

    arr = np.frombuffer(rgb_bytes, dtype=np.uint8).reshape(h, w, 3)
    arr = arr.transpose(2, 0, 1).astype(np.float32) / 255.0
    x = torch.from_numpy(arr).unsqueeze(0)
    x = pad_to_multiple(x, PAD)

    if torch.cuda.is_available():
        x = x.cuda()

    with torch.no_grad():
        out = model.compress(x)

    # 返回 pickled dict (含 strings + shape)
    payload = serialize_out(out)
    stdout.write(struct.pack('<BHH', 0x01, w, h))
    stdout.write(struct.pack('<I', len(payload)))
    stdout.write(payload)
    stdout.flush()
    return True


def do_decompress(model, stdin, stdout):
    """读取 pickled out dict → 解压 → 返回 RGB 像素."""
    # 读取 pickle_len(4)
    sz_bytes = stdin.read(4)
    if len(sz_bytes) < 4:
        return False

    sz, = struct.unpack('<I', sz_bytes)
    payload = stdin.read(sz)
    if len(payload) < sz:
        return False

    out = deserialize_out(payload)

    with torch.no_grad():
        result = model.decompress(out["strings"], out["shape"])

    # result 是 dict: {"x_hat": tensor [1, 3, H, W]}
    x_hat = result["x_hat"].squeeze(0)  # [3, H, W]
    if x_hat.is_cuda:
        x_hat = x_hat.cpu()

    # 裁剪到原始尺寸 (w,h 由调用方传入, 这里返回完整 pad 后的像素)
    # 实际: C 端负责 crop, 因为 Python 不知道原始尺寸
    # 我们返回完整 HxW, C 端有 orig_w/orig_h 可以从 header 知道
    # 但 better: 从 out["shape"] 恢复原始尺寸
    # 简单方案: 返回完整像素, C 端用 orig 尺寸 crop

    arr = x_hat.clamp(0, 1).mul(255).byte().numpy()  # [3, H, W]
    rgb = arr.transpose(1, 2, 0)  # [H, W, 3]
    h_full, w_full = rgb.shape[0], rgb.shape[1]
    rgb_bytes = rgb.tobytes()  # H*W*3

    stdout.write(struct.pack('<BHH', 0x01, w_full, h_full))
    stdout.write(struct.pack('<I', len(rgb_bytes)))
    stdout.write(rgb_bytes)
    stdout.flush()
    return True


def main():
    if len(sys.argv) < 2:
        sys.exit(1)
    quality = int(sys.argv[1])
    if quality < 1 or quality > 6:
        sys.exit(1)

    model = cheng2020_attn(quality=quality, metric='mse', pretrained=True)
    model.eval()
    if torch.cuda.is_available():
        model = model.cuda()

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
                if not ok:
                    break
            elif op == OP_DECOMPRESS:
                ok = do_decompress(model, stdin, stdout)
                if not ok:
                    break
            else:
                stdout.write(b'\x00')
                stdout.flush()
        except Exception:
            import traceback
            traceback.print_exc(file=sys.stderr)
            sys.stderr.flush()
            stdout.write(b'\x00')
            stdout.flush()


if __name__ == '__main__':
    main()
