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
#include <sys/wait.h>
#include <pthread.h>
#include "recompress.h"

#define MLIC_READY_BYTE     0xFF
#define MLIC_OK_BYTE        0x01
#define MLIC_FAIL_BYTE      0x00
#define MLIC_OP_COMPRESS    0x00
#define MLIC_OP_DECOMPRESS  0x01

#define MLIC_MAGIC          0x43494C4D  /* "MLIC" LE */
#define MLIC_HEADER_SIZE    17

#define PYTHON_BIN          "/usr/local/bin/python3"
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

static int mlic_restore_start_python(int quality)
{
    if (g_mlic_pid > 0) return 0;

    if (quality < 1) quality = 1;
    if (quality > 6) quality = 6;
    g_mlic_quality = quality;

    int pipe_to_child[2], pipe_from_child[2];
    if (pipe(pipe_to_child) < 0 || pipe(pipe_from_child) < 0) {
        fprintf(stderr, "[mlic_restore] pipe() 失败\n");
        return -1;
    }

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

    printf("[mlic_restore] MLIC++ 模型加载完成 (quality=%d, 自动检测)\n", quality);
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

void method_mlic_restore_fini(void)
{
    if (g_mlic_wr) { fclose(g_mlic_wr); g_mlic_wr = NULL; }
    if (g_mlic_rd) { fclose(g_mlic_rd); g_mlic_rd = NULL; }
    if (g_mlic_pid > 0) { waitpid(g_mlic_pid, NULL, 0); g_mlic_pid = 0; }
    pthread_mutex_destroy(&g_mlic_mutex);
    printf("[mlic_restore] Python 子进程已终止\n");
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

    /* 自动检测: 如果未指定 -q, 从文件 header 读取 model_q 并加载 */
    if (g_mlic_pid == 0) {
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

    uint8_t op = MLIC_OP_DECOMPRESS;
    if (write_exact(g_mlic_wr, &op, 1) != 0 ||
        write_exact(g_mlic_wr, &payload_len, 4) != 0 ||
        write_exact(g_mlic_wr, payload, payload_len) != 0) {
        fprintf(stderr, "[mlic_restore] 写入管道失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }
    fflush(g_mlic_wr);

    uint8_t  status;
    uint16_t w_full, h_full;
    if (read_exact(g_mlic_rd, &status, 1) != 0 ||
        read_exact(g_mlic_rd, &w_full, 2) != 0 ||
        read_exact(g_mlic_rd, &h_full, 2) != 0) {
        fprintf(stderr, "[mlic_restore] 读取状态失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    if (status != MLIC_OK_BYTE) {
        fprintf(stderr, "[mlic_restore] 解压失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    uint32_t rgb_len;
    if (read_exact(g_mlic_rd, &rgb_len, 4) != 0) {
        fprintf(stderr, "[mlic_restore] 读取 RGB 长度失败: %s\n", item->filepath);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    uint8_t *rgb_full = g_malloc(rgb_len);
    if (!rgb_full) {
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    if (read_exact(g_mlic_rd, rgb_full, rgb_len) != 0) {
        fprintf(stderr, "[mlic_restore] 读取 RGB 数据失败: %s\n", item->filepath);
        g_free(rgb_full);
        pthread_mutex_unlock(&g_mlic_mutex);
        return -1;
    }

    pthread_mutex_unlock(&g_mlic_mutex);

    /* Crop 到原始尺寸再 JPEG 编码 */
    {
        uint8_t *jpg_out = NULL;
        size_t   jpg_len = 0;

        int ret = jpeg_encode_from_rgb(rgb_full, w_full, h_full,
                                       orig_w, orig_h, (int)jpeg_q,
                                       &jpg_out, &jpg_len);
        g_free(rgb_full);

        if (ret != 0 || !jpg_out || jpg_len == 0) {
            fprintf(stderr, "[mlic_restore] JPEG 编码失败: %s\n", item->filepath);
            return -1;
        }

        item->cmp_data = jpg_out;
        item->cmp_len  = jpg_len;
    }

    /* 输出文件名: <原名>.jpg */
    {
        const char *filename = strrchr(item->filepath, '/');
        if (!filename) filename = item->filepath; else filename++;
        snprintf(item->output_path, MAX_PATH_LEN, "%s", filename);
        char *dot = strrchr(item->output_path, '.');
        if (dot) *dot = '\0';
        strncat(item->output_path, ".jpg", MAX_PATH_LEN - strlen(item->output_path) - 1);
    }

    return 0;
}
