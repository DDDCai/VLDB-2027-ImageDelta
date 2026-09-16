/**
 * pipe_compress.c - Stage 5: 拼保留像素图 + JPEG压缩 + 组装.cmp
 *
 * 三平面各自按 block_kept_* 拼图 (kept=复制像素, not_kept=填0)
 * 然后用 jpeg_set_quality(q) 压缩为 JPEG, 再组装 .cmp 二进制.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxdedup.h"

int pipe_compress_init(void)
{
    DPRINTF("[pipe_compress] 初始化完成\n");
    return 0;
}

/* 写 2B LE */
static void write_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

/* 写 4B LE */
static void write_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* 对单平面按 kept 数组拼图: kept 复制像素, not_kept 填 0 */
static uint8_t *assemble_plane(const uint8_t *src, int plane_w, int plane_h,
                                int num_bx, int num_by,
                                const int *block_kept)
{
    size_t total = (size_t)plane_w * plane_h;
    uint8_t *dst = calloc(total, 1);
    if (!dst) return NULL;

    for (int by = 0; by < num_by; by++) {
        for (int bx = 0; bx < num_bx; bx++) {
            int idx = by * num_bx + bx;
            if (!block_kept[idx]) continue;  /* 不保留, 保持 0 */

            /* 拷贝该块像素 */
            int block_w = BLOCK_SIZE;
            int block_h = BLOCK_SIZE;
            if (bx == num_bx - 1 && plane_w % BLOCK_SIZE != 0)
                block_w = plane_w % BLOCK_SIZE;
            if (by == num_by - 1 && plane_h % BLOCK_SIZE != 0)
                block_h = plane_h % BLOCK_SIZE;

            for (int y = 0; y < block_h; y++) {
                int py = by * BLOCK_SIZE + y;
                if (py >= plane_h) break;
                memcpy(dst + (size_t)py * plane_w + (size_t)bx * BLOCK_SIZE,
                       src + (size_t)py * plane_w + (size_t)bx * BLOCK_SIZE,
                       (size_t)block_w);
            }
        }
    }
    return dst;
}

/* 计算 .cmp 文件大小 */
static size_t compute_cmp_size(const pipe_item_t *item)
{
    size_t sz = 0;
    sz += CMP_MAGIC_LEN;           /* magic */
    sz += 2;                        /* version */
    sz += 2 + 2 + 2 + 2;           /* img_width, img_height, chroma_width, chroma_height */
    sz += 1 + 1;                   /* orig_Q, compress_q */
    sz += 4 + item->jpeg_head_len; /* jpeg_head_len + jpeg_head */
    sz += 4 + item->cmp_len;       /* kept_jpeg (cmp_len 里面是 kept_jpeg) */

    /* Y 元数据段 */
    sz += 2 + 2;                   /* num_blocks_x_y, num_blocks_y_y */
    for (int i = 0; i < item->num_blocks_x_y * item->num_blocks_y_y; i++) {
        sz += 1;                   /* kept flag */
        if (!item->block_kept_y[i]) sz += FP_HASH_LEN;
    }

    /* Cb 元数据段 */
    sz += 2 + 2;
    for (int i = 0; i < item->num_blocks_x_cb * item->num_blocks_y_cb; i++) {
        sz += 1;
        if (!item->block_kept_cb[i]) sz += FP_HASH_LEN;
    }

    /* Cr 元数据段 */
    sz += 2 + 2;
    for (int i = 0; i < item->num_blocks_x_cr * item->num_blocks_y_cr; i++) {
        sz += 1;
        if (!item->block_kept_cr[i]) sz += FP_HASH_LEN;
    }

    return sz;
}

/* 序列化 .cmp 到内存 */
static int serialize_cmp(const pipe_item_t *item, uint8_t **out, size_t *out_len)
{
    size_t total = compute_cmp_size(item);
    uint8_t *buf = g_malloc(total);
    if (!buf) return -1;
    size_t pos = 0;

    /* magic */
    memcpy(buf + pos, CMP_MAGIC, CMP_MAGIC_LEN); pos += CMP_MAGIC_LEN;
    /* version */
    write_u16(buf + pos, CMP_VERSION); pos += 2;
    /* image dimensions */
    write_u16(buf + pos, (uint16_t)item->image->width);   pos += 2;
    write_u16(buf + pos, (uint16_t)item->image->height);  pos += 2;
    write_u16(buf + pos, (uint16_t)item->image->chroma_width);  pos += 2;
    write_u16(buf + pos, (uint16_t)item->image->chroma_height); pos += 2;
    /* quality */
    buf[pos++] = (uint8_t)item->quality_Q;
    buf[pos++] = (uint8_t)item->compress_q;
    /* jpeg_head */
    write_u32(buf + pos, (uint32_t)item->jpeg_head_len); pos += 4;
    memcpy(buf + pos, item->jpeg_head, item->jpeg_head_len); pos += item->jpeg_head_len;
    /* kept_jpeg (通过 cmp_data 传入) */
    write_u32(buf + pos, (uint32_t)item->cmp_len); pos += 4;
    memcpy(buf + pos, item->cmp_data, item->cmp_len); pos += item->cmp_len;

    /* 写元数据段的辅助宏 */
#define WRITE_META(num_bx, num_by, block_kept, block_fp) do { \
        write_u16(buf + pos, (uint16_t)(num_bx)); pos += 2; \
        write_u16(buf + pos, (uint16_t)(num_by)); pos += 2; \
        for (int _i = 0; _i < (num_bx)*(num_by); _i++) { \
            buf[pos++] = (uint8_t)(block_kept[_i] ? 1 : 0); \
            if (!block_kept[_i]) { \
                memcpy(buf + pos, block_fp[_i].data, FP_HASH_LEN); \
                pos += FP_HASH_LEN; \
            } \
        } \
    } while(0)

    WRITE_META(item->num_blocks_x_y, item->num_blocks_y_y,
               item->block_kept_y, item->block_fp_y);
    WRITE_META(item->num_blocks_x_cb, item->num_blocks_y_cb,
               item->block_kept_cb, item->block_fp_cb);
    WRITE_META(item->num_blocks_x_cr, item->num_blocks_y_cr,
               item->block_kept_cr, item->block_fp_cr);

#undef WRITE_META

    *out     = buf;
    *out_len = total;
    return 0;
}

int pipe_compress_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* 上游 dct_decode 失败: 静默空走 (cmp_data 保持 NULL, write 回退保留原图) */
    if (item->decode_failed)
        return 0;

    if (!item->image) {
        fprintf(stderr, "[pipe_compress] 无效条目\n");
        return -1;
    }

    image_t *img = item->image;
    int w  = img->width,  h  = img->height;
    int cw = img->chroma_width, ch = img->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)cw * ch;
    const uint8_t *y_plane  = img->data;
    const uint8_t *cb_plane = img->data + y_size;
    const uint8_t *cr_plane = img->data + y_size + cb_size;

    /* 三平面各自按 kept 拼图 */
    uint8_t *kept_y  = assemble_plane(y_plane,  w,  h,
                                       item->num_blocks_x_y,  item->num_blocks_y_y,
                                       item->block_kept_y);
    uint8_t *kept_cb = assemble_plane(cb_plane, cw, ch,
                                       item->num_blocks_x_cb, item->num_blocks_y_cb,
                                       item->block_kept_cb);
    uint8_t *kept_cr = assemble_plane(cr_plane, cw, ch,
                                       item->num_blocks_x_cr, item->num_blocks_y_cr,
                                       item->block_kept_cr);

    if (!kept_y || !kept_cb || !kept_cr) {
        free(kept_y); free(kept_cb); free(kept_cr);
        fprintf(stderr, "[pipe_compress] 拼图分配失败: %s\n", item->filepath);
        return -1;
    }

    /* 用 quality=q 压缩 kept 像素为 JPEG */
    uint8_t *kept_jpeg    = NULL;
    size_t   kept_jpeg_len = 0;
    int ret = jpeg_encode_pixels_with_quality(
        kept_y, kept_cb, kept_cr,
        w, h, cw, ch,
        item->jpeg_head, item->jpeg_head_len,
        item->compress_q, 0,  /* include_head=0, 用 jpeg_head替换 */
        &kept_jpeg, &kept_jpeg_len);

    free(kept_y); free(kept_cb); free(kept_cr);

    if (ret != 0 || !kept_jpeg) {
        fprintf(stderr, "[pipe_compress] JPEG编码失败: %s\n", item->filepath);
        return -1;
    }

    /* 暂存 kept_jpeg 到 cmp_data/cmp_len (组装 .cmp 时会用到) */
    item->cmp_data = kept_jpeg;
    item->cmp_len  = kept_jpeg_len;

    /* 组装 .cmp 二进制 */
    uint8_t *cmp_buf  = NULL;
    size_t   cmp_total = 0;
    if (serialize_cmp(item, &cmp_buf, &cmp_total) != 0) {
        fprintf(stderr, "[pipe_compress] .cmp 序列化失败: %s\n", item->filepath);
        g_free(kept_jpeg);
        item->cmp_data = NULL;
        return -1;
    }

    /* 替换: .cmp 数据覆盖 kept_jpeg */
    g_free(kept_jpeg);

    /* 构造基础路径: 保留子目录结构 (rel_path 去扩展名) */
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : item->filepath;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);

        /* .cmp 不比原始 JPEG 小时, 放弃 cmp 直接保留原 JPEG */
        if (cmp_total >= item->orig_size) {
            g_free(cmp_buf);
            item->cmp_data = NULL;
            item->cmp_len  = 0;
            memcpy(item->output_path + blen, ".jpg", 5);  /* 含 '\0' */
            DPRINTF("[pipe_compress] cmp >= 原图, 保留原 JPEG: %s → %s\n",
                   item->filepath, item->output_path);
        } else {
            item->cmp_data = cmp_buf;
            item->cmp_len  = cmp_total;
            memcpy(item->output_path + blen, ".cmp", 5);  /* 含 '\0' */
            DPRINTF("[pipe_compress] 压缩完成: %s → %s (%zu bytes)\n",
                   item->filepath, item->output_path, cmp_total);
        }
    }

    return 0;
}

void pipe_compress_cleanup(void)
{
    DPRINTF("[pipe_compress] 资源已释放\n");
}
