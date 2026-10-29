"""SIFT 适配 (cv2, rootSIFT)。用于验证换提取器不改 C 侧与 worker 主循环。

SIFT 描述子按关键点主方向归一化, 对**旋转**不变 (90° 的整数倍更是无损),
因此旋转朝向只需变换关键点坐标, D4 枚举几乎零成本;
但镜像不在旋转不变性覆盖范围内 (梯度方向直方图会左右反序), 实测只做坐标
映射时镜像子集命中率从 ~93% 掉到 ~56%, 所以 flip 朝向要重算描述子
(flip_needs_reextract=True)。
"""

import cv2
import numpy as np

from .base import Extractor, orient_rgb


class SiftExtractor(Extractor):
    name = "sift"
    dim = 128
    desc_rotation_invariant = True
    flip_needs_reextract = True

    def __init__(self, device=None):
        # 检测器按 top_k 懒建: nfeatures 直接决定 SIFT 的耗时, 固定成 8192
        # 再丢掉 99% 会让基线凭空慢一个数量级。取 8x top_k 留余量,
        # 保证排序后前 top_k 个仍是全局响应最高的那批。
        self.sift = None

    def _detector(self, top_k):
        if self.sift is None:
            n = max(8 * int(top_k), 512)
            self.sift = cv2.SIFT_create(nfeatures=n, contrastThreshold=0.01,
                                        edgeThreshold=20)
        return self.sift

    def extract(self, rgb, top_k):
        gray = cv2.cvtColor(rgb, cv2.COLOR_RGB2GRAY)
        kp, desc = self._detector(top_k).detectAndCompute(gray, None)
        if not kp or desc is None or len(kp) == 0:
            return self._empty()

        xy = np.array([k.pt for k in kp], dtype=np.float32)
        score = np.array([k.response for k in kp], dtype=np.float32)
        desc = np.ascontiguousarray(desc, dtype=np.float32)

        # rootSIFT: L1 归一化 + 开方
        s = desc.sum(axis=1, keepdims=True)
        s[s == 0] = 1.0
        desc = np.sqrt(desc / s)

        order = np.argsort(-score)[:top_k]
        xy, score, desc = xy[order], score[order], desc[order]
        return xy, self._normalize(desc), score

    def extract_oriented(self, rgb, top_k, rot, flip):
        """带 flip 的朝向: 必须对镜像后的图重算描述子 (旋转可直接复用)。"""
        return self.extract(orient_rgb(rgb, rot, flip), top_k)

    def _empty(self):
        return (np.zeros((0, 2), np.float32),
                np.zeros((0, self.dim), np.float32),
                np.zeros((0,), np.float32))
