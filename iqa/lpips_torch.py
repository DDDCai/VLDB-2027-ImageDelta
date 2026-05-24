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

files = sorted(f for f in os.listdir(b_dir)
               if f.lower().endswith(('.jpg', '.jpeg')))
scores = []

for fn in files:
    ap = os.path.join(a_dir, fn)
    bp = os.path.join(b_dir, fn)
    if not os.path.exists(ap):
        print(f'  [跳过] {fn} (原图缺失)', file=sys.stderr)
        continue
    a = transform(Image.open(ap).convert('RGB')).unsqueeze(0)
    b = transform(Image.open(bp).convert('RGB')).unsqueeze(0)
    d = loss_fn(a, b).item()
    scores.append(d)
    if verbose:
        print(f'  {fn:40s}  lpips_{model} = {d:.6f}')

if scores:
    print(f'\n  均值 ({len(scores)} 文件): {sum(scores)/len(scores):.4f}')
