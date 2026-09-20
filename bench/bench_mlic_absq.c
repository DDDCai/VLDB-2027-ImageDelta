/**
 * bench_mlic_absq.c - MLIC 压缩的 "恢复像素绝对误差 < Q" 接受判定实验 (YCbCr 口径)
 *
 * 语义 (逐原图单文件, 无跨图状态; 压缩与解压同进程同源):
 *   1. 读原 JPEG → 解码出 RGB 像素 (jpeg_decode_to_rgb, 与压缩端
 *      pipe_decode 的像素重建位级一致), 即 mlic 方法的模型输入;
 *   2. method_mlic_process 压缩 (Python 子进程 + MLIC++ 模型);
 *   3. method_mlic_restore_process 解压 (与恢复端同源), 取 "重编码前" 的
 *      内存还原像素 (method_mlic_restore_set_keep_rgb/get_kept_rgb) ——
 *      恢复端之后还会做一次 JPEG 编码造成二次损失, 判定绝不能在重编码后
 *      的 jpg 上做 (与 abs_delta 实验口径一致);
 *   4. 两侧 RGB 都按 JPEG 编码器的 RGB→YCbCr 转换 (libjpeg-turbo
 *      jccolor.c 的定点表, 与 jpeg_encode_from_rgb 同源) 转成 YCbCr,
 *      再逐平面逐像素比较 |Δ| (色度为全分辨率, 不做二次色度下采样);
 *   5. 判定 (-P 选口径, 默认 all): 该口径下的全图最大绝对误差 max|Δ| 严格
 *      小于 Q → 接受 (.mlic 落盘); 否则放弃本次压缩 (不写 .mlic, 保留原
 *      jpg)。只要有一个像素不满足即放弃。
 *
 * 实验目的: 强制绝对误差上界 Q 后观察压缩率 —— 混合流大小 =
 *   被接受图的 .mlic 大小和 + 被放弃图的原 jpg 大小和, 压缩率 =
 *   混合流 / 原 jpg 总大小; 与全量硬压缩 (mlic_only_rate) 对比即可看出
 *   质量保证的代价。
 *
 * 输出:
 *   -c csv:  逐图明细 rel,w,h,orig_bytes,mlic_bytes,
 *            max_abs_y,max_abs_cb,max_abs_cr,max_abs_all
 *            (四个平面口径的最大 |Δ| 均与 Q 无关, 由它可离线推算任意 Q、
 *             任意口径的接受情况, 看到不同 Q 下压缩率的权衡;
 *             max_abs_all = 三平面合并, csv 供 exp_scripts/abs_level 分析)
 *   -s 文件: 本次判定汇总 (key=value): 口径, 接受/放弃图数, 混合流压缩率,
 *            被接受子集压缩率, 判定口径下 max|Δ| 按图分布等
 *   -o 目录: 被接受图的 .mlic (保留数据集相对子目录结构)
 *
 * 用法:
 *   bin/bench_mlic_absq -d <数据集目录|单个jpg> -Q <阈值> \
 *       [-P <y|cb|cr|all>] [-q <模型质量1-6>] [-o <输出目录>] \
 *       [-c <逐图csv>] [-s <汇总文件>] [-w <预热遍数>] [-n <条数上限>] [-r]
 *
 * 长跑健壮性:
 *   - MLIC 子进程 I/O 全部走 poll 超时 (环境变量 MLIC_IO_TIMEOUT_MS, 默认
 *     10 分钟): 超时/EOF/写失败会终止子进程并打日志, 下次调用自动重启,
 *     该图计为 fail 而不会让整轮卡死;
 *   - -r 断点续跑: 复用 -c CSV 里已完成的图 (统计一起累积), 只处理剩余,
 *     适合被中断/被 kill 后继续; 环境变量 MLIC_PROTO_DEBUG=1 打印协议轨迹
 *
 * 说明:
 *   - 判据严格小于 (max|Δ| < Q), 故 Q=1 表示要求四舍五入前完全无差;
 *     |Δ| ∈ [0,255]
 *   - -P 口径: y = 亮度 (同 compass 的 y_), cb/cr = 色度, all = 三平面
 *     合并 (任一平面任一像素越界即放弃, 最严)
 *   - 逐图失败 (压缩/解压/解码失败) 计入 images_fail 并从统计中剔除,
 *     不影响其余样本; 仅当全部失败 (无任何有效样本) 时进程以非 0 退出
 *     (实验脚本 set -e 感知)
 *   - MLIC++ 子进程在循环之前启动 (模型加载不计入单图统计)
 *   - 全部 .mlic 均出自本 bench 同一压缩路径, 与 recompress CLI 的
 *     -m mlic 产物逐字节一致, 可用于校验/复用
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include "recompress.h"
#include "omp_threads.h"
#include "bench_common.h"

#define ABSQ_MAX_Q      255
#define ABSQ_HIST_LEN   (ABSQ_MAX_Q + 2)   /* 末桶兜底 (理论不可达) */

/* ---- 判定口径 (-P): 选哪一/哪些平面参与 "max|Δ| < Q" 判定 ---- */
typedef enum {
    ABSQ_PLANE_Y = 0,    /* 亮度 Y */
    ABSQ_PLANE_CB,       /* 色度 Cb */
    ABSQ_PLANE_CR,       /* 色度 Cr */
    ABSQ_PLANE_ALL,      /* Y+Cb+Cr 三平面合并 (任一越界即放弃) */
    ABSQ_PLANE_N
} absq_plane_t;

static const char *const ABSQ_PLANE_NAMES[ABSQ_PLANE_N] = { "y", "cb", "cr", "all" };
static const char *const ABSQ_PLANE_DESC[ABSQ_PLANE_N] = {
    "Y 平面", "Cb 平面", "Cr 平面", "Y+Cb+Cr 三平面合并"
};

/* ---- 全局配置 (main 解析) ---- */
static int         g_q       = 0;                 /* -Q 判定阈值 (严格小于) */
static absq_plane_t g_plane  = ABSQ_PLANE_ALL;    /* -P 判定口径 */
static int         g_quality = 6;                 /* -q 模型质量 */
static const char *g_out_dir = NULL;              /* -o 输出目录 (NULL = 不写 .mlic) */
static FILE       *g_csvf    = NULL;              /* -c 逐图 CSV */

/* ---- 统计 ---- */
static size_t   g_total = 0;   /* 收集到的 jpg 数 */
static size_t   g_ok    = 0;   /* 压缩+解压+比较成功 */
static size_t   g_fail  = 0;   /* 处理失败 */
static size_t   g_accept = 0;  /* 接受 (max|Δ| <= Q) */
static uint64_t g_orig_total  = 0;   /* 全部原 jpg 大小和 */
static uint64_t g_orig_accept = 0;   /* 被接受图的原 jpg 大小和 */
static uint64_t g_mlic_accept = 0;   /* 被接受图的 .mlic 大小和 */
static uint64_t g_mlic_all    = 0;   /* 全部图的 .mlic 大小和 (仅参照) */
static uint64_t g_hist[ABSQ_HIST_LEN];   /* 按图 max|Δ| 直方图 (成功图) */

/* 按图 max|Δ| 样本 (箱线图用; 按 jpg 总数预分配) */
static double *g_s_max = NULL;
static size_t  g_ns    = 0;

/* 断点续跑: 逐条目标记 (1 = 已在 CSV 中, 跳过) 与复用行数 */
static uint8_t *g_done = NULL;
static size_t   g_resumed_rows = 0;

/* 分阶段累计耗时 (ms, 单图口径; 供分析瓶颈) */
static double g_t_decode_orig = 0;   /* 原图 DCT+像素重建 */
static double g_t_compress    = 0;   /* MLIC 压缩 */
static double g_t_restore     = 0;   /* MLIC 解压 + 还原 jpg 解码 */
static double g_t_compare     = 0;   /* RGB→YCbCr + 逐平面比较 + 判定 */

/* ============================================================
 *  RGB → YCbCr (逐行移植 libjpeg-turbo 1.5.2 jccolor.c rgb_ycc_convert)
 *
 *  jpeg_encode_from_rgb (恢复端重编码) 设 in_color_space=JCS_RGB 后, libjpeg
 *  内部即用该定点表完成 RGB→YCbCr, 因此本 bench 的 |Δ| 统计口径与 JPEG
 *  编码器的色彩空间一致, 也与 abs_delta 实验 (mlic_abs_delta.py) 逐位一致:
 *    SCALEBITS = 16, ONE_HALF = 1<<15, CBCR_OFFSET = 128<<16,
 *    FIX(x) = (int32)(x * 65536 + 0.5)
 *    tY_r[i] = FIX(0.29900)*i    tY_g[i] = FIX(0.58700)*i
 *    tY_b[i] = FIX(0.11400)*i + ONE_HALF
 *    tCb_r[i] = -FIX(0.16874)*i  tCb_g[i] = -FIX(0.33126)*i
 *    tCb_b[i] = FIX(0.5)*i + CBCR_OFFSET + ONE_HALF - 1   (亦作 tCr_r)
 *    tCr_g[i] = -FIX(0.41869)*i  tCr_b[i] = -FIX(0.08131)*i
 *    Y  = (tY_r[r]  + tY_g[g]  + tY_b[b])  >> 16
 *    Cb = (tCb_r[r] + tCb_g[g] + tCb_b[b]) >> 16
 *    Cr = (tCb_b[r] + tCr_g[g] + tCr_b[b]) >> 16
 *  色度为全分辨率 (与模型输入 RGB 同分辨率的上采样域), 不做二次下采样。
 * ============================================================ */
#define YCC_SCALEBITS   16
#define YCC_ONE_HALF    ((int32_t)1 << (YCC_SCALEBITS - 1))
#define YCC_CBCR_OFFSET ((int32_t)128 << YCC_SCALEBITS)
#define YCC_FIX(x)      ((int32_t)((x) * (double)(1L << YCC_SCALEBITS) + 0.5))

typedef struct {
    int32_t ty_r[256], ty_g[256], ty_b[256];
    int32_t tcb_r[256], tcb_g[256], tcb_b[256];   /* tcb_b 亦作 tcr_r */
    int32_t tcr_g[256], tcr_b[256];
} ycc_tab_t;

static ycc_tab_t g_ycc;

static void ycc_tab_init(void)
{
    for (int i = 0; i < 256; i++) {
        g_ycc.ty_r[i]  = YCC_FIX(0.29900) * i;
        g_ycc.ty_g[i]  = YCC_FIX(0.58700) * i;
        g_ycc.ty_b[i]  = YCC_FIX(0.11400) * i + YCC_ONE_HALF;
        g_ycc.tcb_r[i] = -YCC_FIX(0.16874) * i;
        g_ycc.tcb_g[i] = -YCC_FIX(0.33126) * i;
        g_ycc.tcb_b[i] = YCC_FIX(0.50000) * i + YCC_CBCR_OFFSET + YCC_ONE_HALF - 1;
        g_ycc.tcr_g[i] = -YCC_FIX(0.41869) * i;
        g_ycc.tcr_b[i] = -YCC_FIX(0.08131) * i;
    }
}

/* 一个 RGB 像素 → Y/Cb/Cr (int, 值域 [0,255]), 与 libjpeg 编码器逐位一致。
 * 末端 (uint8_t) 强转: fudge factor 保证结果本就在 [0,255], 该转换与
 * abs_delta 统计脚本 (numpy uint8 赋值) 的溢出行为也保持一致。 */
static inline void rgb_px_to_ycbcr(const uint8_t *px, int *y, int *cb, int *cr)
{
    const int32_t r = px[0], g = px[1], b = px[2];
    *y  = (int)(uint8_t)((g_ycc.ty_r[r]  + g_ycc.ty_g[g]  + g_ycc.ty_b[b])
                         >> YCC_SCALEBITS);
    *cb = (int)(uint8_t)((g_ycc.tcb_r[r] + g_ycc.tcb_g[g] + g_ycc.tcb_b[b])
                         >> YCC_SCALEBITS);
    *cr = (int)(uint8_t)((g_ycc.tcb_b[r] + g_ycc.tcr_g[g] + g_ycc.tcr_b[b])
                         >> YCC_SCALEBITS);
}

/* ============================================================
 *  断点续跑: 解析已有 per_image.csv, 累积其统计并标记已完成条目
 *  - 表头不匹配 (旧格式) 时放弃续跑 (返回 0, 调用方按全新运行处理)
 *  - 统计量均为 Q 无关量 (四平面 max|Δ|/大小) + 当前 -P/-Q 口径下的接受数;
 *    换口径/换 Q 时接受数需与本次一致, 否则以 CSV 离线推导为准
 * ============================================================ */
static size_t resume_from_csv(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[BENCH_PATH_MAX * 4];
    if (!fgets(line, sizeof(line), f) || strncmp(line, "rel,", 4) != 0) {
        fclose(f);
        return 0;
    }
    g_done = g_malloc0(bench_nents);
    if (!g_done) { fclose(f); return 0; }

    size_t n = 0;
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (!line[0]) continue;

        char *rel = line;
        char *p = strchr(line, ',');
        if (!p) continue;
        *p++ = '\0';

        long v[8];                       /* w,h,orig,mlic,y,cb,cr,all */
        int k = 0;
        while (k < 8 && p) {
            char *next = strchr(p, ',');
            if (next) *next = '\0';
            v[k++] = atol(p);
            p = next ? next + 1 : NULL;
        }
        if (k < 8) continue;

        size_t idx = bench_nents;
        for (size_t i = 0; i < bench_nents; i++) {
            if (!g_done[i] && strcmp(bench_ents[i].rel, rel) == 0) { idx = i; break; }
        }
        if (idx == bench_nents) continue;    /* 不在本次集合内 (数据集/限制变了) */

        g_done[idx] = 1;
        n++;

        int mx[3] = { (int)v[4], (int)v[5], (int)v[6] };
        int max_all = (int)v[7];
        int max_gate = (g_plane == ABSQ_PLANE_ALL) ? max_all : mx[(int)g_plane];

        g_ok++;
        g_orig_total += (uint64_t)v[2];
        g_mlic_all   += (uint64_t)v[3];
        g_hist[max_gate]++;
        if (g_s_max && g_ns < g_total) g_s_max[g_ns++] = (double)max_gate;
        if (max_gate < g_q) {
            g_accept++;
            g_orig_accept += (uint64_t)v[2];
            g_mlic_accept += (uint64_t)v[3];
        }
    }
    fclose(f);
    return n;
}

/* ============================================================
 *  写 .mlic (扩展名替换为 .mlic, 保留 rel 子目录结构)
 * ============================================================ */
static int write_mlic(const char *rel, const uint8_t *data, size_t len)
{
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    size_t slen = (dot && (strcasecmp(dot, ".jpg") == 0 ||
                           strcasecmp(dot, ".jpeg") == 0))
                  ? (size_t)(dot - rel) : rlen;
    if (slen == 0 || slen >= BENCH_PATH_MAX) return -1;

    char out_path[BENCH_PATH_MAX * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%.*s.mlic",
                     g_out_dir, (int)slen, rel);
    if (n < 0 || (size_t)n >= sizeof(out_path)) return -1;

    char dir[BENCH_PATH_MAX * 2];
    snprintf(dir, sizeof(dir), "%s", out_path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (ensure_dir_exists(dir) != 0) return -1;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[bench] 无法创建 .mlic: %s\n", out_path);
        return -1;
    }
    size_t written = fwrite(data, 1, len, fp);
    fclose(fp);
    if (written != len) {
        fprintf(stderr, "[bench] .mlic 写入不完整: %s (%zu/%zu)\n",
                out_path, written, len);
        return -1;
    }
    return 0;
}

/* ============================================================
 *  按图 max|Δ| 直方图 (值域 [0,255] 整数)
 *  0 基秩查表 + 线性插值 (numpy type-7 等价)
 * ============================================================ */
static uint64_t absq_hist_n(void)
{
    uint64_t n = 0;
    for (int v = 0; v < ABSQ_HIST_LEN; v++) n += g_hist[v];
    return n;
}

static int absq_hist_value_at_rank(uint64_t rank)
{
    uint64_t cum = 0;
    for (int v = 0; v < ABSQ_HIST_LEN; v++) {
        cum += g_hist[v];
        if (cum > rank) return v;
    }
    return ABSQ_MAX_Q;
}

static double absq_hist_pct(double qv)
{
    uint64_t n = absq_hist_n();
    if (n == 0) return 0.0;
    if (n == 1) return (double)absq_hist_value_at_rank(0);
    double pos = (double)(n - 1) * qv;
    uint64_t i = (uint64_t)pos;
    if (i + 1 >= n) return (double)absq_hist_value_at_rank(n - 1);
    double frac = pos - (double)i;
    double vi  = (double)absq_hist_value_at_rank(i);
    double vi1 = (double)absq_hist_value_at_rank(i + 1);
    return vi + frac * (vi1 - vi);
}

static double absq_hist_mean(void)
{
    uint64_t n = absq_hist_n(), sum = 0;
    for (int v = 0; v < ABSQ_HIST_LEN; v++)
        sum += (uint64_t)v * g_hist[v];
    return n ? (double)sum / (double)n : 0.0;
}

/* ============================================================
 *  单图处理: 压缩 → 解压 → 比较 → 判定/写盘
 *  返回 0 成功 (含放弃判定), -1 处理失败
 * ============================================================ */
static int process_one(const bench_ent_t *e)
{
    pipe_item_t *item = pipe_item_create();
    if (!item) return -1;

    if (strlen(e->abs) >= sizeof(item->filepath) ||
        strlen(e->rel) >= sizeof(item->rel_path)) {
        fprintf(stderr, "[bench] 路径超出 item 上限, 跳过: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    snprintf(item->filepath, sizeof(item->filepath), "%.*s",
             (int)sizeof(item->filepath) - 1, e->abs);
    snprintf(item->rel_path, sizeof(item->rel_path), "%.*s",
             (int)sizeof(item->rel_path) - 1, e->rel);

    /* ---- [1/5] 读原 jpg ---- */
    FILE *fp = fopen(e->abs, "rb");
    if (!fp) {
        fprintf(stderr, "[bench] 无法打开: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fprintf(stderr, "[bench] 文件为空: %s\n", e->abs);
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    item->raw_data = g_malloc((size_t)fsize);
    if (!item->raw_data) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    if (fread(item->raw_data, 1, (size_t)fsize, fp) != (size_t)fsize) {
        fprintf(stderr, "[bench] 读取不完整: %s\n", e->abs);
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    fclose(fp);
    item->raw_size  = (size_t)fsize;
    item->orig_size = (size_t)fsize;

    /* ---- [2/5] 解码: 走压缩端同一 pipe_decode 两阶段 (dct → rgb) ---- */
    double ph0 = bench_now_ms();
    pipe_decode_dct_process(item);     /* 熵解码 + JPEG 头提取 */
    pipe_decode_pixel_process(item);   /* 头 + DCT → RGB (dec_data) */
    g_t_decode_orig += bench_now_ms() - ph0;
    if (!item->dec_data || item->dec_w <= 0 || item->dec_h <= 0) {
        fprintf(stderr, "[bench] 原图解码失败: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    /* 原图像素深拷贝一份 (item->dec_data 由 item 生命周期管理, 供后续比较) */
    int ow = item->dec_w, oh = item->dec_h;
    uint8_t *orig_rgb = g_malloc((size_t)ow * (size_t)oh * 3);
    int rc = -1;
    if (!orig_rgb) {
        pipe_item_destroy(item);
        return -1;
    }
    memcpy(orig_rgb, item->dec_data, (size_t)ow * (size_t)oh * 3);

    /* ---- [3/5] MLIC 压缩 ---- */
    ph0 = bench_now_ms();
    if (method_mlic_process(item) != 0 || !item->cmp_data || item->cmp_len == 0) {
        fprintf(stderr, "[bench] MLIC 压缩失败: %s\n", e->abs);
        goto out_free_rgb;
    }
    g_t_compress += bench_now_ms() - ph0;
    size_t mlic_len = item->cmp_len;

    /* ---- [4/5] MLIC 解压 (恢复端同一路径, 得到重编码前 jpg 字节) ----
     * 解压入口读 raw_data; 用 .mlic (cmp_data) 换出已无用的原 jpg */
    if (mlic_len < sizeof(uint32_t) || memcmp(item->cmp_data, "MLIC", 4) != 0) {
        fprintf(stderr, "[bench] 压缩产物头部非法: %s\n", e->abs);
        goto out_free_rgb;
    }
    g_free(item->raw_data);
    item->raw_data = item->cmp_data;
    item->raw_size = item->cmp_len;
    item->cmp_data = NULL;
    item->cmp_len  = 0;

    ph0 = bench_now_ms();
    if (method_mlic_restore_process(item) != 0 ||
        !item->cmp_data || item->cmp_len == 0) {
        fprintf(stderr, "[bench] MLIC 解压失败: %s\n", e->abs);
        goto out_free_rgb;
    }

    /* 取 "重编码前" 的全尺寸内存还原像素 (method_mlic_restore_set_keep_rgb(1),
     * 与 abs_delta 统计口径一致 —— 绝不用重编码后的 jpg 判, 那会多一层损失)。
     * 返回的是模型输出的 pad_w x pad_h 全尺寸缓冲, 只有左上 orig 区域属于图像。 */
    const uint8_t *res_full = NULL;
    int rw = 0, rh = 0;
    if (method_mlic_restore_get_kept_rgb(&res_full, &rw, &rh) != 0 || !res_full) {
        fprintf(stderr, "[bench] 未取到重编码前还原像素: %s\n", e->abs);
        goto out_free_rgb;
    }
    g_t_restore += bench_now_ms() - ph0;

    if (rw < ow || rh < oh) {
        fprintf(stderr, "[bench] 还原尺寸异常 (还原 %dx%d vs 原图 %dx%d): %s\n",
                rw, rh, ow, oh, e->abs);
        goto out_free_rgb;
    }

    /* ---- [5/5] RGB→YCbCr → 逐平面 max|Δ| → 按 Q 严格小于判定 ----
     * 只在原尺寸区域 (ow x oh) 比较: res_full 为 pad_w x pad_h 全尺寸, 行步长
     * rw; 填充区域不属于图像, 不参与统计。 */
    {
        ph0 = bench_now_ms();
        int mx[3] = { 0, 0, 0 };   /* Y / Cb / Cr 各自最大 |Δ| */
        const uint8_t *ra = res_full;
        const uint8_t *rb = orig_rgb;
        for (int y = 0; y < oh; y++) {
            const uint8_t *pa = ra;
            const uint8_t *pb = rb;
            for (int x = 0; x < ow; x++, pa += 3, pb += 3) {
                int ay, acb, acr, by, bcb, bcr;
                rgb_px_to_ycbcr(pa, &ay, &acb, &acr);
                rgb_px_to_ycbcr(pb, &by, &bcb, &bcr);
                int dy  = ay  > by  ? ay  - by  : by  - ay;
                int dcb = acb > bcb ? acb - bcb : bcb - acb;
                int dcr = acr > bcr ? acr - bcr : bcr - acr;
                if (dy  > mx[0]) mx[0] = dy;
                if (dcb > mx[1]) mx[1] = dcb;
                if (dcr > mx[2]) mx[2] = dcr;
            }
            ra += (size_t)rw * 3;
            rb += (size_t)ow * 3;
        }

        int max_all = mx[0] > mx[1] ? mx[0] : mx[1];
        if (mx[2] > max_all) max_all = mx[2];
        /* 判定口径: 单平面取该平面, all 取三平面合并 (最严) */
        int max_gate = (g_plane == ABSQ_PLANE_ALL) ? max_all : mx[(int)g_plane];

        g_orig_total += (uint64_t)fsize;
        g_mlic_all   += (uint64_t)mlic_len;
        g_hist[max_gate]++;      /* 判定口径下的按图 max|Δ| 直方图 */
        if (g_s_max && g_ns < g_total) g_s_max[g_ns++] = (double)max_gate;

        if (max_gate < g_q) {    /* 严格小于: 任一像素不满足即放弃 */
            g_accept++;
            g_orig_accept += (uint64_t)fsize;
            g_mlic_accept += (uint64_t)mlic_len;
            /* .mlic 字节: item->raw_data (raw_size) 即压缩产物本体 */
            if (g_out_dir &&
                write_mlic(e->rel, item->raw_data, item->raw_size) != 0) {
                fprintf(stderr, "[bench] .mlic 写盘失败: %s\n", e->abs);
                goto out_free_rgb;
            }
        }

        if (g_csvf) {
            fprintf(g_csvf, "%s,%d,%d,%ld,%zu,%d,%d,%d,%d\n",
                    e->rel, ow, oh, fsize, mlic_len,
                    mx[0], mx[1], mx[2], max_all);
        }
        g_t_compare += bench_now_ms() - ph0;
        rc = 0;
    }

out_free_rgb:
    free(orig_rgb);
    pipe_item_destroy(item);
    return rc;
}

/* ============================================================
 *  summary 写出: key=value
 * ============================================================ */
static int save_summary(const char *path, double wall_s)
{
    size_t reject = g_ok - g_accept;
    uint64_t stream = g_mlic_accept + (g_orig_total - g_orig_accept);

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_mlic_absq 绝对误差上界 Q=%d (严格小于) 下的 MLIC 压缩接受统计\n",
            g_q);
    fprintf(f, "# 判定: 重编码前还原像素 vs 原图, 两侧 RGB 均按 JPEG 编码器\n");
    fprintf(f, "#       (libjpeg jccolor.c 定点表) 转 YCbCr 后逐平面比较;\n");
    fprintf(f, "#       判定口径 %s (%s), 全图 max|Δ| < %d 接受,\n",
            ABSQ_PLANE_NAMES[g_plane], ABSQ_PLANE_DESC[g_plane], g_q);
    fprintf(f, "#       否则放弃本次压缩 (保留原 jpg); |Δ| ∈ [0,255]\n");
    fprintf(f, "method=mlic\n");
    fprintf(f, "model_quality=%d\n", g_quality);
    fprintf(f, "gate_plane=%s\n", ABSQ_PLANE_NAMES[g_plane]);
    fprintf(f, "q_threshold=%d\n", g_q);
    fprintf(f, "images_total=%zu\n", g_total);
    fprintf(f, "images_ok=%zu\n", g_ok);
    fprintf(f, "images_fail=%zu\n", g_fail);
    fprintf(f, "resumed_rows=%zu\n", g_resumed_rows);   /* 续跑复用的历史行数 */
    fprintf(f, "accept=%zu\n", g_accept);
    fprintf(f, "reject=%zu\n", reject);
    fprintf(f, "accept_ratio=%.8f\n",
            g_ok ? (double)g_accept / (double)g_ok : 0.0);
    fprintf(f, "orig_total_bytes=%llu\n", (unsigned long long)g_orig_total);
    fprintf(f, "mlic_total_bytes=%llu\n", (unsigned long long)g_mlic_all);
    fprintf(f, "orig_accept_bytes=%llu\n", (unsigned long long)g_orig_accept);
    fprintf(f, "mlic_accept_bytes=%llu\n", (unsigned long long)g_mlic_accept);
    /* 口径 1: 混合流 = 接受的 .mlic + 放弃的原 jpg, 除以原 jpg 总大小 */
    fprintf(f, "total_stream_bytes=%llu\n", (unsigned long long)stream);
    fprintf(f, "rate=%.8f\n",
            g_orig_total ? (double)stream / (double)g_orig_total : 0.0);
    fprintf(f, "compress_ratio=%.8f\n",
            stream ? (double)g_orig_total / (double)stream : 0.0);
    /* 口径 2: 被接受子集单独压缩率 (mlic / 其原 jpg) */
    fprintf(f, "accept_only_rate=%.8f\n",
            g_orig_accept ? (double)g_mlic_accept / (double)g_orig_accept : 0.0);
    /* 口径 3: 全量硬压缩 (无判定), 仅参照 */
    fprintf(f, "mlic_only_rate=%.8f\n",
            g_orig_total ? (double)g_mlic_all / (double)g_orig_total : 0.0);
    /* 判定口径下 max|Δ| 的按图分布 (全部成功图, 与 Q 无关) */
    fprintf(f, "# [按图 max|Δ| 分布 (判定口径 %s, 全部成功图, 与 Q 无关)]\n",
            ABSQ_PLANE_NAMES[g_plane]);
    fprintf(f, "img_count=%zu\n", g_ok);
    fprintf(f, "img_max_mean=%.6f\n", absq_hist_mean());
    fprintf(f, "img_max_min=%.0f\n", (double)absq_hist_value_at_rank(0));
    fprintf(f, "img_max_p50=%.4f\n", absq_hist_pct(0.50));
    fprintf(f, "img_max_p90=%.4f\n", absq_hist_pct(0.90));
    fprintf(f, "img_max_p99=%.4f\n", absq_hist_pct(0.99));
    {
        size_t last = 0;
        for (int v = 0; v < ABSQ_HIST_LEN; v++)
            if (g_hist[v]) last = (size_t)v;
        fprintf(f, "img_max_max=%.0f\n", (double)last);
    }
    /* 按图 max|Δ| 箱线图 (bench_common; 与直方图口径互为校验) */
    if (g_ns > 0) {
        bench_box_t b;
        if (bench_box_compute(g_s_max, g_ns, &b) == 0) {
            fprintf(f, "# [按图 max|Δ| 箱线图]\n");
            bench_box_save_block(f, &b, "box_img_max_", 0, wall_s);
            bench_box_free(&b);
        }
    }
    fprintf(f, "wall_s=%.2f\n", wall_s);
    fclose(f);
    return 0;
}

static void usage(void)
{
    printf("用法: bin/bench_mlic_absq -d <数据集目录|单个jpg> -Q <阈值> "
           "[-q <模型质量1-6>]\n"
           "          [-o <输出目录>] [-c <逐图csv>] [-s <汇总文件>] "
           "[-w <预热遍数>] [-n <条数上限>] [-r]\n"
           "  逐图: MLIC 压缩 → 解压出重编码前还原像素 → 两侧 RGB→YCbCr → 逐平面比较;\n"
           "  判定 max|Δ| < Q (严格小于): 接受写 <o>/<rel>.mlic, 否则放弃本次压缩\n"
           "  -P 口径: y|cb|cr|all (默认 all = 三平面合并, 最严); |Δ| ∈ [0,255]\n"
           "  -r 断点续跑: 复用 -c CSV 中已完成的图 (需表头一致), 只处理剩余图\n"
           "  (MLIC 子进程异常/超时会自动拆掉并在下次调用重启, 不会卡死整轮)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *csv = NULL, *sum = NULL, *out = NULL;
    int have_q = 0, warm = 0, limit = 0, resume = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--resume") == 0)
            resume = 1;
        else if (strcmp(argv[i], "-Q") == 0 && i + 1 < argc) {
            g_q = atoi(argv[++i]);
            have_q = 1;
        }
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) g_quality = atoi(argv[++i]);
        else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc) {
            const char *pname = argv[++i];
            int found = 0;
            for (int k = 0; k < ABSQ_PLANE_N; k++) {
                if (strcmp(pname, ABSQ_PLANE_NAMES[k]) == 0) {
                    g_plane = (absq_plane_t)k;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                fprintf(stderr, "[bench] 未知判定口径: %s (可选 y|cb|cr|all)\n",
                        pname);
                return 1;
            }
        }
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) limit = atoi(argv[++i]);
        else usage();
    }
    if (!input || !have_q || warm < 0 || limit < 0) usage();
    if (g_q < 0 || g_q > ABSQ_MAX_Q) {
        fprintf(stderr, "[bench] 阈值超出 [0,%d]: %d\n", ABSQ_MAX_Q, g_q);
        return 1;
    }
    if (g_quality < 1 || g_quality > 6) {
        fprintf(stderr, "[bench] 模型质量必须在 1-6: %d\n", g_quality);
        return 1;
    }
    ycc_tab_init();   /* RGB→YCbCr 定点表 (与 libjpeg 编码器同源) */

    /* ---- 输入收集 ---- */
    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ".jpg") != 0 &&
            bench_push_single_file(input, ".jpeg") != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        /* 扩展名比较大小写不敏感 (bench_is_ext), 只需两趟; .JPG/.JPEG 自动覆盖 */
        bench_collect(input, "", ".jpg");
        bench_collect(input, "", ".jpeg");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    bench_sort_ents();
    if (limit > 0 && (size_t)limit < bench_nents) bench_nents = (size_t)limit;
    g_total = bench_nents;
    if (g_total == 0) {
        fprintf(stderr, "[bench] 未找到 jpg: %s\n", input);
        return 1;
    }

    printf("[bench] 方法: mlic (MLIC++), 模型质量 %d\n", g_quality);
    printf("[bench] 数据集: %s (%zu 个 jpg)\n", input, g_total);
    printf("[bench] 判定: 口径 %s (%s), 全图 max|Δ| < %d (严格小于) 才接受,"
           " 否则放弃压缩\n",
           ABSQ_PLANE_NAMES[g_plane], ABSQ_PLANE_DESC[g_plane], g_q);
    printf("[bench] 口径: 重编码前还原像素 vs 原图 (两侧 RGB→YCbCr, "
           "libjpeg 编码器定点表), 逐平面 |Δ|\n");
    if (out) printf("[bench] 接受产物: %s/<rel>.mlic\n", out);

    if (warm > 0) {
        for (int w = 0; w < warm; w++) bench_warm_tree(input);
        printf("[bench] 预热完成 (%d 遍)\n", warm);
    }

    /* ---- 解码器配置 (与 recompress pipeline_run 对 mlic 的设置一致) ---- */
    pipe_decode_init();
    pipe_decode_set_mode(1 /* needs_decode */, 0 /* decode_dct=0 → RGB */);

    /* ---- 方法初始化 (模型加载不进单图统计) ---- */
    if (method_mlic_init(g_quality) != 0) {
        fprintf(stderr, "[bench] MLIC 初始化失败 (模型质量 %d)\n", g_quality);
        return 1;
    }
    /* 让恢复端保留重编码前的内存还原像素 (与 abs_delta 统计口径一致) */
    method_mlic_restore_set_keep_rgb(1);

    /* 按图 max|Δ| 样本缓冲 (每 jpg 至多一个样本; 续跑解析也要用, 故提前分配) */
    g_s_max = malloc(g_total * sizeof(double));
    if (!g_s_max) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        method_mlic_fini();
        return 1;
    }

    if (csv) {
        size_t resumed = 0;
        if (resume) resumed = resume_from_csv(csv);
        g_csvf = fopen(csv, resumed > 0 ? "a" : "w");
        if (!g_csvf) {
            fprintf(stderr, "[bench] 逐图 CSV 打开失败: %s\n", csv);
            method_mlic_fini();
            return 1;
        }
        if (resumed > 0) {
            g_resumed_rows = resumed;
            printf("[bench] 断点续跑: 复用已有 %zu 行, 只处理剩余 %zu 张\n",
                   resumed, g_total - resumed);
        } else {
            fprintf(g_csvf, "rel,w,h,orig_bytes,mlic_bytes,"
                            "max_abs_y,max_abs_cb,max_abs_cr,max_abs_all\n");
        }
    }
    if (out) {
        g_out_dir = out;
        if (ensure_dir_exists(out) != 0) {
            fprintf(stderr, "[bench] 输出目录创建失败: %s\n", out);
            if (g_csvf) fclose(g_csvf);
            method_mlic_fini();
            return 1;
        }
    }

    /* ---- 主循环 ---- */
    double t0 = bench_now_ms();
    for (size_t i = 0; i < bench_nents; i++) {
        if ((i + 1) % 50 == 0 || i + 1 == g_total) {
            printf("[bench] 进度 %zu/%zu (%.0fs)\n",
                   i + 1, g_total, (bench_now_ms() - t0) / 1e3);
            fflush(stdout);
            /* 逐图 CSV 增量刷盘: 长跑被中断时保留已完成部分 */
            if (g_csvf) fflush(g_csvf);
        }
        if (g_done && g_done[i]) continue;      /* 续跑: 该图已处理过 */
        if (process_one(&bench_ents[i]) == 0)
            g_ok++;
        else
            g_fail++;
    }
    double wall_s = (bench_now_ms() - t0) / 1e3;

    method_mlic_fini();
    method_mlic_restore_fini();   /* 关闭恢复端 Python 子进程 */

    if (g_csvf) {
        fclose(g_csvf);
        printf("[bench] 逐图明细: %s\n", csv);
    }

    printf("[bench] 完成: ok %zu / fail %zu (总 %zu), 耗时 %.1fs%s\n",
           g_ok, g_fail, g_total, wall_s,
           g_fail > 0 ? " (失败样本已剔除, 详见 stderr)" : "");
    printf("[bench] 单图阶段均耗时 (ms): 原图解码 %.1f + 压缩 %.1f + "
           "解压 %.1f + 比较判定 %.1f = %.1f\n",
           g_ok ? g_t_decode_orig / (double)g_ok : 0.0,
           g_ok ? g_t_compress / (double)g_ok : 0.0,
           g_ok ? g_t_restore / (double)g_ok : 0.0,
           g_ok ? g_t_compare / (double)g_ok : 0.0,
           g_ok ? (g_t_decode_orig + g_t_compress + g_t_restore + g_t_compare)
                  / (double)g_ok : 0.0);

    {
        size_t reject = g_ok - g_accept;
        uint64_t stream = g_mlic_accept + (g_orig_total - g_orig_accept);
        printf("[bench] Q=%d 接受 %zu / 放弃 %zu (接受率 %.4f) | "
               "混合流压缩率 %.6f (压缩比 %.4f) | 仅接受子集 %.6f\n",
               g_q, g_accept, reject,
               g_ok ? (double)g_accept / (double)g_ok : 0.0,
               g_orig_total ? (double)stream / (double)g_orig_total : 0.0,
               stream ? (double)g_orig_total / (double)stream : 0.0,
               g_orig_accept ? (double)g_mlic_accept / (double)g_orig_accept
                             : 0.0);
    }

    if (g_ns > 0) {
        bench_box_t b;
        if (bench_box_compute(g_s_max, g_ns, &b) == 0) {
            printf("[bench] 按图 max|Δ| 箱线图 (%zu 图): 均值=%.2f 最小=%.0f "
                   "Q1=%.1f 中位=%.1f Q3=%.1f P99=%.1f 最大=%.0f\n",
                   b.count, b.mean, b.vmin, b.q1, b.median, b.q3, b.p99, b.vmax);
            bench_box_free(&b);
        }
    }

    if (sum) {
        if (save_summary(sum, wall_s) == 0)
            printf("[bench] 汇总: %s\n", sum);
    }

    free(g_s_max);
    free(g_done);
    free(bench_ents);
    /* 部分样本失败不视为整体失败 (失败数见 summary 的 images_fail);
     * 全部失败/无有效样本才算失败 (实验脚本 set -e 感知) */
    return g_ok > 0 ? 0 : 1;
}
