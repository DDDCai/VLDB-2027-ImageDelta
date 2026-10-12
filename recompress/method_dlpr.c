/**
 * method_dlpr.c - DLPR (Deep Lossy Plus Residual Coding) 压缩方法
 *
 * 参考: https://github.com/BYchao100/Deep-Lossy-Plus-Residual-Coding (TPAMI'24)
 *
 * init:   通过 pipe+fork+exec 启动 Python 持久子进程 (dlpr_helper.py), 加载
 *         DLPR 模型; 同时创建 memfd 共享内存 (RGB 大块数据经 shm 零拷贝传递)
 * process: 控制消息走管道, RGB 走 shm (op 0x02); shm 不可用/图过大时
 *          回退纯管道协议 (op 0x00)
 * fini:   关闭管道/解除映射/终止子进程
 *
 * 质量等级 -q 与 DLPR 变体的映射 (与 dlpr.sh 实验脚本一致):
 *   q = 0     -> variant 1 = DLPR_ll  (纯无损, tau=0, 逐像素精确还原)
 *   q = 1..5  -> variant 2 = DLPR_nll (近无损, tau = q, 误差界 |err|<=tau)
 *   q > 5 时按 DLPR 官方实现截断为 tau=5 (nll 条件分支共 5 个)
 *
 * .dlpr 文件格式:
 *   [magic:"DLPR":4][variant:1][tau:1][reserved:2][jpeg_q:1][w:2][h:2][payload_len:4][payload][jpeg_head]
 *   header 共 17 字节; payload 为 dlpr_helper.py 的不透明码流 (含 tau);
 *   jpeg_head (SOI~SOS) 可选, 供恢复端按原图量化表/采样因子精确重编码
 * 反压缩回退: 压缩产物不小于原 JPEG 时保留原 JPEG (输出 .jpg, 统计计
 *   入 fallback_images; 恢复端按 JPEG 魔数识别并透传, 不产生时延样本)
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
#define DLPR_FAIL_BYTE      0x00
#define DLPR_OP_COMPRESS          0x00
#define DLPR_OP_DECOMPRESS        0x01
#define DLPR_OP_COMPRESS_SHM      0x02  /* RGB 在共享内存, 管道只传控制消息 */

#define DLPR_MAGIC          0x52504C44  /* "DLPR" LE */
#define DLPR_HEADER_SIZE    17          /* magic(4)+variant(1)+tau(1)+reserved(2)+jpeg_q(1)+w(2)+h(2)+len(4) */

#define DLPR_VARIANT_LL     1
#define DLPR_VARIANT_NLL    2
#define DLPR_TAU_MAX        5

/* 共享内存容量 (物理页按需分配, 不用不占): 需容纳单图 padded RGB, 可编译期覆盖 */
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

static FILE       *g_dlpr_wr = NULL;  /* C → Python stdin */
static FILE       *g_dlpr_rd = NULL;  /* Python stdout → C */
static pid_t       g_dlpr_pid = 0;
static pthread_mutex_t g_dlpr_mutex = PTHREAD_MUTEX_INITIALIZER;
static int         g_dlpr_quality = 1;   /* 运行时 -q (init 时保存, 供重启) */
static int         g_dlpr_variant = DLPR_VARIANT_LL;
static uint8_t    *g_dlpr_shm = NULL; /* C/Python 共享的 RGB 数据区 */
static int         g_dlpr_shm_fd = -1;

/* ---- 原子读写 (原始 read/write + poll 超时; 设计理由见 method_mlic.c) ----
 * 超时值取环境变量 DLPR_IO_TIMEOUT_MS (默认 900000 = 15 分钟, DLPR 残差
 * 编码逐 COT 步进行, 大图单图耗时可超过 10 分钟)。 */

static int dlpr_io_timeout_ms(void)
{
    const char *s = getenv("DLPR_IO_TIMEOUT_MS");
    if (s && *s) {
        long v = atol(s);
        if (v > 0) return (int)(v > 3600000 ? 3600000 : v);
    }
    return 900000;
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

/* 管道 fd 置 FD_CLOEXEC (理由同 method_mlic.c set_cloexec) */
static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

/* -q 与 (variant, tau) 映射, 见文件头注释: q=0 无损; q>=1 近无损 tau=q */
void method_dlpr_quality_map(int quality, int *variant, int *tau)
{
    if (quality <= 0) {
        *variant = DLPR_VARIANT_LL;
        *tau = 0;
    } else {
        *variant = DLPR_VARIANT_NLL;
        *tau = quality;
        if (*tau > DLPR_TAU_MAX) *tau = DLPR_TAU_MAX;
    }
}

/* ---- init / fini ---- */

int method_dlpr_init(int quality)
{
    if (g_dlpr_pid > 0) return 0;

    int quality_in = quality;   /* 记录原始输入, 截断时告警 */
    if (quality < 0) quality = 0;
    if (quality > DLPR_TAU_MAX) quality = DLPR_TAU_MAX;
    if (quality != quality_in) {
        /* 静默截断会误导实验解读 (如 -q 9 实际跑的是 tau=5), 显式提示 */
        fprintf(stderr, "[dlpr] 警告: -q %d 超出 DLPR 支持范围 (tau=0 无损, tau=1..%d 近无损), "
                        "实际使用 tau=%d\n", quality_in, DLPR_TAU_MAX, quality);
    }
    g_dlpr_quality = quality;

    int variant, tau;
    method_dlpr_quality_map(quality, &variant, &tau);
    g_dlpr_variant = variant;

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
        fprintf(stderr, "[dlpr] pipe() 失败\n");
        return -1;
    }
    /* 子进程只应持有 dup2 后的 0/1 与共享内存 fd, 其余端点带 CLOEXEC */
    set_cloexec(pipe_to_child[0]);
    set_cloexec(pipe_to_child[1]);
    set_cloexec(pipe_from_child[0]);
    set_cloexec(pipe_from_child[1]);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[dlpr] fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]); close(pipe_to_child[1]);
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        freopen("/tmp/dlpr_stderr.log", "w", stderr);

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
        fprintf(stderr, "[dlpr] fdopen() 失败\n");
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
        fprintf(stderr, "[dlpr] Python 就绪信号异常: 0x%02x\n", ready);
        method_dlpr_fini();
        return -1;
    }

    printf("[dlpr] DLPR 模型加载完成 (variant=%d, shm=%s)\n",
           g_dlpr_variant, g_dlpr_shm ? "on" : "off");
    return 0;
}

/* 内部: 关闭管道并回收子进程 (设计理由见 method_mlic.c mlic_teardown) */
static void dlpr_teardown(int force_kill)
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
                fprintf(stderr, "[dlpr] 子进程未退出, 强制终止 (pid=%d)\n",
                        (int)g_dlpr_pid);
                kill(g_dlpr_pid, SIGKILL);
                waitpid(g_dlpr_pid, NULL, 0);
            }
        }
        g_dlpr_pid = 0;
    }
    if (g_dlpr_shm) { munmap(g_dlpr_shm, DLPR_SHM_SIZE); g_dlpr_shm = NULL; }
    if (g_dlpr_shm_fd >= 0) { close(g_dlpr_shm_fd); g_dlpr_shm_fd = -1; }
    printf("[dlpr] Python 子进程已终止\n");
}

void method_dlpr_fini(void)
{
    dlpr_teardown(0);
}

/* 协议故障 (超时 / EOF / 写失败): 打日志并拆掉子进程, 下次 process 自动重启 */
static int dlpr_abort(const char *path, const char *why)
{
    fprintf(stderr, "[dlpr] %s: %s (子进程已终止, 下次调用自动重启)\n", why, path);
    dlpr_teardown(1);
    return -1;
}

/* ---- process ---- */

int method_dlpr_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* 子进程若已被拆掉 (协议故障后 / 首次调用), 这里自动重启 */
    if (g_dlpr_pid <= 0) {
        if (method_dlpr_init(g_dlpr_quality) != 0) {
            fprintf(stderr, "[dlpr] 子进程重启失败: %s\n", item->filepath);
            return -1;
        }
    }
    if (!g_dlpr_wr || !g_dlpr_rd) {
        fprintf(stderr, "[dlpr] 子进程未启动\n");
        return -1;
    }

    if (item->dec_w == 0 || item->dec_h == 0 || !item->dec_data) {
        DPRINTF("[dlpr] 跳过 (无解码数据): %s\n", item->filepath);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    int jpeg_q = 75;
    /* PNG 模式输入不是 JPEG, estimate_jpeg_quality 里的 libjpeg 头解析
     * 会触发默认 error_exit 直接杀进程; PNG 无 JPEG 质量可言, 跳过估计 */
    if (!is_png_bytes(item->raw_data, item->raw_size))
        estimate_jpeg_quality(item->raw_data, item->raw_size, &jpeg_q);

    int w = item->dec_w;
    int h = item->dec_h;
    size_t rgb_len = (size_t)w * h * 3;

    /* 质量等级 → (variant, tau) */
    int variant, tau;
    method_dlpr_quality_map(g_dlpr_quality, &variant, &tau);
    uint8_t tau_b = (uint8_t)tau;

    DPRINTF("[dlpr] 压缩: %s (%dx%d, jpeg_q=%d, variant=%d, tau=%d)\n",
            item->filepath, w, h, jpeg_q, variant, tau);

    pthread_mutex_lock(&g_dlpr_mutex);

    /* RGB 走共享内存, 管道只传控制消息; 图超过 shm 容量则回退纯管道 */
    int use_shm = (g_dlpr_shm != NULL && rgb_len <= (size_t)DLPR_SHM_SIZE);
    if (use_shm)
        memcpy(g_dlpr_shm, item->dec_data, rgb_len);

    uint8_t op = use_shm ? DLPR_OP_COMPRESS_SHM : DLPR_OP_COMPRESS;
    uint32_t w_le = (uint32_t)w;
    uint32_t h_le = (uint32_t)h;
    if (write_exact(g_dlpr_wr, &op, 1) != 0 ||
        write_exact(g_dlpr_wr, &w_le, 4) != 0 ||
        write_exact(g_dlpr_wr, &h_le, 4) != 0 ||
        write_exact(g_dlpr_wr, &tau_b, 1) != 0 ||
        (!use_shm && write_exact(g_dlpr_wr, item->dec_data, rgb_len) != 0)) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_abort(item->filepath, "写入压缩请求失败");
    }

    uint8_t status;
    uint16_t orig_w, orig_h;
    if (read_exact(g_dlpr_rd, &status, 1) != 0 ||
        read_exact(g_dlpr_rd, &orig_w, 2) != 0 ||
        read_exact(g_dlpr_rd, &orig_h, 2) != 0) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_abort(item->filepath, "读取压缩状态失败");
    }

    if (status != DLPR_OK_BYTE) {
        fprintf(stderr, "[dlpr] 压缩失败: %s (status=0x%02x)\n",
                item->filepath, status);
        pthread_mutex_unlock(&g_dlpr_mutex);
        return -1;
    }

    uint32_t payload_len;
    if (read_exact(g_dlpr_rd, &payload_len, 4) != 0) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_abort(item->filepath, "读取压缩长度失败");
    }

    /* 构造 .dlpr 文件: header(17) + payload + jpeg_head */
    size_t head_len_reserve = item->jpeg_head ? item->jpeg_head_len : 0;
    size_t total = DLPR_HEADER_SIZE + (size_t)payload_len + head_len_reserve;
    uint8_t *dlpr_data = g_malloc(total);
    if (!dlpr_data) {
        pthread_mutex_unlock(&g_dlpr_mutex);
        return -1;
    }

    uint32_t magic = DLPR_MAGIC;
    memcpy(dlpr_data, &magic, 4);
    dlpr_data[4] = (uint8_t)variant;            /* 1=ll, 2=nll */
    dlpr_data[5] = tau_b;                       /* 近无损误差界 tau */
    memset(dlpr_data + 6, 0, 2);                /* reserved */
    dlpr_data[8] = (uint8_t)jpeg_q;             /* original JPEG quality */
    memcpy(dlpr_data + 9,  &orig_w, 2);
    memcpy(dlpr_data + 11, &orig_h, 2);
    memcpy(dlpr_data + 13, &payload_len, 4);

    if (read_exact(g_dlpr_rd, dlpr_data + DLPR_HEADER_SIZE, payload_len) != 0) {
        g_free(dlpr_data);
        pthread_mutex_unlock(&g_dlpr_mutex);
        return dlpr_abort(item->filepath, "读取压缩 payload 失败");
    }

    /* 附加原始 JPEG 头 (SOI~SOS, 含量化表/采样因子), 供恢复端精确重编码 */
    size_t head_len = 0;
    if (item->jpeg_head && item->jpeg_head_len > 0) {
        head_len = item->jpeg_head_len;
        if (DLPR_HEADER_SIZE + (size_t)payload_len + head_len <= total) {
            memcpy(dlpr_data + DLPR_HEADER_SIZE + payload_len,
                   item->jpeg_head, head_len);
        } else {
            head_len = 0;   /* 防御: 不应发生 */
        }
    }

    pthread_mutex_unlock(&g_dlpr_mutex);

    /* 反压缩回退: .dlpr 不小于原 JPEG 时放弃压缩结果, 保留原 JPEG
     * (cmp_data 置空 → pipe_write 复制原文件、计 fallback_images、
     *  output_total 记原大小; 与 naive/jxl 的"未减小则回退"口径一致)。
     * 恢复端对应: method_dlpr_restore 对 JPEG 魔数输入直接透传 */
    if (total >= item->orig_size) {
        DPRINTF("[dlpr] %s: 反压缩 (%zu bytes >= 原图 %zu bytes), 回退保留原%s\n",
                item->filepath, total, item->orig_size,
                is_png_bytes(item->raw_data, item->raw_size) ? "PNG" : "JPEG");
        g_free(dlpr_data);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        /* 回退保留原文件: JPEG 输入保留 .jpg, PNG 模式输入保留 .png */
        set_output_path_ext(item,
                is_png_bytes(item->raw_data, item->raw_size) ? ".png" : ".jpg");
        return 0;
    }

    item->cmp_data = dlpr_data;
    item->cmp_len  = total;

    DPRINTF("[dlpr] 压缩完成: %s (%zu bytes, %.1f%%, jpeg_q=%d, tau=%d)\n",
            item->filepath, item->cmp_len,
            100.0 * (double)item->cmp_len / (double)item->orig_size, jpeg_q, tau);

set_output_path:
    /* 输出文件名: <原名>.dlpr (保留子目录结构) */
    set_output_path_ext(item, ".dlpr");

    return 0;
}
