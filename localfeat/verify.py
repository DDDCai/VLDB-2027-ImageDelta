"""几何验证: 位移中位数投票。

刻意与 compass 的 best_vote 保持同一口径 —— 输入都是"匹配上的局部特征对",
输出都是"票数 + 一个整数平移量"。差别只在于配对来源:
  compass : 64-bit 哈希值相等
  本方案  : 64 维描述子的最近邻 + ratio test

不做 D4 枚举: rot/flip 恒为 0, 旋转集失败是实验结论而不是实现缺陷。
"""

import numpy as np


def vote_translation(xy_cur, xy_base, pi, pj, tol=1.0):
    """给定配对 (pi, pj), 用位移中位数做一致性投票。

    返回 (votes, ox, oy); ox/oy 为整数像素, 语义与 compass 一致:
    cur 坐标 + offset = base 坐标。
    """
    if len(pi) == 0:
        return 0, 0, 0
    d = xy_base[pj] - xy_cur[pi]
    med = np.median(d, axis=0)
    err = np.abs(d - med).max(axis=1)
    inl = err <= tol
    votes = int(inl.sum())
    if votes > 0:
        med = np.median(d[inl], axis=0)
    return votes, int(round(float(med[0]))), int(round(float(med[1])))


def ratio_filter(sims, vids, ratio, alive, img_of, min_sim=0.0):
    """对每个 query 描述子做 ratio test。

    返回 (query_kp_idx, vector_id, sim) 三个等长列表。

    "次优必须来自不同图片": 同一张图里的相邻关键点描述子天然相似,
    取本图次优会把自己的正确匹配误杀掉。
    """
    keep_i, keep_vid, keep_sim = [], [], []
    n, k = sims.shape
    for i in range(n):
        if k == 0:
            break
        best, best_v, second = -1.0, -1, -1.0
        for r in range(k):
            vid = int(vids[i, r])
            if vid < 0 or not alive(img_of(vid)):
                continue
            if best_v < 0:
                best, best_v = float(sims[i, r]), vid
                continue
            if img_of(vid) != img_of(best_v):
                second = float(sims[i, r])
                break
        if best_v < 0 or best < min_sim:
            continue
        if second > -1.0 and best < ratio * second:
            continue
        keep_i.append(i)
        keep_vid.append(best_v)
        keep_sim.append(best)
    return keep_i, keep_vid, keep_sim
