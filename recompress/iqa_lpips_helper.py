#!/usr/bin/env python3
"""
iqa_lpips_helper.py - LPIPS IQA 持久子进程 (restore+IQA 合并 bench 用)

用法 (由 bench_restore_recompress fork/exec, 不直接调用):
  python3 iqa_lpips_helper.py <alex|vgg|squeeze>

协议 (stdin/stdout 二进制, 小端, 全部精确读写):
  C -> Py : 1 字节 op
        op == 0x01 (逐图打分):
          w : uint32, h : uint32
          rgb_a : w*h*3 字节 (重建像素)
          rgb_b : w*h*3 字节 (原图像素)
        其他 op / EOF: 退出
  Py -> C : op 0x01 响应:
          status : 1 字节 (0x01 = 成功)
          score  : float32 LE (LPIPS 距离, 越小越相似, 0 = 一致)

启动时加载模型 (不进 bench 时延样本), 就绪后写 1 字节 0xFF。
图像不落盘: RGB 字节直接经管道传入, 与 bench 内存像素逐位一致。
"""
import struct
import sys

import numpy as np

OP_SCORE = 0x01
READY_BYTE = 0xFF
OK_BYTE = 0x01
FAIL_BYTE = 0x00


def read_exact(stream, n):
    buf = b""
    while len(buf) < n:
        chunk = stream.read(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("alex", "vgg", "squeeze"):
        sys.stderr.write("Usage: iqa_lpips_helper.py <alex|vgg|squeeze>\n")
        sys.exit(1)
    net = sys.argv[1]

    import torch                                    # noqa: PLC0415 (延迟导入, 错误信息可定位)
    import lpips                                    # noqa: PLC0415
    from torchvision import transforms              # noqa: PLC0415

    torch.set_num_threads(8)
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    loss_fn = lpips.LPIPS(net=net, verbose=False).to(dev)
    for p in loss_fn.parameters():
        p.requires_grad_(False)

    transform = transforms.Compose([
        transforms.ToTensor(),
        transforms.Normalize(mean=[0.5, 0.5, 0.5], std=[0.5, 0.5, 0.5]),
    ])

    stdin = sys.stdin.buffer
    stdout = sys.stdout.buffer

    stdout.write(bytes([READY_BYTE]))
    stdout.flush()

    with torch.no_grad():
        while True:
            op = read_exact(stdin, 1)
            if op is None or op[0] != OP_SCORE:
                return
            head = read_exact(stdin, 8)
            if head is None:
                return
            w, h = struct.unpack("<II", head)
            n = w * h * 3
            ra = read_exact(stdin, n)
            rb = read_exact(stdin, n)
            if ra is None or rb is None:
                return
            try:
                a = np.frombuffer(ra, dtype=np.uint8).reshape(h, w, 3)
                b = np.frombuffer(rb, dtype=np.uint8).reshape(h, w, 3)
                ta = transform(a).unsqueeze(0).to(dev)
                tb = transform(b).unsqueeze(0).to(dev)
                score = float(loss_fn(ta, tb).item())
                stdout.write(bytes([OK_BYTE]) + struct.pack("<f", score))
            except Exception:                        # noqa: BLE001 (单图失败不终止协议)
                stdout.write(bytes([FAIL_BYTE]) + struct.pack("<f", 0.0))
            stdout.flush()


if __name__ == "__main__":
    main()
