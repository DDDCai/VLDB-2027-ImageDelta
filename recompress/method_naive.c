/**
 * method_naive.c - naive 方法: Q 估计 + Q-5 重压缩 (DCT 域转码)
 *
 * 流程: 估计质量 Q → clamp(Q-5, 1, 95) → 对 decode pipe 产出的 DCT 系数
 *       按新质量重新量化 → 熵编码输出 .jpg (全程不解码到像素)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recompress.h"

static int g_naive_quality_drop = 5;  /* 默认下降 5 */

int method_naive_init(int quality)
{
    if (quality < 1) quality = 1;
    g_naive_quality_drop = quality;
    DPRINTF("[naive] 质量下降=%d\n", g_naive_quality_drop);
    return 0;
}

void method_naive_fini(void)
{
    g_naive_quality_drop = 5;
}

int method_naive_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    /* Step 1: 估计当前 JPEG 的质量系数 Q */
    int Q;
    if (estimate_jpeg_quality(item->raw_data, item->raw_size, &Q) != 0) {
        fprintf(stderr, "[naive] 质量估计失败: %s\n", item->filepath);
        return -1;
    }

    /* Step 2: 计算新质量 */
    int new_Q = Q - g_naive_quality_drop;
    if (new_Q < 1) new_Q = 1;
    if (new_Q > 100 - g_naive_quality_drop) new_Q = 100 - g_naive_quality_drop;

    DPRINTF("[naive] %s: Q=%d → Q'=%d (drop=%d)\n", item->filepath, Q, new_Q, g_naive_quality_drop);

    /* 如果 Q <= g_naive_quality_drop, 无法进一步降低, 回退原文件 */
    if (Q <= g_naive_quality_drop) {
        DPRINTF("[naive] %s: Q=%d 过低, 回退原文件\n", item->filepath, Q);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    /* Step 3: 使用 decode pipe 阶段产出的量化后 DCT 系数 */
    dct_coeff_t *dct = item->dec_dct;
    if (!dct) {
        fprintf(stderr, "[naive] 无 DCT 解码数据: %s\n", item->filepath);
        return -1;
    }

    /* Step 4: DCT 域重新量化并编码 (按新质量 Q') */
    uint8_t *out_data = NULL;
    size_t   out_len  = 0;

    if (jpeg_requantize_encode_dct(item->raw_data, item->raw_size,
                                   dct, new_Q,
                                   &out_data, &out_len) != 0 ||
        !out_data || out_len == 0) {
        fprintf(stderr, "[naive] DCT 转码失败: %s\n", item->filepath);
        return -1;
    }

    /* 如果重压缩后反而更大, 回退原文件 */
    if (out_len >= item->orig_size) {
        DPRINTF("[naive] %s: 重压缩未减小 (%zu >= %zu), 回退原文件\n",
                item->filepath, out_len, item->orig_size);
        free(out_data);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
    } else {
        item->cmp_data = out_data;
        item->cmp_len  = out_len;
    }

set_output_path:
    /* 设置输出文件名: <原名>.jpg (保留子目录结构) */
    set_output_path_ext(item, ".jpg");

    return 0;
}
