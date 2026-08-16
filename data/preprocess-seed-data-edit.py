#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
递归扫描目录下所有 .jpg/.jpeg 文件，校验其真实格式并修正。

规则：
  - 真实 JPEG（签名 FF D8 FF）            → 保持 .jpg/.jpeg 不变
  - 真实 PNG（签名 89 50 4E 47）          → 改后缀为 .png
  - 真实 GIF（签名 47 49 46）             → 改后缀为 .gif
  - AppleDouble 元数据（签名 00 05 16 07，
    文件名以 ._ 开头）                    → 改后缀为 .none
  - 其他格式 / 非图片                      → 删除 .jpg 后缀
    （如 readme.txt.jpg → readme.txt，只去掉末尾的 .jpg，
      保留文件原本的真实后缀）

用法：
  python fix_jpg_ext.py <输入目录> [--dry-run]

  --dry-run  只打印将要执行的操作，不实际修改文件

示例：
  python fix_jpg_ext.py /home/dc/data/seed-data-edit/multi_turn_editing/
  python fix_jpg_ext.py /home/dc/data/seed-data-edit/multi_turn_editing/ --dry-run
"""

import argparse
import os
import sys

# 文件签名魔数
JPEG_SIG = b"\xff\xd8\xff"
PNG_SIG = b"\x89\x50\x4e\x47"
GIF_SIG = b"GIF8"
APPLE_DOUBLE_SIG = b"\x00\x05\x16\x07"

JPEG_EXTS = (".jpg", ".jpeg")


def sniff_format(data: bytes, fname: str) -> str:
    """根据文件头判断真实格式: 'jpeg' / 'png' / 'gif' / 'apple_double' / 'unknown'"""
    if data.startswith(JPEG_SIG):
        return "jpeg"
    if data.startswith(PNG_SIG):
        return "png"
    if data.startswith(GIF_SIG):
        return "gif"
    if data.startswith(APPLE_DOUBLE_SIG) or fname.startswith("._"):
        return "apple_double"
    return "unknown"


def unique_target(path: str) -> str:
    """若目标路径已存在, 则在主文件名后追加 _1/_2/... 避免覆盖"""
    if not os.path.exists(path):
        return path
    base, ext = os.path.splitext(path)
    i = 1
    while os.path.exists(f"{base}_{i}{ext}"):
        i += 1
    return f"{base}_{i}{ext}"


def do_rename(src: str, dst: str, dry_run: bool, stats: dict) -> bool:
    """执行改名(或 dry-run 预览)。成功返回 True。"""
    dst = unique_target(dst)
    if not dry_run:
        try:
            os.rename(src, dst)
        except OSError as e:
            print(f"[错误] 改名失败: {src} -> {dst}: {e}", file=sys.stderr)
            stats["skip"] += 1
            return False
    print(f"[改名] {src}  ->  {dst}")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description="校验 .jpg/.jpeg 文件的真实格式并修正后缀名")
    parser.add_argument("input_dir", help="要递归扫描的输入目录")
    parser.add_argument("--dry-run", action="store_true", help="只预览, 不实际修改")
    args = parser.parse_args()

    if not os.path.isdir(args.input_dir):
        print(f"错误: 输入目录不存在: {args.input_dir}", file=sys.stderr)
        return 1

    stats = {"jpeg": 0, "png": 0, "gif": 0, "apple_double": 0, "unknown": 0, "strip": 0, "skip": 0}
    total = 0

    for root, _dirs, files in os.walk(args.input_dir):
        for fname in sorted(files):
            ext = os.path.splitext(fname)[1].lower()
            if ext not in JPEG_EXTS:
                continue

            fpath = os.path.join(root, fname)
            total += 1

            try:
                with open(fpath, "rb") as f:
                    head = f.read(8)
            except OSError as e:
                print(f"[错误] 无法读取: {fpath}: {e}", file=sys.stderr)
                stats["skip"] += 1
                continue

            fmt = sniff_format(head, fname)

            if fmt == "jpeg":
                stats["jpeg"] += 1
                continue

            if fmt == "png":
                stats["png"] += 1
                new_path = os.path.join(root, os.path.splitext(fname)[0] + ".png")
                do_rename(fpath, new_path, args.dry_run, stats)
            elif fmt == "gif":
                stats["gif"] += 1
                new_path = os.path.join(root, os.path.splitext(fname)[0] + ".gif")
                do_rename(fpath, new_path, args.dry_run, stats)
            elif fmt == "apple_double":
                stats["apple_double"] += 1
                new_path = os.path.join(root, os.path.splitext(fname)[0] + ".none")
                do_rename(fpath, new_path, args.dry_run, stats)
            else:
                # 其他格式: 去掉末尾 .jpg 后缀, 保留真实后缀 (readme.txt.jpg -> readme.txt)
                stats["unknown"] += 1
                stripped_path = os.path.join(root, os.path.splitext(fname)[0])
                do_rename(fpath, stripped_path, args.dry_run, stats)
                stats["strip"] += 1

    print("\n===== 汇总 =====")
    print(f"扫描 .jpg/.jpeg 文件总数: {total}")
    print(f"  真实 JPEG 保持:        {stats['jpeg']}")
    print(f"  改为 .png:             {stats['png']}")
    print(f"  改为 .gif:             {stats['gif']}")
    print(f"  改为 .none:            {stats['apple_double']} (AppleDouble)")
    print(f"  删除 .jpg 后缀:        {stats['strip']} ({stats['unknown']} 个其他格式)")
    print(f"  跳过(读取/操作失败):   {stats['skip']}")
    if args.dry_run:
        print("(dry-run 模式, 未实际修改任何文件)")

    return 0


if __name__ == "__main__":
    sys.exit(main())
