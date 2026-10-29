"""提取器抽象: 所有提取器只依赖这一层, 换 XFeat/SIFT 不改 worker。

约定:
  extract(rgb) -> (xy, desc, score)
    rgb   : np.ndarray (H, W, 3) uint8, RGB 顺序
    xy    : np.ndarray (N, 2) float32, 像素坐标 (x, y)
    desc  : np.ndarray (N, D) float32, 已 L2 归一化
    score : np.ndarray (N,)  float32, 越大越可靠

  extract_oriented(rgb, top_k, rot, flip) -> (xy, desc, score)
    在朝向帧 𝒪_g (把 cur 按 g 旋转/翻转后的坐标系) 里取特征, 语义见
    verify.py。只有 desc_rotation_invariant=False 的提取器需要实现
    —— 描述子旋转不变的提取器由 worker 直接变换关键点坐标, 不必重算。

  desc_rotation_invariant
    True  = 描述子本身旋转不变 (SIFT 由关键点主方向归一化实现): 旋转方向
            只需变换关键点坐标, 枚举成本可忽略;
    False = 需要把图真的转过去重新提特征 (XFeat 等 CNN 描述子 —— 普通
            卷积只有平移等变, 旋转特征图与重跑前向不等价), 成本按 8 倍
            检测计。

  flip_needs_reextract
    True  = 镜像会改变描述子 (SIFT 的旋转不变性不覆盖镜像): 带 flip 的
            朝向要重算描述子, 否则只能靠坐标映射, 镜像子集会掉一半命中。
"""

import numpy as np


def orient_rgb(rgb, rot, flip):
    """按 compass 语义变换图像: 顺时针 rot*90 度, 再水平翻转。"""
    if rot:
        rgb = np.rot90(rgb, k=-rot, axes=(0, 1))   # k<0 = 顺时针
    if flip:
        rgb = rgb[:, ::-1]
    return np.ascontiguousarray(rgb)


class Extractor:
    name = "base"
    dim = 0
    desc_rotation_invariant = False
    flip_needs_reextract = False

    def extract(self, rgb, top_k):
        raise NotImplementedError

    def extract_oriented(self, rgb, top_k, rot, flip):
        raise NotImplementedError(
            f"{self.name}: 需要按朝向重算描述子, 必须实现 extract_oriented()")

    @staticmethod
    def _normalize(desc):
        desc = np.ascontiguousarray(desc, dtype=np.float32)
        norm = np.linalg.norm(desc, axis=1, keepdims=True)
        norm[norm == 0] = 1.0
        return desc / norm
