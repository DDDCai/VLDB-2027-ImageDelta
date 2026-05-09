#include "diff_common.h"

/* ============================================================
 *  DCT 域 XOR 差量计算 (DIFF_METHOD_DCT)
 * ============================================================ */

/**
 * compute_dct_xor - 对 DCT 系数做 XOR (逐 int16_t, 按位异或)
 * @cur:   当前图 DCT 系数
 * @base:  base 图 DCT 系数
 * @count: 系数个数
 * @out:   输出 XOR 差量 (int16_t)
 */
static void compute_dct_xor(const int16_t *cur, const int16_t *base,
                             size_t count, int16_t *out)
{
    for (size_t i = 0; i < count; i++) {
        /* 按位 XOR: 两个 int16_t 的逐位异或, 结果仍为 int16_t */
        out[i] = (int16_t)((uint16_t)cur[i] ^ (uint16_t)base[i]);
    }
}

/**
 * compute_dct_xor_align - DCT 系数块数不一致时, 左上角对齐 XOR
 * 对重叠块区域 XOR, cur 独有的块保持原值
 */
static void compute_dct_xor_align(const int16_t *cur, int cur_bw, int cur_bh,
                                   const int16_t *base, int base_bw, int base_bh,
                                   int blocks_per_row_cur, int blocks_per_row_base,
                                   int16_t *out)
{
    int overlap_bw = cur_bw < base_bw ? cur_bw : base_bw;
    int overlap_bh = cur_bh < base_bh ? cur_bh : base_bh;

    /* 先复制全部 cur 系数 (未重叠块: diff = cur ^ 0 = cur) */
    size_t total_cur = (size_t)cur_bh * blocks_per_row_cur * 64;
    memcpy(out, cur, total_cur * sizeof(int16_t));

    /* 重叠块: XOR */
    for (int by = 0; by < overlap_bh; by++) {
        for (int bx = 0; bx < overlap_bw; bx++) {
            const int16_t *cur_block  = cur  + ((size_t)by * blocks_per_row_cur  + bx) * 64;
            const int16_t *base_block = base + ((size_t)by * blocks_per_row_base + bx) * 64;
            int16_t *out_block = out + ((size_t)by * blocks_per_row_cur + bx) * 64;
            for (int i = 0; i < 64; i++) {
                out_block[i] = (int16_t)((uint16_t)cur_block[i] ^ (uint16_t)base_block[i]);
            }
        }
    }
}

int diff_dct_process(pipe_item_t *item)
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

    if (!item->dct) {
        fprintf(stderr, "[pipe_diff] 当前图片无 DCT 系数: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    const dct_coeff_t *cur_dct  = item->dct;
    const dct_coeff_t *base_dct = base_item->dct;

    /* 计算各分量的系数总数和字节长度 */
    size_t y_count  = (size_t)cur_dct->blocks_w[0] * cur_dct->blocks_h[0] * 64;
    size_t cb_count = (size_t)cur_dct->blocks_w[1] * cur_dct->blocks_h[1] * 64;
    size_t cr_count = (size_t)cur_dct->blocks_w[2] * cur_dct->blocks_h[2] * 64;

    size_t y_bytes  = y_count  * sizeof(int16_t);
    size_t cb_bytes = cb_count * sizeof(int16_t);
    size_t cr_bytes = cr_count * sizeof(int16_t);

    /* 分配差量缓冲区 */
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

    /* Y 分量 */
    if (cur_dct->blocks_w[0] == base_dct->blocks_w[0] &&
        cur_dct->blocks_h[0] == base_dct->blocks_h[0]) {
        compute_dct_xor(cur_dct->coeffs[0], base_dct->coeffs[0],
                        y_count, item->diff.y_diff);
    } else {
        DPRINTF("[pipe_diff] Y DCT块数不一致, 左上角对齐: cur(%dx%d) vs base(%dx%d)\n",
               cur_dct->blocks_w[0], cur_dct->blocks_h[0],
               base_dct->blocks_w[0], base_dct->blocks_h[0]);
        compute_dct_xor_align(cur_dct->coeffs[0], cur_dct->blocks_w[0], cur_dct->blocks_h[0],
                              base_dct->coeffs[0], base_dct->blocks_w[0], base_dct->blocks_h[0],
                              cur_dct->blocks_w[0], base_dct->blocks_w[0],
                              item->diff.y_diff);
    }

    /* Cb 分量 */
    if (cur_dct->blocks_w[1] == base_dct->blocks_w[1] &&
        cur_dct->blocks_h[1] == base_dct->blocks_h[1]) {
        compute_dct_xor(cur_dct->coeffs[1], base_dct->coeffs[1],
                        cb_count, item->diff.cb_diff);
    } else {
        DPRINTF("[pipe_diff] Cb DCT块数不一致, 左上角对齐: cur(%dx%d) vs base(%dx%d)\n",
               cur_dct->blocks_w[1], cur_dct->blocks_h[1],
               base_dct->blocks_w[1], base_dct->blocks_h[1]);
        compute_dct_xor_align(cur_dct->coeffs[1], cur_dct->blocks_w[1], cur_dct->blocks_h[1],
                              base_dct->coeffs[1], base_dct->blocks_w[1], base_dct->blocks_h[1],
                              cur_dct->blocks_w[1], base_dct->blocks_w[1],
                              item->diff.cb_diff);
    }

    /* Cr 分量 */
    if (cur_dct->blocks_w[2] == base_dct->blocks_w[2] &&
        cur_dct->blocks_h[2] == base_dct->blocks_h[2]) {
        compute_dct_xor(cur_dct->coeffs[2], base_dct->coeffs[2],
                        cr_count, item->diff.cr_diff);
    } else {
        DPRINTF("[pipe_diff] Cr DCT块数不一致, 左上角对齐: cur(%dx%d) vs base(%dx%d)\n",
               cur_dct->blocks_w[2], cur_dct->blocks_h[2],
               base_dct->blocks_w[2], base_dct->blocks_h[2]);
        compute_dct_xor_align(cur_dct->coeffs[2], cur_dct->blocks_w[2], cur_dct->blocks_h[2],
                              base_dct->coeffs[2], base_dct->blocks_w[2], base_dct->blocks_h[2],
                              cur_dct->blocks_w[2], base_dct->blocks_w[2],
                              item->diff.cr_diff);
    }

    item->diff.y_diff_len  = y_bytes;
    item->diff.cb_diff_len = cb_bytes;
    item->diff.cr_diff_len = cr_bytes;
    item->diff.compressed  = NULL;
    item->diff.compressed_len = 0;

#if DEBUG_DIFF_VISUALIZE
    {
        const char *bname = get_filename_from_path(item->filepath);
        char base_name[MAX_PATH_LEN];
        strncpy(base_name, bname ? bname : "unknown", MAX_PATH_LEN - 1);
        base_name[MAX_PATH_LEN - 1] = '\0';
        char *dot = strrchr(base_name, '.');
        if (dot) *dot = '\0';
        const char *odir = item->output_dir ? item->output_dir : ".";
        visualize_dct_diff(base_name, "Y", item->diff.y_diff, y_bytes,
                           cur_dct->blocks_w[0], cur_dct->blocks_h[0], odir);
        visualize_dct_diff(base_name, "Cb", item->diff.cb_diff, cb_bytes,
                           cur_dct->blocks_w[1], cur_dct->blocks_h[1], odir);
        visualize_dct_diff(base_name, "Cr", item->diff.cr_diff, cr_bytes,
                           cur_dct->blocks_w[2], cur_dct->blocks_h[2], odir);
    }
#endif

    DPRINTF("[pipe_diff] DCT域XOR差量计算完成 (match=%s, Y:%zu coeffs, Cb:%zu coeffs, Cr:%zu coeffs)\n",
           item->match_filepath, y_count, cb_count, cr_count);
    pipe_search_put_item(base_item);
    return 0;
}

int diff_dct_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: DCT域XOR)\n");
    return 0;
}
void diff_dct_cleanup(void) {}
