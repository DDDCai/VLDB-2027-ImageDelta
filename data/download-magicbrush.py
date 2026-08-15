#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从国内镜像下载 HuggingFace 数据集 osunlp/MagicBrush。

原理：通过 HF_ENDPOINT 环境变量把 HuggingFace 的请求重定向到
国内镜像站 https://hf-mirror.com，无需代理即可访问。

用法示例：
    # 下载整个数据集到本脚本所在目录下的 MagicBrush/ 子目录
    python download_magicbrush.py

    # 指定输出目录
    python download_magicbrush.py --output D:/data/MagicBrush

    # 只下载数据集的某些文件（如标注 json，跳过图片）
    python download_magicbrush.py --allow "data/*.json"

    # 先列出远端有哪些文件（不下载）
    python download_magicbrush.py --list

依赖：huggingface_hub（首次运行前先安装，见脚本顶部注释）。
"""

import argparse
import os
import sys

# 优先把镜像地址写进环境变量，必须在 import huggingface_hub 之前设置。
os.environ.setdefault("HF_ENDPOINT", "https://hf-mirror.com")
# 显式声明镜像变量，供 huggingface_hub >= 0.23 版本识别。
os.environ.setdefault("HF_HUB_ENDPOINT", "https://hf-mirror.com")

DATASET_ID = "osunlp/MagicBrush"
DEFAULT_OUTPUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "MagicBrush")


def check_hf_hub():
    """检查 huggingface_hub 是否已安装，未安装则给出镜像安装命令。"""
    try:
        import huggingface_hub  # noqa: F401
    except ImportError:
        print("未检测到 huggingface_hub，请先安装：", file=sys.stderr)
        print(
            "  pip install -U huggingface_hub -i https://pypi.tuna.tsinghua.edu.cn/simple",
            file=sys.stderr,
        )
        sys.exit(1)


def list_files(repo_id):
    from huggingface_hub import list_repo_files

    print(f"正在获取数据集文件列表：{repo_id}")
    files = list_repo_files(repo_id, repo_type="dataset")
    print(f"共 {len(files)} 个文件：")
    for f in files:
        print("  ", f)
    return files


def download(repo_id, output_dir, allow_patterns=None, ignore_patterns=None, revision=None):
    from huggingface_hub import snapshot_download

    print(f"开始下载数据集：{repo_id}")
    print(f"镜像地址：{os.environ['HF_ENDPOINT']}")
    print(f"输出目录：{output_dir}")
    if allow_patterns:
        print(f"文件过滤（allow）：{allow_patterns}")

    local_dir = snapshot_download(
        repo_id=repo_id,
        repo_type="dataset",
        local_dir=output_dir,
        revision=revision,
        allow_patterns=allow_patterns,
        ignore_patterns=ignore_patterns,
        resume_download=True,
        max_workers=8,
    )
    print(f"\n下载完成：{local_dir}")
    return local_dir


def main():
    parser = argparse.ArgumentParser(
        description="从国内镜像下载 HuggingFace 数据集 osunlp/MagicBrush"
    )
    parser.add_argument(
        "--output", "-o",
        default=DEFAULT_OUTPUT,
        help=f"输出目录（默认：{DEFAULT_OUTPUT}）",
    )
    parser.add_argument(
        "--allow",
        nargs="*",
        default=None,
        help="只下载匹配这些通配符的文件，如 'data/*.json' '*.json'（默认下载全部）",
    )
    parser.add_argument(
        "--ignore",
        nargs="*",
        default=None,
        help="跳过匹配这些通配符的文件，如 'images/*'",
    )
    parser.add_argument(
        "--revision",
        default=None,
        help="指定分支/commit（默认 main）",
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="只列出远端文件列表，不下载",
    )
    args = parser.parse_args()

    check_hf_hub()

    if args.list:
        list_files(DATASET_ID)
        return

    download(
        repo_id=DATASET_ID,
        output_dir=args.output,
        allow_patterns=args.allow,
        ignore_patterns=args.ignore,
        revision=args.revision,
    )


if __name__ == "__main__":
    main()
