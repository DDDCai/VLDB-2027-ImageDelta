#!/usr/bin/env python3
"""
LPIPS 测量脚本 (使用官方 lpips 包)

用法:
  python3 lpips_torch.py <dir_a> <dir_b> [alex|vgg|squeeze] [--verbose]

遍历 dir_b 下的 .jpg, 与 dir_a 下同名文件比较, 输出每文件和均值.
默认只输出最终均值，--verbose 输出每个文件的详情。
"""
import sys, os
import lpips
import torch
from PIL import Image
from torchvision import transforms

# 限制 CPU 线程数: LPIPS 逐张图 batch=1 前向推理, 开满线程(如32)会因调度/同步
# 开销反而变慢。与 MLIC 不同, 这里无压缩/解压对称性约束, 纯性能优化, 无正确性风险。
torch.set_num_threads(8)

transform = transforms.Compose([
    transforms.ToTensor(),
    transforms.Normalize(mean=[0.5, 0.5, 0.5], std=[0.5, 0.5, 0.5]),
])

if len(sys.argv) < 3:
    sys.exit(f'用法: {sys.argv[0]} <dir_a> <dir_b> [alex|vgg|squeeze] [--verbose]')

a_dir, b_dir = sys.argv[1], sys.argv[2]
model = 'alex'
verbose = False
for a in sys.argv[3:]:
    if a == '--verbose':
        verbose = True
    else:
        model = a

loss_fn = lpips.LPIPS(net=model)

# 递归遍历 dir_b, 参考图按相同子目录路径在 dir_a 下查找
files = []
for root, _dirs, fs in os.walk(b_dir):
    for f in fs:
        if f.lower().endswith(('.jpg', '.jpeg')):
            rel = os.path.relpath(os.path.join(root, f), b_dir)
            files.append(rel)
files.sort()

scores = []
LPIPS_BAD = 0.15   # 大于该值计为质量较差
LPIPS_MID = 0.05   # (0.05, 0.15] 计为中等; ≤0.05 达标
LPIPS_EPS = 1e-6        # 小于该值计为完全一致 (0)

for rel in files:
    ap = os.path.join(a_dir, rel)
    bp = os.path.join(b_dir, rel)
    if not os.path.exists(ap):
        print(f'  [跳过] {rel} (原图缺失)', file=sys.stderr)
        continue
    a = transform(Image.open(ap).convert('RGB')).unsqueeze(0)
    b = transform(Image.open(bp).convert('RGB')).unsqueeze(0)
    d = loss_fn(a, b).item()
    scores.append(d)
    if verbose:
        print(f'  {rel:40s}  lpips_{model} = {d:.6f}')

if scores:
    bad = sum(1 for d in scores if d > LPIPS_BAD)
    mid_cnt = sum(1 for d in scores if LPIPS_MID < d <= LPIPS_BAD)
    good = len(scores) - bad - mid_cnt
    zero = sum(1 for d in scores if d <= LPIPS_EPS)
    nonzero = [d for d in scores if d > LPIPS_EPS]
    print(f'\n  均值 ({len(scores)} 文件): {sum(scores)/len(scores):.4f}')
    if nonzero:
        print(f'  均值 (排除 {zero} 张完全一致, {len(nonzero)} 文件): {sum(nonzero)/len(nonzero):.4f}')
    else:
        print(f'  排除完全一致后无差异样本')
    print(f'  质量分段:')
    print(f'    较差 (lpips > {LPIPS_BAD:.2f})         : {bad} 张')
    print(f'    中等 ({LPIPS_MID:.2f} < lpips ≤ {LPIPS_BAD:.2f}) : {mid_cnt} 张')
    print(f'    达标 (lpips ≤ {LPIPS_MID:.2f})         : {good} 张')
    print(f'  完全一致 (等于 0): {zero} 张')
