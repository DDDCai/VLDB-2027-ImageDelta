"""XFeat 适配 (唯一依赖 torch 的提取器)。"""

import os
import sys

import numpy as np
import torch

from .base import Extractor

_XFEAT_ROOT = os.path.abspath(
    os.path.join(os.path.dirname(__file__), "..", "third_party", "accelerated_features")
)


class XFeatExtractor(Extractor):
    name = "xfeat"
    dim = 64

    def __init__(self, device=None):
        if _XFEAT_ROOT not in sys.path:
            sys.path.insert(0, _XFEAT_ROOT)
        from modules.xfeat import XFeat as _XFeat  # noqa: E402

        self.model = _XFeat(top_k=4096)
        if device:
            self.model.dev = torch.device(device)
            self.model.net.to(self.model.dev)
        print(f"[xfeat] 运行设备: {self.model.dev}", file=sys.stderr, flush=True)

    @torch.inference_mode()
    def extract(self, rgb, top_k):
        h, w = rgb.shape[:2]
        if h < 32 or w < 32:
            return self._empty()

        x = torch.from_numpy(np.ascontiguousarray(rgb)).to(self.model.dev)
        x = x.permute(2, 0, 1)[None].float().div_(255.0)

        out = self.model.detectAndCompute(x, top_k=top_k)[0]
        kp = out["keypoints"].detach().float().cpu().numpy()
        desc = out["descriptors"].detach().float().cpu().numpy()
        score = out["scores"].detach().float().cpu().numpy()

        if kp.size == 0:
            return self._empty()

        # 边界过滤: 贴着图像边缘的关键点在裁剪/叠加后会飘
        m = 8.0
        keep = (kp[:, 0] >= m) & (kp[:, 0] < w - m) & (kp[:, 1] >= m) & (kp[:, 1] < h - m)
        kp, desc, score = kp[keep], desc[keep], score[keep]
        if kp.shape[0] == 0:
            return self._empty()
        return (np.ascontiguousarray(kp, dtype=np.float32),
                self._normalize(desc),
                np.ascontiguousarray(score, dtype=np.float32))

    def _empty(self):
        return (np.zeros((0, 2), np.float32),
                np.zeros((0, self.dim), np.float32),
                np.zeros((0,), np.float32))
