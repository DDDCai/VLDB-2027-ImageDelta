/**
 * restore.c - 恢复模式: 从 .cmp 差量文件恢复 JPG 图片
 *
 * 流程:
 *   1. 读取 .cmp 文件, 解析头部 (base路径 + JPEG头 + 压缩差量)
 *   2. 读取 base JPG, 解码得到 DCT 系数
 *   3. 解压差量, XOR 恢复 cur DCT 系数
 *   4. 用 JPEG 头 + 恢复的 DCT 系数重新编码为 JPG
 *
 * 输入可为目录 (递归收集全部 .cmp/.jxl, 按 mtime 新→旧排序处理) 或单个
 * .cmp/.jxl 文件 (仅恢复该图, 链上 base 照常递归重建且不落盘)。链上
 * base 以内存产物 (DCT/像素/head) 直传父层, 消除 "编码 jpg → 父层
 * 重解码" 往返; run 内维护已恢复集合: 同一 cmp 至多完整恢复一次。
 * --jxl-base 模式 (压缩端开关): base 图落盘为 JPEG-XL (.jxl), 恢复端
 * 按 base_path 扩展名自动先解码 base 再恢复 (无需任何开关)。
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/jxl_codec.h"
#include "common/jpegls_codec.h"
#include "restore/restore_common.h"
#include "restore/restore_methods.h"

/* 声明 compress_common.c 中的解压函数 */

/* ============================================================
 *  恢复单个 .cmp 文件
 * ============================================================ */

/* 链深上限 (防引用环; 正常压缩顺序保证无环, 此为防御) */
#define MAX_RESTORE_DEPTH 64

/* restore_run 保存的恢复输入目录, 供递归时从 base_path (绝对路径)
 * 推导 base 的相对路径 (输出命名用) */
static char g_restore_input_dir[MAX_PATH_LEN];

/* bench_abs_delta 统计钩子 (默认 NULL, 常规恢复零开销): 非空时每个
 * 顶层恢复请求成功后回调一次 (见 restore_single_ex 内调用点), 传参为
 * 重编码前内存还原产物与 rel 路径。给 g_restore_decode_top_pixels 时
 * DCT 产物 (compass DCT_SUB / imdedup) 已补齐 IDCT, img 恒为真实还原
 * 像素 (dct 同时保留, 仅作补充信息)。钩子只读, 不取得所有权。 */
void (*restore_stats_hook)(const char *rel_path, const image_t *img,
                           const dct_coeff_t *dct) = NULL;

/* 顶层恢复图 JPEG 编码落盘开关 (默认 1 = 常规恢复语义)。置 0 后顶层
 * 同中间图一样只产出内存产物 (enc_path = NULL), 跳过 "重编码 + 写盘"
 * ——bench_abs_delta 的统计口径本就是重编码前像素, 编码落盘纯属开销 */
int g_restore_write_top = 1;

/* bench 统一时延口径 "恢复 = 解码出像素" 的开关 (默认 0)。置 1 后,
 * 产物为 DCT 的方法 (imdedup, compass 的 DCT_SUB 路径) 在顶层恢复时于
 * 编码落盘之前把 DCT 立即 IDCT 解码为像素, 并把像素产出时刻写入
 * g_restore_pixel_ready_ms; bench 的时延样本止于该时刻 (恢复 jpg 仍按
 * g_restore_write_top 产出, 供 iqa 使用, 但其编码/落盘不计入恢复时延)。
 * compass 的 DCT_SUB 产物 (dct 模式 / auto 的无损分支) 由本文件在恢复
 * 返回后补齐 IDCT, 像素同时交给统计钩子。 */
int g_restore_decode_top_pixels = 0;

/* 最近一次顶层恢复的像素产出时刻 (CLOCK_MONOTONIC, ms; 0 = 未做) */
double g_restore_pixel_ready_ms = 0.0;

/* ============================================================
 *  bench 像素口径: DCT 产物 → 三平面像素
 *
 *  compass DCT_SUB 产物恢复端只重建 DCT 系数; 开像素口径时继续 IDCT
 *  出三平面像素 (jpeg_decode_pixels3_from_dct_coeffs, 与 JPEG 解码
 *  raw_data_out 逐位一致, 色度不上采样), 使 "恢复" 真正止于得到像素:
 *  时延样本取像素产出时刻, 像素交给统计钩子做 |Δ|/iqa。
 * ============================================================ */
static double restore_bench_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int restore_dct_to_pixels(const dct_coeff_t *dct,
                                 const uint8_t *head, size_t head_len,
                                 image_t **img_out)
{
    if (!dct || !head || head_len == 0) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, head, head_len);

    image_t *img = NULL;
    int ok = (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK &&
              jpeg_decode_pixels3_from_dct_coeffs(&cinfo, dct, &img) == 0 &&
              img != NULL);
    jpeg_destroy_decompress(&cinfo);

    if (!ok) {
        if (img) image_destroy(img);
        return -1;
    }
    *img_out = img;
    return 0;
}

static int is_cmp_file(const char *name);

/* .jxl 后缀判定 (--jxl-base 模式的 base 落盘形态) */
static int is_jxl_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".jxl") == 0);
}

/* .jls 后缀判定 (--base-codec jpegls 模式的 base 落盘形态) */
static int is_jls_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".jls") == 0);
}

/* ============================================================
 *  run 内已恢复集合 (rel_path 去重)
 *  同一 cmp 可能既被目录遍历命中, 又被差量链递归恢复; 集合保证
 *  每个 cmp 在一次 restore run 内至多完整恢复一次, 后续命中直接
 *  复用输出目录中已重建的 jpg。恢复失败不入集合, 同 run 内后续
 *  引用可重试。仅本 run 有效, run 结束销毁。
 * ============================================================ */
#define RSET_INIT_BUCKETS 1024

typedef struct rset_node {
    char *rel;
    struct rset_node *next;
} rset_node_t;

static rset_node_t **g_rset       = NULL;
static size_t         g_rset_bkts = 0;

static unsigned long rset_hash(const char *s)
{
    unsigned long h = 1469598103934665603UL;  /* FNV-1a 64-bit offset */
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211UL;                 /* FNV prime */
    }
    return h;
}

static void rset_init(void)
{
    g_rset = calloc(RSET_INIT_BUCKETS, sizeof(rset_node_t *));
    g_rset_bkts = g_rset ? RSET_INIT_BUCKETS : 0;
    if (!g_rset)
        fprintf(stderr, "[restore] 已恢复集合初始化失败, 去重退化关闭 (仅损失性能)\n");
}

static void rset_destroy(void)
{
    if (!g_rset) return;
    for (size_t i = 0; i < g_rset_bkts; i++) {
        rset_node_t *n = g_rset[i];
        while (n) {
            rset_node_t *nx = n->next;
            free(n->rel);
            free(n);
            n = nx;
        }
    }
    free(g_rset);
    g_rset      = NULL;
    g_rset_bkts = 0;
}

/* 已恢复过返回 1; 未恢复返回 0 (不插入) */
static int rset_contains(const char *rel)
{
    if (!g_rset || !rel || !*rel) return 0;
    size_t idx = rset_hash(rel) % g_rset_bkts;
    for (rset_node_t *n = g_rset[idx]; n; n = n->next)
        if (strcmp(n->rel, rel) == 0) return 1;
    return 0;
}

/* 插入 rel (已存在则忽略)。分配失败仅丢失该条去重信息, 不影响正确性 */
static void rset_add(const char *rel)
{
    if (!g_rset || !rel || !*rel || rset_contains(rel)) return;
    rset_node_t *n = malloc(sizeof(*n));
    if (!n) return;
    n->rel = strdup(rel);
    if (!n->rel) { free(n); return; }
    size_t idx = rset_hash(rel) % g_rset_bkts;
    n->next = g_rset[idx];
    g_rset[idx] = n;
}

/* 目录模式: 链上中间 cmp 也是恢复目标, 递归恢复时照样落盘 jpg;
 * 单文件模式: 仅请求的根图落盘, 中间图只产出内存产物 */
static int g_write_intermediates = 1;

/* 从 jpg 文件构建内存产物 (base 为原始 jpg, 或目录模式下 rset 命中的
 * 已恢复输出 jpg)。产物含 DCT + jpeg head; 像素惰性反演 */
static restore_product_t *product_from_jpeg_file(const char *path)
{
    restore_product_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    if (jpeg_decode_dct_from_file(path, &p->dct) != 0) {
        fprintf(stderr, "[restore] base DCT 解码失败: %s\n", path);
        free(p);
        return NULL;
    }
    if (jpeg_extract_head_from_file(path, &p->head, &p->head_len) != 0) {
        fprintf(stderr, "[restore] base JPEG 头部提取失败: %s\n", path);
        dct_coeff_destroy(p->dct);
        free(p);
        return NULL;
    }
    p->ncomp = (uint8_t)jpeg_get_num_components(p->head, p->head_len);
    return p;
}

/* 从 .jxl 文件构建内存产物 (--jxl-base 模式的 base):
 * 先经 JxlDecoder 还原原始 JPEG 字节流 (压缩端 JxlEncoderStoreJPEGMetadata
 * 保证逐字节一致), 之后 DCT/head 提取与 jpg 文件产物完全同构 */
static restore_product_t *product_from_jxl_file(const char *path)
{
    restore_product_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;

    size_t jxl_len = 0;
    uint8_t *jxl = jxl_read_file(path, &jxl_len);
    if (!jxl) {
        fprintf(stderr, "[restore] base jxl 读取失败: %s\n", path);
        free(p);
        return NULL;
    }

    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0;
    int rc = jxl_decode_to_jpeg(jxl, jxl_len, &jpeg, &jpeg_len);
    g_free(jxl);
    if (rc != 0) {
        fprintf(stderr, "[restore] base jxl 解码失败: %s\n", path);
        free(p);
        return NULL;
    }

    if (jpeg_decode_dct_from_mem(jpeg, jpeg_len, &p->dct) != 0) {
        fprintf(stderr, "[restore] base (jxl 还原) DCT 解码失败: %s\n", path);
        g_free(jpeg);
        free(p);
        return NULL;
    }
    if (jpeg_extract_head(jpeg, jpeg_len, &p->head, &p->head_len) != 0) {
        fprintf(stderr, "[restore] base (jxl 还原) JPEG 头部提取失败: %s\n", path);
        dct_coeff_destroy(p->dct);
        p->dct = NULL;
        g_free(jpeg);
        free(p);
        return NULL;
    }
    p->ncomp = (uint8_t)jpeg_get_num_components(p->head, p->head_len);
    g_free(jpeg);

    DPRINTF("[restore] base jxl 解码还原成功: %s (%zu bytes jpeg)\n", path, jpeg_len);
    return p;
}

/* 从 .jls 文件构建内存产物 (--base-codec jpegls 模式的 base):
 * 三平面 CharLS 解码 (恢复像素即解码端一致像素, 与压缩端 item_table
 * 表项同源) 构建三平面 img + 原 JPEG head; DCT 不在此构建 —— SQ/旋转
 * 子层只消费 Y 像素 (restore_base_y_pixels 直取 img), DCT 需求走既有
 * 按需反演门 (product_derive_dct: 由恢复像素 FDCT+量化, 闭环一致) */
static restore_product_t *product_from_jls_file(const char *path)
{
    restore_product_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;

    size_t jls_len = 0;
    uint8_t *jls = jxl_read_file(path, &jls_len);
    if (!jls) {
        fprintf(stderr, "[restore] base jls 读取失败: %s\n", path);
        free(p);
        return NULL;
    }

    uint8_t *planes = NULL;
    int w, h, cw, ch;
    uint8_t *head = NULL;
    size_t head_len = 0;
    int rc = jpegls_decode_tri(jls, jls_len, &planes, &w, &h, &cw, &ch,
                               &head, &head_len);
    g_free(jls);
    if (rc != 0) {
        fprintf(stderr, "[restore] base jls 解码失败: %s\n", path);
        free(p);
        return NULL;
    }

    p->img = image_create(w, h, cw, ch);
    if (!p->img) {
        fprintf(stderr, "[restore] base jls 像素缓冲分配失败: %s\n", path);
        free(planes);
        g_free(head);
        free(p);
        return NULL;
    }
    memcpy(p->img->data, planes, (size_t)w * h + 2 * (size_t)cw * ch);
    free(planes);

    p->head = head;
    p->head_len = head_len;
    p->ncomp = (uint8_t)jpeg_get_num_components(p->head, p->head_len);

    DPRINTF("[restore] base jls 解码还原成功: %s (%dx%d, 色度 %dx%d)\n",
            path, w, h, cw, ch);
    return p;
}

static void product_free(restore_product_t *p)
{
    if (!p) return;
    if (p->dct) dct_coeff_destroy(p->dct);
    if (p->img) image_destroy(p->img);
    free(p->head);
    free(p);
}

static int restore_single_ex(const char *cmp_path, const char *rel_path,
                             const char *output_dir, int depth,
                             int write_jpg, restore_product_t **out_product)
{
    /* run 内去重: 该 cmp 已在本 run 恢复过 (排序遍历命中或链上 base)
     * → 跳过。返回 1 与"本次新恢复"(0) 区分; 目录模式下其重建 jpg
     * 必已落盘, 父层可从输出 jpg 走文件回退通道构建 base 产物 */
    if (rset_contains(rel_path)) {
        DPRINTF("[restore] 本 run 已恢复, 跳过: %s\n", cmp_path);
        return 1;
    }

    /* 解析 cmp 文件。
     * 零初始化保证 cmp_parse 早期失败(如文件过大/内存不足, 尚未 memset cmp)时,
     * 下面失败分支调用 cmp_data_free 也不会误 free 野指针。 */
    cmp_data_t cmp = {0};
    if (cmp_parse(cmp_path, &cmp) != 0) {
        fprintf(stderr, "[restore] cmp 文件解析失败: %s\n", cmp_path);
        /* 解析中途可能已分配部分字段, 统一释放 (NULL 字段 g_free 安全) */
        cmp_data_free(&cmp);
        return -1;
    }

    DPRINTF("[restore] cmp 解析成功: base=%s, diff_method=%u, compress=%u\n",
           cmp.base_path, cmp.diff_method, cmp.compress_method);

    /* 仅支持当前保留的方法的恢复 (localfeat 复用 compass 的产物格式) */
    if (cmp.diff_method != METHOD_IMDEDUP &&
        cmp.diff_method != METHOD_COMPASS &&
        cmp.diff_method != METHOD_LOCALFEAT) {
        fprintf(stderr, "[restore] 不支持的差量方法 (diff_method=%u)\n", cmp.diff_method);
        cmp_data_free(&cmp);
        return -1;
    }

    /* base 加载: base_path 指 jpg → 文件构建产物; 指 cmp (base 已被压缩,
     * 见 pipe_write.c 的 rewrite_base_path_to_cmp) → 递归恢复取内存产物,
     * 全程不经 "落盘 jpg → 父层重解码" 往返; 指 jxl (--jxl-base 模式,
     * base 被 JPEG-XL 压缩) → 先解码还原原始 JPEG 字节流再构建产物;
     * 指 jls (--base-codec jpegls 模式, base 被 JPEG-LS 压缩) → 三平面
     * 解码直接构建像素产物 (恢复像素 = 解码端一致像素)。
     * 无试探: 按指针语义确定, 失败即报错。 */
    restore_product_t *base_prod = NULL;
    if (is_jxl_file(cmp.base_path)) {
        /* --jxl-base: base 落盘为 JPEG-XL, 解码还原后与 jpg base 同构 */
        base_prod = product_from_jxl_file(cmp.base_path);
        if (!base_prod) {
            cmp_data_free(&cmp);
            return -1;
        }
    } else if (is_jls_file(cmp.base_path)) {
        /* --base-codec jpegls: base 落盘为 JPEG-LS 三平面容器 */
        base_prod = product_from_jls_file(cmp.base_path);
        if (!base_prod) {
            cmp_data_free(&cmp);
            return -1;
        }
    } else if (is_cmp_file(cmp.base_path)) {
        if (depth >= MAX_RESTORE_DEPTH) {
            fprintf(stderr, "[restore] 链深超限 (%d), 疑似引用环: %s\n",
                    depth, cmp_path);
            cmp_data_free(&cmp);
            return -1;
        }

        /* base 的相对路径: base_path 剥恢复输入目录前缀 */
        char base_rel[MAX_PATH_LEN];
        {
            const char *p = cmp.base_path;
            size_t ilen = strlen(g_restore_input_dir);
            if (ilen && strncmp(p, g_restore_input_dir, ilen) == 0) {
                p += ilen;
                while (*p == '/') p++;
            }
            snprintf(base_rel, sizeof(base_rel), "%s", p);
        }

        int r = restore_single_ex(cmp.base_path, base_rel, output_dir, depth + 1,
                                  g_write_intermediates, &base_prod);
        if (r < 0) {
            fprintf(stderr, "[restore] base 恢复失败 (差量链): %s\n", cmp.base_path);
            cmp_data_free(&cmp);
            return -1;
        }

        if (!base_prod) {
            /* rset 命中被跳过 → 其重建 jpg 已在输出目录, 走文件通道 */
            char base_rel_jpg[MAX_PATH_LEN];
            {
                size_t rlen = strlen(base_rel);
                const char *dot = strrchr(base_rel, '.');
                if (dot && strcasecmp(dot, ".cmp") == 0)
                    rlen = (size_t)(dot - base_rel);
                if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
                memcpy(base_rel_jpg, base_rel, rlen);
                memcpy(base_rel_jpg + rlen, ".jpg", 5);
            }
            char base_load_path[MAX_PATH_LEN * 2];
            snprintf(base_load_path, sizeof(base_load_path),
                     "%s/%s", output_dir, base_rel_jpg);
            base_prod = product_from_jpeg_file(base_load_path);
            if (!base_prod) {
                cmp_data_free(&cmp);
                return -1;
            }
        }
    } else {
        base_prod = product_from_jpeg_file(cmp.base_path);
        if (!base_prod) {
            cmp_data_free(&cmp);
            return -1;
        }
    }

    /* 有损 (SQ/旋转) base 产物无 DCT: 由重建像素 FDCT+量化反演。
     * diff 端 state 驱动分派修复后, DCT_SUB 节点的 base 恒为无损链,
     * 此分支仅对旧版 cmp 文件 (宽松链时期 DCT_SUB 挂有损 base) 兜底;
     * 反演系数与旧流程 "编码 jpg → 解码 DCT" 逐位一致。
     *
     * 按需反演: 只有恢复路径真的会读 base->dct 时才做。判定口径与
     * restore_by_compass / restore_by_adaptive 的分派一致:
     *   - METHOD_IMDEDUP (DCT 块复制) 与 compass 恒等 + DCT_SUB
     *     (base_uni 对齐加法) 需要 base DCT → 反演;
     *   - SIGNED_QUANT (pixel) 与旋转/翻转路径只用 base 的 Y 像素
     *     (restore_base_y_pixels 直取 base->img) → 跳过, 反演是整图
     *     FDCT+量化的白做开销, 还会计入恢复时延统计。 */
    if (!base_prod->dct) {
        int need_dct = 1;
        if (base_prod->img && (cmp.diff_method == METHOD_COMPASS ||
                               cmp.diff_method == METHOD_LOCALFEAT)) {
            int rot  = (cmp.flags & CMP_FLAG_COMPASS_ROT_MASK)
                       >> CMP_FLAG_COMPASS_ROT_SHIFT;
            int flip = (cmp.flags & CMP_FLAG_COMPASS_FLIP_MASK)
                       >> CMP_FLAG_COMPASS_FLIP_SHIFT;
            if (rot != 0 || flip != 0 ||
                !(cmp.flags & CMP_FLAG_ADAPTIVE_DCT_SUB))
                need_dct = 0;
        }
        if (need_dct) {
            DPRINTF("[restore] base 产物缺 DCT, 像素反演 (旧版 cmp 兜底): %s\n",
                    cmp.base_path);
            if (product_derive_dct(base_prod) != 0) {
                fprintf(stderr, "[restore] base DCT 反演失败: %s\n", cmp.base_path);
                product_free(base_prod);
                cmp_data_free(&cmp);
                return -1;
            }
        } else {
            DPRINTF("[restore] base 产物缺 DCT, 当前路径仅需像素, 跳过反演: %s\n",
                    cmp.base_path);
        }
    }

    /* 使用 cmp 中存储的 cur 块结构; 块数缺失时回退 base DCT 的块维度。
     * 仅 DCT_SUB/IMDEDUP 等需要 DCT 的路径可能用到回退值 (此时 base
     * DCT 已就绪); 像素路径的 base 产物无 DCT, 块数为 0 亦安全——
     * 下游 buff 尺寸统一由 jpeg_head 的像素尺寸推导 (见
     * decompress_pixel_diff / init_cur_pixel_buf)。 */
    int cur_bw[3], cur_bh[3];
    for (int c = 0; c < 3; c++) {
        cur_bw[c] = cmp.cur_blocks_w[c];
        cur_bh[c] = cmp.cur_blocks_h[c];
        if ((cur_bw[c] <= 0 || cur_bh[c] <= 0) && base_prod->dct) {
            cur_bw[c] = base_prod->dct->blocks_w[c];
            cur_bh[c] = base_prod->dct->blocks_h[c];
        }
    }

    /* 输出路径: 仅落盘节点 (write_jpg) 需要; 中间图不落盘时方法收到
     * NULL 路径, 跳过编码只产出内存产物 */
    char output_path[MAX_PATH_LEN * 2] = "";
    if (write_jpg) {
        /* 保留子目录结构, 扩展名 .cmp → .jpg */
        char rel_jpg[MAX_PATH_LEN];
        {
            size_t rlen = strlen(rel_path);
            const char *dot = strrchr(rel_path, '.');
            if (dot && strcasecmp(dot, ".cmp") == 0)
                rlen = (size_t)(dot - rel_path);
            if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
            memcpy(rel_jpg, rel_path, rlen);
            memcpy(rel_jpg + rlen, ".jpg", 5);  /* 含 '\0' */
        }
        snprintf(output_path, sizeof(output_path), "%s/%s", output_dir, rel_jpg);

        /* 创建输出文件的父目录 (output_path 可能含子目录结构) */
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", output_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    int ret = -1;
    dct_coeff_t *out_dct = NULL;
    image_t  *out_img = NULL;
    const char *enc_path = write_jpg ? output_path : NULL;

    /* 根据差量方法调用相应的恢复函数。
     * decode_pixels: 仅顶层 + bench 开启像素口径时, imdedup 在编码前
     * 追加 DCT→像素解码 (bench 的 "restore" 止于像素) */
    int decode_pixels = (depth == 0 && g_restore_decode_top_pixels) ? 1 : 0;
    if (cmp.diff_method == METHOD_IMDEDUP) {
        ret = restore_by_imdedup(enc_path, &cmp, base_prod, cur_bw, cur_bh,
                                 &out_dct, decode_pixels);
    } else if (cmp.diff_method == METHOD_COMPASS ||
               cmp.diff_method == METHOD_LOCALFEAT) {
        /* localfeat 的差量产物与 compass 完全同构 (同一 diff/compress 链路),
         * 恢复路径直接复用; 检测器差异在 cmp 中不体现。 */
        ret = restore_by_compass(enc_path, &cmp, base_prod, cur_bw, cur_bh,
                                 &out_dct, &out_img);
    }

    product_free(base_prod);

    /* 恢复成功 → 记入已恢复集合 (失败不记, 同 run 后续引用可重试) */
    if (ret == 0) {
        /* bench 像素口径 "恢复 = 解码出像素": compass 的 DCT_SUB 产物
         * (dct 模式 / auto 的无损分支) 恢复端只产出 DCT 系数, 此处继续
         * IDCT 出三平面像素并记下产出时刻 —— 时延止于得到像素 (含 IDCT),
         * 像素随 out_img 交给统计钩子实测 |Δ| / iqa (不再按全零假设)。
         * 仅 bench 会走到这里: g_restore_decode_top_pixels 恒由 bench 置位
         * (默认 0)。常规恢复 (image_dedup -r) 不做任何 IDCT —— DCT 直接
         * 由 encode_jpeg_from_dct 编码成 JPEG, 得到 DCT 即完成恢复。
         * imdedup 的 DCT→像素已在 restore_by_imdedup 内完成 (仅供计时,
         * 像素即弃), 此处不重复解码 */
        if (decode_pixels && !out_img && out_dct &&
            (cmp.diff_method == METHOD_COMPASS ||
             cmp.diff_method == METHOD_LOCALFEAT)) {
            image_t *px = NULL;
            if (restore_dct_to_pixels(out_dct, cmp.jpeg_head,
                                      cmp.jpeg_head_len, &px) == 0) {
                g_restore_pixel_ready_ms = restore_bench_now_ms();
                out_img = px;
            } else {
                fprintf(stderr, "[restore] bench 像素口径: DCT→像素解码失败, "
                                "时延按恢复返回时刻计: %s\n", rel_path);
            }
        }

        rset_add(rel_path);

        /* 统计钩子 (bench_abs_delta): 仅顶层请求 (depth == 0) 触发一次,
         * 在产物包装/释放之前回调 —— out_img/out_dct 此刻仍指向有效数据。
         * out_img = 重编码前内存还原像素 (SQ/旋转路径, 以及像素口径下
         * 已 IDCT 的 DCT_SUB 路径), 是该顶层产物的唯一像素形态 */
        if (depth == 0 && restore_stats_hook)
            restore_stats_hook(rel_path, out_img, out_dct);

        /* 包装内存产物交付父层 (out_product 为 NULL 时无人消费, 直接释放) */
        if (out_product) {
            restore_product_t *p = calloc(1, sizeof(*p));
            if (!p) {
                ret = -1;
            } else {
                p->dct = out_dct; out_dct = NULL;
                p->img = out_img; out_img = NULL;
                p->head_len = cmp.jpeg_head_len;
                p->ncomp = cmp.ncomp;
                if (cmp.jpeg_head && cmp.jpeg_head_len > 0) {
                    p->head = malloc(cmp.jpeg_head_len);
                    if (p->head) {
                        memcpy(p->head, cmp.jpeg_head, cmp.jpeg_head_len);
                    } else {
                        p->head_len = 0;
                    }
                }
                *out_product = p;
            }
        }
    }

    /* 无人接管的重建产物直接释放 */
    if (out_dct) dct_coeff_destroy(out_dct);
    if (out_img) image_destroy(out_img);

    cmp_data_free(&cmp);
    return ret;
}

/* ============================================================
 *  单图解码端一致 Y 提取 (压缩端 reload 重建用, 闭环差量)
 * ============================================================ */

int restore_cmp_y_plane(const char *cmp_path, const char *input_dir,
                        uint8_t **out_y, int *out_w, int *out_h)
{
    if (!cmp_path || !out_y) return -1;

    /* 保存/恢复 run 全局: 本函数以独立 run 语义执行, 与压缩端流水线
     * 并存 (仅由合并 search+diff 线程串行调用, 不与 restore_run 并发) */
    char saved_input_dir[MAX_PATH_LEN];
    snprintf(saved_input_dir, sizeof(saved_input_dir), "%s", g_restore_input_dir);
    int saved_write_intermediates = g_write_intermediates;
    int saved_write_top = g_restore_write_top;

    snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), "%s",
             input_dir ? input_dir : ".");
    g_write_intermediates = 0;   /* 链上中间图不落盘, 仅内存产物 */
    g_restore_write_top = 0;     /* 顶层同样只产出内存产物 */

    rset_init();                 /* 每 run 独立去重集合 (线性链内无重复) */

    /* rel 取 basename: 链上 base 的相对路径推导只依赖
     * g_restore_input_dir 前缀剥离, rel 仅作 rset 键与 (不落盘的)
     * 输出路径, basename 足够 */
    const char *slash = strrchr(cmp_path, '/');
    const char *rel = slash ? slash + 1 : cmp_path;

    restore_product_t *prod = NULL;
    int r = restore_single_ex(cmp_path, rel, ".", 0, 0, &prod);

    int ret = -1;
    if (r == 0 && prod && prod->img) {
        /* SQ/旋转路径产物为三平面 image_t, Y 平面在前 w*h 字节 */
        int w = prod->img->width, h = prod->img->height;
        size_t y_sz = (size_t)w * h;
        uint8_t *y = malloc(y_sz);   /* 调用方 image->data 同分配器 (可交换) */
        if (y) {
            memcpy(y, prod->img->data, y_sz);
            *out_y = y;
            if (out_w) *out_w = w;
            if (out_h) *out_h = h;
            ret = 0;
        }
    } else if (r == 0) {
        /* DCT_SUB 无损节点无像素产物: 调用方仅在 LOSSY 项上调用,
         * 此为防御分支 (保持原图参考即可, 无损节点原图=解码端像素) */
        fprintf(stderr, "[restore] cmp 产物无像素 (DCT_SUB?), 保留原图参考: %s\n",
                cmp_path);
    }

    product_free(prod);
    rset_destroy();

    /* 恢复 run 全局 */
    snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), "%s", saved_input_dir);
    g_write_intermediates = saved_write_intermediates;
    g_restore_write_top = saved_write_top;

    return ret;
}

/* ============================================================
 *  恢复模式入口
 * ============================================================ */

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".cmp") == 0);
}

/* ---- 目录栈递归遍历辅助 ---- */
#define RSTACK_INIT_CAP   1024
#define RSTACK_GROW_STEP  1024
static DIR   *g_rdir       = NULL;
static char   g_rcur_dir[MAX_PATH_LEN];
static char **g_rstack     = NULL;
static int    g_rstack_cap = 0;
static int    g_rstack_top = -1;

static void rdir_push(const char *path)
{
    if (g_rstack_top + 1 >= g_rstack_cap) {
        int new_cap = g_rstack_cap + RSTACK_GROW_STEP;
        char **ns = realloc(g_rstack, (size_t)new_cap * sizeof(char *));
        if (!ns) {
            fprintf(stderr, "[restore] 目录栈扩容失败, 忽略: %s\n", path);
            return;
        }
        g_rstack = ns;
        g_rstack_cap = new_cap;
    }
    g_rstack[++g_rstack_top] = strdup(path);
    if (!g_rstack[g_rstack_top]) {
        fprintf(stderr, "[restore] 目录路径分配失败, 忽略: %s\n", path);
        g_rstack_top--;
    }
}

static int rdir_pop(char *out, size_t out_size)
{
    if (g_rstack_top < 0) return -1;
    char *p = g_rstack[g_rstack_top];
    g_rstack_top--;
    if (p) {
        strncpy(out, p, out_size - 1);
        out[out_size - 1] = '\0';
        free(p);
        return 0;
    }
    return -1;
}

static int rdir_open_next(void)
{
    char next[MAX_PATH_LEN];
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    if (rdir_pop(next, sizeof(next)) != 0) return -1;
    g_rdir = opendir(next);
    if (!g_rdir) { perror("[restore] opendir 失败"); return -1; }
    strncpy(g_rcur_dir, next, MAX_PATH_LEN - 1);
    g_rcur_dir[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

static void rdir_cleanup(void)
{
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    for (int i = 0; i <= g_rstack_top; i++) { free(g_rstack[i]); g_rstack[i] = NULL; }
    free(g_rstack);
    g_rstack = NULL;
    g_rstack_top = -1;
    g_rstack_cap = 0;
}

/* ---- 目录模式收集: 全树 .cmp/.jxl/.jls 条目 (先收集, 后按 mtime 新→旧排序处理) ---- */
typedef struct cmp_entry {
    char   *path;    /* 绝对路径 */
    char   *rel;     /* 相对输入根 */
    time_t  m_sec;   /* mtime 秒 */
    long    m_nsec;  /* mtime 纳秒: 区分同一秒内落盘的链序节点 */
    int     base_kind; /* 顶层条目形态: 0=.cmp 差量图, 1=.jxl (jxl base),
                        * 2=.jls (jpegls base) */
} cmp_entry_t;

static cmp_entry_t *g_ents     = NULL;
static size_t       g_ents_len = 0;
static size_t       g_ents_cap = 0;

static int ents_add(const char *full_path, const char *rel,
                    const struct stat *st, int base_kind)
{
    if (g_ents_len == g_ents_cap) {
        size_t ncap = g_ents_cap ? g_ents_cap * 2 : 4096;
        cmp_entry_t *ne = realloc(g_ents, ncap * sizeof(cmp_entry_t));
        if (!ne) return -1;
        g_ents = ne;
        g_ents_cap = ncap;
    }
    cmp_entry_t *e = &g_ents[g_ents_len];
    e->path = strdup(full_path);
    e->rel  = strdup(rel);
    if (!e->path || !e->rel) { free(e->path); free(e->rel); return -1; }
    e->m_sec  = st->st_mtim.tv_sec;
    e->m_nsec = st->st_mtim.tv_nsec;
    e->base_kind = base_kind;
    g_ents_len++;
    return 0;
}

static void ents_free(void)
{
    for (size_t i = 0; i < g_ents_len; i++) {
        free(g_ents[i].path);
        free(g_ents[i].rel);
    }
    free(g_ents);
    g_ents      = NULL;
    g_ents_len  = 0;
    g_ents_cap  = 0;
}

/* 排序键: mtime 新→旧 (压缩端 write FIFO 保证 base 先于引用者落盘,
 * 故新→旧 ≈ 链层深→浅, 高层 cmp 先处理); 同刻按 rel 字典序保持确定 */
static int ents_time_desc(const void *a, const void *b)
{
    const cmp_entry_t *ea = a, *eb = b;
    if (ea->m_sec != eb->m_sec) return ea->m_sec > eb->m_sec ? -1 : 1;
    if (ea->m_nsec != eb->m_nsec) return ea->m_nsec > eb->m_nsec ? -1 : 1;
    return strcmp(ea->rel, eb->rel);
}

/* 顶层 .jxl 恢复 (--jxl-base 模式的 base 图):
 * JXL 解码还原原始 JPEG 字节流 (与原图逐字节一致) 并按 rel 结构落盘。
 * 返回 0 成功, -1 失败。恢复主流程 (目录/单文件模式) 与 bench_restore
 * 的 jxl 计时路径共用 (非 static, 声明见 image_dedup.h)。 */
int restore_jxl_entry(const char *jxl_path, const char *rel,
                      const char *output_dir)
{
    size_t jxl_len = 0;
    uint8_t *jxl = jxl_read_file(jxl_path, &jxl_len);
    if (!jxl) {
        fprintf(stderr, "[restore] jxl 读取失败: %s\n", jxl_path);
        return -1;
    }

    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0;
    int rc = jxl_decode_to_jpeg(jxl, jxl_len, &jpeg, &jpeg_len);
    g_free(jxl);
    if (rc != 0) {
        fprintf(stderr, "[restore] jxl 解码失败: %s\n", jxl_path);
        return -1;
    }

    /* 输出路径: rel 的 .jxl → .jpg, 保留子目录结构 */
    char rel_jpg[MAX_PATH_LEN];
    {
        size_t rlen = strlen(rel);
        const char *dot = strrchr(rel, '.');
        if (dot && strcasecmp(dot, ".jxl") == 0)
            rlen = (size_t)(dot - rel);
        if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
        memcpy(rel_jpg, rel, rlen);
        memcpy(rel_jpg + rlen, ".jpg", 5);   /* 含 '\0' */
    }

    char out_path[MAX_PATH_LEN * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", output_dir, rel_jpg);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[restore] 输出路径过长: %s/%s\n", output_dir, rel_jpg);
        g_free(jpeg);
        return -1;
    }

    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[restore] 无法创建恢复文件: %s\n", out_path);
        g_free(jpeg);
        return -1;
    }
    size_t written = fwrite(jpeg, 1, jpeg_len, fp);
    fclose(fp);
    g_free(jpeg);
    if (written != jpeg_len) {
        fprintf(stderr, "[restore] 恢复写入不完整: %s (%zu/%zu)\n",
                out_path, written, jpeg_len);
        return -1;
    }

    DPRINTF("[restore] jxl 已还原: %s (%zu bytes)\n", out_path, written);
    return 0;
}

/* 顶层 .jls 恢复 (--base-codec jpegls 模式的 base 图):
 * 三平面 CharLS 解码 → 用容器内保存的原 JPEG head (量化表+采样因子)
 * 重编码 jpg 落盘。恢复像素与压缩端表项同源 (闭环一致); 重编码 jpg 的
 * DCT 量化损失仅影响本图最终呈现 (子代差量链恢复引用内存产物像素,
 * 不经该重编码)。返回 0 成功, -1 失败。 */
int restore_jls_entry(const char *jls_path, const char *rel,
                      const char *output_dir)
{
    size_t jls_len = 0;
    uint8_t *jls = jxl_read_file(jls_path, &jls_len);
    if (!jls) {
        fprintf(stderr, "[restore] jls 读取失败: %s\n", jls_path);
        return -1;
    }

    uint8_t *planes = NULL;
    int w, h, cw, ch;
    uint8_t *head = NULL;
    size_t head_len = 0;
    int rc = jpegls_decode_tri(jls, jls_len, &planes, &w, &h, &cw, &ch,
                               &head, &head_len);
    g_free(jls);
    if (rc != 0) {
        fprintf(stderr, "[restore] jls 解码失败: %s\n", jls_path);
        return -1;
    }

    size_t y_size = (size_t)w * h;
    size_t c_size = (size_t)cw * ch;
    const uint8_t *y_plane  = planes;
    const uint8_t *cb_plane = planes + y_size;
    const uint8_t *cr_plane = planes + y_size + c_size;

    /* 输出路径: rel 的 .jls → .jpg, 保留子目录结构 */
    char rel_jpg[MAX_PATH_LEN];
    {
        size_t rlen = strlen(rel);
        const char *dot = strrchr(rel, '.');
        if (dot && strcasecmp(dot, ".jls") == 0)
            rlen = (size_t)(dot - rel);
        if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
        memcpy(rel_jpg, rel, rlen);
        memcpy(rel_jpg + rlen, ".jpg", 5);   /* 含 '\0' */
    }

    char out_path[MAX_PATH_LEN * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", output_dir, rel_jpg);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[restore] 输出路径过长: %s/%s\n", output_dir, rel_jpg);
        free(planes);
        g_free(head);
        return -1;
    }

    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    /* 用原 JPEG head (量化表) 重编码恢复像素 */
    rc = encode_jpeg_pixels_with_head_replace(out_path, y_plane, cb_plane,
                                              cr_plane, w, h, cw, ch,
                                              head, head_len);
    free(planes);
    g_free(head);
    if (rc != 0) {
        fprintf(stderr, "[restore] jls 重编码失败: %s\n", out_path);
        return -1;
    }

    DPRINTF("[restore] jls 已还原: %s\n", out_path);
    return 0;
}

/* 顶层条目统一入口: 恢复 + 计数 (r<0 失败, 0 新恢复, 1 本 run 已恢复跳过) */
static void restore_run_one(const char *full_path, const char *rel,
                            const char *output_dir,
                            int *count, int *skipped, int *errors)
{
    restore_product_t *prod = NULL;   /* 顶层产物无人消费, 立即释放 */
    /* 顶层编码落盘受 g_restore_write_top 控制 (默认 1 = 常规语义;
     * bench_abs_delta 置 0 跳过重编码与写盘, 统计止于内存还原像素) */
    int r = restore_single_ex(full_path, rel, output_dir, 0,
                              g_restore_write_top, &prod);
    product_free(prod);
    if (r < 0) {
        fprintf(stderr, "[restore] 恢复失败: %s\n", full_path);
        (*errors)++;
    } else if (r == 0) {
        (*count)++;
    } else {
        (*skipped)++;
    }
}

int restore_run(const char *input_dir, const char *output_dir)
{
    struct stat st;
    if (stat(input_dir, &st) != 0) {
        fprintf(stderr, "[restore] 输入路径不可访问: %s\n", input_dir);
        return -1;
    }

    /* run 内已恢复集合: 顶层条目与链上 base 共用, 每个 cmp 至多完整恢复一次 */
    rset_init();

    int count = 0, skipped = 0, errors = 0;

    if (S_ISREG(st.st_mode)) {
        /* ---- 单文件模式: 输入为一张 .cmp / .jxl / .jls ---- */
        if (is_jxl_file(input_dir) || is_jls_file(input_dir)) {
            /* 单个 base 产物 (--jxl-base / --base-codec jpegls 模式的
             * base 图): 直接解码还原 jpg */
            const char *bn = get_filename_from_path(input_dir);
            DPRINTF("[restore] 恢复模式启动 (单文件 base 产物), 输入: %s, 输出: %s\n",
                    input_dir, output_dir);
            int r = is_jxl_file(input_dir)
                    ? restore_jxl_entry(input_dir, bn, output_dir)
                    : restore_jls_entry(input_dir, bn, output_dir);
            if (r < 0) errors++;
            else count++;
            rset_destroy();
            DPRINTF("[restore] 恢复完成: %d 恢复, %d 失败\n", count, errors);
            return errors > 0 ? -1 : 0;
        }
        if (!is_cmp_file(input_dir)) {
            fprintf(stderr, "[restore] 单文件输入必须是 .cmp: %s\n", input_dir);
            rset_destroy();
            return -1;
        }

        /* 输入根 = 文件所在目录: 递归恢复 base 时, base_path (绝对路径)
         * 以此为前缀剥离得 base 的 rel (base 与本 cmp 同目录时精确;
         * 前缀失配时回退为绝对路径, 与目录模式同款回退行为一致) */
        char dirbuf[MAX_PATH_LEN * 2];
        snprintf(dirbuf, sizeof(dirbuf), "%s", input_dir);
        char *slash = strrchr(dirbuf, '/');
        const char *rel;
        if (slash) {
            rel = slash + 1;
            *slash = '\0';
            /* dirbuf = 文件所在目录 (裸 "/xxx.cmp" → 根目录) */
            snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), "%.*s",
                     (int)sizeof(g_restore_input_dir) - 1,
                     dirbuf[0] ? dirbuf : "/");
        } else {
            rel = input_dir;
            snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), ".");
        }

        g_write_intermediates = 0;   /* 链上中间图不落盘, 仅产出内存产物 */
        DPRINTF("[restore] 恢复模式启动 (单文件), 输入: %s, 输出: %s\n",
                input_dir, output_dir);
        restore_run_one(input_dir, rel, output_dir, &count, &skipped, &errors);
    } else if (S_ISDIR(st.st_mode)) {
        /* ---- 目录模式: 全树收集 .cmp → 按 mtime 新→旧排序 → 依次恢复 ----
         * 最深的差量链最先整链重建, 链上其余 cmp 顶层命中已恢复集合跳过;
         * 顺带消除 readdir 顺序不确定性, 中途中断时最新的图最先恢复可用 */
        g_write_intermediates = 1;   /* 中间 cmp 同为恢复目标, 递归时照常落盘 */
        DPRINTF("[restore] 恢复模式启动, 输入: %s, 输出: %s\n", input_dir, output_dir);
        snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), "%s", input_dir);

        /* 初始化目录栈并打开根目录 */
        g_rstack_top = -1;
        g_rstack_cap = RSTACK_INIT_CAP;
        g_rstack = malloc((size_t)g_rstack_cap * sizeof(char *));
        if (!g_rstack) {
            fprintf(stderr, "[restore] 目录栈初始化失败\n");
            rset_destroy();
            return -1;
        }
        rdir_push(input_dir);
        if (rdir_open_next() != 0) {
            fprintf(stderr, "[restore] 无法打开输入目录: %s\n", input_dir);
            rdir_cleanup();
            rset_destroy();
            return -1;
        }

        /* 收集阶段: 递归遍历全树, 记录每个 .cmp 的路径与 mtime */
        struct dirent *entry;

        for (;;) {
            while ((entry = readdir(g_rdir)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 ||
                    strcmp(entry->d_name, "..") == 0)
                    continue;

                char full_path[MAX_PATH_LEN * 2];
                snprintf(full_path, sizeof(full_path), "%s/%s", g_rcur_dir, entry->d_name);

                struct stat ent_st;
                if (stat(full_path, &ent_st) != 0)
                    continue;

                if (S_ISDIR(ent_st.st_mode)) {
                    rdir_push(full_path);
                    continue;
                }

                if (!S_ISREG(ent_st.st_mode)) continue;
                /* 收集 .cmp (差量图) 与 base 产物 (.jxl / .jls) */
                int ent_kind = is_jxl_file(entry->d_name) ? 1
                             : (is_jls_file(entry->d_name) ? 2 : 0);
                if (ent_kind == 0 && !is_cmp_file(entry->d_name))
                    continue;

                /* 计算相对 input_dir 的路径 (保留子目录结构, 供输出路径使用) */
                const char *rel = full_path;
                size_t input_len = strlen(input_dir);
                if (strncmp(rel, input_dir, input_len) == 0) {
                    rel += input_len;
                    while (*rel == '/') rel++;
                }

                if (ents_add(full_path, rel, &ent_st, ent_kind) != 0)
                    fprintf(stderr, "[restore] 条目记录失败, 跳过: %s\n", full_path);
            }

            if (rdir_open_next() != 0)
                break;
        }

        rdir_cleanup();

        /* 排序: mtime 新→旧, 同刻按 rel 字典序保持确定 */
        qsort(g_ents, g_ents_len, sizeof(cmp_entry_t), ents_time_desc);
        DPRINTF("[restore] 收集完成: %zu 个 cmp, 按 mtime 新→旧处理\n", g_ents_len);

        /* 恢复阶段 */
        for (size_t i = 0; i < g_ents_len; i++) {
            DPRINTF("[restore] 处理: %s\n", g_ents[i].path);
            if (g_ents[i].base_kind != 0) {
                /* base 产物模式: 顶层 base 图直接解码还原 jpg */
                int r = (g_ents[i].base_kind == 1)
                        ? restore_jxl_entry(g_ents[i].path, g_ents[i].rel,
                                            output_dir)
                        : restore_jls_entry(g_ents[i].path, g_ents[i].rel,
                                            output_dir);
                if (r != 0) {
                    fprintf(stderr, "[restore] 恢复失败: %s\n", g_ents[i].path);
                    errors++;
                } else {
                    count++;
                }
                continue;
            }
            restore_run_one(g_ents[i].path, g_ents[i].rel, output_dir,
                            &count, &skipped, &errors);
        }

        ents_free();
    } else {
        fprintf(stderr, "[restore] 输入既非文件也非目录: %s\n", input_dir);
        rset_destroy();
        return -1;
    }

    rset_destroy();

    DPRINTF("[restore] 恢复完成: %d 恢复, %d 跳过(本 run 已恢复), %d 失败\n",
            count, skipped, errors);
    return errors > 0 ? -1 : 0;
}
