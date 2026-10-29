/**
 * localfeat_client.c - 局部特征 worker 的进程内客户端
 *
 * 协议见 localfeat/worker.py 头部注释。像素经 memfd 共享内存传递
 * (与 recompress/method_mlic.c 同款), 避免 1.5 MB/图 的管道拷贝
 * 被算进基线的耗时里。
 *
 * 线程模型: feature pipe (提特征) 与 search pipe (检索) 都会调用,
 * 用一把互斥锁串行化对 worker 的请求; 两条 pipe 的调用顺序由流水线
 * 阶段顺序保证 (同一 item 先 extract 后 query), 不同 item 之间 worker
 * 内部按请求到达顺序处理, 索引可见性由 PUBLISH 时机决定。
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <signal.h>

#include <glib.h>

#include "image_dedup.h"
#include "localfeat.h"

#define LF_SHM_SIZE   (64u * 1024 * 1024)
#define LF_STDERR_LOG "/tmp/localfeat_worker.log"

localfeat_cfg_t g_localfeat_cfg = {
    .extractor = "xfeat",
    .index     = "exact",
    .topk      = 32,
    .k         = 10,
    .verify_top = 10,
    .ratio     = 0.95f,
    .min_votes = 4,
    .tol       = 4.0f,
    .d4        = 1,
    .python    = NULL,
    .device    = "auto",
};

static GMutex   g_lf_mutex;
static FILE    *g_lf_wr = NULL;
static FILE    *g_lf_rd = NULL;
static pid_t    g_lf_pid = -1;
static uint8_t *g_lf_shm = NULL;
static int      g_lf_shm_fd = -1;
static int      g_lf_on = 0;

int localfeat_enabled(void)
{
    return g_lf_on;
}

/* ---------------- 协议基本读写 ---------------- */

static int lf_write(const void *buf, size_t n)
{
    return fwrite(buf, 1, n, g_lf_wr) == n ? 0 : -1;
}

static int lf_read(void *buf, size_t n)
{
    return fread(buf, 1, n, g_lf_rd) == n ? 0 : -1;
}

static int lf_put_u32(uint32_t v) { return lf_write(&v, 4); }
static int lf_put_u8(uint8_t v)   { return lf_write(&v, 1); }

static int lf_get_u32(uint32_t *v) { return lf_read(v, 4); }
static int lf_get_u8(uint8_t *v)   { return lf_read(v, 1); }

static int lf_put_str(const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    if (lf_put_u32(n) != 0) return -1;
    return n ? lf_write(s, n) : 0;
}

/* 发送 cmd + path, 读状态字节 */
static int lf_call_path(uint8_t cmd, const char *path)
{
    uint8_t status = 1;
    if (lf_put_u8(cmd) != 0 || lf_put_str(path) != 0) return -1;
    fflush(g_lf_wr);
    if (lf_get_u8(&status) != 0) return -1;
    return status == 0 ? 0 : -1;
}

/* ---------------- 生命周期 ---------------- */

static const char *lf_python_path(void)
{
    if (g_localfeat_cfg.python && g_localfeat_cfg.python[0])
        return g_localfeat_cfg.python;
    const char *env = getenv("LF_PYTHON");
    if (env && env[0]) return env;
    return PROJECT_ROOT_DIR "/localfeat/.venv/bin/python";
}

int localfeat_init(void)
{
    if (g_lf_on) return 0;

    /* 共享内存: fork 前创建, fd 不带 CLOEXEC, 子进程继承同一 fd 号 */
    g_lf_shm_fd = (int)syscall(SYS_memfd_create, "localfeat_shm", 0);
    if (g_lf_shm_fd < 0 || ftruncate(g_lf_shm_fd, LF_SHM_SIZE) != 0) {
        fprintf(stderr, "[localfeat] memfd 创建失败: %s\n", strerror(errno));
        if (g_lf_shm_fd >= 0) { close(g_lf_shm_fd); g_lf_shm_fd = -1; }
        return -1;
    }
    g_lf_shm = mmap(NULL, LF_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                    g_lf_shm_fd, 0);
    if (g_lf_shm == MAP_FAILED) {
        fprintf(stderr, "[localfeat] mmap 失败: %s\n", strerror(errno));
        g_lf_shm = NULL;
        close(g_lf_shm_fd);
        g_lf_shm_fd = -1;
        return -1;
    }

    int to_child[2], from_child[2];
    if (pipe(to_child) != 0 || pipe(from_child) != 0) {
        fprintf(stderr, "[localfeat] pipe 创建失败\n");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[localfeat] fork 失败\n");
        return -1;
    }
    if (pid == 0) {
        /* 父进程消失时 worker 必须一起退出, 否则中断的实验会留下孤儿进程
         * 持着显存和 shm (调试期间已踩过)。 */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        dup2(to_child[0], STDIN_FILENO);
        close(to_child[0]); close(to_child[1]);
        dup2(from_child[1], STDOUT_FILENO);
        close(from_child[0]); close(from_child[1]);
        if (!freopen(LF_STDERR_LOG, "w", stderr)) {
            /* 打不开日志也不致命: 继续保持继承的 stderr */
        }

        char shm_fd_s[16], shm_sz_s[16], topk_s[16], k_s[16], vt_s[16];
        char ratio_s[32], mv_s[16], tol_s[32], d4_s[8];
        snprintf(shm_fd_s, sizeof shm_fd_s, "%d", g_lf_shm_fd);
        snprintf(shm_sz_s, sizeof shm_sz_s, "%u", LF_SHM_SIZE);
        snprintf(topk_s, sizeof topk_s, "%d", g_localfeat_cfg.topk);
        snprintf(k_s, sizeof k_s, "%d", g_localfeat_cfg.k);
        snprintf(vt_s, sizeof vt_s, "%d", g_localfeat_cfg.verify_top);
        snprintf(ratio_s, sizeof ratio_s, "%.6g", (double)g_localfeat_cfg.ratio);
        snprintf(mv_s, sizeof mv_s, "%d", g_localfeat_cfg.min_votes);
        snprintf(tol_s, sizeof tol_s, "%.6g", (double)g_localfeat_cfg.tol);
        snprintf(d4_s, sizeof d4_s, "%d", g_localfeat_cfg.d4 ? 1 : 0);

        execl(lf_python_path(), lf_python_path(),
              PROJECT_ROOT_DIR "/localfeat/worker.py",
              "--extractor", g_localfeat_cfg.extractor,
              "--index",     g_localfeat_cfg.index,
              "--topk",      topk_s,
              "--k",         k_s,
              "--verify-top", vt_s,
              "--ratio",     ratio_s,
              "--min-votes", mv_s,
              "--tol",       tol_s,
              "--d4",        d4_s,
              "--device",    (g_localfeat_cfg.device && g_localfeat_cfg.device[0])
                             ? g_localfeat_cfg.device : "auto",
              "--shm-fd",    shm_fd_s,
              "--shm-size",  shm_sz_s,
              (char *)NULL);
        _exit(127);
    }

    close(to_child[0]);
    close(from_child[1]);
    g_lf_pid = pid;
    g_lf_wr = fdopen(to_child[1], "w");
    g_lf_rd = fdopen(from_child[0], "r");

    /* 握手: 用一个 STATS 往返确认 worker 已加载模型并就绪 */
    uint8_t status = 1;
    double s[3] = {0, 0, 0};
    uint64_t u[3] = {0, 0, 0};
    if (lf_put_u8(5) != 0 || fflush(g_lf_wr) != 0 ||
        lf_get_u8(&status) != 0 || status != 0 ||
        lf_read(s, sizeof s) != 0 || lf_read(u, sizeof u) != 0) {
        fprintf(stderr, "[localfeat] worker 就绪握手失败 (详见 %s)\n", LF_STDERR_LOG);
        return -1;
    }

    g_mutex_init(&g_lf_mutex);
    g_lf_on = 1;
    printf("[localfeat] worker 就绪: extractor=%s index=%s device=%s topk=%d "
           "min_votes=%d tol=%.4g d4=%d\n",
           g_localfeat_cfg.extractor, g_localfeat_cfg.index,
           (g_localfeat_cfg.device && g_localfeat_cfg.device[0])
               ? g_localfeat_cfg.device : "auto",
           g_localfeat_cfg.topk, g_localfeat_cfg.min_votes,
           (double)g_localfeat_cfg.tol, g_localfeat_cfg.d4 ? 1 : 0);
    return 0;
}

void localfeat_cleanup(void)
{
    if (!g_lf_on) return;

    g_mutex_lock(&g_lf_mutex);
    lf_put_u8(9);
    fflush(g_lf_wr);
    g_mutex_unlock(&g_lf_mutex);

    if (g_lf_rd) { fclose(g_lf_rd); g_lf_rd = NULL; }
    if (g_lf_wr) { fclose(g_lf_wr); g_lf_wr = NULL; }
    if (g_lf_pid > 0) { waitpid(g_lf_pid, NULL, 0); g_lf_pid = -1; }
    if (g_lf_shm) { munmap(g_lf_shm, LF_SHM_SIZE); g_lf_shm = NULL; }
    if (g_lf_shm_fd >= 0) { close(g_lf_shm_fd); g_lf_shm_fd = -1; }
    g_lf_on = 0;
}

/* ---------------- 三个原语 ---------------- */

int localfeat_extract(const char *path, const image_t *img)
{
    if (!g_lf_on || !img || !img->data) return -1;

    size_t n_y  = (size_t)img->width * img->height;
    size_t n_c  = (size_t)img->chroma_width * img->chroma_height;
    size_t need = n_y + 2 * n_c;
    if (need > LF_SHM_SIZE) {
        fprintf(stderr, "[localfeat] 图像过大, 跳过: %s (%zu B)\n", path, need);
        return -1;
    }

    memcpy(g_lf_shm, img->data, n_y);
    if (n_c > 0 && !img->y_only) {
        memcpy(g_lf_shm + n_y, img->data + n_y, n_c);
        memcpy(g_lf_shm + n_y + n_c, img->data + n_y + n_c, n_c);
    }

    int ret = -1;
    uint8_t status = 1;
    uint32_t n = 0, dim = 0;

    g_mutex_lock(&g_lf_mutex);
    if (lf_put_u8(1) == 0 && lf_put_str(path) == 0 &&
        lf_put_u32((uint32_t)img->width) == 0 &&
        lf_put_u32((uint32_t)img->height) == 0 &&
        lf_put_u32((uint32_t)img->chroma_width) == 0 &&
        lf_put_u32((uint32_t)img->chroma_height) == 0 &&
        fflush(g_lf_wr) == 0 &&
        lf_get_u8(&status) == 0 && status == 0 &&
        lf_get_u32(&n) == 0 && lf_get_u32(&dim) == 0) {
        ret = (int)n;
    }
    g_mutex_unlock(&g_lf_mutex);

    if (ret < 0)
        fprintf(stderr, "[localfeat] 提特征失败: %s\n", path);
    return ret;
}

void localfeat_publish(const char *path)
{
    if (!g_lf_on || !path) return;
    g_mutex_lock(&g_lf_mutex);
    lf_call_path(3, path);
    g_mutex_unlock(&g_lf_mutex);
}

void localfeat_unpublish(const char *path)
{
    if (!g_lf_on || !path) return;
    g_mutex_lock(&g_lf_mutex);
    lf_call_path(4, path);
    g_mutex_unlock(&g_lf_mutex);
}

int localfeat_query(const char *path, char *base_out, size_t base_size,
                    lf_match_t *out)
{
    if (!g_lf_on || !path || !out) return 0;

    memset(out, 0, sizeof *out);
    if (base_out && base_size) base_out[0] = '\0';

    uint8_t status = 1, hit = 0;
    float votes = 0.0f;
    int32_t rot = 0, flip = 0, ox = 0, oy = 0;
    uint32_t plen = 0;

    g_mutex_lock(&g_lf_mutex);
    int ok = (lf_put_u8(2) == 0 && lf_put_str(path) == 0 &&
              fflush(g_lf_wr) == 0 &&
              lf_get_u8(&status) == 0 && status == 0 &&
              lf_get_u8(&hit) == 0 &&
              lf_read(&votes, 4) == 0 &&
              lf_read(&rot, 4) == 0 && lf_read(&flip, 4) == 0 &&
              lf_read(&ox, 4) == 0 && lf_read(&oy, 4) == 0 &&
              lf_get_u32(&plen) == 0);
    if (ok && hit && plen > 0 && plen < base_size) {
        ok = (lf_read(base_out, plen) == 0);
        if (ok) base_out[plen] = '\0';
    } else if (ok && plen > 0) {
        /* 路径超长: 只读丢弃, 视为未命中 */
        char sink[512];
        for (uint32_t off = 0; ok && off < plen; ) {
            uint32_t chunk = plen - off < sizeof sink ? plen - off : sizeof sink;
            ok = (lf_read(sink, chunk) == 0);
            off += chunk;
        }
        ok = 0;
    }
    g_mutex_unlock(&g_lf_mutex);

    if (!ok || !hit) return 0;

    out->valid = 1;
    out->votes = (int)(votes + 0.5f);
    out->rot = rot;
    out->flip = flip;
    out->ox = ox;
    out->oy = oy;
    return out->votes;
}

void localfeat_report(void)
{
    if (!g_lf_on) return;

    uint8_t status = 1;
    double s[3] = {0, 0, 0};
    uint64_t u[3] = {0, 0, 0};

    g_mutex_lock(&g_lf_mutex);
    int ok = (lf_put_u8(5) == 0 && fflush(g_lf_wr) == 0 &&
              lf_get_u8(&status) == 0 && status == 0 &&
              lf_read(s, sizeof s) == 0 && lf_read(u, sizeof u) == 0);
    g_mutex_unlock(&g_lf_mutex);

    if (!ok) return;
    printf("\n--- 局部特征检测开销 (worker 口径) ---\n");
    printf("提取总耗时:         %.2f s (%.2f ms/图, %llu 图)\n",
           s[0], s[0] * 1000.0 / (u[0] ? (double)u[0] : 1.0),
           (unsigned long long)u[0]);
    printf("检索总耗时:         %.2f s (%.2f ms/图)\n",
           s[1], s[1] * 1000.0 / (u[0] ? (double)u[0] : 1.0));
    printf("索引向量数:         %llu\n", (unsigned long long)u[1]);
    printf("worker RSS:         %llu MB\n", (unsigned long long)u[2]);
}
