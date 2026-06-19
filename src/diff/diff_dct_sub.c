/**
 * diff_dct_sub.c - DCT域统一量化差量计算 (METHOD_DCT_SUB)
 *
 * 策略: 对 base 的 DCT 系数先反量化 (base_Q), 再用 cur 的量化表重新量化,
 * 使 base 映射到 cur 的量化空间 (base_uni), 再计算 cur - base_uni。
 * 这样 diff 在 cur 的量化空间中, restore 只需做简单加法即可无损恢复 cur。
 */
#include "diff_common.h"
#include "common/image_utils.h"

/**
 * requant_base_to_cur_plane - 将 base 映射到 cur 的量化空间, 计算差量
 * @cur_coeffs:  cur 的量化 DCT 系数
 * @base_coeffs: base 的量化 DCT 系数
 * @base_Q:      base 的量化表 (64 个 uint16_t)
 * @cur_Q:       cur 的量化表 (64 个 uint16_t)
 * @overlap_bw:  重叠宽度 (blocks)
 * @overlap_bh:  重叠高度 (blocks)
 * @cur_bh:      cur 的总行块数
 * @cur_bpr:     cur 每行块数
 * @base_bpr:    base 每行块数
 * @out:         输出差量 (cur - base_uni)
 *
 * 非重叠的 cur 独有块: out = cur (不做统一量化, 直接保留 cur 原始值)
 */
static void requant_base_to_cur_plane(const int16_t *cur_coeffs,
                                       const int16_t *base_coeffs,
                                       const uint16_t *base_Q,
                                       const uint16_t *cur_Q,
                                       int overlap_bw, int overlap_bh,
                                       int cur_bh,
                                       int cur_bpr, int base_bpr,
                                       int16_t *out)
{
    size_t total_cur = (size_t)cur_bh * cur_bpr * 64;

    /* 先复制全部 cur 系数 (非重叠块: diff[i] = cur[i] - 0 = cur[i]) */
    memcpy(out, cur_coeffs, total_cur * sizeof(int16_t));

    /* 重叠区域: base → base_uni → diff = cur - base_uni */
    for (int by = 0; by < overlap_bh; by++) {
        for (int bx = 0; bx < overlap_bw; bx++) {
            const int16_t *cur_block  = cur_coeffs  + ((size_t)by * cur_bpr  + bx) * 64;
            const int16_t *base_block = base_coeffs + ((size_t)by * base_bpr + bx) * 64;
            int16_t *out_block = out + ((size_t)by * cur_bpr + bx) * 64;

            for (int i = 0; i < 64; i++) {
                /* base 反量化: raw = base[i] * base_Q[i] */
                int32_t raw = (int32_t)base_block[i] * base_Q[i];

                /* 用 cur_Q 重新量化 (四舍五入) */
                int16_t base_uni;
                if (raw >= 0)
                    base_uni = (int16_t)((raw + (int32_t)cur_Q[i] / 2) / cur_Q[i]);
                else
                    base_uni = (int16_t)((raw - (int32_t)cur_Q[i] / 2) / cur_Q[i]);

                /* 差分: cur - base_uni (结果仍在 cur 的量化空间) */
                out_block[i] = cur_block[i] - base_uni;
            }
        }
    }
}

/**
 * requant_base_to_cur_plane_align - 块数不一致时的统一量化差量
 */
static void requant_base_to_cur_plane_align(const int16_t *cur_coeffs,
                                             const int16_t *base_coeffs,
                                             const uint16_t *base_Q,
                                             const uint16_t *cur_Q,
                                             int cur_bw, int cur_bh,
                                             int base_bw, int base_bh,
                                             int cur_bpr, int base_bpr,
                                             int16_t *out)
{
    int overlap_bw = cur_bw < base_bw ? cur_bw : base_bw;
    int overlap_bh = cur_bh < base_bh ? cur_bh : base_bh;

    requant_base_to_cur_plane(cur_coeffs, base_coeffs, base_Q, cur_Q,
                               overlap_bw, overlap_bh,
                               cur_bh, cur_bpr, base_bpr, out);
}

int diff_dct_sub_process(pipe_item_t *item)
{
    if (!item) return -1;

    if (item->match_filepath[0] == '\0') {
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        DPRINTF("[pipe_diff] 无相似图片, 跳过差量计算\n");
        return 0;
    }

    pipe_item_t *base_item = pipe_search_get_item(item->match_filepath);
    if (!base_item || !base_item->dct) {
        fprintf(stderr, "[pipe_diff] 无法获取 base DCT 系数: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        return -1;
    }

    if (!item->dct || !item->jpeg_head || !base_item->jpeg_head) {
        fprintf(stderr, "[pipe_diff] 缺少 DCT 或 JPEG 头部: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    const dct_coeff_t *cur_dct  = item->dct;
    const dct_coeff_t *base_dct = base_item->dct;

    /* 提取 cur 和 base 各分量的量化表 */
    uint16_t cur_Q[3][64], base_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (jpeg_get_component_quant_table(item->jpeg_head, item->jpeg_head_len,
                                            c, cur_Q[c]) != 0) {
            fprintf(stderr, "[pipe_diff] 提取 cur 量化表失败 (comp=%d)\n", c);
            pipe_search_put_item(base_item);
            return -1;
        }
        if (jpeg_get_component_quant_table(base_item->jpeg_head,
                                            base_item->jpeg_head_len,
                                            c, base_Q[c]) != 0) {
            fprintf(stderr, "[pipe_diff] 提取 base 量化表失败 (comp=%d)\n", c);
            pipe_search_put_item(base_item);
            return -1;
        }
    }

    size_t y_count  = (size_t)cur_dct->blocks_w[0] * cur_dct->blocks_h[0] * 64;
    size_t cb_count = (size_t)cur_dct->blocks_w[1] * cur_dct->blocks_h[1] * 64;
    size_t cr_count = (size_t)cur_dct->blocks_w[2] * cur_dct->blocks_h[2] * 64;

    size_t y_bytes  = y_count  * sizeof(int16_t);
    size_t cb_bytes = cb_count * sizeof(int16_t);
    size_t cr_bytes = cr_count * sizeof(int16_t);

    item->diff.y_diff  = g_malloc(y_bytes);
    item->diff.cb_diff = g_malloc(cb_bytes);
    item->diff.cr_diff = g_malloc(cr_bytes);
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
        fprintf(stderr, "[pipe_diff] 差量缓冲区分配失败\n");
        g_free(item->diff.y_diff);
        g_free(item->diff.cb_diff);
        g_free(item->diff.cr_diff);
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 处理每个分量 */
    for (int c = 0; c < 3; c++) {
        int cur_bw  = cur_dct->blocks_w[c];
        int cur_bh  = cur_dct->blocks_h[c];
        int base_bw = base_dct->blocks_w[c];
        int base_bh = base_dct->blocks_h[c];

        int16_t *dst = (c == 0) ? (int16_t *)item->diff.y_diff :
                       (c == 1) ? (int16_t *)item->diff.cb_diff :
                                  (int16_t *)item->diff.cr_diff;

        if (cur_bw == base_bw && cur_bh == base_bh) {
            requant_base_to_cur_plane(cur_dct->coeffs[c], base_dct->coeffs[c],
                                       base_Q[c], cur_Q[c],
                                       cur_bw, cur_bh, cur_bh,
                                       cur_bw, base_bw, dst);
        } else {
            DPRINTF("[pipe_diff] 分量%d DCT块数不一致: cur(%dx%d) vs base(%dx%d)\n",
                   c, cur_bw, cur_bh, base_bw, base_bh);
            requant_base_to_cur_plane_align(cur_dct->coeffs[c], base_dct->coeffs[c],
                                             base_Q[c], cur_Q[c],
                                             cur_bw, cur_bh, base_bw, base_bh,
                                             cur_bw, base_bw, dst);
        }
    }

    item->diff.y_diff_len  = y_bytes;
    item->diff.cb_diff_len = cb_bytes;
    item->diff.cr_diff_len = cr_bytes;
    item->diff.compressed  = NULL;
    item->diff.compressed_len = 0;

    DPRINTF("[pipe_diff] DCT域统一量化差量完成 (match=%s, "
           "Y:%zu, Cb:%zu, Cr:%zu)\n",
           item->match_filepath, y_count, cb_count, cr_count);
    pipe_search_put_item(base_item);
    return 0;
}

int diff_dct_sub_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: DCT域减法-统一量化到cur)\n");
    return 0;
}
void diff_dct_sub_cleanup(void) {}
