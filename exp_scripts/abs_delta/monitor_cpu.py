#!/usr/bin/env python3
"""按阶段统计一条实验流水线的 CPU 占用 (只用 /proc, 不依赖 psutil)。

用法:
    monitor_cpu.py [选项] -- <命令...>

选项:
    -i <秒>        采样间隔 (默认 0.2)
    -o <csv>       逐段明细另存为 csv
    --live         每段结束时立即打印 (默认只在最后汇总)

为什么要它:
    /usr/bin/time 只给"整条命令"一个 CPU 结论, 而 xfeat.sh / compass.sh 里
    compress (image_dedup + worker) 与 bench_abs_delta 的 CPU 强度相差 5 倍以上,
    混在一起的平均值没有意义。本脚本跟踪目标命令的整个进程树, 按 image_dedup /
    bench_abs_delta 进程的生命周期切段, 逐段给出 real / CPU 秒 / 平均核数 / 峰值。

口径:
    * CPU 时间 = utime + stime (含子进程, 按 (pid, starttime) 去重, 规避 pid 复用);
    * 段内数据 = 该段主进程及其全部后代的增量之和 (worker 是 image_dedup 的
      fork+exec 子进程, 自然并入 compress 段);
    * 平均核数 = CPU 秒 / 段墙钟; 进程首次出现的那一个采样间隔不计 (最大误差
      约一个采样间隔, 段越长误差越小);
    * 采样器自身在目标命令的进程树之外, 不计入统计。
"""
import argparse
import csv
import os
import signal
import subprocess
import sys
import time

# 主进程 -> 阶段名; 其它进程并入所属主进程的段
MAIN_PROCS = {"image_dedup": "compress", "bench_abs_delta": "bench"}

HZ = os.sysconf("SC_CLK_TCK")


def read_procs():
    """{pid: (comm, ppid, cpu_jiffies, starttime)}"""
    rows = {}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % pid, "rb") as f:
                data = f.read()
            l = data.index(b"(")
            r = data.rindex(b")")
            rest = data[r + 2:].split()
            rows[int(pid)] = (data[l + 1:r].decode("utf-8", "replace"),
                              int(rest[1]), int(rest[11]) + int(rest[12]),
                              int(rest[19]))
        except (OSError, ValueError, IndexError):
            continue
    return rows


def tree_of(procs, root):
    children = {}
    for pid, (_c, ppid, _cpu, _st) in procs.items():
        children.setdefault(ppid, []).append(pid)
    out, stack, seen = set(), [root], set()
    while stack:
        p = stack.pop()
        if p in seen:
            continue
        seen.add(p)
        if p in procs:          # 根进程可能已退出, 但其子进程仍要在树里
            out.add(p)
        stack.extend(children.get(p, []))
    return out


class Segment:
    def __init__(self, name, label, t0):
        self.name = name          # compress / bench
        self.label = label        # 主进程 pid (仅用于切段, 统计范围是整棵进程树)
        self.t0 = t0
        self.cpu_s = 0.0
        self.peak = 0.0
        self.by_comm = {}         # 段内按进程名拆分的 CPU 秒

    def add(self, cpu_seconds, by_comm, interval):
        self.cpu_s += cpu_seconds
        for comm, v in by_comm.items():
            self.by_comm[comm] = self.by_comm.get(comm, 0.0) + v
        pct = cpu_seconds / interval * 100.0
        if pct > self.peak:
            self.peak = pct

    def share(self, top=3):
        """段内 CPU 主要来自谁 (worker 是 python3, 不是 image_dedup)。"""
        if self.cpu_s <= 0:
            return ""
        items = sorted(self.by_comm.items(), key=lambda kv: -kv[1])[:top]
        return "  ".join("%s %.0f%%" % (c, v / self.cpu_s * 100.0)
                         for c, v in items)

    def summary(self):
        real = max(self.t_end - self.t0, 1e-9)
        return dict(stage=self.name, real_s=round(real, 2),
                    cpu_s=round(self.cpu_s, 1),
                    avg_pct=round(self.cpu_s / real * 100.0, 0),
                    peak_pct=round(self.peak, 0),
                    share=self.share())


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("-i", "--interval", type=float, default=0.2)
    ap.add_argument("-o", "--csv", default=None)
    ap.add_argument("--live", action="store_true")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    args = ap.parse_args()

    cmd = args.cmd
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd:
        ap.error("缺少要执行的命令 (放在 -- 之后)")

    proc = subprocess.Popen(cmd)
    root = proc.pid
    t_start = time.time()

    last = {}                 # (pid, starttime) -> cpu_jiffies
    segs = []
    cur = None                # 当前段
    cur_key = None            # (主进程 pid, starttime)
    total_cpu = 0.0

    def close_seg(t):
        nonlocal cur, cur_key
        if cur is not None:
            cur.t_end = t
            segs.append(cur)
            if args.live:
                s = cur.summary()
                print("[%s] real=%ss cpu=%ss avg=%.0f%% peak=%.0f%%"
                      % (s["stage"], s["real_s"], s["cpu_s"],
                         s["avg_pct"], s["peak_pct"]), flush=True)
        cur, cur_key = None, None

    try:
        while True:
            time.sleep(args.interval)
            now = time.time()
            procs = read_procs()
            nodes = tree_of(procs, root)

            # 选主进程: 优先 image_dedup, 其次 bench_abs_delta
            main_pid, main_name = None, None
            for pid in nodes:
                comm = procs[pid][0]
                stage = MAIN_PROCS.get(comm)
                if stage is None:
                    continue
                if main_name is None or comm == "image_dedup":
                    main_pid, main_name = pid, comm
                if comm == "image_dedup":
                    break

            delta_s, delta_by_comm = 0.0, {}
            for pid in nodes:
                comm, _ppid, cpu, start = procs[pid]
                key = (pid, start)
                prev = last.get(key)
                d = (cpu - prev) if prev is not None else 0
                if d > 0:
                    delta_s += d / HZ
                    delta_by_comm[comm] = delta_by_comm.get(comm, 0.0) + d / HZ
            last = {(pid, s[3]): s[2] for pid, s in procs.items() if pid in nodes}

            # 段切换: 主进程变了 (或出现/消失)
            if main_name is not None:
                start = procs[main_pid][3]
                key = (main_pid, start)
                if cur_key != key:
                    close_seg(now)
                    cur = Segment(MAIN_PROCS[main_name], main_pid, now)
                    cur_key = key
            else:
                close_seg(now)

            if cur is not None:
                cur.add(delta_s, delta_by_comm, args.interval)
            total_cpu += delta_s

            if proc.poll() is not None:
                # 收尾: 再采一次, 把最后一段的尾巴计入
                time.sleep(args.interval)
                now = time.time()
                procs = read_procs()
                nodes = tree_of(procs, root)
                tail_s, tail_by_comm = 0.0, {}
                for pid in nodes:
                    comm, cpu, start = procs[pid][0], procs[pid][2], procs[pid][3]
                    key = (pid, start)
                    prev = last.get(key)
                    d = (cpu - prev) if prev is not None else 0
                    if d > 0:
                        tail_s += d / HZ
                        tail_by_comm[comm] = tail_by_comm.get(comm, 0.0) + d / HZ
                total_cpu += tail_s
                if cur is not None:
                    cur.add(tail_s, tail_by_comm, args.interval)
                break
    except KeyboardInterrupt:
        proc.terminate()
    finally:
        close_seg(time.time())

    rc = proc.wait()
    elapsed = time.time() - t_start

    rows = [s.summary() for s in segs]
    counts = {}
    named = []
    for s in rows:
        counts[s["stage"]] = counts.get(s["stage"], 0) + 1
        named.append(("%s#%d" % (s["stage"], counts[s["stage"]]), s))

    print("")
    print("=" * 74)
    print(" %-11s %8s %9s %8s %8s" % ("阶段", "real(s)", "CPU(s)", "平均%", "峰值%"))
    print("-" * 74)
    for name, s in named:
        print(" %-11s %8.2f %9.1f %7.0f%% %7.0f%%"
              % (name, s["real_s"], s["cpu_s"], s["avg_pct"], s["peak_pct"]))
        if s["share"]:
            print("   └ %s" % s["share"])
    print("-" * 74)
    print(" %-11s %8.2f %9.1f %7.0f%%"
          % ("总计", elapsed, total_cpu, total_cpu / max(elapsed, 1e-9) * 100.0))
    print("=" * 74)

    if args.csv:
        with open(args.csv, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["stage", "real_s", "cpu_s", "avg_pct", "peak_pct", "share"])
            for name, s in named:
                w.writerow([name, s["real_s"], s["cpu_s"], s["avg_pct"],
                            s["peak_pct"], s["share"]])
        print(" 逐段明细: %s" % args.csv)

    return rc


if __name__ == "__main__":
    sys.exit(main())
