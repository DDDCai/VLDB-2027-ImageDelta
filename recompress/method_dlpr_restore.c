/**
 * method_dlpr_restore.c - .dlpr 文件恢复为 JPEG
 *
 * 流程: 解析 .dlpr 头 → 发送解压请求给 Python → 收 RGB → JPEG 编码 → 输出 .jpg
 *
 * .dlpr 格式:
 *   [magic:"DLPR":4][variant:1][tau:1][reserved:2][jpeg_q:1][w:2][h:2][payload_len:4][payload][jpeg_head]
 *   header 共 17 字节; 尾部 jpeg_head 可选 (按原图参数精确重编码)
 *
 * variant (1=ll / 2=nll) 决定加载的模型; tau 包含在 payload 内由 Python 解析。
 * -q 直接对应 DLPR 变体: q=0 -> ll (无损), q>=1 -> nll (近无损, tau=q)。
 * 按 -q 预加载对应变体 (模型加载不计入 bench 首个样本); 若文件的 variant
 * 与 -q 推断的不一致, 按文件 header 自动重启子进程切换 (tau 以文件为准)。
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

#define DLPR_READY_BYTE     0xFF
#define DLPR_OK_BYTE        0x01
#define DLPR_OP_DECOMPRESS        0x01
#define DLPR_OP_DECOMPRESS_SHM    0x03  /* 结果 RGB 写入共享内存 */

#define DLPR_MAGIC          0x52504C44  /* "DLPR" LE */
#define DLPR_HEADER_SIZE    17

#define DLPR_PAD            64  /* 必须与 dlpr_helper.py 中 PAD 一致 */

#define DLPR_VARIANT_LL     1
#define DLPR_VARIANT_NLL    2

/* 共享内存容量: 需容纳单图 padded 后的 RGB, 可编译期覆盖 */
#ifndef DLPR_SHM_SIZE
#define DLPR_SHM_SIZE       (256 * 1024 * 1024)
#endif

#ifndef PYTHON_BIN
#define PYTHON_BIN          "/usr/local/bin/python3"
#endif
#ifndef DLPR_SCRIPT
#define DLPR_SCRIPT          "dlpr_helper.py"
#endif
#ifndef DLPR_MODELS_DIR
#define DLPR_MODELS_DIR      "models/DLPR"
#endif

static FILE       *g_dlpr_wr = NULL;
static FILE       *g_dlpr_rd = NULL;
static pid_t       g_dlpr_pid = 0;
static pthread_mutex_t g_dlpr_mutex = PTHREAD_MUTEX_INITIALIZER;
static int         g_dlpr_variant = 0;   /* 已加载的模型变体 (0=未加载) */
static uint8_t    *g_dlpr_shm = NULL; /* Python 解压结果 RGB 写入区 */
static int         g_dlpr_shm_fd = -1;

/* ---- 原子读写 (原始 read/write + poll 超时; 设计理由见 method_mlic.c) ---- */

static int dlpr_io_timeout_ms(void)
{
    const char *s = getenv("DLPR_IO_TIMEOUT_MS");
    if (s && *s) {
        long v = atol(s);
        if (v > 0) return (int)(v > 3600000 ? 3600000 : v);
    }
    return 900000;
}

static int read_exact(FILE *fp, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    int fd = fileno(fp);
    int timeout = dlpr_io_timeout_ms();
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
    int timeout = dlpr_io_timeout_ms();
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

/* 管道 fd 置 FD_CLOEXEC (理由同 method_mlic.c set_cloexec) */
static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int dlpr_restore_start_python(int variant)
{
    if (g_dlpr_pid > 0) return 0;

    if (variant != DLPR_VARIANT_LL && variant != DLPR_VARIANT_NLL) {
        fprintf(stderr, "[dlpr_restore] 非法 variant: %d\n", variant);
        return -1;
    }

    /* 子进程可能先退出: 忽略 SIGPIPE, 由 write 的错误码兜底并触发重启 */
    signal(SIGPIPE, SIG_IGN);

    /* ---- 创建共享内存 (fork 前完成, fd 与环境变量由子进程继承) ---- */
    g_dlpr_shm_fd = (int)syscall(SYS_memfd_create, "dlpr_shm", 0 /* 无 CLOEXEC, exec 后保留 */);
    if (g_dlpr_shm_fd >= 0 && ftruncate(g_dlpr_shm_fd, DLPR_SHM_SIZE) == 0) {
        g_dlpr_shm = mmap(NULL, DLPR_SHM_SIZE, PROT_READ | PROT_WRITE,
                          MAP_SHARED, g_dlpr_shm_fd, 0);
        if (g_dlpr_shm == MAP_FAILED) {
            g_dlpr_shm = NULL;
            close(g_dlpr_shm_fd);
            g_dlpr_shm_fd = -1;
        }
    } else if (g_dlpr_shm_fd >= 0) {
        close(g_dlpr_shm_fd);
        g_dlpr_shm_fd = -1;
    }
    if (g_dlpr_shm) {
        char fd_str[16], size_str[24];
        snprintf(fd_str, sizeof(fd_str), "%d", g_dlpr_shm_fd);
        snprintf(size_str, sizeof(size_str), "%d", DLPR_SHM_SIZE);
        setenv("DLPR_SHM_FD", fd_str, 1);
        setenv("DLPR_SHM_SIZE", size_str, 1);
    }
    /* 创建失败则静默回退到纯管道协议 */

    int pipe_to_child[2], pipe_from_child[2];
    if (pipe(pipe_to_child) < 0 || pipe(pipe_from_child) < 0) {
        fprintf(stderr, "[dlpr_restore] pipe() 失败\n");
        return -1;
    }
    /* 子进程只应持有 dup2 后的 0/1 与共享内存 fd, 其余端点带 CLOEXEC */
    set_cloexec(pipe_to_child[0]);
    set_cloexec(pipe_to_child[1]);
    set_cloexec(pipe_from_child[0]);
    set_cloexec(pipe_from_child[1]);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[dlpr_restore] fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]); close(pipe_to_child[1]);
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        freopen("/tmp/dlpr_restore_stderr.log", "w", stderr);

        char variant_str[8];
        snprintf(variant_str, sizeof(variant_str), "%d", variant);

        execl(PYTHON_BIN, PYTHON_BIN, DLPR_SCRIPT,
              DLPR_MODELS_DIR, variant_str, (char *)NULL);
        _exit(127);
    }

    close(pipe_to_child[0]);
    close(pipe_from_child[1]);

    g_dlpr_pid = pid;
    g_dlpr_wr = fdopen(pipe_to_child[1], "w");
    g_dlpr_rd = fdopen(pipe_from_child[0], "r");

    if (!g_dlpr_wr || !g_dlpr_rd) {
        fprintf(stderr, "[dlpr_restore] fdopen() 失败\n");
        if (g_dlpr_wr) fclose(g_dlpr_wr);
        if (g_dlpr_rd) fclose(g_dlpr_rd);
        close(pipe_to_child[1]); close(pipe_from_child[0]);
        g_dlpr_pid = 0;
        return -1;
    }

    setvbuf(g_dlpr_wr, NULL, _IONBF, 0);
    setvbuf(g_dlpr_rd, NULL, _IONBF, 0);

    uint8_t ready;
    if (read_exact(g_dlpr_rd, &ready, 1) != 0 || ready != DLPR_READY_BYTE) {
        fprintf(stderr, "[dlpr_restore] Python 就绪信号异常: 0x%02x\n", ready);
        method_dlpr_restore_fini();
        return -1;
    }

    g_dlpr_variant = variant;
    printf("[dlpr_restore] DLPR 模型加载完成 (variant=%d, 自动检测, shm=%s)\n",
           variant, g_dlpr_shm ? "on" : "off");
    return 0;
}

int method_dlpr_restore_init(int quality)
{
    if (g_dlpr_pid > 0) return 0;

    /* q=0 -> ll (无损), q>=1 -> nll (近无损, tau=q), 立即预加载 */
    int variant = (quality <= 0) ? DLPR_VARIANT_LL : DLPR_VARIANT_NLL;
    return dlpr_restore_start_python(variant);
}

/* 内部: 关闭管道并回收子进程 (设计理由见 method_mlic.c) */
static void dlpr_restore_teardown(int force_kill)
{
    if (g_dlpr_wr) { fclose(g_dlpr_wr); g_dlpr_wr = NULL; }
    if (g_dlpr_rd) { fclose(g_dlpr_rd); g_dlpr_rd = NULL; }
    if (g_dlpr_pid > 0) {
        if (force_kill) {
            kill(g_dlpr_pid, SIGKILL);
            waitpid(g_dlpr_pid, NULL, 0);
        } else {
            int done = 0;
            for (int i = 0; i < 20 && !done; i++) {
                pid_t r = waitpid(g_dlpr_pid, NULL, WNOHANG);
                if (r == g_dlpr_pid || (r < 0 && errno == ECHILD)) done = 1;
                else usleep(100000);
            }
            if (!done) {
                fprintf(stderr, "[dlpr_restore] 子进程未退出, 强制终止 (pid=%d)\n",
                        (int)g_dlpr_pid);
                kill(g_dlpr_pid, SIGKILL);
                waitpid(g_dlpr_pid, NULL, 0);
            }
        }
        g_dlpr_pid = 0;
    }
    if (g_dlpr_shm) { munmap(g_dlpr_shm, DLPR_SHM_SIZE); g_dlpr_shm = NULL; }
    if (g_dlpr_shm_fd >= 0) { close(g_dlpr_shm_fd); g_dlpr_shm_fd = -1; }
    g_dlpr_variant = 0;
    method_dlpr_restore_set_raw_mode(0);   /* 释放保留的还原 RGB (若开启) */
    printf("[dlpr_restore] Python 子进程已终止\n");
}

void method_dlpr_restore_fini(void)
{
    dlpr_restore_teardown(0);
}

/* 协议故障 (超时 / EOF / 写失败): 打日志并拆掉子进程, 下次 process 自动重启 */
static int dlpr_restore_abort(const char *path, const char *why)
{
    fprintf(stderr, "[dlpr_restore] %s: %s (子进程已终止, 下次调用自动重启)\n",
            why, path);
    dlpr_restore_teardown(1);
    return -1;
}

/* ---- 免编码 raw 模式 (restore+IQA 合并 bench 用) ----
 * 开启后解出 RGB 不再 JPEG 编码, crop 到原始尺寸保留在模块缓冲,
 * 经 method_dlpr_restore_get_raw_rgb 取出 (与 mlic_restore 同款 API)。 */
static int      g_raw_mode = 0;
static uint8_t *g_raw_rgb  = NULL;   /* orig_w * orig_h * 3 */
static int      g_raw_w = 0, g_raw_h = 0;

void method_dlpr_restore_set_raw_mode(int on)
{
    g_raw_mode = on ? 1 : 0;
    if (!g_raw_mode && g_raw_rgb) {
        g_free(g_raw_rgb);
        g_raw_rgb = NULL;
        g_raw_w   = 0;
        g_raw_h   = 0;
    }
}

int method_dlpr_restore_get_raw_rgb(const uint8_t **rgb, int *w, int *h)
{
    if (!g_raw_mode || !g_raw_rgb) return -1;
    if (rgb) *rgb = g_raw_rgb;
    if (w)   *w   = g_raw_w;
    if (h)   *h   = g_raw_h;
    return 0;
}

int method_dlpr_restore_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (!item->raw_data || item->raw_size < DLPR_HEADER_SIZE) {
        fprintf(stderr, "[dlpr_restore] 无效数据: %s\n", item->filepath);
        return -1;
    }
    /* 解析 .dlpr 头 */
    const uint8_t *data = item->raw_data;
    size_t         size = item->raw_size;

    uint32_t magic;
    memcpy(&magic, data, 4);
    if (magic != DLPR_MAGIC) {
        /* 回退透传: compress 端反压缩回退保留的原 JPEG/PNG (魔数识别, 非
         * .dlpr 码流), 原样透传到输出 (cmp_data 独立拷贝, 与 raw_data
         * 各自释放; 输出 <原名>.jpg/.png, 回退图 = 原图, 无重建损失) */
        if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
            DPRINTF("[dlpr_restore] 回退透传原 JPEG: %s (%zu bytes)\n",
                    item->filepath, size);
            item->cmp_data = g_memdup(item->raw_data, item->raw_size);
            if (!item->cmp_data) {
                fprintf(stderr, "[dlpr_restore] 透传拷贝失败: %s\n", item->filepath);
                return -1;
            }
            item->cmp_len = item->raw_size;
            set_output_path_ext(item, ".jpg");
            return 0;
        }
        if (is_png_bytes(data, size)) {
            DPRINTF("[dlpr_restore] 回退透传原 PNG: %s (%zu bytes)\n",
                    item->filepath, size);
            item->cmp_data = g_memdup(item->raw_data, item->raw_size);
            if (!item->cmp_data) {
                fprintf(stderr, "[dlpr_restore] 透传拷贝失败: %s\n", item->filepath);
                return -1;
            }
            item->cmp_len = item->raw_size;
            set_output_path_ext(item, ".png");
            return 0;
        }
        fprintf(stderr, "[dlpr_restore] 无效 magic: 0x%08x\n", magic);
        return -1;
    }

    uint8_t  variant = data[4];
    uint8_t  tau     = data[5];    /* 透传信息, 实际解压由 payload 内的 tau 驱动 */
    uint8_t  jpeg_q  = data[8];
    (void)tau;

    /* 按文件 header 自动加载/切换模型变体:
     * - 未加载: 加载文件对应变体;
     * - 已加载但 variant 不一致: 重启子进程切换 (tau 是运行时参数, 不需重载) */
    if (g_dlpr_pid == 0 || g_dlpr_variant != (int)variant) {
        if (g_dlpr_pid > 0) {
            DPRINTF("[dlpr_restore] 切换模型变体 %d -> %d\n",
                    g_dlpr_variant, (int)variant);
            dlpr_restore_teardown(1);
        }
        if (dlpr_restore_start_python((int)variant) != 0) {
            fprintf(stderr, "[dlpr_restore] 自动加载模型 (variant=%d) 失败\n",
                    variant);
            return -1;
        }
    }
    if (!g_dlpr_wr || !g_dlpr_rd) {
        fprintf(stderr, "[dlpr_restore] 子进程未启动\n");
        return -1;
    }
    uint16_t orig_w, orig_h;
    memcpy(&orig_w, data + 9,  2);
    memcpy(&orig_h, data + 11, 2);
    uint32_t payload_len;
    memcpy(&payload_len, data + 13, 4);

    if ((size_t)DLPR_HEADER_SIZE + payload_len > size) {
        fprintf(stderr, "[dlpr_restore] 数据截断\n");
        return -1;
    }

    const uint8_t *payload = data + DLPR_HEADER_SIZE;

    DPRINTF("[dlpr_restore] 恢复: %s (%dx%d, jpeg_q=%d, variant=%d, tau=%d, payload=%u)\n",
            item->filepath, orig_w, orig_h, jpeg_q, variant, tau, payload_len);

    /* 发送解压请求 (tau 在 payload 内, 由 Python 解析) */
    pthread_mutex_lock(&g_dlpr_mutex);

    /* 预估 padded 后的 RGB 尺寸 (与 Python 端 img2patch 一致), 判断 shm 是否放得下 */
    uint32_t pad_w = ((orig_w + DLPR_PAD - 1) / DLPR_PAD) * DLPR_PAD;
    uint32_t pad_h = ((orig_h + DLPR_PAD - 1) / DLPR_PAD) * DLPR_PAD;
    size_t   rgb_cap = (size_t)pad_w * pad_h * 3;
    int      use_shm = (g_dlpr_shm != NULL && rgb_cap <= (size_t)DLPR_SHM_SIZE);

    uint8_t op = use_shm ? DLPR_OP_DECOMPRESS_SHM : DLPR_OP_DECOMPRESS;
    if (write_exact(g_dlpr_wr, &op, 1) != 0 ||
        write_exact(g_dlpr_wr, &payload_len, 4) != 0 ||
        write_exact(g_dlpr_wr, payload, payload_len) != 0) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_restore_abort(item->filepath, "写入解压请求失败");
    }

    uint8_t  status;
    uint16_t w_full, h_full;
    if (read_exact(g_dlpr_rd, &status, 1) != 0 ||
        read_exact(g_dlpr_rd, &w_full, 2) != 0 ||
        read_exact(g_dlpr_rd, &h_full, 2) != 0) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_restore_abort(item->filepath, "读取解压状态失败");
    }

    if (status != DLPR_OK_BYTE) {
        fprintf(stderr, "[dlpr_restore] 解压失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_dlpr_mutex);
        return -1;
    }

    uint32_t rgb_len;
    if (read_exact(g_dlpr_rd, &rgb_len, 4) != 0) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_restore_abort(item->filepath, "读取 RGB 长度失败");
    }
    /* 防御: 长度必须非 0 且不超过 shm 容量 (否则 memcpy 越界/分配爆炸) */
    if (rgb_len == 0 || rgb_len > (uint32_t)DLPR_SHM_SIZE) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_restore_abort(item->filepath, "响应 RGB 长度非法");
    }

    uint8_t *rgb_full = g_malloc(rgb_len);
    if (!rgb_full) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return -1;
    }

    if (use_shm) {
        /* RGB 由 Python 写入共享内存, 这里零管道拷贝取出 */
        memcpy(rgb_full, g_dlpr_shm, rgb_len);
    } else if (read_exact(g_dlpr_rd, rgb_full, rgb_len) != 0) {
        g_free(rgb_full);
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_restore_abort(item->filepath, "读取 RGB 数据失败");
    }

    pthread_mutex_unlock(&g_dlpr_mutex);

    /* 免编码 raw 模式: crop 到原始尺寸保留在模块缓冲, 跳过 JPEG 编码
     * (restore+IQA 合并 bench 在此直接取还原像素算 IQA, 不落盘 jpg) */
    if (g_raw_mode) {
        uint8_t *cropped = NULL;
        if (crop_rgb(rgb_full, (int)w_full, (int)h_full,
                     (int)orig_w, (int)orig_h, &cropped) != 0 || !cropped) {
            g_free(rgb_full);
            fprintf(stderr, "[dlpr_restore] raw 模式 crop 失败: %s\n", item->filepath);
            return -1;
        }
        g_free(rgb_full);
        g_free(g_raw_rgb);
        g_raw_rgb = cropped;
        g_raw_w   = (int)orig_w;
        g_raw_h   = (int)orig_h;
        item->cmp_data = NULL;   /* 无编码产物, bench 经 get_raw_rgb 取像素 */
        item->cmp_len  = 0;
        return 0;
    }

    /* JPEG 重编码: 优先使用文件尾部附带的原始 JPEG 头 (量化表/采样因子/
     * Huffman 与原图一致, 解码像素逐位还原), 无头时回退估计质量编码 */
    {
        uint8_t *jpg_out = NULL;
        size_t   jpg_len = 0;
        int ret = -1;

        size_t head_avail = (size > (size_t)DLPR_HEADER_SIZE + payload_len)
                            ? size - DLPR_HEADER_SIZE - payload_len : 0;
        if (head_avail > 0) {
            ret = jpeg_encode_from_rgb_with_head(rgb_full, w_full, h_full,
                                                 data + DLPR_HEADER_SIZE + payload_len,
                                                 head_avail,
                                                 &jpg_out, &jpg_len);
            if (ret != 0) {
                fprintf(stderr, "[dlpr_restore] 按原头编码失败, 回退估计质量: %s\n",
                        item->filepath);
                jpg_out = NULL;
            }
        }
        if (ret != 0 || !jpg_out) {
            ret = jpeg_encode_from_rgb(rgb_full, w_full, h_full,
                                       orig_w, orig_h, (int)jpeg_q,
                                       &jpg_out, &jpg_len);
        }
        g_free(rgb_full);

        if (ret != 0 || !jpg_out || jpg_len == 0) {
            fprintf(stderr, "[dlpr_restore] JPEG 编码失败: %s\n", item->filepath);
            return -1;
        }

        item->cmp_data = jpg_out;
        item->cmp_len  = jpg_len;
    }

    /* 输出文件名: <原名>.jpg (保留子目录结构) */
    set_output_path_ext(item, ".jpg");

    return 0;
}
