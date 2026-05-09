/**
 * restore_selective.c - DIFF_METHOD_PIXEL_SELECTIVE / DIFF_METHOD_PIXEL_ENTROPY 恢复
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

extern uint8_t *rle_decode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len);

extern uint8_t *downsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern uint8_t *upsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern int jpeg_pixels_roundtrip(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                  int w, int h, int cw, int ch,
                                  const uint8_t *jpeg_head, size_t jpeg_head_len,
                                  image_t **out_img);

typedef struct {
    uint8_t *y;
    uint8_t *cb;
    uint8_t *cr;
    size_t y_len;
    size_t cb_len;
    size_t cr_len;
} pixel_diff_t;

typedef struct {
    int16_t *y;
    int16_t *cb;
    int16_t *cr;
    size_t y_count;
    size_t cb_count;
    size_t cr_count;
} dct_residual_t;

/* ============================================================
 *  步骤1: 解压像素域差量
 * ============================================================ */

static int decompress_pixel_diff(const cmp_data_t *cmp,
                                  const int cur_bw[3], const int cur_bh[3],
                                  pixel_diff_t *diff)
{
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    /* 全平面差量格式 */
    size_t y_plane_size = (size_t)cur_w * cur_h;
    size_t cb_plane_size = (size_t)cur_cw * cur_ch;

    /* 先解压差量数据 */
    uint8_t *y_decomp = cmp_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                              y_plane_size * 2, cmp->compress_method, &diff->y_len);
    uint8_t *cb_decomp = cmp_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                               cb_plane_size * 4, cmp->compress_method, &diff->cb_len);
    uint8_t *cr_decomp = cmp_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                               cb_plane_size * 4, cmp->compress_method, &diff->cr_len);

    if (!y_decomp || !cb_decomp || !cr_decomp) {
        fprintf(stderr, "[restore:sel] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    DPRINTF("[restore:sel] 像素差量解压完成 (RLE前): Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);

    /* 游程解码恢复连续的 0 值 */
    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    diff->y = rle_decode_zeros(y_decomp, diff->y_len, &y_rle_len);
    diff->cb = rle_decode_zeros(cb_decomp, diff->cb_len, &cb_rle_len);
    diff->cr = rle_decode_zeros(cr_decomp, diff->cr_len, &cr_rle_len);

    /* 释放解压后的临时数据 */
    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);

    if (!diff->y || !diff->cb || !diff->cr) {
        fprintf(stderr, "[restore:sel] RLE 解码失败\n");
        g_free(diff->y); g_free(diff->cb); g_free(diff->cr);
        return -1;
    }

    /* 更新实际长度 */
    diff->y_len = y_rle_len;
    diff->cb_len = cb_rle_len;
    diff->cr_len = cr_rle_len;

    DPRINTF("[restore:sel] 像素差量RLE解码完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);
    return 0;
}

/* ============================================================
 *  步骤2: 初始化 cur 像素缓冲区
 * ============================================================ */

typedef struct {
    uint8_t *y;
    uint8_t *cb;
    uint8_t *cr;
    int w, h, cw, ch;
} cur_pixel_buf_t;

static int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                              cur_pixel_buf_t *buf)
{
    /* 从 jpeg_head 获取 cur 的实际像素尺寸 */
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    buf->w = cur_w;
    buf->h = cur_h;
    buf->cw = cur_cw;
    buf->ch = cur_ch;

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    buf->y = g_malloc0(cur_y_sz);
    buf->cb = g_malloc0(cur_cb_sz);
    buf->cr = g_malloc0(cur_cb_sz);

    if (!buf->y || !buf->cb || !buf->cr) {
        g_free(buf->y); g_free(buf->cb); g_free(buf->cr);
        buf->y = buf->cb = buf->cr = NULL;
        return -1;
    }

    return 0;
}

/* ============================================================
 *  步骤3: 使用 pixel layout optimized 方法处理
 * ============================================================ */

static int apply_pixel_layout_optimized(const cmp_data_t *cmp,
                                       const image_t *base_img,
                                       const pixel_diff_t *diff,
                                       cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    int optimize_chroma = (cur_subsampled == base_subsampled);

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *fit_buf_y = g_malloc(cur_y_sz);
    uint8_t *fit_buf_cb = g_malloc(cur_cb_sz);
    uint8_t *fit_buf_cr = g_malloc(cur_cb_sz);
    if (!fit_buf_y || !fit_buf_cb || !fit_buf_cr) {
        g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);
        return -1;
    }
    memset(fit_buf_y, 128, cur_y_sz);
    memset(fit_buf_cb, 128, cur_cb_sz);
    memset(fit_buf_cr, 128, cur_cb_sz);

    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + off_y_px;
        if (by < 0 || by >= bh) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + off_x_px;
            if (bx < 0 || bx >= bw) continue;
            fit_buf_y[cy * cur_w + cx] = by_ptr[by * bw + bx];
        }
    }
    if (optimize_chroma) {
        int chr_ox = (cur_w > 0) ? off_x_px * cur_cw / cur_w : 0;
        int chr_oy = (cur_h > 0) ? off_y_px * cur_ch / cur_h : 0;
        for (int cy = 0; cy < cur_ch; cy++) {
            int by = cy + chr_oy;
            if (by < 0 || by >= bch) continue;
            for (int cx = 0; cx < cur_cw; cx++) {
                int bx = cx + chr_ox;
                if (bx < 0 || bx >= bcw) continue;
                fit_buf_cb[cy * cur_cw + cx] = bcb_ptr[by * bcw + bx];
                fit_buf_cr[cy * cur_cw + cx] = bcr_ptr[by * bcw + bx];
            }
        }
    }

    image_t *fitted_img = NULL;
    int fit_ret = jpeg_pixels_roundtrip(fit_buf_y, fit_buf_cb, fit_buf_cr,
                                         cur_w, cur_h, cur_cw, cur_ch,
                                         cmp->jpeg_head, cmp->jpeg_head_len,
                                         &fitted_img);
    g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);

    if (fit_ret == 0 && fitted_img) {
        size_t fi_y_sz = (size_t)fitted_img->width * fitted_img->height;
        size_t fi_cb_sz = (size_t)fitted_img->chroma_width * fitted_img->chroma_height;
        const uint8_t *fi_y = fitted_img->data;
        const uint8_t *fi_cb = fitted_img->data + fi_y_sz;
        const uint8_t *fi_cr = fitted_img->data + fi_y_sz + fi_cb_sz;

        int fi_w = fitted_img->width;
        int fi_cw = fitted_img->chroma_width;
        for (int y = 0; y < cur_h; y++)
            for (int x = 0; x < cur_w; x++)
                buf->y[y * cur_w + x] = fi_y[y * fi_w + x] + diff->y[y * cur_w + x];
        for (int y = 0; y < cur_ch; y++)
            for (int x = 0; x < cur_cw; x++) {
                buf->cb[y * cur_cw + x] = fi_cb[y * fi_cw + x] + diff->cb[y * cur_cw + x];
                buf->cr[y * cur_cw + x] = fi_cr[y * fi_cw + x] + diff->cr[y * cur_cw + x];
            }
        image_destroy(fitted_img);
    }

    return 0;
}

/* ============================================================
 *  步骤4: 使用旧方法（base + diff）处理
 * ============================================================ */

static int apply_base_plus_diff(const cmp_data_t *cmp,
                                const image_t *base_img,
                                const pixel_diff_t *diff,
                                cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    /* Y 分量 */
    if (off_x_px != 0 || off_y_px != 0) {
        for (int y = 0; y < cur_h; y++)
            memcpy(buf->y + y * cur_w, diff->y + y * cur_w, cur_w);
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                buf->y[cy * cur_w + cx] = by_ptr[by * bw + bx] + diff->y[cy * cur_w + cx];
            }
        }
    } else {
        int overlap_w = cur_w < bw ? cur_w : bw;
        int overlap_h = cur_h < bh ? cur_h : bh;
        for (int y = 0; y < cur_h; y++) {
            for (int x = 0; x < cur_w; x++) {
                if (y < overlap_h && x < overlap_w)
                    buf->y[y * cur_w + x] = by_ptr[y * bw + x] + diff->y[y * cur_w + x];
                else
                    buf->y[y * cur_w + x] = diff->y[y * cur_w + x];
            }
        }
    }

    /* Cb/Cr 分量 */
    int chr_off_x = (cur_w > 0) ? (int)cmp->offset_x * cur_cw / cur_w : 0;
    int chr_off_y = (cur_h > 0) ? (int)cmp->offset_y * cur_ch / cur_h : 0;
    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    const uint8_t *use_bcb = bcb_ptr;
    const uint8_t *use_bcr = bcr_ptr;
    int use_bcw = bcw, use_bch = bch;
    uint8_t *tmp_cb_buf = NULL;
    uint8_t *tmp_cr_buf = NULL;

    if (cur_subsampled && !base_subsampled) {
        int ds_w, ds_h;
        tmp_cb_buf = downsample_plane_2x(bcb_ptr, bcw, bch, &ds_w, &ds_h);
        tmp_cr_buf = downsample_plane_2x(bcr_ptr, bcw, bch, &ds_w, &ds_h);
        if (tmp_cb_buf && tmp_cr_buf) {
            use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
            use_bcw = ds_w; use_bch = ds_h;
        }
    } else if (!cur_subsampled && base_subsampled) {
        int us_w, us_h;
        tmp_cb_buf = upsample_plane_2x(bcb_ptr, bcw, bch, &us_w, &us_h);
        tmp_cr_buf = upsample_plane_2x(bcr_ptr, bcw, bch, &us_w, &us_h);
        if (tmp_cb_buf && tmp_cr_buf) {
            use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
            use_bcw = us_w; use_bch = us_h;
        }
    }

    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cb + y * cur_cw, diff->cb + y * cur_cw, cur_cw);
    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cr + y * cur_cw, diff->cr + y * cur_cw, cur_cw);
    for (int cy = 0; cy < cur_ch; cy++) {
        int by = cy + chr_off_y;
        if (by < 0 || by >= use_bch) continue;
        for (int cx = 0; cx < cur_cw; cx++) {
            int bx = cx + chr_off_x;
            if (bx < 0 || bx >= use_bcw) continue;
            buf->cb[cy * cur_cw + cx] = use_bcb[by * use_bcw + bx] + diff->cb[cy * cur_cw + cx];
            buf->cr[cy * cur_cw + cx] = use_bcr[by * use_bcw + bx] + diff->cr[cy * cur_cw + cx];
        }
    }
    g_free(tmp_cb_buf);
    g_free(tmp_cr_buf);

    return 0;
}

/* ============================================================
 *  步骤5: 解码 kept_jpeg
 * ============================================================ */

typedef struct {
    dct_coeff_t *dct;
    uint8_t *y, *cb, *cr;
    int w, h, cw, ch;
} kept_data_t;

static int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept)
{
    if (!cmp->kept_jpeg || cmp->kept_jpeg_len <= 0) {
        memset(kept, 0, sizeof(*kept));
        return 0;
    }

    /* kept_jpeg 只包含扫描数据, 需要和 cmp 的 jpeg_head 拼接 */
    size_t full_jpeg_len = cmp->jpeg_head_len + cmp->kept_jpeg_len;
    uint8_t *full_jpeg = g_malloc(full_jpeg_len);
    if (!full_jpeg) {
        fprintf(stderr, "[restore] 无法分配内存拼接 kept_jpeg\n");
        return -1;
    }
    memcpy(full_jpeg, cmp->jpeg_head, cmp->jpeg_head_len);
    memcpy(full_jpeg + cmp->jpeg_head_len, cmp->kept_jpeg, cmp->kept_jpeg_len);

    if (jpeg_decode_dct_from_mem(full_jpeg, full_jpeg_len, &kept->dct) != 0) {
        fprintf(stderr, "[restore] kept DCT 解码失败\n");
        g_free(full_jpeg);
        return -1;
    }

    image_t *kept_img = NULL;
    if (jpeg_decode_to_pixels(full_jpeg, full_jpeg_len, &kept_img) == 0) {
        kept->w = kept_img->width;
        kept->h = kept_img->height;
        kept->cw = kept_img->chroma_width;
        kept->ch = kept_img->chroma_height;
        size_t ky_sz = (size_t)kept->w * kept->h;
        size_t kcb_sz = (size_t)kept->cw * kept->ch;
        kept->y = g_malloc(ky_sz);
        kept->cb = g_malloc(kcb_sz);
        kept->cr = g_malloc(kcb_sz);
        if (kept->y && kept->cb && kept->cr) {
            memcpy(kept->y, kept_img->data, ky_sz);
            memcpy(kept->cb, kept_img->data + ky_sz, kcb_sz);
            memcpy(kept->cr, kept_img->data + ky_sz + kcb_sz, kcb_sz);
        }
        image_destroy(kept_img);
    }

    g_free(full_jpeg);

    DPRINTF("[restore:sel] kept_jpeg 解码完成: DCT %s, 像素 %s (%dx%d, Cb/Cr %dx%d)\n",
           kept->dct ? "OK" : "FAIL",
           kept->y ? "OK" : "FAIL",
           kept->w, kept->h, kept->cw, kept->ch);

    return 0;
}

/* ============================================================
 *  步骤6: 填充保留区域像素
 * ============================================================ */

static void fill_kept_pixels(const cmp_data_t *cmp,
                              const kept_data_t *kept,
                              cur_pixel_buf_t *buf)
{
    if (!kept->y || !kept->cb || !kept->cr || !cmp->kept_bitmap) return;

    int grid = SELECTIVE_SUBGRID_SIZE;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量 */
    int sg_y_cols = (cur_w + grid - 1) / grid;
    int sg_y_rows = (cur_h + grid - 1) / grid;
    size_t bmp_y_len = (sg_y_cols * sg_y_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_y_rows; sgy++) {
        for (int sgx = 0; sgx < sg_y_cols; sgx++) {
            int idx = sgy * sg_y_cols + sgx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_w) px1 = cur_w;
            if (py1 > cur_h) py1 = cur_h;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->w && y < kept->h)
                        buf->y[y * cur_w + x] = kept->y[y * kept->w + x];
                }
            }
        }
    }

    /* Cb 分量 */
    int sg_cb_cols = (cur_cw + grid - 1) / grid;
    int sg_cb_rows = (cur_ch + grid - 1) / grid;
    size_t bmp_cb_len = (sg_cb_cols * sg_cb_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_cb_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cb_cols; sgx++) {
            int idx = sgy * sg_cb_cols + sgx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cb[y * cur_cw + x] = kept->cb[y * kept->cw + x];
                }
            }
        }
    }

    /* Cr 分量 */
    int sg_cr_cols = sg_cb_cols;
    int sg_cr_rows = sg_cb_rows;
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int sgy = 0; sgy < sg_cr_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cr_cols; sgx++) {
            int idx = sgy * sg_cr_cols + sgx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cr[y * cur_cw + x] = kept->cr[y * kept->cw + x];
                }
            }
        }
    }

    DPRINTF("[restore:sel] 保留区域像素已填充到 cur 像素\n");
}

/* ============================================================
 *  步骤7: 解压 DCT 残差
 * ============================================================ */

static int decompress_dct_residuals(const cmp_data_t *cmp,
                                    const int cur_bw[3], const int cur_bh[3],
                                    const cur_pixel_buf_t *buf,
                                    dct_residual_t *res)
{
    memset(res, 0, sizeof(*res));

    if (cmp->y_dct_res_comp && cmp->y_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[0] * cur_bh[0] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->y_dct_res_comp,
            cmp->y_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp && cmp->kept_bitmap) {
            int grid = SELECTIVE_SUBGRID_SIZE;
            int sg_y_cols = (buf->w + grid - 1) / grid;
            int sg_y_rows = (buf->h + grid - 1) / grid;
            int blocks_per_sg = grid / DCTSIZE;
            size_t bmp_y_len = ((size_t)sg_y_cols * sg_y_rows + 7) / 8;
            int total_blocks = cur_bw[0] * cur_bh[0];
            size_t full_size = (size_t)total_blocks * 64 * sizeof(int16_t);
            int16_t *full_res = g_malloc0(full_size);
            if (full_res) {
                int16_t *src = (int16_t *)decomp;
                int16_t *src_end = (int16_t *)(decomp + decomp_len);
                for (int by = 0; by < cur_bh[0]; by++) {
                    for (int bx = 0; bx < cur_bw[0]; bx++) {
                        int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                        int sg_idx = sgy * sg_y_cols + sgx;
                        if (sg_idx / 8 < (int)bmp_y_len &&
                            !(cmp->kept_bitmap[sg_idx / 8] & (1 << (sg_idx % 8)))) {
                            if (src + 64 <= src_end) {
                                memcpy(&full_res[((size_t)by * cur_bw[0] + bx) * 64],
                                       src, 64 * sizeof(int16_t));
                                src += 64;
                            }
                        }
                    }
                }
                g_free(decomp);
                res->y = full_res;
                res->y_count = (size_t)total_blocks * 64;
            } else {
                res->y_count = decomp_len / sizeof(int16_t);
                res->y = (int16_t *)decomp;
            }
        } else if (decomp) {
            res->y_count = decomp_len / sizeof(int16_t);
            res->y = (int16_t *)decomp;
        }
    }

    if (cmp->cb_dct_res_comp && cmp->cb_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[1] * cur_bh[1] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->cb_dct_res_comp,
            cmp->cb_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp) {
            res->cb_count = decomp_len / sizeof(int16_t);
            res->cb = (int16_t *)decomp;
        }
    }

    if (cmp->cr_dct_res_comp && cmp->cr_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[2] * cur_bh[2] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->cr_dct_res_comp,
            cmp->cr_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp) {
            res->cr_count = decomp_len / sizeof(int16_t);
            res->cr = (int16_t *)decomp;
        }
    }

    if (res->y || res->cb || res->cr) {
        DPRINTF("[restore:sel] DCT残差解压完成: Y=%zu, Cb=%zu, Cr=%zu coeffs\n",
               res->y_count, res->cb_count, res->cr_count);
    }

    return 0;
}

/* ============================================================
 *  步骤8: 应用 DCT 残差
 * ============================================================ */

static void apply_dct_residuals(dct_coeff_t *cur_dct,
                                 const dct_residual_t *res,
                                 const int cur_bw[3], const int cur_bh[3])
{
    if (!cur_dct) return;

    if (res->y && res->y_count > 0) {
        size_t total = (size_t)cur_bw[0] * cur_bh[0] * 64;
        size_t count = res->y_count < total ? res->y_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[0][i] ^= res->y[i];
        }
    }
    if (res->cb && res->cb_count > 0) {
        size_t total = (size_t)cur_bw[1] * cur_bh[1] * 64;
        size_t count = res->cb_count < total ? res->cb_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[1][i] ^= res->cb[i];
        }
    }
    if (res->cr && res->cr_count > 0) {
        size_t total = (size_t)cur_bw[2] * cur_bh[2] * 64;
        size_t count = res->cr_count < total ? res->cr_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[2][i] ^= res->cr[i];
        }
    }

    if (res->y || res->cb || res->cr)
        DPRINTF("[restore:sel] DCT残差已应用, 非保留区域DCT系数已无损还原\n");
}

/* ============================================================
 *  步骤9: 用 kept_dct 覆盖保留区域
 * ============================================================ */

static void apply_kept_dct(const cmp_data_t *cmp,
                          const kept_data_t *kept,
                          dct_coeff_t *cur_dct,
                          const cur_pixel_buf_t *buf,
                          const int cur_bw[3], const int cur_bh[3])
{
    if (!cur_dct || !kept->dct || !cmp->kept_bitmap) return;

    int grid = SELECTIVE_SUBGRID_SIZE;
    int blocks_per_sg = grid / DCTSIZE;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量 */
    int sg_y_cols = (cur_w + grid - 1) / grid;
    int sg_y_rows = (cur_h + grid - 1) / grid;
    size_t bmp_y_len = (sg_y_cols * sg_y_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_y_rows; sgy++) {
        for (int sgx = 0; sgx < sg_y_cols; sgx++) {
            int idx = sgy * sg_y_cols + sgx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[0]) bx1 = cur_bw[0];
            if (by1 > cur_bh[0]) by1 = cur_bh[0];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[0] && by < kept->dct->blocks_h[0]) {
                        int16_t *src = &kept->dct->coeffs[0][((size_t)by * kept->dct->blocks_w[0] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[0][((size_t)by * cur_bw[0] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }

    /* Cb 分量 */
    int sg_cb_cols = (cur_cw + grid - 1) / grid;
    int sg_cb_rows = (cur_ch + grid - 1) / grid;
    size_t bmp_cb_len = (sg_cb_cols * sg_cb_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_cb_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cb_cols; sgx++) {
            int idx = sgy * sg_cb_cols + sgx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[1]) bx1 = cur_bw[1];
            if (by1 > cur_bh[1]) by1 = cur_bh[1];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[1] && by < kept->dct->blocks_h[1]) {
                        int16_t *src = &kept->dct->coeffs[1][((size_t)by * kept->dct->blocks_w[1] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[1][((size_t)by * cur_bw[1] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }

    /* Cr 分量 */
    int sg_cr_cols = sg_cb_cols;
    int sg_cr_rows = sg_cb_rows;
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int sgy = 0; sgy < sg_cr_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cr_cols; sgx++) {
            int idx = sgy * sg_cr_cols + sgx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[2]) bx1 = cur_bw[2];
            if (by1 > cur_bh[2]) by1 = cur_bh[2];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[2] && by < kept->dct->blocks_h[2]) {
                        int16_t *src = &kept->dct->coeffs[2][((size_t)by * kept->dct->blocks_w[2] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[2][((size_t)by * cur_bw[2] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }
}

/* ============================================================
 *  主恢复函数
 * ============================================================ */

int restore_by_selective(const char *output_path, const cmp_data_t *cmp,
                         const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct;

    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};
    dct_residual_t dct_res = {NULL, NULL, NULL, 0, 0, 0};
    image_t *base_img = NULL;
    dct_coeff_t *cur_dct = NULL;
    int ret = -1;

    /* 1. 解压像素域差量 */
    if (decompress_pixel_diff(cmp, cur_bw, cur_bh, &diff) != 0) {
        goto cleanup;
    }

    /* 2. 从 base JPG 解码像素 */
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) {
        goto cleanup;
    }

    /* 3. 初始化 cur 像素缓冲区 */
    if (init_cur_pixel_buf(cmp, cur_bw, cur_bh, &cur_buf) != 0) {
        goto cleanup;
    }

    /* 4. 根据标志选择处理方式加上像素差量 */
    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        if (apply_pixel_layout_optimized(cmp, base_img, &diff, &cur_buf) != 0) {
            goto cleanup;
        }
    } else {
        if (apply_base_plus_diff(cmp, base_img, &diff, &cur_buf) != 0) {
            goto cleanup;
        }
    }

    /* 5. 解码 kept_jpeg */
    if (decode_kept_jpeg(cmp, &kept) != 0) {
        goto cleanup;
    }

    /* 6. 填充保留区域像素 */
    fill_kept_pixels(cmp, &kept, &cur_buf);

    /* 7. 解压 DCT 残差 */
    if (decompress_dct_residuals(cmp, cur_bw, cur_bh, &cur_buf, &dct_res) != 0) {
        goto cleanup;
    }

    /* 8. 将恢复的像素编码为 DCT */
    if (jpeg_encode_pixels_to_dct_direct(cur_buf.y, cur_buf.cb, cur_buf.cr,
                                         cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch,
                                         cmp->jpeg_head, cmp->jpeg_head_len, &cur_dct) != 0) {
        fprintf(stderr, "[restore] 像素→DCT编码失败\n");
        goto cleanup;
    }

    /* 9. 应用 DCT 残差 */
    apply_dct_residuals(cur_dct, &dct_res, cur_bw, cur_bh);

    /* 10. 用 kept_dct 覆盖保留区域 */
    apply_kept_dct(cmp, &kept, cur_dct, &cur_buf, cur_bw, cur_bh);

    /* 11. 编码为 JPG */
    if (cur_dct) {
        ret = encode_jpeg_from_dct(output_path, cur_dct,
                                    cmp->jpeg_head, cmp->jpeg_head_len,
                                    cmp->base_path);
    }

cleanup:
    /* 清理资源 */
    if (cur_dct) dct_coeff_destroy(cur_dct);
    if (kept.dct) dct_coeff_destroy(kept.dct);
    if (base_img) image_destroy(base_img);
    g_free(cur_buf.y); g_free(cur_buf.cb); g_free(cur_buf.cr);
    g_free(diff.y); g_free(diff.cb); g_free(diff.cr);
    g_free(kept.y); g_free(kept.cb); g_free(kept.cr);
    g_free(dct_res.y); g_free(dct_res.cb); g_free(dct_res.cr);

    return ret;
}
