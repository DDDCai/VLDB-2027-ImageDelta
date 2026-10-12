/**
 * method_mlic_restore.c - .mlic 文件恢复为 JPEG
 *
 * 流程: 解析 .mlic 头 → 发送解压请求给 Python → 收 RGB → JPEG 编码 → 输出 .jpg
 *
 * .mlic 格式:
 *   [magic:"MLIC":4][model_q:1][reserved:3][jpeg_q:1][w:2][h:2][pickle_len:4][pickled_out_dict]
 *   header 共 17 字节
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <pthread.h>
#include "recompress.h"

#define MLIC_READY_BYTE     0xFF
#define MLIC_OK_BYTE        0x01
#define MLIC_FAIL_BYTE      0x00
#define MLIC_OP_COMPRESS          0x00
#define MLIC_OP_DECOMPRESS        0x01
#define MLIC_OP_COMPRESS_SHM      0x02
#define MLIC_OP_DECOMPRESS_SHM    0x03  /* 结果 RGB 写入共享内存 */

#define MLIC_MAGIC          0x43494C4D  /* "MLIC" LE */
#define MLIC_HEADER_SIZE    17

#define MLIC_PAD            64  /* 必须与 mlic_helper.py 中 PAD 一致 */

/* 共享内存容量: 需容纳单图 padded 后的 RGB, 可编译期覆盖 */
#ifndef MLIC_SHM_SIZE
#define MLIC_SHM_SIZE       (256 * 1024 * 1024)
#endif

#ifndef PYTHON_BIN
#define PYTHON_BIN          "/usr/local/bin/python3"
#endif
#ifndef MLIC_SCRIPT
#define MLIC_SCRIPT          "mlic_helper.py"
#endif
#ifndef MLIC_MODELS_DIR
#define MLIC_MODELS_DIR      "models"
#endif

static FILE       *g_mlic_wr = NULL;
static FILE       *g_mlic_rd = NULL;
static pid_t       g_mlic_pid = 0;
static pthread_mutex_t g_mlic_mutex = PTHREAD_MUTEX_INITIALIZER;
static int         g_mlic_quality = 6;
static uint8_t    *g_mlic_shm = NULL; /* Python 解压结果 RGB 写入区 */
static int         g_mlic_shm_fd = -1;

/* ---- 原子读写 (原始 read/write + poll 超时; 见 method_mlic.c 同名注释) ----
 * 不用 stdio: 避免 fflush 返回值被忽略导致请求丢失/协议失步, 并让 fread 可超时。
 * 超时取环境变量 MLIC_IO_TIMEOUT_MS (默认 600000 = 10 分钟)。 */

static int mlic_io_timeout_ms(void)
{
    const char *s = getenv("MLIC_IO_TIMEOUT_MS");
    if (s && *s) {
        long v = atol(s);
        if (v > 0) return (int)(v > 3600000 ? 3600000 : v);
    }
    return 600000;
}

static int mlic_proto_debug(void)
{
    static int v = -1;
    if (v < 0) v = getenv("MLIC_PROTO_DEBUG") ? 1 : 0;
    return v;
}

static int read_exact(FILE *fp, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    int fd = fileno(fp);
    int timeout = mlic_io_timeout_ms();
    size_t got = 0;
    while (got < n) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) return -1;                       /* 超时: 子进程无响应 */
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        ssize_t r = read(fd, p + got, n - got);
        if (r == 0) return -1;                        /* EOF: 子进程已退出 */
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int write_exact(FILE *fp, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    int fd = fileno(fp);
    int timeout = mlic_io_timeout_ms();
    size_t put = 0;
    while (put < n) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) return -1;
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        ssize_t w = write(fd, p + put, n - put);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        put += (size_t)w;
    }
    return 0;
}

/* 管道 fd 置 FD_CLOEXEC (理由同 method_mlic.c set_cloexec):
 * 防止本子进程继承其他 MLIC 子进程管道的端点, 造成对方 fini 阻塞 */
static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int mlic_restore_start_python(int quality)
{
    if (g_mlic_pid > 0) return 0;

    if (quality < 1) quality = 1;
    if (quality > 6) quality = 6;
    g_mlic_quality = quality;

    /* 子进程可能先退出: 忽略 SIGPIPE, 由 write 的错误码兜底并触发重启 */
    signal(SIGPIPE, SIG_IGN);

    /* ---- 创建共享内存 (fork 前完成, fd 与环境变量由子进程继承) ---- */
    g_mlic_shm_fd = (int)syscall(SYS_memfd_create, "mlic_shm", 0 /* 无 CLOEXEC, exec 后保留 */);
    if (g_mlic_shm_fd >= 0 && ftruncate(g_mlic_shm_fd, MLIC_SHM_SIZE) == 0) {
        g_mlic_shm = mmap(NULL, MLIC_SHM_SIZE, PROT_READ | PROT_WRITE,
                          MAP_SHARED, g_mlic_shm_fd, 0);
        if (g_mlic_shm == MAP_FAILED) {
            g_mlic_shm = NULL;
            close(g_mlic_shm_fd);
            g_mlic_shm_fd = -1;
        }
    } else if (g_mlic_shm_fd >= 0) {
        close(g_mlic_shm_fd);
        g_mlic_shm_fd = -1;
    }
    if (g_mlic_shm) {
        char fd_str[16], size_str[24];
        snprintf(fd_str, sizeof(fd_str), "%d", g_mlic_shm_fd);
        snprintf(size_str, sizeof(size_str), "%d", MLIC_SHM_SIZE);
        setenv("MLIC_SHM_FD", fd_str, 1);
        setenv("MLIC_SHM_SIZE", size_str, 1);
    }
    /* 创建失败则静默回退到纯管道协议 */

    int pipe_to_child[2], pipe_from_child[2];
    if (pipe(pipe_to_child) < 0 || pipe(pipe_from_child) < 0) {
        fprintf(stderr, "[mlic_restore] pipe() 失败\n");
        return -1;
    }
    /* 子进程只应持有 dup2 后的 0/1 与共享内存 fd, 其余端点带 CLOEXEC */
    set_cloexec(pipe_to_child[0]);
    set_cloexec(pipe_to_child[1]);
    set_cloexec(pipe_from_child[0]);
    set_cloexec(pipe_from_child[1]);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[mlic_restore] fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]); close(pipe_to_child[1]);
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        freopen("/tmp/mlic_restore_stderr.log", "w", stderr);

        char quality_str[8];
        snprintf(quality_str, sizeof(quality_str), "%d", quality);

        execl(PYTHON_BIN, PYTHON_BIN, MLIC_SCRIPT,
              MLIC_MODELS_DIR, quality_str, (char *)NULL);
        _exit(127);
    }

    close(pipe_to_child[0]);
    close(pipe_from_child[1]);

    g_mlic_pid = pid;
    g_mlic_wr = fdopen(pipe_to_child[1], "w");
    g_mlic_rd = fdopen(pipe_from_child[0], "r");

    if (!g_mlic_wr || !g_mlic_rd) {
        fprintf(stderr, "[mlic_restore] fdopen() 失败\n");
        if (g_mlic_wr) fclose(g_mlic_wr);
        if (g_mlic_rd) fclose(g_mlic_rd);
        close(pipe_to_child[1]); close(pipe_from_child[0]);
        g_mlic_pid = 0;
        return -1;
    }

    setvbuf(g_mlic_wr, NULL, _IONBF, 0);
    setvbuf(g_mlic_rd, NULL, _IONBF, 0);

    uint8_t ready;
    if (read_exact(g_mlic_rd, &ready, 1) != 0 || ready != MLIC_READY_BYTE) {
        fprintf(stderr, "[mlic_restore] Python 就绪信号异常: 0x%02x\n", ready);
        method_mlic_restore_fini();
        return -1;
    }

    printf("[mlic_restore] MLIC++ 模型加载完成 (quality=%d, 自动检测, shm=%s)\n",
           quality, g_mlic_shm ? "on" : "off");
    return 0;
}

int method_mlic_restore_init(int quality)
{
    if (g_mlic_pid > 0) return 0;

    if (quality > 0) {
        /* 指定了 -q，立即加载 */
        return mlic_restore_start_python(quality);
    }
    /* quality == 0: 自动检测，推迟到 process 时加载 */
    g_mlic_quality = 0;
    return 0;
}

/* 内部: 关闭管道并回收子进程; force_kill=1 时直接 SIGKILL
 * (协议卡死场景子进程不会响应 EOF, waitpid 会挂), 正常路径 2s 宽限后兜底 */
static void mlic_restore_teardown(int force_kill)
{
    if (g_mlic_wr) { fclose(g_mlic_wr); g_mlic_wr = NULL; }
    if (g_mlic_rd) { fclose(g_mlic_rd); g_mlic_rd = NULL; }
    if (g_mlic_pid > 0) {
        if (force_kill) {
            kill(g_mlic_pid, SIGKILL);
            waitpid(g_mlic_pid, NULL, 0);
        } else {
            int done = 0;
            for (int i = 0; i < 20 && !done; i++) {
                pid_t r = waitpid(g_mlic_pid, NULL, WNOHANG);
                if (r == g_mlic_pid || (r < 0 && errno == ECHILD)) done = 1;
                else usleep(100000);
            }
            if (!done) {
                fprintf(stderr, "[mlic_restore] 子进程未退出, 强制终止 (pid=%d)\n",
                        (int)g_mlic_pid);
                kill(g_mlic_pid, SIGKILL);
                waitpid(g_mlic_pid, NULL, 0);
            }
        }
        g_mlic_pid = 0;
    }
    if (g_mlic_shm) { munmap(g_mlic_shm, MLIC_SHM_SIZE); g_mlic_shm = NULL; }
    if (g_mlic_shm_fd >= 0) { close(g_mlic_shm_fd); g_mlic_shm_fd = -1; }
    /* 静态初始化的 mutex 无需 destroy; 若 fini 后再次 init, destroy 会导致后续 lock 为 UB */
    method_mlic_restore_set_keep_rgb(0);   /* 释放保留的还原 RGB (若开启) */
    method_mlic_restore_set_raw_mode(0);   /* 释放保留的还原 RGB (若开启) */
    printf("[mlic_restore] Python 子进程已终止\n");
}

void method_mlic_restore_fini(void)
{
    mlic_restore_teardown(0);
}

/* 协议故障 (超时 / EOF / 写失败): 打日志并拆掉子进程, 下次 process 自动重启 */
static int mlic_restore_abort(const char *path, const char *why)
{
    fprintf(stderr, "[mlic_restore] %s: %s (子进程已终止, 下次调用自动重启)\n",
            why, path);
    mlic_restore_teardown(1);
    return -1;
}

/* ---- 可选: 保留 "重编码前" 的全尺寸还原 RGB ----
 * 默认关闭: 关闭时 process 里编码后即释放 rgb_full, 行为与原先完全一致。
 * 开启后把 rgb_full 所有权移交模块缓冲, 供 bench_mlic_absq 这类判定实验
 * 读取 (abs_delta 实验要求 "统计绝不能落在重编码后的 jpg 上")。 */
static int      g_keep_rgb   = 0;
static uint8_t *g_last_rgb   = NULL;   /* pad_w * pad_h * 3 */
static int      g_last_rgb_w = 0;
static int      g_last_rgb_h = 0;

void method_mlic_restore_set_keep_rgb(int on)
{
    g_keep_rgb = on ? 1 : 0;
    if (!g_keep_rgb && g_last_rgb) {
        g_free(g_last_rgb);
        g_last_rgb   = NULL;
        g_last_rgb_w = 0;
        g_last_rgb_h = 0;
    }
}

int method_mlic_restore_get_kept_rgb(const uint8_t **rgb_full,
                                     int *w_full, int *h_full)
{
    if (!g_keep_rgb || !g_last_rgb) return -1;
    if (rgb_full) *rgb_full = g_last_rgb;
    if (w_full)   *w_full   = g_last_rgb_w;
    if (h_full)   *h_full   = g_last_rgb_h;
    return 0;
}

/* ---- 免编码 raw 模式 (restore+IQA 合并 bench 用) ----
 * 开启后解出 RGB 不再 JPEG 编码, crop 到原始尺寸保留在模块缓冲,
 * 经 method_mlic_restore_get_raw_rgb 取出 (与 dlpr_restore 同款 API)。 */
static int      g_raw_mode = 0;
static uint8_t *g_raw_rgb  = NULL;   /* orig_w * orig_h * 3 */
static int      g_raw_w = 0, g_raw_h = 0;

void method_mlic_restore_set_raw_mode(int on)
{
    g_raw_mode = on ? 1 : 0;
    if (!g_raw_mode && g_raw_rgb) {
        g_free(g_raw_rgb);
        g_raw_rgb = NULL;
        g_raw_w   = 0;
        g_raw_h   = 0;
    }
}

int method_mlic_restore_get_raw_rgb(const uint8_t **rgb, int *w, int *h)
{
    if (!g_raw_mode || !g_raw_rgb) return -1;
    if (rgb) *rgb = g_raw_rgb;
    if (w)   *w   = g_raw_w;
    if (h)   *h   = g_raw_h;
    return 0;
}

int method_mlic_restore_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (!item->raw_data || item->raw_size < MLIC_HEADER_SIZE) {
        fprintf(stderr, "[mlic_restore] 无效数据: %s\n", item->filepath);
        return -1;
    }
    /* 解析 .mlic 头 */
    const uint8_t *data = item->raw_data;
    size_t         size = item->raw_size;

    uint32_t magic;
    memcpy(&magic, data, 4);
    if (magic != MLIC_MAGIC) {
        fprintf(stderr, "[mlic_restore] 无效 magic: 0x%08x\n", magic);
        return -1;
    }

    /* data[4] = model_q, data[5..7] = reserved */
    uint8_t  model_q = data[4];
    uint8_t  jpeg_q  = data[8];

    /* 按文件 header 加载/切换模型质量:
     * - 未加载 (未指定 -q 的自动检测): 加载文件对应质量;
     * - 已加载但质量不一致: 重启子进程切换 —— 不同质量的模型不可混用,
     *   错配会把码流解成垃圾 (与 dlpr_restore 的 variant 自动切换同款) */
    if (g_mlic_pid == 0) {
        if (mlic_restore_start_python((int)model_q) != 0) {
            fprintf(stderr, "[mlic_restore] 自动加载模型 (q=%d) 失败\n", model_q);
            return -1;
        }
    } else if (g_mlic_quality != (int)model_q) {
        fprintf(stderr, "[mlic_restore] 警告: 文件质量 q=%d 与已加载模型 q=%d "
                        "不一致, 自动切换\n", (int)model_q, g_mlic_quality);
        mlic_restore_teardown(1);
        if (mlic_restore_start_python((int)model_q) != 0) {
            fprintf(stderr, "[mlic_restore] 自动加载模型 (q=%d) 失败\n", model_q);
            return -1;
        }
    }
    if (!g_mlic_wr || !g_mlic_rd) {
        fprintf(stderr, "[mlic_restore] 子进程未启动\n");
        return -1;
    }
    uint16_t orig_w, orig_h;
    memcpy(&orig_w, data + 9,  2);
    memcpy(&orig_h, data + 11, 2);
    uint32_t payload_len;
    memcpy(&payload_len, data + 13, 4);

    if ((size_t)MLIC_HEADER_SIZE + payload_len > size) {
        fprintf(stderr, "[mlic_restore] 数据截断\n");
        return -1;
    }

    const uint8_t *payload = data + MLIC_HEADER_SIZE;

    DPRINTF("[mlic_restore] 恢复: %s (%dx%d, jpeg_q=%d, model_q=%d, payload=%u)\n",
            item->filepath, orig_w, orig_h, jpeg_q, model_q, payload_len);

    /* 发送解压请求 */
    pthread_mutex_lock(&g_mlic_mutex);

    /* 预估 padded 后的 RGB 尺寸 (与 Python 端 pad_to_multiple 一致), 判断 shm 是否放得下 */
    uint32_t pad_w = ((orig_w + MLIC_PAD - 1) / MLIC_PAD) * MLIC_PAD;
    uint32_t pad_h = ((orig_h + MLIC_PAD - 1) / MLIC_PAD) * MLIC_PAD;
    size_t   rgb_cap = (size_t)pad_w * pad_h * 3;
    int      use_shm = (g_mlic_shm != NULL && rgb_cap <= (size_t)MLIC_SHM_SIZE);

    uint8_t op = use_shm ? MLIC_OP_DECOMPRESS_SHM : MLIC_OP_DECOMPRESS;
    if (mlic_proto_debug())
        fprintf(stderr, "[mlic-proto] 解压请求 op=0x%02x payload=%u pad=%ux%u (%s)\n",
                op, payload_len, pad_w, pad_h, use_shm ? "shm" : "pipe");
    if (write_exact(g_mlic_wr, &op, 1) != 0 ||
        write_exact(g_mlic_wr, &payload_len, 4) != 0 ||
        write_exact(g_mlic_wr, payload, payload_len) != 0) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return mlic_restore_abort(item->filepath, "写入解压请求失败");
    }

    uint8_t  status;
    uint16_t w_full, h_full;
    if (read_exact(g_mlic_rd, &status, 1) != 0 ||
        read_exact(g_mlic_rd, &w_full, 2) != 0 ||
        read_exact(g_mlic_rd, &h_full, 2) != 0) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return mlic_restore_abort(item->filepath, "读取解压状态失败");
    }

    if (status != MLIC_OK_BYTE) {
        fprintf(stderr, "[mlic_restore] 解压失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    uint32_t rgb_len;
    if (read_exact(g_mlic_rd, &rgb_len, 4) != 0) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return mlic_restore_abort(item->filepath, "读取 RGB 长度失败");
    }
    /* 防御: 长度必须非 0 且不超过 shm 容量 (否则 memcpy 越界/分配爆炸) */
    if (rgb_len == 0 || rgb_len > (uint32_t)MLIC_SHM_SIZE) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return mlic_restore_abort(item->filepath, "响应 RGB 长度非法");
    }
    if (mlic_proto_debug())
        fprintf(stderr, "[mlic-proto] 解压响应 status=0x%02x full=%ux%u rgb=%u\n",
                status, (unsigned)w_full, (unsigned)h_full, rgb_len);

    uint8_t *rgb_full = g_malloc(rgb_len);
    if (!rgb_full) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    if (use_shm) {
        /* RGB 由 Python 写入共享内存, 这里零管道拷贝取出 */
        memcpy(rgb_full, g_mlic_shm, rgb_len);
    } else if (read_exact(g_mlic_rd, rgb_full, rgb_len) != 0) {
        g_free(rgb_full);
        pthread_mutex_unlock(&g_mlic_mutex);
        return mlic_restore_abort(item->filepath, "读取 RGB 数据失败");
    }

    pthread_mutex_unlock(&g_mlic_mutex);

    /* 可选: 保留 "重编码前" 的全尺寸还原 RGB (所有权移交模块缓冲;
     * 默认关闭时走下面的 g_free, 行为与原先一致) */
    if (g_keep_rgb) {
        g_free(g_last_rgb);
        g_last_rgb   = rgb_full;
        g_last_rgb_w = (int)w_full;
        g_last_rgb_h = (int)h_full;
    }

    /* 免编码 raw 模式: crop 到原始尺寸保留在模块缓冲, 跳过 JPEG 编码
     * (restore+IQA 合并 bench 在此直接取还原像素算 IQA, 不落盘 jpg) */
    if (g_raw_mode) {
        uint8_t *cropped = NULL;
        if (crop_rgb(rgb_full, (int)w_full, (int)h_full,
                     (int)orig_w, (int)orig_h, &cropped) != 0 || !cropped) {
            if (!g_keep_rgb) g_free(rgb_full);
            fprintf(stderr, "[mlic_restore] raw 模式 crop 失败: %s\n", item->filepath);
            return -1;
        }
        if (!g_keep_rgb) g_free(rgb_full);
        g_free(g_raw_rgb);
        g_raw_rgb = cropped;
        g_raw_w   = (int)orig_w;
        g_raw_h   = (int)orig_h;
        item->cmp_data = NULL;   /* 无编码产物, bench 经 get_raw_rgb 取像素 */
        item->cmp_len  = 0;
        return 0;
    }

    /* Crop 到原始尺寸再 JPEG 编码 */
    {
        uint8_t *jpg_out = NULL;
        size_t   jpg_len = 0;

        int ret = jpeg_encode_from_rgb(rgb_full, w_full, h_full,
                                       orig_w, orig_h, (int)jpeg_q,
                                       &jpg_out, &jpg_len);
        if (!g_keep_rgb) g_free(rgb_full);

        if (ret != 0 || !jpg_out || jpg_len == 0) {
            fprintf(stderr, "[mlic_restore] JPEG 编码失败: %s\n", item->filepath);
            return -1;
        }

        item->cmp_data = jpg_out;
        item->cmp_len  = jpg_len;
    }

    /* 输出文件名: <原名>.jpg (保留子目录结构) */
    set_output_path_ext(item, ".jpg");

    return 0;
}
