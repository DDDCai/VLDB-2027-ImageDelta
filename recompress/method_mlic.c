/**
 * method_mlic.c - MLIC++ 压缩方法
 *
 * init:   通过 pipe+fork+exec 启动 Python 持久子进程, 加载 MLIC++ 模型
 *         同时创建 memfd 共享内存 (RGB 大块数据经 shm 零拷贝传递)
 * process: 控制消息走管道, RGB 走 shm (op 0x02); shm 不可用/图过大时
 *          回退纯管道协议 (op 0x00)
 * fini:   关闭管道/解除映射/终止子进程
 *
 * .mlic 文件格式:
 *   [magic:"MLIC":4][model_q:1][reserved:3][jpeg_q:1][w:2][h:2][pickle_len:4][pickled_out_dict]
 *   header 共 17 字节
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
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
#define MLIC_OP_COMPRESS_SHM      0x02  /* RGB 在共享内存, 管道只传控制消息 */
#define MLIC_OP_DECOMPRESS_SHM    0x03  /* 结果 RGB 写入共享内存 */

#define MLIC_MAGIC          0x43494C4D  /* "MLIC" LE */
#define MLIC_HEADER_SIZE    17          /* magic(4)+model_q(1)+reserved(3)+jpeg_q(1)+w(2)+h(2)+len(4) */

/* 共享内存容量 (物理页按需分配, 不用不占): 需容纳单图 padded RGB, 可编译期覆盖 */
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

static FILE       *g_mlic_wr = NULL;  /* C → Python stdin */
static FILE       *g_mlic_rd = NULL;  /* Python stdout → C */
static pid_t       g_mlic_pid = 0;
static pthread_mutex_t g_mlic_mutex = PTHREAD_MUTEX_INITIALIZER;
static int         g_mlic_quality = 6;
static uint8_t    *g_mlic_shm = NULL; /* C/Python 共享的 RGB 数据区 */
static int         g_mlic_shm_fd = -1;

/* ---- 原子读写 ---- */

static int read_exact(FILE *fp, void *buf, size_t n)
{
    size_t total = 0;
    uint8_t *p = (uint8_t *)buf;
    while (total < n) {
        size_t nr = fread(p + total, 1, n - total, fp);
        if (nr == 0) return -1;
        total += nr;
    }
    return 0;
}

static int write_exact(FILE *fp, const void *buf, size_t n)
{
    size_t total = 0;
    const uint8_t *p = (const uint8_t *)buf;
    while (total < n) {
        size_t nw = fwrite(p + total, 1, n - total, fp);
        if (nw == 0) return -1;
        total += nw;
    }
    return 0;
}

/* ---- init / fini ---- */

int method_mlic_init(int quality)
{
    if (g_mlic_pid > 0) return 0;

    if (quality < 1) quality = 1;
    if (quality > 6) quality = 6;
    g_mlic_quality = quality;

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
        fprintf(stderr, "[mlic] pipe() 失败\n");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[mlic] fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]); close(pipe_to_child[1]);
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        freopen("/tmp/mlic_stderr.log", "w", stderr);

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
        fprintf(stderr, "[mlic] fdopen() 失败\n");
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
        fprintf(stderr, "[mlic] Python 就绪信号异常: 0x%02x\n", ready);
        method_mlic_fini();
        return -1;
    }

    printf("[mlic] MLIC++ 模型加载完成 (quality=%d, shm=%s)\n",
           g_mlic_quality, g_mlic_shm ? "on" : "off");
    return 0;
}

void method_mlic_fini(void)
{
    if (g_mlic_wr) { fclose(g_mlic_wr); g_mlic_wr = NULL; }
    if (g_mlic_rd) { fclose(g_mlic_rd); g_mlic_rd = NULL; }
    if (g_mlic_pid > 0) { waitpid(g_mlic_pid, NULL, 0); g_mlic_pid = 0; }
    if (g_mlic_shm) { munmap(g_mlic_shm, MLIC_SHM_SIZE); g_mlic_shm = NULL; }
    if (g_mlic_shm_fd >= 0) { close(g_mlic_shm_fd); g_mlic_shm_fd = -1; }
    /* 静态初始化的 mutex 无需 destroy; 若 fini 后再次 init, destroy 会导致后续 lock 为 UB */
    printf("[mlic] Python 子进程已终止\n");
}

/* ---- process ---- */

int method_mlic_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (!g_mlic_wr || !g_mlic_rd) {
        fprintf(stderr, "[mlic] 子进程未启动\n");
        return -1;
    }

    if (item->dec_w == 0 || item->dec_h == 0 || !item->dec_data) {
        DPRINTF("[mlic] 跳过 (无解码数据): %s\n", item->filepath);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    int jpeg_q = 75;
    estimate_jpeg_quality(item->raw_data, item->raw_size, &jpeg_q);

    int w = item->dec_w;
    int h = item->dec_h;
    size_t rgb_len = (size_t)w * h * 3;

    DPRINTF("[mlic] 压缩: %s (%dx%d, jpeg_q=%d)\n", item->filepath, w, h, jpeg_q);

    pthread_mutex_lock(&g_mlic_mutex);

    /* RGB 走共享内存, 管道只传控制消息; 图超过 shm 容量则回退纯管道 */
    int use_shm = (g_mlic_shm != NULL && rgb_len <= (size_t)MLIC_SHM_SIZE);
    if (use_shm)
        memcpy(g_mlic_shm, item->dec_data, rgb_len);

    uint8_t op = use_shm ? MLIC_OP_COMPRESS_SHM : MLIC_OP_COMPRESS;
    uint32_t w_le = (uint32_t)w;
    uint32_t h_le = (uint32_t)h;
    if (write_exact(g_mlic_wr, &op, 1) != 0 ||
        write_exact(g_mlic_wr, &w_le, 4) != 0 ||
        write_exact(g_mlic_wr, &h_le, 4) != 0 ||
        (!use_shm && write_exact(g_mlic_wr, item->dec_data, rgb_len) != 0)) {
        fprintf(stderr, "[mlic] 写入管道失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }
    fflush(g_mlic_wr);

    uint8_t status;
    uint16_t orig_w, orig_h;
    if (read_exact(g_mlic_rd, &status, 1) != 0 ||
        read_exact(g_mlic_rd, &orig_w, 2) != 0 ||
        read_exact(g_mlic_rd, &orig_h, 2) != 0) {
        fprintf(stderr, "[mlic] 读取状态失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    if (status != MLIC_OK_BYTE) {
        fprintf(stderr, "[mlic] 压缩失败: %s (status=0x%02x)\n",
                item->filepath, status);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    uint32_t payload_len;
    if (read_exact(g_mlic_rd, &payload_len, 4) != 0) {
        fprintf(stderr, "[mlic] 读取数据长度失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    /* 构造 .mlic 文件: header(17) + payload */
    size_t total = MLIC_HEADER_SIZE + (size_t)payload_len;
    uint8_t *mlic_data = g_malloc(total);
    if (!mlic_data) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    uint32_t magic = MLIC_MAGIC;
    memcpy(mlic_data, &magic, 4);
    mlic_data[4] = (uint8_t)g_mlic_quality;     /* model quality 1-6 */
    memset(mlic_data + 5, 0, 3);                /* reserved */
    mlic_data[8] = (uint8_t)jpeg_q;             /* original JPEG quality */
    memcpy(mlic_data + 9,  &orig_w, 2);
    memcpy(mlic_data + 11, &orig_h, 2);
    memcpy(mlic_data + 13, &payload_len, 4);

    if (read_exact(g_mlic_rd, mlic_data + MLIC_HEADER_SIZE, payload_len) != 0) {
        fprintf(stderr, "[mlic] 读取 payload 失败: %s\n", item->filepath);
        g_free(mlic_data);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    pthread_mutex_unlock(&g_mlic_mutex);

    item->cmp_data = mlic_data;
    item->cmp_len  = total;

    DPRINTF("[mlic] 压缩完成: %s (%zu bytes, %.1f%%, jpeg_q=%d)\n",
            item->filepath, item->cmp_len,
            100.0 * (double)item->cmp_len / (double)item->orig_size, jpeg_q);

set_output_path:
    /* 输出文件名: <原名>.mlic (保留子目录结构) */
    set_output_path_ext(item, ".mlic");

    return 0;
}
