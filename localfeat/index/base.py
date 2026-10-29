"""检索后端抽象。

两种实现共用接口, worker 只依赖接口, 因此 exact / hnsw 可运行时切换:
  add(img_id, vecs)  -> None   (vecs 已 L2 归一化, 内积 = 余弦)
  search(q, k)       -> (sims (n,k) f32, vids (n,k) i64)
  remove(img_id)     -> None   (逻辑删除, 状态图被 LRU 逐出/角色交换时调用)
向量 id 由 add 顺序单调分配, worker 侧维护 vid -> (img_id, kp_idx) 映射。
"""

import numpy as np


class BaseIndex:
    name = "base"

    def add(self, img_id, vecs):
        raise NotImplementedError

    def search(self, q, k):
        raise NotImplementedError

    def remove(self, img_id):
        raise NotImplementedError

    def __len__(self):
        raise NotImplementedError


class ExactIndex(BaseIndex):
    """精确最近邻: 增量 float32 矩阵 + 分块内积。

    小数据集 (<= 数十万向量) 下它就是"没有近似损失"的参照, 用来把检索损失
    和描述子本身的判别力分开。删除用存活位图, 检索后过滤。
    """

    name = "exact"
    BLOCK = 65536

    def __init__(self, dim, grow=1 << 16):
        self.dim = dim
        self.cap = grow
        self.M = np.zeros((self.cap, dim), dtype=np.float32)
        self.n = 0
        self.v_img = np.zeros(self.cap, dtype=np.int64)
        self.v_kp = np.zeros(self.cap, dtype=np.int32)
        self.alive = {}

    def _grow(self, need):
        if need <= self.cap:
            return
        cap = self.cap
        while cap < need:
            cap *= 2
        M = np.zeros((cap, self.dim), np.float32)
        M[: self.n] = self.M[: self.n]
        vi = np.zeros(cap, np.int64)
        vk = np.zeros(cap, np.int32)
        vi[: self.n] = self.v_img[: self.n]
        vk[: self.n] = self.v_kp[: self.n]
        self.M, self.v_img, self.v_kp, self.cap = M, vi, vk, cap

    def add(self, img_id, vecs):
        n = vecs.shape[0]
        if n == 0:
            return
        self._grow(self.n + n)
        vids = np.arange(self.n, self.n + n, dtype=np.int64)
        self.M[self.n : self.n + n] = vecs
        self.v_img[self.n : self.n + n] = img_id
        self.v_kp[self.n : self.n + n] = np.arange(n, dtype=np.int32)
        self.n += n
        self.alive[img_id] = True
        return vids

    def search(self, q, k):
        if self.n == 0:
            return np.zeros((q.shape[0], 0), np.float32), np.zeros((q.shape[0], 0), np.int64)
        M = self.M[: self.n]
        sims = q @ M.T
        kk = min(k, self.n)
        idx = np.argpartition(-sims, kk - 1, axis=1)[:, :kk]
        val = np.take_along_axis(sims, idx, axis=1)
        order = np.argsort(-val, axis=1)
        return (np.take_along_axis(val, order, axis=1).astype(np.float32),
                np.take_along_axis(idx, order, axis=1).astype(np.int64))

    def remove(self, img_id):
        self.alive[img_id] = False

    def is_alive(self, img_id):
        return self.alive.get(img_id, True)

    def __len__(self):
        return self.n


class HnswIndex(BaseIndex):
    """faiss HNSW, 增量插入 (无需 k-means 训练), 适合流式建索引。

    删除: HNSW 不支持真删除, 用存活位图 + 检索后过滤 (over-fetch)。
    """

    name = "hnsw"

    def __init__(self, dim, M=32, ef_construction=200, ef_search=64, grow=1 << 16):
        import faiss

        self.faiss = faiss
        self.dim = dim
        self.index = faiss.IndexHNSWFlat(dim, M, faiss.METRIC_INNER_PRODUCT)
        self.index.hnsw.efConstruction = ef_construction
        self.index.hnsw.efSearch = ef_search
        self.n = 0
        self.v_img = np.zeros(grow, dtype=np.int64)
        self.v_kp = np.zeros(grow, dtype=np.int32)
        self.alive = {}

    def _grow(self, need):
        if need <= self.v_img.shape[0]:
            return
        cap = self.v_img.shape[0]
        while cap < need:
            cap *= 2
        vi = np.zeros(cap, np.int64)
        vk = np.zeros(cap, np.int32)
        vi[: self.n] = self.v_img[: self.n]
        vk[: self.n] = self.v_kp[: self.n]
        self.v_img, self.v_kp = vi, vk

    def add(self, img_id, vecs):
        n = vecs.shape[0]
        if n == 0:
            return
        self._grow(self.n + n)
        self.index.add(np.ascontiguousarray(vecs, dtype=np.float32))
        self.v_img[self.n : self.n + n] = img_id
        self.v_kp[self.n : self.n + n] = np.arange(n, dtype=np.int32)
        self.n += n
        self.alive[img_id] = True

    def search(self, q, k):
        if self.n == 0:
            return np.zeros((q.shape[0], 0), np.float32), np.zeros((q.shape[0], 0), np.int64)
        kk = min(k, self.n)
        sims, ids = self.index.search(np.ascontiguousarray(q, np.float32), kk)
        return sims.astype(np.float32), ids.astype(np.int64)

    def remove(self, img_id):
        self.alive[img_id] = False

    def is_alive(self, img_id):
        return self.alive.get(img_id, True)

    def __len__(self):
        return self.n
