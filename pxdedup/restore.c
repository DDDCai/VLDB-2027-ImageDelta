/**
 * restore.c - PXDedup 恢复模式
 *
 * 流程:
 *   1. 加载三路 fp_index
 *   2. 遍历 .cmp 文件
 *   3. 解析 .cmp 获取 kept_jpeg + jpeg_head + 三路块元数据
 *   4. 解码本图 kept_jpeg 为像素 (整帧, 本图全部 kept 块都要)
 *   5. 对 non-kept 块: 三路独立查 fp_index → 按源文件归组 → 每个源文件
 *      解析一次, 只解出被请求的源区域 (jpeg_decode_regions: 一次熵解码 +
 *      仅覆盖请求区域的 8x8 块 IDCT) → 直接写入本图对应块位置。
 *      自引用 (源块即本图 kept 块) 直接同平面拷贝, 不回源文件。
 *   6. 用 jpeg_head 重压为 JPG 输出
 *
 * 源文件定位 (见 decode_source_group): 索引里的 source_file 是压缩端记录
 * 的相对路径 (无论该源图最终写成 cmp 还是回退保留原 jpg, 记录名都是 .cmp),
 * 故优先按同路径取 .cmp, 不存在时取同路径 .jpg, 两者都没有才按 basename
 * 递归搜索整棵输入树 (兜底)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "pxdedup.h"

/* bench_abs_delta_pxdedup 统计钩子 (默认 NULL, 常规恢复零开销): 非空时
 * 每个 cmp 恢复成功后、重编码输出 JPEG 之前回调一次, 传参为重编码前的
 * 内存还原像素 (kept_jpeg 整帧解码 + non-kept 源块区域解码回填) 与 rel
 * 路径。钩子只读, 不取得所有权。 */
void (*restore_stats_hook)(const char *rel_path, const image_t *img) = NULL;

/* 恢复图 JPEG 编码落盘开关 (默认 1 = 常规恢复语义)。置 0 后恢复在产出
 * 内存还原像素后即结束, 跳过 "重编码 + 写盘" —— bench_abs_delta_pxdedup
 * 的统计口径本就是重编码前像素, 编码落盘纯属开销 */
int g_restore_write_top = 1;

/* 读 2B LE */
static inline uint16_t read_u16(const uint8_t *p)
{
    return ((uint16_t)p[1] << 8) | p[0];
}

/* 读 4B LE */
static inline uint32_t read_u32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8)  | p[0];
}

/* 读整个文件到内存 (调用方 g_free); 失败返回 NULL */
static uint8_t *read_file_all(const char *path, size_t *len_out)
{
    if (len_out) *len_out = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0) { fclose(fp); return NULL; }

    uint8_t *data = g_malloc((size_t)size);
    if (!data) { fclose(fp); return NULL; }

    if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        g_free(data);
        return NULL;
    }
    fclose(fp);

    if (len_out) *len_out = (size_t)size;
    return data;
}

/* ============================================================
 *  源区域请求: 按源文件归组, 每个源只解码一次
 *
 *  恢复一个 cmp 时, non-kept 块只需源文件上的少数区域。这里把请求
 *  收集到源文件粒度, 一次熵解码 + 仅对请求区域覆盖的 8x8 块做 IDCT
 *  (jpeg_decode_regions), 结果直接写入本图平面。不缓存源图整帧像素。
 * ============================================================ */

typedef struct {
    jpeg_region_t *regs;
    int            nregs, cap;
} src_group_t;

static void src_group_free(gpointer data)
{
    src_group_t *g = (src_group_t *)data;
    if (!g) return;
    free(g->regs);
    free(g);
}

/* 取 (或按需新建) 某源文件对应的请求组 */
static src_group_t *src_group_get(GHashTable *groups, const char *source_file)
{
    src_group_t *g = g_hash_table_lookup(groups, source_file);
    if (g) return g;

    g = calloc(1, sizeof(src_group_t));
    if (!g) return NULL;
    g_hash_table_insert(groups, g_strdup(source_file), g);
    return g;
}

/* 追加一个区域请求 (按需扩容) */
static int src_group_add(src_group_t *g, const jpeg_region_t *reg)
{
    if (g->nregs == g->cap) {
        int nc = g->cap ? g->cap * 2 : 64;
        jpeg_region_t *nr = realloc(g->regs, (size_t)nc * sizeof(jpeg_region_t));
        if (!nr) return -1;
        g->regs = nr;
        g->cap  = nc;
    }
    g->regs[g->nregs++] = *reg;
    return 0;
}

/* 同平面块拷贝 (自引用: 源块即本图 kept 块, 像素已在当前平面)。
 * 50 像素对齐的块互不部分重叠, memcpy 安全。 */
static void copy_block_in_plane(uint8_t *plane, int stride,
                                int src_bx, int src_by,
                                int dst_x, int dst_y,
                                int plane_w, int plane_h)
{
    int sx = src_bx * BLOCK_SIZE;
    int sy = src_by * BLOCK_SIZE;
    if (sx == dst_x && sy == dst_y) return;
    if (sx < 0 || sy < 0 || sx >= plane_w || sy >= plane_h) return;

    int bw = BLOCK_SIZE, bh = BLOCK_SIZE;
    if (sx + bw > plane_w) bw = plane_w - sx;
    if (sy + bh > plane_h) bh = plane_h - sy;
    if (dst_x + bw > plane_w) bw = plane_w - dst_x;
    if (dst_y + bh > plane_h) bh = plane_h - dst_y;
    if (bw <= 0 || bh <= 0) return;

    for (int y = 0; y < bh; y++)
        memcpy(plane + (size_t)(dst_y + y) * stride + dst_x,
               plane + (size_t)(sy + y) * stride + sx, (size_t)bw);
}

/* ============================================================
 *  .cmp 文件解析
 * ============================================================ */

typedef struct {
    uint16_t version;
    uint16_t img_width, img_height;
    uint16_t chroma_width, chroma_height;
    uint8_t  orig_Q, compress_q;
    uint8_t *jpeg_head;
    size_t   jpeg_head_len;
    uint8_t *kept_jpeg;
    size_t   kept_jpeg_len;

    /* Y 路 */
    int   num_blocks_x_y, num_blocks_y_y;
    int  *kept_y;       /* [ny * nx] */
    fp_t *fp_y;         /* [ny * nx], 仅 non-kept 块有效 */

    /* Cb 路 */
    int   num_blocks_x_cb, num_blocks_y_cb;
    int  *kept_cb;
    fp_t *fp_cb;

    /* Cr 路 */
    int   num_blocks_x_cr, num_blocks_y_cr;
    int  *kept_cr;
    fp_t *fp_cr;
} parsed_cmp_t;

static void parsed_cmp_free(parsed_cmp_t *p)
{
    if (!p) return;
    g_free(p->jpeg_head);
    g_free(p->kept_jpeg);
    free(p->kept_y);  free(p->fp_y);
    free(p->kept_cb); free(p->fp_cb);
    free(p->kept_cr); free(p->fp_cr);
    free(p);
}

static parsed_cmp_t *parse_cmp(const char *cmp_path)
{
    size_t file_size = 0;
    uint8_t *data = read_file_all(cmp_path, &file_size);
    if (!data) return NULL;

    parsed_cmp_t *p = calloc(1, sizeof(parsed_cmp_t));
    if (!p) { g_free(data); return NULL; }

    size_t pos = 0;

    /* magic */
    if (file_size < CMP_MAGIC_LEN || memcmp(data, CMP_MAGIC, CMP_MAGIC_LEN) != 0) {
        fprintf(stderr, "[restore] 无效的 .cmp 文件: %s\n", cmp_path);
        g_free(data); free(p); return NULL;
    }
    pos += CMP_MAGIC_LEN;

    /* version */
    p->version = read_u16(data + pos); pos += 2;

    /* dimensions */
    p->img_width     = read_u16(data + pos); pos += 2;
    p->img_height    = read_u16(data + pos); pos += 2;
    p->chroma_width  = read_u16(data + pos); pos += 2;
    p->chroma_height = read_u16(data + pos); pos += 2;

    /* quality */
    p->orig_Q     = data[pos++];
    p->compress_q = data[pos++];

    /* jpeg_head */
    if (pos + 4 > file_size) goto fail;
    p->jpeg_head_len = read_u32(data + pos); pos += 4;
    if (p->jpeg_head_len > 0) {
        p->jpeg_head = g_malloc(p->jpeg_head_len);
        memcpy(p->jpeg_head, data + pos, p->jpeg_head_len);
        pos += p->jpeg_head_len;
    }

    /* kept_jpeg */
    if (pos + 4 > file_size) goto fail;
    p->kept_jpeg_len = read_u32(data + pos); pos += 4;
    if (p->kept_jpeg_len > 0) {
        p->kept_jpeg = g_malloc(p->kept_jpeg_len);
        memcpy(p->kept_jpeg, data + pos, p->kept_jpeg_len);
        pos += p->kept_jpeg_len;
    }

    /* 解析元数据段的宏 */
#define PARSE_META(nx_name, ny_name, kept_name, fp_name) do { \
        if (pos + 4 > file_size) goto fail; \
        p->nx_name = (int)read_u16(data + pos); pos += 2; \
        p->ny_name = (int)read_u16(data + pos); pos += 2; \
        int _n = p->nx_name * p->ny_name; \
        p->kept_name = calloc((size_t)_n, sizeof(int)); \
        p->fp_name   = calloc((size_t)_n, sizeof(fp_t)); \
        if (!p->kept_name || !p->fp_name) goto fail; \
        for (int _i = 0; _i < _n; _i++) { \
            if (pos >= file_size) goto fail; \
            p->kept_name[_i] = (int)data[pos++]; \
            if (!p->kept_name[_i]) { \
                if (pos + FP_HASH_LEN > file_size) goto fail; \
                memcpy(p->fp_name[_i].data, data + pos, FP_HASH_LEN); \
                pos += FP_HASH_LEN; \
            } \
        } \
    } while(0)

    PARSE_META(num_blocks_x_y,  num_blocks_y_y,  kept_y,  fp_y);
    PARSE_META(num_blocks_x_cb, num_blocks_y_cb, kept_cb, fp_cb);
    PARSE_META(num_blocks_x_cr, num_blocks_y_cr, kept_cr, fp_cr);

#undef PARSE_META

    g_free(data);
    return p;

fail:
    g_free(data);
    parsed_cmp_free(p);
    return NULL;
}

/* 递归查找指定文件名的文件 (用于 source_file 引用解析回退) */
static int find_file_recursive(const char *dir, const char *name,
                               char *out, size_t out_sz)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)) != NULL && found != 0) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char path[MAX_PATH_LEN * 2];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (find_file_recursive(path, name, out, out_sz) == 0)
                found = 0;
        } else if (S_ISREG(st.st_mode) && strcmp(e->d_name, name) == 0) {
            strncpy(out, path, out_sz - 1);
            out[out_sz - 1] = '\0';
            found = 0;
        }
    }
    closedir(d);
    return found;
}

/* 同路径查找: input_dir/name (索引里的 source_file 就是压缩端记录的
 * 相对路径, 同路径即正确源文件) */
static int try_same_path(const char *input_dir, const char *name,
                         char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/%s", input_dir, name);
    struct stat st;
    return (stat(out, &st) == 0) ? 0 : -1;
}

/* 递归搜索 basename (兜底: 恢复输入目录与压缩输出目录结构不一致时)。
 * 代价 = 遍历整棵输入树, 大目录下极贵, 只在同路径都找不到时才用。 */
static int try_recursive(const char *input_dir, const char *name,
                         char *out, size_t out_sz)
{
    const char *base = strrchr(name, '/');
    if (base) base++; else base = name;
    return find_file_recursive(input_dir, base, out, out_sz);
}

/* 解析并区域解码一个源 .cmp; 失败返回 0 */
static int decode_src_cmp(const src_group_t *g, const char *path, int *skipped)
{
    parsed_cmp_t *parsed = parse_cmp(path);
    if (!parsed) return 0;

    int ret = jpeg_decode_regions(parsed->kept_jpeg, parsed->kept_jpeg_len,
                                  g->regs, g->nregs, skipped);
    parsed_cmp_free(parsed);
    if (ret != 0) {
        fprintf(stderr, "[restore] 无法解码源 kept_jpeg: %s\n", path);
        return 0;
    }
    return 1;
}

/* 读文件并区域解码一个源 .jpg (源图当初被放弃 cmp、回退保留原图); 失败返回 0 */
static int decode_src_jpg(const src_group_t *g, const char *path, int *skipped)
{
    size_t len = 0;
    uint8_t *data = read_file_all(path, &len);
    if (!data) return 0;

    int ret = jpeg_decode_regions(data, len, g->regs, g->nregs, skipped);
    g_free(data);
    if (ret != 0) {
        fprintf(stderr, "[restore] 无法解码源 jpg: %s\n", path);
        return 0;
    }
    return 1;
}

/* 解码一个源文件组的全部请求区域。
 *
 * 候选源按优先级: 同路径 .cmp → 同路径 .jpg → 递归 .cmp → 递归 .jpg。
 * 索引里的 source_file 是压缩端记录的相对路径, 压缩写出 cmp 时同路径必
 * 命中; 该源图当初放弃 cmp (输出不小于原图) 时同路径只有 .jpg, 也必须先
 * 试同路径 jpg —— 否则每次都会先做一遍整树递归搜索 (大目录下是主要开销)。
 * 整组只做一次熵解码, 且只对请求区域覆盖的 8x8 块做 IDCT, 解出的像素
 * 直接写入各请求的目标位置。
 * 返回 0 = 已写入; -1 = 源不可用 (该组请求的块保持原状) */
static int decode_source_group(const src_group_t *g, const char *source_file,
                               const char *input_dir)
{
    char full_path[MAX_PATH_LEN];
    char jpg_name[MAX_PATH_LEN];
    int  skipped = 0;
    int  ok = 0;

    snprintf(jpg_name, sizeof(jpg_name), "%s", source_file);
    char *dot = strrchr(jpg_name, '.');
    if (dot) strcpy(dot, ".jpg");

    if (try_same_path(input_dir, source_file, full_path, sizeof(full_path)) == 0)
        ok = decode_src_cmp(g, full_path, &skipped);

    if (!ok && try_same_path(input_dir, jpg_name, full_path, sizeof(full_path)) == 0)
        ok = decode_src_jpg(g, full_path, &skipped);

    if (!ok && try_recursive(input_dir, source_file, full_path, sizeof(full_path)) == 0)
        ok = decode_src_cmp(g, full_path, &skipped);

    if (!ok && try_recursive(input_dir, jpg_name, full_path, sizeof(full_path)) == 0)
        ok = decode_src_jpg(g, full_path, &skipped);

    if (!ok) {
        fprintf(stderr, "[restore] 找不到源文件 (cmp/jpg 均失败): %s\n", source_file);
        return -1;
    }

    if (skipped > 0)
        fprintf(stderr, "[restore] 源 %s: %d 个请求区域越界被跳过\n",
                source_file, skipped);
    DPRINTF("[restore] 源按需解码: %s (%d 个区域)\n", source_file, g->nregs);
    return 0;
}

/* ============================================================
 *  恢复单张 .cmp
 * ============================================================ */

static int restore_single_cmp(const char *cmp_path, const char *input_dir,
                               const char *output_dir)
{
    char full_path[MAX_PATH_LEN];
    snprintf(full_path, sizeof(full_path), "%s/%s", input_dir, cmp_path);

    parsed_cmp_t *p = parse_cmp(full_path);
    if (!p) return -1;

    /* 解码当前图的 kept_jpeg 为像素 (整帧: 本图全部 kept 块都需要) */
    image_t *cur_img = NULL;
    if (jpeg_decode_to_pixels(p->kept_jpeg, p->kept_jpeg_len, &cur_img) != 0) {
        fprintf(stderr, "[restore] 无法解码 kept_jpeg: %s\n", full_path);
        parsed_cmp_free(p);
        return -1;
    }

    int w  = (int)p->img_width;
    int h  = (int)p->img_height;
    int cw = (int)p->chroma_width;
    int ch = (int)p->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)cw * ch;
    uint8_t *y_plane  = cur_img->data;
    uint8_t *cb_plane = cur_img->data + y_size;
    uint8_t *cr_plane = cur_img->data + y_size + cb_size;

    /* ---- 收集 non-kept 块的源区域请求 (自引用直接同平面拷贝) ---- */
    struct {
        uint8_t    *plane;
        int         width;      /* 行距 = 平面宽 (三平面连续存储, 无 padding) */
        int         height;
        int         num_bx, num_by;
        const int  *kept;
        const fp_t *fps;
    } planes[NUM_COMPONENTS] = {
        { y_plane,  w,  h,  p->num_blocks_x_y,  p->num_blocks_y_y,  p->kept_y,  p->fp_y  },
        { cb_plane, cw, ch, p->num_blocks_x_cb, p->num_blocks_y_cb, p->kept_cb, p->fp_cb },
        { cr_plane, cw, ch, p->num_blocks_x_cr, p->num_blocks_y_cr, p->kept_cr, p->fp_cr },
    };
    const char *comp_names[NUM_COMPONENTS] = { "Y", "Cb", "Cr" };

    GHashTable *groups = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, src_group_free);
    int unfilled = 0;

    for (int c = 0; c < NUM_COMPONENTS; c++) {
        for (int by = 0; by < planes[c].num_by; by++) {
            for (int bx = 0; bx < planes[c].num_bx; bx++) {
                int idx = by * planes[c].num_bx + bx;
                if (planes[c].kept[idx]) continue;   /* kept, 已有效 */

                /* 查 fp_index 找源 */
                fp_entry_t *ref = NULL;
                if (fp_index_lookup(&planes[c].fps[idx], c, &ref) != 0 || !ref) {
                    fprintf(stderr, "[restore] 指纹未找到 (%s [%d,%d]): %s\n",
                            comp_names[c], bx, by, cmp_path);
                    unfilled++;
                    continue;
                }

                int dst_x = bx * BLOCK_SIZE;
                int dst_y = by * BLOCK_SIZE;

                /* 自引用: 源块即本图 kept 块, 像素已在当前平面 */
                if (strcmp(ref->source_file, cmp_path) == 0) {
                    copy_block_in_plane(planes[c].plane, planes[c].width,
                                        ref->block_x, ref->block_y, dst_x, dst_y,
                                        planes[c].width, planes[c].height);
                    continue;
                }

                jpeg_region_t reg = {
                    .component  = c,
                    .src_x      = ref->block_x * BLOCK_SIZE,
                    .src_y      = ref->block_y * BLOCK_SIZE,
                    .w          = BLOCK_SIZE,
                    .h          = BLOCK_SIZE,
                    .dst        = planes[c].plane,
                    .dst_stride = planes[c].width,
                    .dst_x      = dst_x,
                    .dst_y      = dst_y,
                };
                src_group_t *g = src_group_get(groups, ref->source_file);
                if (!g || src_group_add(g, &reg) != 0) {
                    fprintf(stderr, "[restore] 请求缓冲分配失败: %s\n", cmp_path);
                    unfilled++;
                }
            }
        }
    }

    /* ---- 每个源文件一次: 只解出被请求的源区域, 直接写入本图平面 ---- */
    if (g_hash_table_size(groups) > 0) {
        GHashTableIter it;
        gpointer key, val;
        g_hash_table_iter_init(&it, groups);
        while (g_hash_table_iter_next(&it, &key, &val)) {
            src_group_t *g = (src_group_t *)val;
            if (decode_source_group(g, (const char *)key, input_dir) != 0)
                unfilled += g->nregs;
        }
    }
    g_hash_table_destroy(groups);

    if (unfilled > 0)
        DPRINTF("[restore] %s: %d 个 non-kept 块未能填充\n", cmp_path, unfilled);

    /* ---- 统计钩子 (bench_abs_delta_pxdedup) ----
     * 在重编码之前回调: cur_img 此刻是完整的重编码前内存还原像素
     * (kept_jpeg 解码 + non-kept 源块回填), 是差量统计的唯一有效形态 */
    if (restore_stats_hook)
        restore_stats_hook(cmp_path, cur_img);

    /* ---- 跳过重编码与落盘 (bench 统计口径止于重编码前像素) ---- */
    if (!g_restore_write_top) {
        image_destroy(cur_img);
        parsed_cmp_free(p);
        return 0;
    }

    /* ---- 重新压缩为 JPG (用 jpeg_head) ----
     * 保留子目录结构: cmp_path 是相对 input_dir 的路径, 去扩展名 + .jpg */
    char out_path[MAX_PATH_LEN];
    {
        char rel_jpg[MAX_PATH_LEN];
        size_t rlen = strlen(cmp_path);
        const char *dot = strrchr(cmp_path, '.');
        if (dot) rlen = (size_t)(dot - cmp_path);
        if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
        memcpy(rel_jpg, cmp_path, rlen);
        memcpy(rel_jpg + rlen, ".jpg", 5);  /* 含 '\0' */
        snprintf(out_path, sizeof(out_path), "%s/%s", output_dir, rel_jpg);

        /* 创建输出文件的父目录 */
        char dir[MAX_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) { *slash = '\0'; ensure_dir_exists(dir); }
    }

    /* 编码像素为 JPEG (jpeg_head替换格式) */
    uint8_t *enc_buf = NULL;
    size_t   enc_len = 0;
    int ret = jpeg_encode_pixels_with_quality(
        y_plane, cb_plane, cr_plane,
        w, h, cw, ch,
        p->jpeg_head, p->jpeg_head_len,
        p->orig_Q, 0,  /* include_head=0, jpeg_head替换 */
        &enc_buf, &enc_len);

    if (ret != 0 || !enc_buf) {
        fprintf(stderr, "[restore] JPEG编码失败: %s\n", cmp_path);
        image_destroy(cur_img);
        parsed_cmp_free(p);
        return -1;
    }

    FILE *outfp = fopen(out_path, "wb");
    if (outfp) {
        fwrite(enc_buf, 1, enc_len, outfp);
        fclose(outfp);
    } else {
        fprintf(stderr, "[restore] 无法创建输出文件: %s\n", out_path);
    }
    g_free(enc_buf);

    DPRINTF("[restore] 恢复完成: %s → %s\n", cmp_path, out_path);

    image_destroy(cur_img);
    parsed_cmp_free(p);
    return 0;
}

/* ============================================================
 *  bench_restore_pxdedup 专用入口
 * ============================================================ */

/* 单图恢复: 指纹索引的加载/释放由调用方负责 (bench 生命周期内
 * 常驻), 其余语义与 restore_run 目录模式一致 */
int restore_run_single(const char *cmp_path, const char *input_dir,
                       const char *output_dir)
{
    if (!cmp_path || !input_dir || !output_dir) return -1;
    return restore_single_cmp(cmp_path, input_dir, output_dir);
}

/* 统计一个 cmp 通过指纹引用的其他文件数量 (按 source_file 去重):
 * 逐个非 kept 块查 fp_index, 收集引用的源文件名。键为索引内指针,
 * 索引生命周期覆盖本函数调用即可。解析失败返回 -1。 */
int restore_count_refs(const char *cmp_path, const char *input_dir)
{
    char full_path[MAX_PATH_LEN * 2];
    snprintf(full_path, sizeof(full_path), "%s/%s", input_dir, cmp_path);

    parsed_cmp_t *p = parse_cmp(full_path);
    if (!p) return -1;

    struct {
        int         nx, ny;
        const int  *kept;
        const fp_t *fps;
    } planes[NUM_COMPONENTS] = {
        { p->num_blocks_x_y,  p->num_blocks_y_y,  p->kept_y,  p->fp_y  },
        { p->num_blocks_x_cb, p->num_blocks_y_cb, p->kept_cb, p->fp_cb },
        { p->num_blocks_x_cr, p->num_blocks_y_cr, p->kept_cr, p->fp_cr },
    };

    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    int count = 0;

    for (int c = 0; c < NUM_COMPONENTS; c++) {
        int n = planes[c].nx * planes[c].ny;
        for (int i = 0; i < n; i++) {
            if (planes[c].kept[i]) continue;   /* kept 块不引用外部文件 */
            fp_entry_t *ref = NULL;
            if (fp_index_lookup(&planes[c].fps[i], c, &ref) != 0 || !ref ||
                !ref->source_file)
                continue;
            if (!g_hash_table_contains(seen, ref->source_file)) {
                g_hash_table_add(seen, (gpointer)ref->source_file);
                count++;
            }
        }
    }

    g_hash_table_destroy(seen);
    parsed_cmp_free(p);
    return count;
}

/* ============================================================
 *  主恢复入口
 * ============================================================ */

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".cmp") == 0;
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

int restore_run(const char *input_dir, const char *output_dir)
{
    if (!input_dir || !output_dir) return -1;

    DPRINTF("[restore] 开始恢复: %s → %s\n", input_dir, output_dir);

    ensure_dir_exists(output_dir);

    /* 加载三路指纹索引 */
    fp_index_init();
    fp_index_deserialize(input_dir);

    /* 递归遍历 .cmp 文件 */
    size_t root_len = strlen(input_dir);
    g_rstack_top = -1;
    g_rstack_cap = RSTACK_INIT_CAP;
    g_rstack = malloc((size_t)g_rstack_cap * sizeof(char *));
    if (!g_rstack) {
        fprintf(stderr, "[restore] 目录栈初始化失败\n");
        fp_index_cleanup();
        return -1;
    }
    rdir_push(input_dir);
    if (rdir_open_next() != 0) {
        fprintf(stderr, "[restore] 无法打开输入目录: %s\n", input_dir);
        rdir_cleanup();
        fp_index_cleanup();
        return -1;
    }

    int count = 0, errors = 0;
    struct dirent *entry;

    for (;;) {
        while ((entry = readdir(g_rdir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;

            char full_path[MAX_PATH_LEN * 2];
            snprintf(full_path, sizeof(full_path), "%s/%s", g_rcur_dir, entry->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0)
                continue;

            if (S_ISDIR(st.st_mode)) {
                rdir_push(full_path);
                continue;
            }

            if (!S_ISREG(st.st_mode) || !is_cmp_file(entry->d_name))
                continue;

            /* 计算相对 input_dir 的路径 (供 source_file 解析用) */
            const char *rel = full_path + root_len;
            while (*rel == '/') rel++;

            if (restore_single_cmp(rel, input_dir, output_dir) != 0)
                errors++;
            else
                count++;
        }

        if (rdir_open_next() != 0)
            break;
    }

    rdir_cleanup();

    fp_index_cleanup();

    DPRINTF("[restore] 恢复完成: %d 成功, %d 失败\n", count, errors);
    return 0;
}
