"""提取器抽象: 所有提取器只依赖这一层, 换 XFeat/SIFT 不改 worker。

约定:
  extract(rgb) -> (xy, desc, score)
    rgb   : np.ndarray (H, W, 3) uint8, RGB 顺序
    xy    : np.ndarray (N, 2) float32, 像素坐标 (x, y)
    desc  : np.ndarray (N, D) float32, 已 L2 归一化
    score : np.ndarray (N,)  float32, 越大越可靠
"""

import numpy as np


class Extractor:
    name = "base"
    dim = 0

    def extract(self, rgb, top_k):
        raise NotImplementedError

    @staticmethod
    def _normalize(desc):
        desc = np.ascontiguousarray(desc, dtype=np.float32)
        norm = np.linalg.norm(desc, axis=1, keepdims=True)
        norm[norm == 0] = 1.0
        return desc / norm
