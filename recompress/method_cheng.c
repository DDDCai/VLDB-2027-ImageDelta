/**
 * method_cheng.c - Cheng2020Attention (CompressAI) 压缩方法
 *
 * init:   通过 pipe+fork+exec 启动 Python 持久子进程, 加载模型一次
 * process: 通过两个管道传 RGB 像素, 接收压缩结果
 * fini:   关闭管道/终止子进程
 *
 * 并发安全: pipe_recompress 多线程可能同时调用 process,
 *          管道读写加互斥锁保护。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>
#include "recompress.h"

#define CHENG_READY_BYTE  0xFF
#define CHENG_OK_BYTE     0x01
#define CHENG_FAIL_BYTE   0x00
#define CHENG_OP_COMPRESS   0x00
#define CHENG_OP_DECOMPRESS 0x01

/* .cheng 文件格式 */
#define CHENG_MAGIC   0x474E4843  /* "CHNG" LE */
#define CHENG_HEADER_SIZE  13     /* magic(4) + model_q(1) + jpeg_q(1) + w(2) + h(2) + len(4) = 14, wait: 4+1+1+2+2+4=14 */

#define PYTHON_BIN  "/usr/local/bin/python3"
#ifndef CHENG_SCRIPT
#define CHENG_SCRIPT "pants_helper.py"
#endif

static FILE       *g_cheng_wr = NULL;  /* 写管道 (C → Python stdin) */
static FILE       *g_cheng_rd = NULL;  /* 读管道 (Python stdout → C) */
static pid_t       g_cheng_pid = 0;
static pthread_mutex_t g_cheng_mutex = PTHREAD_MUTEX_INITIALIZER;
static int         g_cheng_quality = 6;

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

int method_cheng_init(int quality)
{
    if (g_cheng_pid > 0) return 0;  /* 已初始化 */

    if (quality < 1) quality = 1;
    if (quality > 6) quality = 6;
    g_cheng_quality = quality;

    int pipe_to_child[2];   /* C 写 → Python stdin */
    int pipe_from_child[2]; /* Python stdout → C 读 */

    if (pipe(pipe_to_child) < 0 || pipe(pipe_from_child) < 0) {
        fprintf(stderr, "[cheng] pipe() 失败\n");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[cheng] fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }

    if (pid == 0) {
        /* ---- 子进程: 执行 Python helper ---- */

        /* stdin ← pipe_to_child[0] */
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]);
        close(pipe_to_child[1]);

        /* stdout → pipe_from_child[1] */
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]);
        close(pipe_from_child[1]);

        /* stderr → 文件 */
        freopen("/tmp/cheng_stderr.log", "w", stderr);

        char quality_str[8];
        snprintf(quality_str, sizeof(quality_str), "%d", quality);

        execl(PYTHON_BIN, PYTHON_BIN, CHENG_SCRIPT, quality_str, (char *)NULL);

        /* exec 失败 */
        fprintf(stderr, "execl failed\n");
        _exit(127);
    }

    /* ---- 父进程: 保存读写 FILE* ---- */

    close(pipe_to_child[0]);    /* 不读 */
    close(pipe_from_child[1]);  /* 不写 */

    g_cheng_pid = pid;
    g_cheng_wr = fdopen(pipe_to_child[1], "w");
    g_cheng_rd = fdopen(pipe_from_child[0], "r");

    if (!g_cheng_wr || !g_cheng_rd) {
        fprintf(stderr, "[cheng] fdopen() 失败\n");
        if (g_cheng_wr) fclose(g_cheng_wr);
        if (g_cheng_rd) fclose(g_cheng_rd);
        close(pipe_to_child[1]);
        close(pipe_from_child[0]);
        g_cheng_pid = 0;
        return -1;
    }

    /* 无缓冲, 避免 fread/fwrite 死锁 */
    setvbuf(g_cheng_wr, NULL, _IONBF, 0);
    setvbuf(g_cheng_rd, NULL, _IONBF, 0);

    /* 等待就绪信号 (0xFF) */
    uint8_t ready;
    if (read_exact(g_cheng_rd, &ready, 1) != 0 || ready != CHENG_READY_BYTE) {
        fprintf(stderr, "[cheng] Python 就绪信号异常: 0x%02x\n", ready);
        method_cheng_fini();
        return -1;
    }

    printf("[cheng] 模型加载完成 (quality=%d)\n", g_cheng_quality);
    return 0;
}

void method_cheng_fini(void)
{
    if (g_cheng_wr) {
        fclose(g_cheng_wr);  /* stdin EOF → Python 退出循环 */
        g_cheng_wr = NULL;
    }

    if (g_cheng_rd) {
        fclose(g_cheng_rd);
        g_cheng_rd = NULL;
    }

    if (g_cheng_pid > 0) {
        waitpid(g_cheng_pid, NULL, 0);
        g_cheng_pid = 0;
    }

    pthread_mutex_destroy(&g_cheng_mutex);
    printf("[cheng] Python 子进程已终止\n");
}

/* ---- process ---- */

int method_cheng_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (!g_cheng_wr || !g_cheng_rd) {
        fprintf(stderr, "[cheng] 子进程未启动\n");
        return -1;
    }

    /* 检查 decode 阶段是否成功 */
    if (item->dec_w == 0 || item->dec_h == 0 || !item->dec_data) {
        DPRINTF("[cheng] 跳过 (无解码数据): %s\n", item->filepath);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    /* 估计原始 JPEG 质量 */
    int jpeg_q = 75;
    estimate_jpeg_quality(item->raw_data, item->raw_size, &jpeg_q);

    int w = item->dec_w;
    int h = item->dec_h;
    size_t rgb_len = (size_t)w * h * 3;

    DPRINTF("[cheng] 压缩: %s (%dx%d, jpeg_q=%d)\n", item->filepath, w, h, jpeg_q);

    /* 互斥 */
    pthread_mutex_lock(&g_cheng_mutex);

    /* 发送: op(1) + width(4) + height(4) + RGB */
    uint8_t op = CHENG_OP_COMPRESS;
    uint32_t w_le = (uint32_t)w;
    uint32_t h_le = (uint32_t)h;
    if (write_exact(g_cheng_wr, &op, 1) != 0 ||
        write_exact(g_cheng_wr, &w_le, 4) != 0 ||
        write_exact(g_cheng_wr, &h_le, 4) != 0 ||
        write_exact(g_cheng_wr, item->dec_data, rgb_len) != 0) {
        fprintf(stderr, "[cheng] 写入管道失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }
    fflush(g_cheng_wr);

    /* 接收压缩结果 */
    uint8_t status;
    uint16_t orig_w, orig_h;
    if (read_exact(g_cheng_rd, &status, 1) != 0 ||
        read_exact(g_cheng_rd, &orig_w, 2) != 0 ||
        read_exact(g_cheng_rd, &orig_h, 2) != 0) {
        fprintf(stderr, "[cheng] 读取状态失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }

    if (status != CHENG_OK_BYTE) {
        fprintf(stderr, "[cheng] 压缩失败: %s (status=0x%02x)\n",
                item->filepath, status);
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }

    uint32_t payload_len;
    if (read_exact(g_cheng_rd, &payload_len, 4) != 0) {
        fprintf(stderr, "[cheng] 读取数据长度失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }

    /* 构造 .cheng 文件: header(14) + payload */
    size_t total = 14 + (size_t)payload_len;
    uint8_t *cheng_data = g_malloc(total);
    if (!cheng_data) {
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }

    /* magic "CHNG" (LE → 0x474E4843) */
    uint32_t magic = CHENG_MAGIC;
    memcpy(cheng_data, &magic, 4);
    cheng_data[4] = (uint8_t)g_cheng_quality;  /* model quality 1-6 */
    cheng_data[5] = (uint8_t)jpeg_q;            /* original JPEG quality */
    memcpy(cheng_data + 6, &orig_w, 2);
    memcpy(cheng_data + 8, &orig_h, 2);
    memcpy(cheng_data + 10, &payload_len, 4);

    if (read_exact(g_cheng_rd, cheng_data + 14, payload_len) != 0) {
        fprintf(stderr, "[cheng] 读取 payload 失败: %s\n", item->filepath);
        g_free(cheng_data);
        pthread_mutex_unlock(&g_cheng_mutex);
        return -1;
    }

    pthread_mutex_unlock(&g_cheng_mutex);

    item->cmp_data = cheng_data;
    item->cmp_len  = total;

    DPRINTF("[cheng] 压缩完成: %s (%zu bytes, %.1f%%, jpeg_q=%d)\n",
            item->filepath, item->cmp_len,
            100.0 * (double)item->cmp_len / (double)item->orig_size, jpeg_q);

set_output_path:
    {
        const char *filename = strrchr(item->filepath, '/');
        if (!filename) filename = item->filepath; else filename++;
        snprintf(item->output_path, MAX_PATH_LEN, "%s", filename);
        char *dot = strrchr(item->output_path, '.');
        if (dot) *dot = '\0';
        strncat(item->output_path, ".cheng", MAX_PATH_LEN - strlen(item->output_path) - 1);
    }

    return 0;
}
