/**
 * restore.c - PXDedup 恢复模式
 *
 * 流程:
 *   1. 加载三路 fp_index
 *   2. 遍历 .cmp 文件
 *   3. 解析 .cmp 获取 kept_jpeg + jpeg_head + 三路块元数据
 *   4. 解码 kept_jpeg 为像素
 *   5. 对 non-kept 块: 三路独立查 fp_index → 找到源 cmp → 提取块像素 → 填充
 *   6. 用 jpeg_head 重压为 JPG 输出
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "pxdedup.h"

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

/* cached source pixels; 每张图片的 restore_single_cmp 内独立维护一个 cache,
 * 避免同张图中多个 non-kept 块重复解码同一源 cmp。图片完成后整个 cache 释放。 */
typedef struct {
    image_t *image;
    uint8_t *y, *cb, *cr;   /* shortcut pointers */
} cached_cmp_t;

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
    FILE *fp = fopen(cmp_path, "rb");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    size_t file_size = (size_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);

    uint8_t *data = g_malloc(file_size);
    if (!data || fread(data, 1, file_size, fp) != file_size) {
        fclose(fp);
        g_free(data);
        return NULL;
    }
    fclose(fp);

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

/* ============================================================
 *  恢复时的块像素提取和填充
 * ============================================================ */

static int fill_block_from_src(uint8_t *dst_plane, int dst_w,
                                int dst_bx, int dst_by,
                                const cached_cmp_t *src_cache,
                                int src_bx, int src_by,
                                int plane_w, int plane_h,
                                int component)
{
    const uint8_t *src_plane = NULL;
    switch (component) {
        case COMPONENT_Y:  src_plane = src_cache->y;  break;
        case COMPONENT_CB: src_plane = src_cache->cb; break;
        case COMPONENT_CR: src_plane = src_cache->cr; break;
        default: return -1;
    }

    int bw = BLOCK_SIZE;
    int bh = BLOCK_SIZE;
    int src_x = src_bx * BLOCK_SIZE;
    int src_y = src_by * BLOCK_SIZE;
    if (src_x >= plane_w || src_y >= plane_h) return 0;

    if (src_x + BLOCK_SIZE > plane_w) bw = plane_w - src_x;
    if (src_y + BLOCK_SIZE > plane_h) bh = plane_h - src_y;

    int dst_x = dst_bx * BLOCK_SIZE;
    int dst_y = dst_by * BLOCK_SIZE;

    for (int y = 0; y < bh; y++)
        memcpy(dst_plane + (size_t)(dst_y + y) * dst_w + dst_x,
               src_plane + (size_t)(src_y + y) * plane_w + src_x, (size_t)bw);

    return 0;
}

/* ============================================================
 *  cache: cmp_path → cached_cmp_t*  (per-image, 无 LRU)
 * ============================================================ */

static void cached_cmp_free(cached_cmp_t *c)
{
    if (!c) return;
    if (c->image) image_destroy(c->image);
    free(c);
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

/* 解析源文件完整路径: 先平铺查找 (input_dir/name), 找不到则递归搜索 basename */
static int resolve_source_path(const char *input_dir, const char *name,
                               char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/%s", input_dir, name);
    struct stat st;
    if (stat(out, &st) == 0)
        return 0;

    const char *base = strrchr(name, '/');
    if (base) base++; else base = name;
    return find_file_recursive(input_dir, base, out, out_sz);
}

/* 按需解码 source cmp 并加入 cache */
static cached_cmp_t *get_or_decode_cmp(GHashTable *cache,
                                        const char *cmp_path, const char *input_dir)
{
    cached_cmp_t *cached = (cached_cmp_t *)g_hash_table_lookup(cache, cmp_path);
    if (cached) return cached;

    image_t *img = NULL;
    char full_path[MAX_PATH_LEN];

    /* 1. 先尝试作为 .cmp 解析 (平铺优先, 找不到则递归搜索 basename) */
    if (resolve_source_path(input_dir, cmp_path, full_path, sizeof(full_path)) == 0) {
        parsed_cmp_t *parsed = parse_cmp(full_path);
        if (parsed) {
            if (jpeg_decode_to_pixels(parsed->kept_jpeg, parsed->kept_jpeg_len, &img) != 0) {
                fprintf(stderr, "[restore] 无法解码源 kept_jpeg: %s\n", full_path);
                parsed_cmp_free(parsed);
                return NULL;
            }
            parsed_cmp_free(parsed);
        }
    }

    /* 2. .cmp 解析失败, 尝试同名 .jpg (该源图当初被放弃 cmp、回退为原图) */
    if (!img) {
        char jpg_name[MAX_PATH_LEN];
        snprintf(jpg_name, sizeof(jpg_name), "%s", cmp_path);
        char *dot = strrchr(jpg_name, '.');
        if (dot) strcpy(dot, ".jpg");
        if (resolve_source_path(input_dir, jpg_name, full_path, sizeof(full_path)) == 0) {
            if (jpeg_decode_file_to_pixels(full_path, &img) != 0) {
                fprintf(stderr, "[restore] 无法解码源 jpg: %s\n", full_path);
                return NULL;
            }
            DPRINTF("[restore] 从 JPEG 源解码: %s (%dx%d)\n",
                    cmp_path, img->width, img->height);
        }
    }

    if (!img) {
        fprintf(stderr, "[restore] 找不到源文件 (cmp/jpg 均失败): %s\n", cmp_path);
        return NULL;
    }

    cached = malloc(sizeof(cached_cmp_t));
    if (!cached) {
        image_destroy(img);
        return NULL;
    }

    cached->image = img;
    size_t y_size  = (size_t)img->width * img->height;
    size_t cb_size = (size_t)img->chroma_width * img->chroma_height;
    cached->y  = img->data;
    cached->cb = img->data + y_size;
    cached->cr = img->data + y_size + cb_size;

    g_hash_table_insert(cache, g_strdup(cmp_path), cached);

    DPRINTF("[restore] 临时缓存源: %s (%dx%d)\n", cmp_path, img->width, img->height);
    return cached;
}

/* 释放 cache 中所有条目 */
static void cache_destroy(GHashTable *cache)
{
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, cache);
    while (g_hash_table_iter_next(&iter, &k, &v))
        cached_cmp_free((cached_cmp_t *)v);
    g_hash_table_destroy(cache);
}

/* ============================================================
 *  恢复单张 .cmp
 * ============================================================ */

static int restore_single_cmp(const char *cmp_path, const char *input_dir,
                               const char *output_dir)
{
    /* 每张图片独立的缓存, 避免重复解码同一源 cmp */
    GHashTable *cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    char full_path[MAX_PATH_LEN];
    snprintf(full_path, sizeof(full_path), "%s/%s", input_dir, cmp_path);

    parsed_cmp_t *p = parse_cmp(full_path);
    if (!p) { cache_destroy(cache); return -1; }

    /* 解码当前图的 kept_jpeg 为像素 */
    image_t *cur_img = NULL;
    if (jpeg_decode_to_pixels(p->kept_jpeg, p->kept_jpeg_len, &cur_img) != 0) {
        fprintf(stderr, "[restore] 无法解码 kept_jpeg: %s\n", full_path);
        parsed_cmp_free(p);
        cache_destroy(cache);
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

    /* ---- 填充 Y 路 non-kept 块 ---- */
    for (int by = 0; by < p->num_blocks_y_y; by++) {
        for (int bx = 0; bx < p->num_blocks_x_y; bx++) {
            int idx = by * p->num_blocks_x_y + bx;
            if (p->kept_y[idx]) continue;  /* kept, 已有效 */

            /* 查 fp_index 找源 */
            fp_entry_t *ref = NULL;
            if (fp_index_lookup(&p->fp_y[idx], COMPONENT_Y, &ref) != 0 || !ref) {
                fprintf(stderr, "[restore] 指纹未找到 (Y [%d,%d]): %s\n", bx, by, cmp_path);
                continue;
            }
            cached_cmp_t *src = get_or_decode_cmp(cache, ref->source_file, input_dir);
            if (!src) continue;

            fill_block_from_src(y_plane, w, bx, by, src,
                                ref->block_x, ref->block_y,
                                src->image->width, src->image->height, COMPONENT_Y);
        }
    }

    /* ---- 填充 Cb 路 non-kept 块 ---- */
    for (int by = 0; by < p->num_blocks_y_cb; by++) {
        for (int bx = 0; bx < p->num_blocks_x_cb; bx++) {
            int idx = by * p->num_blocks_x_cb + bx;
            if (p->kept_cb[idx]) continue;

            fp_entry_t *ref = NULL;
            if (fp_index_lookup(&p->fp_cb[idx], COMPONENT_CB, &ref) != 0 || !ref)
                continue;
            cached_cmp_t *src = get_or_decode_cmp(cache, ref->source_file, input_dir);
            if (!src) continue;

            fill_block_from_src(cb_plane, cw, bx, by, src,
                                ref->block_x, ref->block_y,
                                src->image->chroma_width, src->image->chroma_height, COMPONENT_CB);
        }
    }

    /* ---- 填充 Cr 路 non-kept 块 ---- */
    for (int by = 0; by < p->num_blocks_y_cr; by++) {
        for (int bx = 0; bx < p->num_blocks_x_cr; bx++) {
            int idx = by * p->num_blocks_x_cr + bx;
            if (p->kept_cr[idx]) continue;

            fp_entry_t *ref = NULL;
            if (fp_index_lookup(&p->fp_cr[idx], COMPONENT_CR, &ref) != 0 || !ref)
                continue;
            cached_cmp_t *src = get_or_decode_cmp(cache, ref->source_file, input_dir);
            if (!src) continue;

            fill_block_from_src(cr_plane, cw, bx, by, src,
                                ref->block_x, ref->block_y,
                                src->image->chroma_width, src->image->chroma_height, COMPONENT_CR);
        }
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
        cache_destroy(cache);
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
    cache_destroy(cache);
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
