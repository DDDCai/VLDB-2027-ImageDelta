/**
 * pipe_decode.c - Stage 2/3: 解码 JPEG (纯计算, 无 I/O)
 *
 * 仿主项目 src/pipe_decode.c, 将原单阶段 decode (熵解码 + IDCT 一体)
 * 拆为两个 pipe:
 *
 *   pipe_decode_dct_process (dct_decode):
 *     估计质量 Q → 提取 JPEG 头 → 熵解码一次, 量化 DCT 系数存入
 *     item->dct; 释放 raw_data。
 *   pipe_decode_pixel_process (pixel_decode):
 *     用 item->jpeg_head 重建 cinfo, 从 item->dct 逐块逆量化+IDCT
 *     重建不上采样 YCbCr 平面 (熵解码只做一次, 在上游), 结果与
 *     原融合版 (jpeg_decode_to_pixels) 位级一致; 随后释放 DCT。
 *
 * 拆分动机: 与主项目保持相同的流水线阶段粒度, 熵解码与像素重建
 * (以及下游 fp/dedup) 可重叠流动, 各方法间对比才公平。
 */
#include <stdio.h>
#include <jpeglib.h>
#include "pxdedup.h"

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成 (dct_decode + pixel_decode 两阶段)\n");
    return 0;
}

/**
 * pipe_decode_dct_process - Stage 2: JPEG 熵解码 → 量化 DCT 系数
 *
 * 从 item->raw_data 单次熵解码读出量化后 DCT 系数 (jpeg_read_coefficients),
 * 复制到 item->dct 供像素重建使用; 同时估计质量 Q 与提取 JPEG 头
 * (item->jpeg_head, 供像素 pipe 重建 cinfo 与压缩端重编码)。
 * 完成后释放原始文件数据。
 */
int pipe_decode_dct_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0) {
        fprintf(stderr, "[pipe_dct_decode] 无效的原始数据\n");
        return -1;
    }

    /* 第1步: 估计质量系数 Q */
    if (estimate_jpeg_quality(item->raw_data, item->raw_size, &item->quality_Q) != 0) {
        fprintf(stderr, "[pipe_dct_decode] 质量估计失败: %s\n", item->filepath);
        item->quality_Q = 75;
    }
    item->compress_q = derive_compress_q(item->quality_Q);
    DPRINTF("[pipe_dct_decode] %s: Q=%d, q=%d\n",
            item->filepath, item->quality_Q, item->compress_q);

    /* 第2步: 提取 JPEG 头部 (像素 pipe 重建 cinfo 用) */
    if (jpeg_extract_head(item->raw_data, item->raw_size,
                          &item->jpeg_head, &item->jpeg_head_len) != 0) {
        fprintf(stderr, "[pipe_dct_decode] JPEG 头部提取失败: %s\n", item->filepath);
        item->jpeg_head     = NULL;
        item->jpeg_head_len = 0;
    }

    /* 第3步: 熵解码, 量化 DCT 系数进入 item->dct */
    if (jpeg_decode_to_dct(item->raw_data, item->raw_size,
                           item->filepath, &item->dct) != 0 || !item->dct) {
        /* 具体原因 (分量数不支持/头部解析失败等) 已由 jpeg_decode_to_dct
         * 打印。置失败标记: 下游 fp/dedup/compress 静默空走 (不再级联报
         * "无效条目"), item 流转到 write 回退保留原图 (fallback)。 */
        item->dct = NULL;
        item->decode_failed = 1;
        g_free(item->raw_data);
        item->raw_data = NULL;
        item->raw_size = 0;
        return -1;
    }

    /* 熵解码完成, 释放原始文件数据 */
    g_free(item->raw_data);
    item->raw_data = NULL;
    item->raw_size = 0;

    DPRINTF("[pipe_dct_decode] DCT 解码完成: %s (DCT blocks: Y[%dx%d] Cb[%dx%d] Cr[%dx%d])\n",
            item->filepath,
            item->dct->blocks_w[0], item->dct->blocks_h[0],
            item->dct->blocks_w[1], item->dct->blocks_h[1],
            item->dct->blocks_w[2], item->dct->blocks_h[2]);
    return 0;
}

/**
 * pipe_decode_pixel_process - Stage 3: DCT 系数 → YCbCr 像素 (不上采样色度)
 *
 * 用 item->jpeg_head 重建解压 cinfo (quant 表/comp_info 就绪), 再对
 * item->dct 逐块逆量化+IDCT 重建平面——熵解码不在此重复, 结果与
 * 原融合版 (单次熵解码 + raw_data_out) 逐位一致。
 * 上游 DCT 解码失败 (item->dct 为空) 时静默空走, 失败已在上游报告。
 */
int pipe_decode_pixel_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* 上游 DCT 解码失败: 静默空走 (失败已在上游报告, item 透传) */
    if (!item->dct)
        return 0;

    if (!item->jpeg_head || item->jpeg_head_len == 0) {
        fprintf(stderr, "[pipe_pixel_decode] 缺少 JPEG 头: %s\n", item->filepath);
        return -1;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->jpeg_head, item->jpeg_head_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[pipe_pixel_decode] JPEG 头部解析失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    int ret = jpeg_decode_pixels_from_dct_coeffs(&cinfo, item->dct, &item->image);

    jpeg_destroy_decompress(&cinfo);

    if (ret != 0) {
        fprintf(stderr, "[pipe_pixel_decode] 像素重建失败: %s\n", item->filepath);
        return -1;
    }

    /* 像素重建完成, DCT 不再被下游使用 (fp/dedup/compress 只用
     * image + jpeg_head), 释放以控制流水线在途内存 */
    dct_coeff_destroy(item->dct);
    item->dct = NULL;

    DPRINTF("[pipe_pixel_decode] 像素重建完成: %s (Y:%dx%d, Cb/Cr:%dx%d)\n",
            item->filepath,
            item->image->width, item->image->height,
            item->image->chroma_width, item->image->chroma_height);
    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
