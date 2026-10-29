"""SIFT 适配 (cv2, rootSIFT)。用于验证换提取器不改 C 侧与 worker 主循环。"""

import cv2
import numpy as np

from .base import Extractor


class SiftExtractor(Extractor):
    name = "sift"
    dim = 128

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

    def _empty(self):
        return (np.zeros((0, 2), np.float32),
                np.zeros((0, self.dim), np.float32),
                np.zeros((0,), np.float32))
