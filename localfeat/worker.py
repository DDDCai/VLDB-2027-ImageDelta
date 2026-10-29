#!/usr/bin/env python3
"""localfeat worker - 给 C 主程序做在线特征提取与相似图检索。

设计要点:
  * 特征在 feature pipe 现算 (EXTRACT), 不做离线缓存 —— 检测成本必须计入
    本次运行的账上, 否则对 compass 不公平;
  * 检索在 search pipe 现查 (QUERY), 索引里只有已 PUBLISH 的图, 与
    compass "已 settle 才可被匹配" 的可见性语义一致;
  * 换 XFeat -> SIFT 只改 --extractor, C 侧零改动 (dim 由 EXTRACT 回传);
  * 像素经 memfd 共享内存传入, 避免 1.5 MB/图 的管道拷贝记在基线账上。

协议 (小端):
  req : u8 cmd [+ 载荷]
  resp: u8 status(0=ok) [+ 载荷]
  EXTRACT   u32 path_len,path, u32 w,h,cw,ch        -> u32 n, u32 dim
  QUERY     u32 path_len,path                       -> u8 hit,f32 votes,i32 rot,
                                                       i32 flip,i32 ox,oy,
                                                       u32 path_len,base
  PUBLISH   u32 path_len,path                       -> (空)
  UNPUBLISH u32 path_len,path                       -> (空)
  STATS                                             -> f64 x3, u64 x3
  EXIT
"""

import argparse
import json
import os
import struct
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from extractors.sift import SiftExtractor          # noqa: E402
from extractors.xfeat import XFeatExtractor        # noqa: E402
from index.base import ExactIndex, HnswIndex       # noqa: E402
from verify import ratio_filter, vote_translation  # noqa: E402

CMD_EXTRACT, CMD_QUERY, CMD_PUBLISH, CMD_UNPUBLISH, CMD_STATS, CMD_EXIT = 1, 2, 3, 4, 5, 9

EXTRACTORS = {"xfeat": XFeatExtractor, "sift": SiftExtractor}
INDEXES = {"exact": ExactIndex, "hnsw": HnswIndex}

# 协议独占 stdout: 先把真 fd 复制出来, 再把 fd 1 指向 stderr。
# 否则模型加载时的 print() (XFeat 会打 "loading weights from") 会污染协议流。
OUT = None


def init_out():
    global OUT
    OUT = os.fdopen(os.dup(1), "wb", buffering=0)
    os.dup2(2, 1)
    sys.stdout = sys.stderr


# ---------------------------------------------------------------- 协议读写

def read_exact(n):
    buf = sys.stdin.buffer.read(n)
    if buf is None or len(buf) != n:
        raise EOFError
    return buf


def read_u32():
    return struct.unpack("<I", read_exact(4))[0]


def read_str():
    n = read_u32()
    return read_exact(n).decode("utf-8") if n else ""


def write(fmt, *args):
    OUT.write(struct.pack(fmt, *args))


def write_status(ok):
    write("<B", 0 if ok else 1)


# ---------------------------------------------------------------- worker

class Worker:
    def __init__(self, args):
        self.args = args
        # "auto" / 空 = 交给提取器自己判断 (有 GPU 用 GPU); cpu 强制 CPU
        dev = None if args.device in (None, "", "auto") else args.device
        self.ex = EXTRACTORS[args.extractor](device=dev)
        self.dim = self.ex.dim
        self.index = INDEXES[args.index](self.dim)

        self.paths = []                 # img_id -> path
        self.path2id = {}               # path -> img_id
        self.feats = {}                 # img_id -> (xy, desc)
        self.published = set()          # img_id

        self.shm = None
        if args.shm_fd >= 0 and args.shm_size > 0:
            import mmap
            self.shm = mmap.mmap(args.shm_fd, args.shm_size)

        self.t_extract = 0.0
        self.t_query = 0.0
        self.t0 = time.time()
        self.n_extract = 0
        self.n_query = 0

    # ---- 内部 ----

    def _img_of(self, vid):
        return int(self.index.v_img[vid])

    def _kp_of(self, vid):
        return int(self.index.v_kp[vid])

    def _alive(self, img_id):
        return img_id in self.published and self.index.is_alive(img_id)

    def _register(self, path):
        img_id = self.path2id.get(path)
        if img_id is None:
            img_id = len(self.paths)
            self.paths.append(path)
            self.path2id[path] = img_id
        return img_id

    def _planes_to_rgb(self, w, h, cw, ch):
        n_y = w * h
        buf = np.frombuffer(self.shm, dtype=np.uint8, count=n_y + 2 * cw * ch)
        y = buf[:n_y].reshape(h, w)
        if cw == 0 or ch == 0:
            return np.dstack([y, y, y])
        cb = buf[n_y:n_y + cw * ch].reshape(ch, cw)
        cr = buf[n_y + cw * ch:n_y + 2 * cw * ch].reshape(ch, cw)
        import cv2
        cb_u = cv2.resize(cb, (w, h), interpolation=cv2.INTER_LINEAR)
        cr_u = cv2.resize(cr, (w, h), interpolation=cv2.INTER_LINEAR)
        # libjpeg 平面序为 Y,Cb,Cr; OpenCV 的 YCrCb2RGB 需要 Y,Cr,Cb 交错
        return cv2.cvtColor(np.dstack([y, cr_u, cb_u]), cv2.COLOR_YCrCb2RGB)

    # ---- 命令 ----

    def extract(self, path, w, h, cw, ch):
        t = time.time()
        img_id = self._register(path)
        rgb = self._planes_to_rgb(w, h, cw, ch)
        xy, desc, _score = self.ex.extract(rgb, self.args.topk)
        self.feats[img_id] = (xy, desc)
        self.t_extract += time.time() - t
        self.n_extract += 1
        return xy.shape[0], self.dim

    def publish(self, path):
        img_id = self._register(path)
        if img_id in self.published:
            return
        xy, desc = self.feats.get(img_id, (None, None))
        if desc is not None and desc.shape[0] > 0:
            self.index.add(img_id, desc)
        self.published.add(img_id)

    def unpublish(self, path):
        img_id = self.path2id.get(path)
        if img_id is None:
            return
        self.published.discard(img_id)
        self.index.remove(img_id)

    def query(self, path):
        a = self.args
        t = time.time()
        img_id = self.path2id.get(path)
        if img_id is None or img_id not in self.feats:
            self.t_query += time.time() - t
            return False, 0.0, 0, 0, 0, 0, ""

        xy_cur, desc_cur = self.feats[img_id]
        if xy_cur.shape[0] < a.min_votes:
            self.t_query += time.time() - t
            return False, 0.0, 0, 0, 0, 0, ""

        _dbg = os.environ.get("LF_DEBUG")
        if _dbg: print(f"[dbg] query start {path} kp={xy_cur.shape[0]}", file=sys.stderr, flush=True)
        sims, vids = self.index.search(desc_cur, a.k)
        if _dbg: print(f"[dbg] search done {sims.shape}", file=sys.stderr, flush=True)
        if sims.shape[1] == 0:
            self.t_query += time.time() - t
            return False, 0.0, 0, 0, 0, 0, ""

        if _dbg: print("[dbg] ratio start", file=sys.stderr, flush=True)
        keep_i, keep_vid, _keep_sim = ratio_filter(
            sims, vids, a.ratio, self._alive, self._img_of, a.min_sim)
        if _dbg: print(f"[dbg] ratio done pairs={len(keep_vid)}", file=sys.stderr, flush=True)
        if not keep_vid:
            self.t_query += time.time() - t
            return False, 0.0, 0, 0, 0, 0, ""

        # 按图片聚合 -> 取匹配数最多的若干张做几何投票
        buckets = {}
        for i, vid in zip(keep_i, keep_vid):
            buckets.setdefault(self._img_of(vid), []).append((i, self._kp_of(vid)))
        cands = sorted(buckets.items(), key=lambda kv: len(kv[1]), reverse=True)[: a.verify_top]

        best = None
        for cand_id, pairs in cands:
            xy_base, _ = self.feats.get(cand_id, (None, None))
            if xy_base is None:
                continue
            pi = np.fromiter((p[0] for p in pairs), np.int32, len(pairs))
            pj = np.fromiter((p[1] for p in pairs), np.int32, len(pairs))
            if _dbg: print(f"[dbg] vote start img={cand_id} pairs={len(pairs)}", file=sys.stderr, flush=True)
            votes, ox, oy = vote_translation(xy_cur, xy_base, pi, pj, a.tol)
            if _dbg: print(f"[dbg] vote done votes={votes}", file=sys.stderr, flush=True)
            if best is None or votes > best[1]:
                best = (cand_id, votes, ox, oy)

        self.t_query += time.time() - t
        if best is None or best[1] < a.min_votes:
            return False, 0.0, 0, 0, 0, 0, ""
        cand_id, votes, ox, oy = best
        return True, float(votes), 0, 0, ox, oy, self.paths[cand_id]

    def stats(self):
        n_vec = len(self.index)
        rss = 0
        try:
            with open("/proc/self/status") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        rss = int(line.split()[1]) // 1024
                        break
        except OSError:
            pass
        return (self.t_extract, self.t_query, time.time() - self.t0,
                self.n_extract, n_vec, rss)


# ---------------------------------------------------------------- 主循环

def serve(w):
    while True:
        try:
            cmd = read_exact(1)[0]
        except EOFError:
            return 0

        if cmd == CMD_EXTRACT:
            path = read_str()
            wd, ht, cw, ch = (read_u32() for _ in range(4))
            try:
                n, dim = w.extract(path, wd, ht, cw, ch)
                write_status(True)
                write("<II", n, dim)
            except Exception as e:                       # noqa: BLE001
                print(f"[worker] extract 失败 {path}: {e}", file=sys.stderr)
                write_status(False)
                write("<II", 0, 0)
            sys.stdout.buffer.flush()

        elif cmd == CMD_QUERY:
            path = read_str()
            try:
                hit, votes, rot, flip, ox, oy, base = w.query(path)
                write_status(True)
                write("<Bfiiii", 1 if hit else 0, votes, rot, flip, ox, oy)
                b = base.encode() if hit else b""
                write("<I", len(b))
                if b:
                    OUT.write(b)
            except Exception as e:                       # noqa: BLE001
                print(f"[worker] query 失败 {path}: {e}", file=sys.stderr)
                write_status(False)
                write("<Bfiiii", 0, 0.0, 0, 0, 0, 0)
                write("<I", 0)
            sys.stdout.buffer.flush()

        elif cmd in (CMD_PUBLISH, CMD_UNPUBLISH):
            path = read_str()
            try:
                (w.publish if cmd == CMD_PUBLISH else w.unpublish)(path)
                write_status(True)
            except Exception as e:                       # noqa: BLE001
                print(f"[worker] publish 失败 {path}: {e}", file=sys.stderr)
                write_status(False)
            sys.stdout.buffer.flush()

        elif cmd == CMD_STATS:
            te, tq, tt, ne, nv, rss = w.stats()
            write_status(True)
            write("<dddQQQ", te, tq, tt, ne, nv, rss)
            sys.stdout.buffer.flush()

        elif cmd == CMD_EXIT:
            return 0

        else:
            print(f"[worker] 未知命令 {cmd}", file=sys.stderr)
            return 1


# ---------------------------------------------------------------- 自测

def selftest(args):
    """不依赖 C 主程序的最小闭环: 顺序流式跑一个目录, 打印耗时与命中。"""
    import cv2

    files = []
    for root, _dirs, names in os.walk(args.selftest):
        for n in names:
            if n.lower().endswith((".jpg", ".jpeg")):
                files.append(os.path.join(root, n))
    files.sort(key=lambda p: (os.stat(p).st_mtime_ns, p))

    w = Worker(argparse.Namespace(**{**vars(args), "shm_fd": -1}))
    print(f"[selftest] {len(files)} 张, extractor={args.extractor} index={args.index} topk={args.topk}",
          file=sys.stderr)

    for p in files:
        img = cv2.imread(p)
        if img is None:
            continue
        img_id = w._register(p)
        t = time.time()
        xy, desc, _ = w.ex.extract(cv2.cvtColor(img, cv2.COLOR_BGR2RGB), args.topk)
        w.t_extract += time.time() - t
        w.n_extract += 1
        w.feats[img_id] = (xy, desc)
        # 先查后发布: 与主流水线一致 (commit 才 publish), 否则会匹配到自己
        hit, votes, _r, _f, ox, oy, base = w.query(p)
        w.publish(p)
        if hit:
            print(f"  {os.path.basename(p)} -> {os.path.basename(base)} "
                  f"votes={votes:.0f} off=({ox},{oy})")

    te, tq, tt, ne, nv, rss = w.stats()
    print(f"\n[selftest] extract {te*1000/max(ne,1):.1f} ms/图, "
          f"query {tq*1000/max(ne,1):.1f} ms/图, 向量 {nv}, RSS {rss} MB")
    if args.stats_json:
        with open(args.stats_json, "w") as f:
            json.dump({"extract_ms_per_img": te * 1000 / max(ne, 1),
                       "query_ms_per_img": tq * 1000 / max(ne, 1),
                       "n_vec": nv, "rss_mb": rss, "n_img": ne}, f, indent=2)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--extractor", default="xfeat", choices=list(EXTRACTORS))
    ap.add_argument("--index", default="exact", choices=list(INDEXES))
    ap.add_argument("--topk", type=int, default=32)
    ap.add_argument("--k", type=int, default=10)
    ap.add_argument("--verify-top", type=int, default=10)
    ap.add_argument("--ratio", type=float, default=0.95)
    ap.add_argument("--min-sim", type=float, default=0.0)
    ap.add_argument("--min-votes", type=int, default=4)
    ap.add_argument("--tol", type=float, default=4.0)
    ap.add_argument("--device", default="auto")
    ap.add_argument("--shm-fd", type=int, default=-1)
    ap.add_argument("--shm-size", type=int, default=0)
    ap.add_argument("--selftest", default=None)
    ap.add_argument("--stats-json", default=None)
    args = ap.parse_args()

    if args.selftest:
        return selftest(args)
    init_out()                 # 必须先于 Worker(): 模型构造时会 print
    return serve(Worker(args))


if __name__ == "__main__":
    sys.exit(main())
