"""几何验证: D4 变换枚举 + 位移中位数投票。

刻意与 compass 的 transform_vote_core 保持同一口径:
  - rot  ∈ {0,1,2,3} = 顺时针 0/90/180/270 度, 作用于 base;
  - flip ∈ {0,1}     = 水平翻转, 在旋转之后 (D4 的 8 个元素用
                       "4 旋转 x {无, 水平翻转}" 表达, 与 compass 一致);
  - offset 语义: cur 坐标 + offset = base_t 坐标, 其中 base_t = T(base),
    T 是 g 的逆 (g 为检索时命中朝向)。

差别只在于配对来源:
  compass : 64-bit 哈希值相等
  本方案  : 64/128 维描述子的最近邻 + ratio test

朝向帧 (orientation frame) 𝒪_g
---------------------------------------------------------------------------
对 g = (rot, flip), 记 𝒪_g 为把 cur 施加 g 之后所在的坐标系。worker 在
𝒪_g 帧里与 base 的原生描述子比对:
  - XFeat 描述子不旋转不变 → 每个朝向都要重跑一次提取;
  - SIFT 描述子旋转不变   → 配对与朝向无关, 只需重投票。
配对拿到后在 𝒪_g 帧做位移中位数投票 (容差各向同性, 帧选择不影响内点判定)。

注意: 关键点坐标要回到"cur 原生帧 / base_t 帧"再相减才能得到 C 侧要的
offset —— cur 与 base 尺寸常常不同 (裁剪), g 作用在两幅不同尺寸的图上
平移项不同, 直接用线性部分旋转位移会在裁剪图上引入数倍于容差的偏差。
d4_point_inverse() 就是按各自尺寸做的精确逆变换, 与 diff 端的
compass_transform_point 严格互逆。
"""

import numpy as np

# D4 枚举顺序: 恒等优先 —— 未发生几何变换的图 (约占一半) 首个朝向即命中,
# 不做多余检索; 其后 3 个纯旋转, 最后 4 个带水平翻转。
D4_ORIENTS = ((0, 0), (1, 0), (2, 0), (3, 0), (0, 1), (1, 1), (2, 1), (3, 1))


def d4_point(xy, w, h, rot, flip):
    """把 (w,h) 图像上的点按 g=(rot,flip) 正向变换 (顺时针 rot*90 后水平翻转)。

    与 src/diff/diff_compass.c 的 compass_transform_point 逐条一致。
    用途: 把 base 的关键点变到 base_t 帧 (base_t = T(base), T = g⁻¹),
    此时传入的是 C 侧参数 (rot_c, flip_c) = d4_c_transform(rot, flip)。
    """
    xy = np.asarray(xy, dtype=np.float32)
    x = xy[:, 0]
    y = xy[:, 1]
    if rot == 1:      # 顺时针 90°: (x,y) -> (h-1-y, x), 尺寸 h×w
        nx = (h - 1) - y
        ny = x
        nw = h
    elif rot == 2:    # 180°: (x,y) -> (w-1-x, h-1-y)
        nx = (w - 1) - x
        ny = (h - 1) - y
        nw = w
    elif rot == 3:    # 270°: (x,y) -> (y, w-1-x), 尺寸 h×w
        nx = y
        ny = (w - 1) - x
        nw = h
    else:
        nx = x
        ny = y
        nw = w
    if flip:
        nx = (nw - 1) - nx
    return np.stack([nx, ny], axis=1).astype(np.float32)


def d4_point_inverse(xy, w, h, rot, flip):
    """把 𝒪_g 帧里的点变回 g 作用前的原生帧 (尺寸 w×h)。

    与 src/diff/diff_compass.c 的 compass_transform_point 严格互逆:
    顺时针 rot*90 后水平翻转的逆 = 先撤销水平翻转, 再逆旋转。
    """
    xy = np.asarray(xy, dtype=np.float32)
    x = xy[:, 0]
    y = xy[:, 1]
    nw = h if rot in (1, 3) else w          # 旋转后宽度
    if flip:
        x = (nw - 1) - x
    if rot == 1:      # 正向 (x,y)->(h-1-y, x)
        rx = y
        ry = (h - 1) - x
    elif rot == 2:    # 正向 (x,y)->(w-1-x, h-1-y)
        rx = (w - 1) - x
        ry = (h - 1) - y
    elif rot == 3:    # 正向 (x,y)->(y, w-1-x)
        rx = (w - 1) - y
        ry = x
    else:
        rx = x
        ry = y
    return np.stack([rx, ry], axis=1).astype(np.float32)


def d4_c_transform(rot, flip):
    """朝向帧 g=(rot,flip) 对应的 C 侧变换 (作用于 base), 即 g 的逆。

    g = F^flip ∘ R^rot  ⇒  g⁻¹ = R^(-rot) ∘ F^flip
      - flip=0: R^(-rot)               → (4-rot)%4, 0
      - flip=1: R^(-rot)∘F = F∘R^rot   → rot, 1   (反射自逆)
    返回值直接写进 lf_match_t.rot/flip, diff 端按 compass 语义消费。
    """
    if flip:
        return rot, 1
    return (4 - rot) % 4, 0


def vote_translation(xy_cur, xy_base, pi, pj, tol=1.0):
    """给定配对 (pi, pj), 用位移中位数做一致性投票。

    两套坐标必须已落在同一坐标系 (cur 帧 与 base_t 帧)。
    返回 (votes, ox, oy); ox/oy 为整数像素, 语义:
    cur 坐标 + offset = base_t 坐标。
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
