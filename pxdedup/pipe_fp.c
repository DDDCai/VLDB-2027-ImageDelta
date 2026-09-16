/**
 * pipe_fp.c - Stage 3: 计算指纹
 *
 * Y/Cb/Cr 三路各自独立 50x50 块网格。
 * 每块: 50×50像素 → 10×10个5×5子块 → 子块均值a → a/5量化得b (0~51) → 100字节 → SHA-1指纹
 * 边缘不足50px的块: 实际像素区域用于计算, 右/下不足部分填0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxdedup.h"

int pipe_fp_init(void)
{
    DPRINTF("[pipe_fp] 初始化完成\n");
    return 0;
}

/* 计算 ceil(a / b) */
static inline int ceil_div(int a, int b)
{
    return (a + b - 1) / b;
}

/* 从像素平面提取 50x50 区域 (带零填充边缘) */
static void extract_block(const uint8_t *plane, int plane_w, int plane_h,
                           int bx, int by, uint8_t *block)
{
    memset(block, 0, BLOCK_SIZE * BLOCK_SIZE);
    for (int y = 0; y < BLOCK_SIZE; y++) {
        int py = by * BLOCK_SIZE + y;
        if (py >= plane_h) break;
        int copy_w = BLOCK_SIZE;
        if (bx * BLOCK_SIZE + BLOCK_SIZE > plane_w)
            copy_w = plane_w - bx * BLOCK_SIZE;
        if (copy_w <= 0) break;
        memcpy(block + (size_t)y * BLOCK_SIZE,
               plane + (size_t)py * plane_w + (size_t)bx * BLOCK_SIZE,
               (size_t)copy_w);
    }
}

/* 计算一个块的 SHA-1 指纹 (20字节) */
static int compute_block_fp(const uint8_t *block, int bw, int bh, fp_t *fp_out)
{
    /* 50×50像素 → 10×10 个5×5子块 → 子块均值a → a/5 → b → 拼100字节 */
    int sub_per_dim = BLOCK_SIZE / SUB_SIZE;  /* 10 */
    uint8_t values[SUB_PER_BLOCK];  /* 100 bytes */
    int idx = 0;

    for (int sy = 0; sy < sub_per_dim; sy++) {
        for (int sx = 0; sx < sub_per_dim; sx++) {
            int sum = 0;
            int count = 0;
            for (int y = sy * SUB_SIZE; y < (sy + 1) * SUB_SIZE && y < bh; y++) {
                for (int x = sx * SUB_SIZE; x < (sx + 1) * SUB_SIZE && x < bw; x++) {
                    sum += block[y * BLOCK_SIZE + x];
                    count++;
                }
            }
            int a = count > 0 ? sum / count : 0;
            int b = a / PXDEDUP_QUANT_DIV;
            if (b > 255) b = 255;
            values[idx++] = (uint8_t)b;
        }
    }

    /* SHA-1 → hex string → raw bytes */
    char *hash_str = g_compute_checksum_for_data(G_CHECKSUM_SHA1,
                                                  values, (gsize)idx);
    if (!hash_str) return -1;

    /* hex 字符串转 32 字节 fp_t */
    for (int i = 0; i < FP_HASH_LEN; i++) {
        unsigned int byte_val;
        sscanf(hash_str + i * 2, "%2x", &byte_val);
        fp_out->data[i] = (uint8_t)byte_val;
    }
    g_free(hash_str);
    return 0;
}

/* 计算一路的指纹数组 */
static int compute_fps_for_component(const uint8_t *plane, int plane_w, int plane_h,
                                      int *num_bx_out, int *num_by_out,
                                      fp_t **fps_out)
{
    int num_bx = ceil_div(plane_w, BLOCK_SIZE);
    int num_by = ceil_div(plane_h, BLOCK_SIZE);

    fp_t *fps = malloc((size_t)num_bx * num_by * sizeof(fp_t));
    if (!fps) return -1;

    for (int by = 0; by < num_by; by++) {
        for (int bx = 0; bx < num_bx; bx++) {
            uint8_t block[BLOCK_SIZE * BLOCK_SIZE];
            int actual_w = BLOCK_SIZE;
            int actual_h = BLOCK_SIZE;
            if (bx == num_bx - 1 && plane_w % BLOCK_SIZE != 0)
                actual_w = plane_w % BLOCK_SIZE;
            if (by == num_by - 1 && plane_h % BLOCK_SIZE != 0)
                actual_h = plane_h % BLOCK_SIZE;

            extract_block(plane, plane_w, plane_h, bx, by, block);
            compute_block_fp(block, actual_w, actual_h,
                             &fps[(size_t)by * num_bx + bx]);
        }
    }

    *num_bx_out = num_bx;
    *num_by_out = num_by;
    *fps_out    = fps;
    return 0;
}

int pipe_fp_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* 上游 dct_decode 失败 (如 4 分量 CMYK 图): 静默空走, 失败已在上游
     * 报告, item 继续流转到 write 回退保留原图 */
    if (item->decode_failed)
        return 0;

    if (!item->image) {
        fprintf(stderr, "[pipe_fp] 无效的图像数据\n");
        return -1;
    }

    image_t *img = item->image;
    int w   = img->width;
    int h   = img->height;
    int cw  = img->chroma_width;
    int ch  = img->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)cw * ch;
    const uint8_t *y_plane  = img->data;
    const uint8_t *cb_plane = img->data + y_size;
    const uint8_t *cr_plane = img->data + y_size + cb_size;

    /* Y 路 */
    if (compute_fps_for_component(y_plane, w, h,
                                   &item->num_blocks_x_y, &item->num_blocks_y_y,
                                   &item->block_fp_y) != 0) {
        fprintf(stderr, "[pipe_fp] Y路指纹计算失败: %s\n", item->filepath);
        return -1;
    }

    /* Cb 路 */
    if (compute_fps_for_component(cb_plane, cw, ch,
                                   &item->num_blocks_x_cb, &item->num_blocks_y_cb,
                                   &item->block_fp_cb) != 0) {
        fprintf(stderr, "[pipe_fp] Cb路指纹计算失败: %s\n", item->filepath);
        return -1;
    }

    /* Cr 路 */
    if (compute_fps_for_component(cr_plane, cw, ch,
                                   &item->num_blocks_x_cr, &item->num_blocks_y_cr,
                                   &item->block_fp_cr) != 0) {
        fprintf(stderr, "[pipe_fp] Cr路指纹计算失败: %s\n", item->filepath);
        return -1;
    }

    /* 分配 kept 数组 (全初始化为 1=kept, pipe_dedup 会修改) */
    int n_blocks_y  = item->num_blocks_x_y  * item->num_blocks_y_y;
    int n_blocks_cb = item->num_blocks_x_cb * item->num_blocks_y_cb;
    int n_blocks_cr = item->num_blocks_x_cr * item->num_blocks_y_cr;

    item->block_kept_y  = malloc((size_t)n_blocks_y  * sizeof(int));
    item->block_kept_cb = malloc((size_t)n_blocks_cb * sizeof(int));
    item->block_kept_cr = malloc((size_t)n_blocks_cr * sizeof(int));

    if (!item->block_kept_y || !item->block_kept_cb || !item->block_kept_cr) {
        fprintf(stderr, "[pipe_fp] kept数组分配失败: %s\n", item->filepath);
        return -1;
    }

    /* 全部初始标记为 kept=1 */
    for (int i = 0; i < n_blocks_y;  i++) item->block_kept_y[i]  = 1;
    for (int i = 0; i < n_blocks_cb; i++) item->block_kept_cb[i] = 1;
    for (int i = 0; i < n_blocks_cr; i++) item->block_kept_cr[i] = 1;

    DPRINTF("[pipe_fp] 指纹计算完成: %s (Y:%dx%d blocks, Cb:%dx%d blocks, Cr:%dx%d blocks)\n",
           item->filepath,
           item->num_blocks_x_y, item->num_blocks_y_y,
           item->num_blocks_x_cb, item->num_blocks_y_cb,
           item->num_blocks_x_cr, item->num_blocks_y_cr);

    return 0;
}

void pipe_fp_cleanup(void)
{
    DPRINTF("[pipe_fp] 资源已释放\n");
}
