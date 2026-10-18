/**
 * selective_common.c - compass SIGNED_QUANT 路径共享函数实现
 *
 *   - 压缩阶段: kept 块 DCT 编码 (kept_jpeg, JPEG 回退路径) 或
 *     kept 数据 JPEG-LS 三流容器产码 (KJLS, 近无损 + 解码往返)
 *   - 恢复阶段: 像素差量还原, kept 区域填充
 *
 * 位图网格: 每 DCT 块 1 位 (8x8 像素), 三分量 (Y/Cb/Cr) 段依次拼接,
 * 网格尺寸 = ceil(分量像素宽/8) x ceil(分量像素高/8)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "../include/common/image_utils.h"
#include "../include/common/jpegls_codec.h"
#include "../include/common/selective_common.h"
#include "../restore/restore_common.h"

/* ============================================================
 *  kept Y 条带平铺/解铺 (KJLS 产码与解码共用)
 *
 *  kept 块按位图 raster 序稠密平铺为固定块列宽的条带: 非 kept 块
 *  零码流成本, JPEG-LS 游程模式作用于真实内容。图像边缘的部分块
 *  以块尺寸为单位搬运 (条带单元恒为 8x8, 尾部空单元填 0, 解铺端
 *  按图像边界裁剪回填)。双侧由同一位图确定性推导, 无需额外索引。
 * ============================================================ */

/* 条带块列数 (条带宽 = 16 块 × 8 = 128 像素) */
#define KEPT_STRIP_BLOCK_COLS 16

static size_t kept_y_count(const uint8_t *bmp_y, int bmp_cols, int bmp_rows)
{
    size_t kept = 0;
    size_t blocks = (size_t)bmp_cols * bmp_rows;
    for (size_t b = 0; b < blocks; b++)
        if (bmp_y[b >> 3] & (1u << (b & 7)))
            kept++;
    return kept;
}

/* 平铺: 返回 malloc 条带 (调用方 free); 尺寸经出参返回。
 * kept 数为 0 时条带仍占 1 行 (空段不合法 CharLS, 恒给最小容量) */
static uint8_t *kept_y_tile_strip(const uint8_t *y, int w, int h,
                                  const uint8_t *bmp_y,
                                  int bmp_cols, int bmp_rows,
                                  int *strip_w, int *strip_h)
{
    size_t kept = kept_y_count(bmp_y, bmp_cols, bmp_rows);
    int rows = (int)((kept + KEPT_STRIP_BLOCK_COLS - 1) / KEPT_STRIP_BLOCK_COLS);
    if (rows == 0) rows = 1;

    *strip_w = KEPT_STRIP_BLOCK_COLS * DCTSIZE;
    *strip_h = rows * DCTSIZE;

    uint8_t *strip = calloc((size_t)(*strip_w) * (*strip_h), 1);
    if (!strip) return NULL;

    size_t cell = 0;
    for (int br = 0; br < bmp_rows; br++) {
        for (int bc = 0; bc < bmp_cols; bc++) {
            size_t b = (size_t)br * bmp_cols + bc;
            if (!(bmp_y[b >> 3] & (1u << (b & 7)))) continue;
            int sx = (int)(cell % KEPT_STRIP_BLOCK_COLS) * DCTSIZE;
            int sy = (int)(cell / KEPT_STRIP_BLOCK_COLS) * DCTSIZE;
            int pw = w - bc * DCTSIZE; if (pw > DCTSIZE) pw = DCTSIZE;
            int ph = h - br * DCTSIZE; if (ph > DCTSIZE) ph = DCTSIZE;
            for (int r = 0; r < ph; r++)
                memcpy(strip + (size_t)(sy + r) * (*strip_w) + sx,
                       y + (size_t)(br * DCTSIZE + r) * w + (size_t)bc * DCTSIZE,
                       (size_t)pw);
            cell++;
        }
    }
    return strip;
}

/* 解铺: 条带 → 全尺寸 Y (kept 位置回填, 其余位置不写; 调用方保证
 * 缓冲已清零)。位图 kept 数超过条带容量返回 -1 (码流/位图不一致)。 */
static int kept_y_untile_strip(const uint8_t *strip, int strip_w, int strip_h,
                               uint8_t *y, int w, int h,
                               const uint8_t *bmp_y, int bmp_cols, int bmp_rows)
{
    if (strip_w <= 0 || strip_h <= 0 ||
        (strip_w % DCTSIZE) != 0 || (strip_h % DCTSIZE) != 0)
        return -1;
    size_t capacity = (size_t)(strip_w / DCTSIZE) * (size_t)(strip_h / DCTSIZE);
    if (kept_y_count(bmp_y, bmp_cols, bmp_rows) > capacity)
        return -1;

    size_t cell = 0;
    for (int br = 0; br < bmp_rows; br++) {
        for (int bc = 0; bc < bmp_cols; bc++) {
            size_t b = (size_t)br * bmp_cols + bc;
            if (!(bmp_y[b >> 3] & (1u << (b & 7)))) continue;
            if (cell >= capacity) return -1;
            int sx = (int)(cell % KEPT_STRIP_BLOCK_COLS) * DCTSIZE;
            int sy = (int)(cell / KEPT_STRIP_BLOCK_COLS) * DCTSIZE;
            int pw = w - bc * DCTSIZE; if (pw > DCTSIZE) pw = DCTSIZE;
            int ph = h - br * DCTSIZE; if (ph > DCTSIZE) ph = DCTSIZE;
            for (int r = 0; r < ph; r++)
                memcpy(y + (size_t)(br * DCTSIZE + r) * w + (size_t)bc * DCTSIZE,
                       strip + (size_t)(sy + r) * strip_w + sx,
                       (size_t)pw);
            cell++;
        }
    }
    return 0;
}

/* ============================================================
 *  压缩阶段共享函数
 * ============================================================ */

int selective_encode_kept_dct(pipe_item_t *item)
{
    if (item->diff.kept_count > 0 && item->dct && item->jpeg_head) {
        size_t bmp_y_len  = ((size_t)item->diff.bmp_cols[0] * item->diff.bmp_rows[0] + 7) / 8;
        size_t bmp_cb_len = ((size_t)item->diff.bmp_cols[1] * item->diff.bmp_rows[1] + 7) / 8;

        uint8_t *bmp_y  = item->diff.kept_bitmap;
        uint8_t *bmp_cb = bmp_y + bmp_y_len;
        uint8_t *bmp_cr = bmp_cb + bmp_cb_len;

        const uint8_t *kept_bmps[3] = { bmp_y, bmp_cb, bmp_cr };

        uint8_t *kept_jpeg = NULL;
        size_t kept_jpeg_len = 0;
        if (jpeg_encode_dct_to_mem(item->dct, item->jpeg_head, item->jpeg_head_len,
                                  kept_bmps, item->diff.bmp_cols, item->diff.bmp_rows,
                                  1, /* include_header = 1: 自包含完整 JPEG */
                                  1, /* optimize_coding = TRUE: 表按本图符号生成
                                      * (非 kept 块清零改变 DC 差分链, 原 head 的
                                      * 窄优化表可能缺符号, libjpeg 会静默丢码字) */
                                  &kept_jpeg, &kept_jpeg_len) != 0) {
            fprintf(stderr, "[pipe_compress] 保留DCT块JPEG编码失败: %s\n",
                    get_filename_from_path(item->filepath));
            return -1;
        }
        item->diff.kept_jpeg     = kept_jpeg;
        item->diff.kept_jpeg_len = kept_jpeg_len;
        DPRINTF("[pipe_compress] 保留DCT块JPEG编码完成: %s (%zu bytes)\n",
                get_filename_from_path(item->filepath), kept_jpeg_len);
    }
    return 0;
}

/**
 * selective_encode_kept_jls - kept 数据 JPEG-LS 产码 (KJLS 容器,
 * diff 阶段 SQ 分支调用; 产码前移模式, compress 消费缓存位流)
 *
 * 内容: Y kept 块稠密条带 + Cb/Cr 全平面, 统一 Near = DELTA_QUANT_DIV-1
 * (与 --base-codec jpegls 同误差界哲学; 色度为纯叶子 —— 不参与任何
 * 差量参考, 误差仅影响最终 JPEG 重编码前的中间像素)。
 *
 * 闭环一致性 (核心): Y 是子代差量的参考源, 近无损解码像素 ≠ 原图,
 * 故本函数同时执行解码往返, 恢复条带经出参返回 —— 调用方
 * (diff_adaptive_signed_quant) 将其作为 selective_build_recon_y 的
 * kept 源, 与解码端从同一码流恢复的像素逐位一致。任一环节失败均
 * 保持 flag 清零并返回 -1: 调用方 recon 回退原图 kept 源 (像素无损
 * 等式成立), compress 走 selective_encode_kept_dct 的 JPEG 路径。
 *
 * 编码选择 (逐图反膨胀): KJLS 是像素域近无损, 在 kept 块稀疏/色度
 * 整平面场景常大于 JPEG DCT 熵编码 (后者逐位无损)。故产码后立即与
 * selective_encode_kept_dct 的备选位流比较, 取小者:
 *   - JPEG 更小/相等 → 丢弃 KJLS (flag 保持清零), 备选位流留在
 *     diff.kept_jpeg 供 compress 直接消费, kept 源回退原图 (无损);
 *   - KJLS 更小 → 丢弃 JPEG 备选, 继续原 KJLS 往返。
 * 选择必须发生在解码往返/recon 之前: kept 源形态 (KJLS 近无损 vs
 * 原图无损) 决定子代参考, 定稿后再切换会破坏闭环。
 *
 * 像素源: item->image 为 y_only (无色度平面), 三平面经
 * jpeg_decode_pixels3_from_dct_coeffs 从 item->dct + head 重建
 * (与 --base-codec jpegls 的 base 往返同款, 逐位等于原 JPEG 解码)。
 *
 * 成功: 置 CMP_FLAG_KEPT_JLS, 位流缓存于 item->diff.kept_jls
 * (g_malloc, compress 转移至 kept_jpeg 槽位), 恢复像素全尺寸 Y
 * 视图 (w*h, g_malloc0, 调用方 g_free) 经 *strip_out 返回。
 */
int selective_encode_kept_jls(pipe_item_t *item, uint8_t **strip_out,
                              int *strip_w_out, int *strip_h_out)
{
    *strip_out = NULL;
    /* 每次流转权威化 (防重注入项残留); 失败路径保持清零 */
    item->diff.flags &= (uint16_t)~CMP_FLAG_KEPT_JLS;
    g_free(item->diff.kept_jls);
    item->diff.kept_jls = NULL;
    item->diff.kept_jls_len = 0;

    /* A/B 测试钩子: 置位时强制回退 JPEG kept 路径 (旧格式基准/回退
     * 路径验证; 正常运行不设置, 无开销) */
    if (getenv("COMPASS_DISABLE_KEPT_JLS")) {
        DPRINTF("[pipe_diff] kept KJLS 产码跳过 (A/B 钩子)\n");
        return -1;
    }

    if (!strip_w_out || !strip_h_out || !item->image || !item->dct ||
        !item->jpeg_head || item->jpeg_head_len == 0 ||
        !item->diff.kept_bitmap) {
        DPRINTF("[pipe_diff] kept KJLS 产码失败: 参数/数据缺失\n");
        return -1;
    }

    /* 三平面像素重建 (含色度; 解码失败整体回退) */
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->jpeg_head, item->jpeg_head_len);

    image_t *full = NULL;
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK ||
        jpeg_decode_pixels3_from_dct_coeffs(&cinfo, item->dct, &full) != 0 ||
        !full) {
        jpeg_destroy_decompress(&cinfo);
        DPRINTF("[pipe_diff] kept KJLS 产码失败: 三平面像素重建失败\n");
        return -1;
    }
    jpeg_destroy_decompress(&cinfo);

    int w = full->width, h = full->height;
    int cw = full->chroma_width, ch = full->chroma_height;
    const int near = DELTA_QUANT_DIV - 1;

    /* Y kept 块稠密条带 */
    uint8_t *strip = kept_y_tile_strip(full->data, w, h,
                                       item->diff.kept_bitmap,
                                       item->diff.bmp_cols[0],
                                       item->diff.bmp_rows[0],
                                       strip_w_out, strip_h_out);
    if (!strip) {
        image_destroy(full);
        DPRINTF("[pipe_diff] kept KJLS 产码失败: Y 条带平铺失败\n");
        return -1;
    }

    /* 段装配: [Y 条带, Cb, Cr]; 灰度 (ncomp=1) 仅 Y 段 */
    jpegls_kjls_sec_in_t secs[3];
    int nsec = 0;
    secs[nsec].data = strip;
    secs[nsec].w = *strip_w_out;
    secs[nsec].h = *strip_h_out;
    secs[nsec].near = near;
    nsec++;
    size_t y_sz = (size_t)w * h;
    size_t c_sz = (size_t)cw * ch;
    if (cw > 0 && ch > 0) {
        secs[nsec].data = full->data + y_sz;
        secs[nsec].w = cw;  secs[nsec].h = ch;  secs[nsec].near = near;
        nsec++;
        secs[nsec].data = full->data + y_sz + c_sz;
        secs[nsec].w = cw;  secs[nsec].h = ch;  secs[nsec].near = near;
        nsec++;
    }

    uint8_t *jls = NULL;
    size_t jls_len = 0;
    int rc = jpegls_kjls_encode(secs, nsec, &jls, &jls_len);
    image_destroy(full);
    free(strip);
    if (rc != 0) {
        DPRINTF("[pipe_diff] kept KJLS 产码失败: 容器编码失败\n");
        return -1;
    }

    /* 2b. 逐图编码选择 (反膨胀): 与 JPEG DCT kept 备选比大小。
     * 必须在解码往返/recon 之前定稿 —— 选 JPEG 时 kept 源回退原图
     * (无损), 选 KJLS 时 kept 源为近无损恢复像素, 二者决定子代参考。
     * JPEG 备选成功且不大于 KJLS → 丢弃 KJLS, flag 保持清零并返回
     * -1 (调用方按既有失败路径用原图 kept 源; compress 直接消费
     * diff.kept_jpeg, 不再重复产码)。 */
    {
        int jrc = selective_encode_kept_dct(item);
        if (jrc == 0) {
            size_t alt_len = item->diff.kept_jpeg ? item->diff.kept_jpeg_len : 0;
            if (alt_len <= jls_len) {
                DPRINTF("[pipe_diff] kept 选择 JPEG DCT 无损路径 "
                        "(%zu <= KJLS %zu bytes): %s\n",
                        alt_len, jls_len,
                        get_filename_from_path(item->filepath));
                g_free(jls);
                return -1;
            }
            /* KJLS 更小 → 丢弃 JPEG 备选, 防 compress 端误用/泄漏 */
            g_free(item->diff.kept_jpeg);
            item->diff.kept_jpeg = NULL;
            item->diff.kept_jpeg_len = 0;
        }
    }

    /* 解码往返: 取回恢复 Y 条带 (recon kept 源); 色度恢复件不留存
     * (compress/restore 端从缓存位流重新解码, 保证同源) */
    jpegls_kjls_sec_out_t *rsecs = NULL;
    int rnsec = 0;
    rc = jpegls_kjls_decode(jls, jls_len, &rsecs, &rnsec);
    if (rc != 0 || rnsec != nsec ||
        rsecs[0].w != *strip_w_out || rsecs[0].h != *strip_h_out) {
        DPRINTF("[pipe_diff] kept KJLS 产码失败: 解码往返失败/尺寸不符 (rc=%d nsec=%d)\n",
                rc, rnsec);
        if (rc == 0) {
            for (int i = 0; i < rnsec; i++) free(rsecs[i].data);
            g_free(rsecs);
        }
        g_free(jls);
        return -1;
    }
    /* 解铺恢复条带 → 全尺寸 Y 视图 (fill_kept_pixels 按 cur 全尺寸
     * 索引 kept->y; kept 位置 = 解码端恢复像素, 其余位置清零不读)。
     * 与恢复端 decode_kept_jls 的解铺完全同构 → 闭环逐位一致 */
    uint8_t *view = g_malloc0((size_t)w * h);
    if (!view ||
        kept_y_untile_strip(rsecs[0].data, rsecs[0].w, rsecs[0].h,
                            view, w, h,
                            item->diff.kept_bitmap,
                            item->diff.bmp_cols[0],
                            item->diff.bmp_rows[0]) != 0) {
        free(view);
        free(rsecs[0].data);
        for (int i = 1; i < rnsec; i++)
            free(rsecs[i].data);
        g_free(rsecs);
        g_free(jls);
        DPRINTF("[pipe_diff] kept KJLS 产码失败: 恢复条带解铺失败\n");
        return -1;
    }
    free(rsecs[0].data);
    for (int i = 1; i < rnsec; i++)
        free(rsecs[i].data);
    g_free(rsecs);

    item->diff.kept_jls = jls;
    item->diff.kept_jls_len = jls_len;
    item->diff.flags |= CMP_FLAG_KEPT_JLS;

    DPRINTF("[pipe_diff] kept KJLS 产码完成 (Y条带 %dx%d + 色度, %zu bytes, near=%d): %s\n",
            *strip_w_out, *strip_h_out, jls_len, near,
            get_filename_from_path(item->filepath));
    *strip_out = view;
    return 0;
}

uint8_t *selective_build_recon_y(const pipe_item_t *item, const image_t *ref_img,
                                 const uint8_t *kept_y_override)
{
    if (!item || !item->image || !item->diff.y_diff ||
        !item->diff.kept_bitmap || !ref_img || !ref_img->data)
        return NULL;

    const int w = item->image->width;
    const int h = item->image->height;
    const size_t y_sz = (size_t)w * h;
    if (y_sz == 0) return NULL;

    /* 位图拷贝: Y 段照抄, 色度段清零 (原始 diff.kept_bitmap 不动)。
     * 清零使 fill_kept_pixels 的色度段循环按位测试天然跳过, 本函数
     * 无需色度平面 (buf.cw/ch = 0)。 */
    const int bmp_y_cols = item->diff.bmp_cols[0];
    const int bmp_y_rows = item->diff.bmp_rows[0];
    size_t bmp_y_len = ((size_t)bmp_y_cols * bmp_y_rows + 7) / 8;
    if (bmp_y_len > item->diff.kept_bitmap_len)
        bmp_y_len = item->diff.kept_bitmap_len;

    uint8_t *bmp_copy = g_malloc(item->diff.kept_bitmap_len);
    if (!bmp_copy) return NULL;
    memcpy(bmp_copy, item->diff.kept_bitmap, item->diff.kept_bitmap_len);
    if (item->diff.kept_bitmap_len > bmp_y_len)
        memset(bmp_copy + bmp_y_len, 0, item->diff.kept_bitmap_len - bmp_y_len);

    /* 差量拷贝 → signed 反量化 + 重心重建 (恢复端同函数, 码流副本不动) */
    uint8_t *dq = g_malloc(y_sz);
    if (!dq) { g_free(bmp_copy); return NULL; }
    memcpy(dq, item->diff.y_diff, y_sz);
    dequantize_diff_signed(dq, y_sz);

    /* 栈上视图: cmp_data_t (offset + 改写位图) / pixel_diff_t / cur_pixel_buf_t */
    cmp_data_t cmp_view;
    memset(&cmp_view, 0, sizeof(cmp_view));
    cmp_view.offset_x = item->diff.offset_x;
    cmp_view.offset_y = item->diff.offset_y;
    cmp_view.kept_bitmap = bmp_copy;
    cmp_view.kept_bitmap_len = item->diff.kept_bitmap_len;

    pixel_diff_t diff_view;
    memset(&diff_view, 0, sizeof(diff_view));
    diff_view.y = dq;
    diff_view.y_len = y_sz;

    cur_pixel_buf_t buf;
    memset(&buf, 0, sizeof(buf));
    buf.w = w; buf.h = h; buf.cw = 0; buf.ch = 0;
    buf.y = calloc(y_sz, 1);   /* malloc 系分配器 (与 image.c 一致, 供交换) */
    if (!buf.y) { g_free(dq); g_free(bmp_copy); return NULL; }

    /* base 参考 + 反量化差量 → 重建 (与恢复端 apply 完全同函数) */
    apply_base_plus_diff_signed(&cmp_view, ref_img, &diff_view, &buf);

    /* kept 块填充: 恢复端同函数 (位图色度段已清零)。
     * kept 源: kept_y_override 非空 = KJLS 往返恢复条带平铺视图
     * (近无损, 与解码端逐位一致); 否则 cur 原图 Y (JPEG kept 回退
     * 路径, 像素无损等式成立)。kept_data_t 视图只读无拷贝 */
    kept_data_t kept_view;
    memset(&kept_view, 0, sizeof(kept_view));
    kept_view.w = w; kept_view.h = h;
    kept_view.cw = 0; kept_view.ch = 0;
    kept_view.y = (uint8_t *)(kept_y_override ? kept_y_override
                                              : item->image->data);
    fill_kept_pixels(&cmp_view, &kept_view, &buf);

    g_free(dq);
    g_free(bmp_copy);
    return buf.y;
}

/* ============================================================
 *  恢复阶段共享函数
 * ============================================================ */

int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                        cur_pixel_buf_t *buf)
{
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
    /* 灰度图 (head 1 分量): 色度尺寸为 0, 缓冲置 NULL (g_malloc0(0) 返回
     * NULL 是正常语义而非分配失败, 不可与失败判据混淆) */
    buf->cb = (cur_cb_sz > 0) ? g_malloc0(cur_cb_sz) : NULL;
    buf->cr = (cur_cb_sz > 0) ? g_malloc0(cur_cb_sz) : NULL;

    if (!buf->y || (cur_cb_sz > 0 && (!buf->cb || !buf->cr))) {
        g_free(buf->y); g_free(buf->cb); g_free(buf->cr);
        buf->y = buf->cb = buf->cr = NULL;
        return -1;
    }

    return 0;
}

/**
 * dequantize_diff_signed - signed 反量化 + 重心重建 (centroid reconstruction)
 *
 * 编码端量化为向零截断, 残差恒与量化值 q 同号:
 *   q > 0: 残差 ∈ [0, Q-1];  q < 0: 残差 ∈ [-(Q-1), 0]
 * 恢复时加减区间质心 (Q-1)/2, 消除"恢复 diff 被拉向 base"的系统性偏置:
 * 非零级 MSE ≈ Q²/3 → ≈ (Q-1)²/12 (与编码端就近取整基本等价),
 * 而码流保持比特级不变——零压缩率代价, 旧 cmp 文件同样受益。
 * q = 0 区间 d ∈ [-(Q-1), Q-1] 对称, 质心为 0, 不加偏置。
 *
 * 范围安全: |q| ≤ 12 → |q·Q| ≤ 120, 加偏置后 ≤ 124 ≤ 127,
 * (uint8_t)↔(int8_t) 载体往返无损 (消费方 apply_base_plus_diff_signed)。
 */
void dequantize_diff_signed(uint8_t *diff, size_t len)
{
    const int bias = (DELTA_QUANT_DIV - 1) / 2;

    for (size_t i = 0; i < len; i++) {
        int q = (int8_t)diff[i];
        diff[i] = (uint8_t)(q * DELTA_QUANT_DIV +
                            (q > 0 ? bias : (q < 0 ? -bias : 0)));
    }
}

/**
 * clamp_u8 - 饱和到 uint8 范围 [0, 255]
 *
 * 修复"白点"缺陷: base + diff 的和可能越界 (如 base=12, 反量化 diff=-14
 * → -2)。原实现直接 (uint8_t) 截断, 负数被环绕到 254~255 —— 一个本应
 * 接近全黑 (原值 0~3) 的像素被恢复成全白, 肉眼可见为孤立白点。
 *
 * 触发条件 (实测 test/input-11, Q=10): base ≈ +10 而 cur ≈ 0 的像素,
 * diff ≈ -10 量化 q=-1, 反量化偏置 -4 → -14, 12-14=-2 环绕成 254。
 * 该像素在 kept 判定中不构成溢出 (|diff| ≤ 127 且非零率低), 故未被
 * 保留原 DCT, 直接受此缺陷影响。
 *
 * 语义: 越界即饱和 —— 与 JPEG 系编解码器对像素越界的标准处理一致
 * (编码端 base/diff 均取自合法像素, 越界只源于 Q=10 量化误差 ±5,
 *  饱和后的误差上界仍由量化步长约束, 不引入新的失真来源)。
 */
static inline uint8_t clamp_u8(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

/**
 * apply_base_plus_diff_signed - signed 版本: base + diff (diff 为 int8 存于 uint8)
 *
 * diff 按 (int8_t) 符号扩展后与 base 相加, 结果饱和到 [0,255] (clamp_u8):
 *   buf = clamp_u8((int16_t)base + (int16_t)(int8_t)diff)
 * 保证 int8 符号位正确解释, 且负和不会环绕到 255 附近形成"白点"。
 */
int apply_base_plus_diff_signed(const cmp_data_t *cmp,
                                const image_t *base_img,
                                const pixel_diff_t *diff,
                                cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int bw = base_img->width, bh = base_img->height;
    const uint8_t *by_ptr = base_img->data;   /* 仅使用 Y 平面 (色度差量已废除) */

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
                int v = (int)(uint16_t)by_ptr[by * bw + bx] +
                        (int)(int8_t)diff->y[cy * cur_w + cx];
                buf->y[cy * cur_w + cx] = clamp_u8(v);
            }
        }
    } else {
        int overlap_w = cur_w < bw ? cur_w : bw;
        int overlap_h = cur_h < bh ? cur_h : bh;
        for (int y = 0; y < cur_h; y++) {
            for (int x = 0; x < cur_w; x++) {
                if (y < overlap_h && x < overlap_w) {
                    int v = (int)(uint16_t)by_ptr[y * bw + x] +
                            (int)(int8_t)diff->y[y * cur_w + x];
                    buf->y[y * cur_w + x] = clamp_u8(v);
                } else {
                    buf->y[y * cur_w + x] = diff->y[y * cur_w + x];
                }
            }
        }
    }

    /* Cb/Cr 分量: 色度差量已彻底废除 (signed_quant 不再产出色度差量,
     * diff->cb/cr 为空), 色度像素全部由 fill_kept_pixels 从 cur 原生
     * DCT (kept_jpeg) 原样填充, 此处不做任何色度加法。 */

    return 0;
}

/**
 * decode_kept_jls - KJLS 容器解码 (CMP_FLAG_KEPT_JLS 置位的 kept 数据)
 *
 * 段布局: [Y kept 条带, Cb, Cr] (灰度仅 Y 段)。Y 段按位图解铺回
 * cur 全尺寸 (kept 位置回填恢复像素, 其余位置留 0 —— fill_kept_pixels
 * 仅按位图读取 kept 位置); 色度段直取。不产 kept->dct: SQ 恢复路径
 * 只消费像素 (最终产物从像素整体重编码), 系数域无需精确。
 * kept->y/cb/cr 使用 g_malloc (与 JPEG 路径及恢复端释放器一致)。
 */
static int decode_kept_jls(const cmp_data_t *cmp, kept_data_t *kept)
{
    memset(kept, 0, sizeof(*kept));   /* 入口清零: fail 路径安全释放 */

    /* cur 尺寸从 jpeg_head 提取 (容器 Y 段为条带, 非全尺寸) */
    int w, h, cw, ch;
    if (!cmp->jpeg_head || cmp->jpeg_head_len == 0 ||
        get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                      &w, &h, &cw, &ch) != 0) {
        fprintf(stderr, "[restore] kept KJLS: head 尺寸提取失败\n");
        return -1;
    }

    jpegls_kjls_sec_out_t *secs = NULL;
    int nsec = 0;
    if (jpegls_kjls_decode(cmp->kept_jpeg, cmp->kept_jpeg_len, &secs, &nsec) != 0) {
        fprintf(stderr, "[restore] kept KJLS 容器解码失败\n");
        return -1;
    }

    /* 段数与色度存在性一致性 */
    int has_chroma = (cw > 0 && ch > 0);
    if ((nsec >= 3) != has_chroma) {
        fprintf(stderr, "[restore] kept KJLS 段数与 head 分量不符 (nsec=%d)\n", nsec);
        goto fail;
    }

    kept->w = w;
    kept->h = h;
    kept->cw = has_chroma ? cw : 0;
    kept->ch = has_chroma ? ch : 0;

    /* Y: 位图解铺 (kept_bitmap 已由 cmp_parse 解为原始位图) */
    int bmp_cols = (w + DCTSIZE - 1) / DCTSIZE;
    int bmp_rows = (h + DCTSIZE - 1) / DCTSIZE;
    size_t bmp_y_len = ((size_t)bmp_cols * bmp_rows + 7) / 8;
    if (!cmp->kept_bitmap || cmp->kept_bitmap_len < bmp_y_len) {
        fprintf(stderr, "[restore] kept KJLS: 位图缺失/过短\n");
        goto fail;
    }
    kept->y = g_malloc0((size_t)w * h);
    if (!kept->y ||
        kept_y_untile_strip(secs[0].data, secs[0].w, secs[0].h,
                            kept->y, w, h,
                            cmp->kept_bitmap, bmp_cols, bmp_rows) != 0) {
        fprintf(stderr, "[restore] kept KJLS: Y 条带解铺失败\n");
        goto fail;
    }

    /* 色度: 全平面直取 */
    if (has_chroma) {
        size_t c_sz = (size_t)cw * ch;
        if ((size_t)secs[1].w * secs[1].h != c_sz ||
            (size_t)secs[2].w * secs[2].h != c_sz) {
            fprintf(stderr, "[restore] kept KJLS: 色度段尺寸不符\n");
            goto fail;
        }
        kept->cb = g_malloc(c_sz);
        kept->cr = g_malloc(c_sz);
        if (!kept->cb || !kept->cr)
            goto fail;
        memcpy(kept->cb, secs[1].data, c_sz);
        memcpy(kept->cr, secs[2].data, c_sz);
    }

#if DEBUG_PRINTF
    int strip_w_log = secs[0].w, strip_h_log = secs[0].h;
    int strip_near_log = secs[0].near;
    DPRINTF("[restore] kept KJLS 解码完成: Y %dx%d, CbCr %dx%d (条带 %dx%d, near=%d)\n",
            w, h, cw, ch, strip_w_log, strip_h_log, strip_near_log);
#endif
    for (int i = 0; i < nsec; i++)
        free(secs[i].data);
    g_free(secs);

    return 0;

fail:
    for (int i = 0; i < nsec; i++)
        free(secs[i].data);
    g_free(secs);
    g_free(kept->y);
    g_free(kept->cb);
    g_free(kept->cr);
    memset(kept, 0, sizeof(*kept));
    return -1;
}

int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept)
{
    if (!cmp->kept_jpeg || cmp->kept_jpeg_len <= 0) {
        memset(kept, 0, sizeof(*kept));
        return 0;
    }

    /* KJLS 容器 (CMP_FLAG_KEPT_JLS): JPEG-LS 三流近无损格式 */
    if (cmp->flags & CMP_FLAG_KEPT_JLS)
        return decode_kept_jls(cmp, kept);

    /* kept_jpeg 为自包含完整 JPEG (SOI 起头, 含 optimize_coding 生成的
     * DHT), 直接解码。不再与 jpeg_head 拼接: 旧格式 (纯扫描数据) 复用
     * head 的 Huffman 表, 而 kept 块清零改变 DC 差分链后符号可能超出
     * head 窄优化表的覆盖, libjpeg 对缺码符号 (ehufsi=0) 静默丢码字,
     * 熵流错位导致解码端 Corrupt JPEG data 警告与系数损坏。 */
    if (jpeg_decode_dct_from_mem(cmp->kept_jpeg, cmp->kept_jpeg_len, &kept->dct) != 0) {
        fprintf(stderr, "[restore] kept DCT 解码失败\n");
        return -1;
    }

    image_t *kept_img = NULL;
    /* 像素解码失败必须整体失败 (返回 -1): kept->y/cb/cr 是
     * fill_kept_pixels 的必需品, 静默忽略会产出色度缺失的错误图。
     * 典型失败源: kept_jpeg 为 Cb/Cr 采样不同的非常规 JPEG
     * (jpeg_decode_to_pixels 拒绝, 见其注释)。 */
    if (jpeg_decode_to_pixels(cmp->kept_jpeg, cmp->kept_jpeg_len, &kept_img) != 0) {
        fprintf(stderr, "[restore] kept 像素解码失败\n");
        return -1;
    }
    {
        kept->w = kept_img->width;
        kept->h = kept_img->height;
        kept->cw = kept_img->chroma_width;
        kept->ch = kept_img->chroma_height;
        size_t ky_sz = (size_t)kept->w * kept->h;
        size_t kcb_sz = (size_t)kept->cw * kept->ch;
        kept->y = g_malloc(ky_sz);
        /* 灰度 kept_jpeg: 色度尺寸 0, cb/cr 允许 NULL (fill_kept_pixels
         * 的色度段按 cur_cw/cur_ch==0 天然跳过, 只填 Y) */
        kept->cb = (kcb_sz > 0) ? g_malloc(kcb_sz) : NULL;
        kept->cr = (kcb_sz > 0) ? g_malloc(kcb_sz) : NULL;
        if (kept->y && (kcb_sz == 0 || (kept->cb && kept->cr))) {
            memcpy(kept->y, kept_img->data, ky_sz);
            if (kcb_sz > 0) {
                memcpy(kept->cb, kept_img->data + ky_sz, kcb_sz);
                memcpy(kept->cr, kept_img->data + ky_sz + kcb_sz, kcb_sz);
            }
        }
        image_destroy(kept_img);
    }

    DPRINTF("[restore] kept_jpeg 解码完成: DCT %s, 像素 %s (%dx%d, CbCr %dx%d)\n",
           kept->dct ? "OK" : "FAIL",
           kept->y ? "OK" : "FAIL",
           kept->w, kept->h, kept->cw, kept->ch);

    return 0;
}

void fill_kept_pixels(const cmp_data_t *cmp,
                      const kept_data_t *kept,
                      cur_pixel_buf_t *buf)
{
    /* kept->cb/cr 允许 NULL (灰度 kept_jpeg 无色度平面): 只要求 Y 有效,
     * 色度段循环按 cur_cw/cur_ch==0 天然跳过 */
    if (!kept->y || !cmp->kept_bitmap) return;

    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量: 位图按块网格 (每块 8x8 像素) */
    int bmp_y_cols = (cur_w + DCTSIZE - 1) / DCTSIZE;
    int bmp_y_rows = (cur_h + DCTSIZE - 1) / DCTSIZE;
    size_t bmp_y_len = ((size_t)bmp_y_cols * bmp_y_rows + 7) / 8;

    for (int by = 0; by < bmp_y_rows; by++) {
        for (int bx = 0; bx < bmp_y_cols; bx++) {
            int idx = by * bmp_y_cols + bx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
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
    int bmp_cb_cols = (cur_cw + DCTSIZE - 1) / DCTSIZE;
    int bmp_cb_rows = (cur_ch + DCTSIZE - 1) / DCTSIZE;
    size_t bmp_cb_len = ((size_t)bmp_cb_cols * bmp_cb_rows + 7) / 8;

    for (int by = 0; by < bmp_cb_rows; by++) {
        for (int bx = 0; bx < bmp_cb_cols; bx++) {
            int idx = by * bmp_cb_cols + bx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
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
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int by = 0; by < bmp_cb_rows; by++) {
        for (int bx = 0; bx < bmp_cb_cols; bx++) {
            int idx = by * bmp_cb_cols + bx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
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

    DPRINTF("[restore] 保留区域像素已填充到 cur 像素\n");
}
