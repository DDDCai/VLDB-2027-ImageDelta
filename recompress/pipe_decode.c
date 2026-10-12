/**
 * pipe_decode.c - Stage 2/3: JPEG 解码 (拆分: dct_decode + pixel_decode)
 *
 * 仿主项目 src/pipe_decode.c, 将原单阶段 decode (单次熵解码同时产出
 * DCT/RGB) 拆为两个 pipe:
 *
 *   pipe_decode_dct_process (dct_decode):
 *     熵解码一次, 量化 DCT 系数存入 item->dec_dct (所有需解码方法
 *     统一); RGB 方法 (decode_dct=0) 另提取 JPEG 头供像素 pipe 重建
 *     cinfo。raw_data 不在此释放 (naive 的 DCT 域转码仍需读取源头)。
 *   pipe_decode_pixel_process (pixel_decode):
 *     decode_dct=1 (naive): 只要 DCT 系数, 空走;
 *     decode_dct=0 (cheng/mlic): 用 jpeg_head 重建 cinfo, 从 dec_dct
 *       逆量化+IDCT+上采样+颜色转换重建 RGB (位级复刻 libjpeg
 *       do_fancy_upsampling=TRUE 的像素输出), 随后释放 DCT;
 *     非 JPEG / 不需解码 / 上游失败: 空走。
 *
 * 拆分动机: 与主项目保持相同的流水线阶段粒度, 熵解码与像素重建
 * (以及下游 AI 编码) 可重叠流动, 各方法间对比才公平。
 */
#include <stdio.h>
#include <jpeglib.h>
#include "recompress.h"

/* 当前方法解码配置 (由 pipeline_run 根据方法设置) */
static int g_needs_decode = 1;
static int g_decode_dct    = 0;

void pipe_decode_set_mode(int needs_decode, int decode_dct)
{
    g_needs_decode = needs_decode;
    g_decode_dct   = decode_dct;
}

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成 (dct_decode + pixel_decode 两阶段)\n");
    return 0;
}

int pipe_decode_dct_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    /* 方法不需要解码 (jxl 等直接处理原始字节): 透传 */
    if (!g_needs_decode) {
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        item->jpeg_head = NULL;
        item->jpeg_head_len = 0;
        return 0;
    }

    /* ---- PNG 模式 (--png): PNG 直接解码为 8-bit RGB, 不经 JPEG/DCT ----
     * 模型压缩输入本就是 RGB (dec_data), 压缩/恢复协议不变;
     * jpeg_head 不存在 (PNG 无 JPEG 头), 恢复端免编码/IQA 用不到 */
    if (recompress_png_mode()) {
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        item->jpeg_head     = NULL;
        item->jpeg_head_len = 0;

        if (is_png_bytes(item->raw_data, item->raw_size) &&
            png_decode_to_rgb(item->raw_data, item->raw_size,
                              &item->dec_data, &item->dec_w, &item->dec_h) == 0 &&
            item->dec_data) {
            DPRINTF("[pipe_decode] 已解码 (PNG->RGB): %s (%dx%d)\n",
                    item->filepath, item->dec_w, item->dec_h);
        } else {
            DPRINTF("[pipe_decode] PNG 解码失败或非 PNG 数据, 跳过: %s\n",
                    item->filepath);
        }
        return 0;
    }

    /* 非 JPEG 数据跳过解码 (例如 restore 的输入是 .jxl) */
    if (item->raw_size < 2 || item->raw_data[0] != 0xFF || item->raw_data[1] != 0xD8) {
        DPRINTF("[pipe_decode] 非 JPEG 数据, 跳过: %s\n", item->filepath);
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        item->jpeg_head = NULL;
        item->jpeg_head_len = 0;
        return 0;
    }

    /* 熵解码一次, 量化 DCT 系数 (naive: DCT 域重新量化转码;
     * cheng/mlic: 像素解码的上游输入) */
    dct_coeff_t *dct = NULL;
    if (jpeg_decode_to_dct(item->raw_data, item->raw_size, &dct) != 0 || !dct) {
        DPRINTF("[pipe_decode] DCT 解码失败: %s\n", item->filepath);
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        item->jpeg_head = NULL;
        item->jpeg_head_len = 0;
        return 0;  /* 解码失败不中断流水线, 下游方法自行处理 */
    }
    item->dec_dct = dct;

    /* RGB 方法提取 JPEG 头 (pixel_decode 重建 cinfo 用); naive 不需要 */
    if (!g_decode_dct) {
        if (jpeg_extract_head(item->raw_data, item->raw_size,
                              &item->jpeg_head, &item->jpeg_head_len) != 0) {
            DPRINTF("[pipe_decode] JPEG 头部提取失败: %s\n", item->filepath);
            item->jpeg_head     = NULL;
            item->jpeg_head_len = 0;
        }
    } else {
        item->jpeg_head     = NULL;
        item->jpeg_head_len = 0;
    }

    item->dec_data = NULL;
    item->dec_w    = 0;
    item->dec_h    = 0;

    DPRINTF("[pipe_decode] 已解码 (DCT): %s (Y:%dx%d Cb:%dx%d Cr:%dx%d blocks)\n",
            item->filepath,
            dct->blocks_w[0], dct->blocks_h[0],
            dct->blocks_w[1], dct->blocks_h[1],
            dct->blocks_w[2], dct->blocks_h[2]);
    return 0;
}

int pipe_decode_pixel_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* 不需解码 / 非 JPEG / 上游 DCT 解码失败: 静默空走 (字段已在上游置位) */
    if (!g_needs_decode || !item->dec_dct)
        return 0;

    /* naive 方法: DCT 域转码, 不需要像素 */
    if (g_decode_dct)
        return 0;

    /* ---- cheng/mlic: DCT 系数 → RGB 像素 ---- */
    if (!item->jpeg_head || item->jpeg_head_len == 0) {
        DPRINTF("[pipe_decode] 缺少 JPEG 头, 无法重建像素: %s\n", item->filepath);
        dct_coeff_destroy(item->dec_dct);
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        return 0;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->jpeg_head, item->jpeg_head_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        DPRINTF("[pipe_decode] JPEG 头部解析失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        dct_coeff_destroy(item->dec_dct);
        item->dec_dct  = NULL;
        item->dec_data = NULL;
        return 0;
    }

    /* 非 YCbCr/灰度色彩空间 (如分量 ID 为 R/G/B 的 JPEG) 无法按
     * YCbCr 语义重建, 回退到 libjpeg 全量解码 (罕见路径, 正确性优先) */
    uint8_t *rgb  = NULL;
    int      w = 0, h = 0;

    if (cinfo.jpeg_color_space == JCS_YCbCr || cinfo.jpeg_color_space == JCS_GRAYSCALE) {
        int ret = jpeg_decode_rgb_from_dct_coeffs(&cinfo, item->dec_dct,
                                                  &rgb, &w, &h);
        if (ret != 0 || !rgb)
            rgb = NULL;
    } else {
        DPRINTF("[pipe_decode] 色彩空间 %d 非常规, 回退全量解码: %s\n",
                (int)cinfo.jpeg_color_space, item->filepath);
        if (jpeg_decode_to_rgb(item->raw_data, item->raw_size, &rgb, &w, &h) != 0)
            rgb = NULL;
    }

    jpeg_destroy_decompress(&cinfo);

    /* 像素已产出 (或失败), DCT 均不再使用, 释放以控制在途内存 */
    dct_coeff_destroy(item->dec_dct);
    item->dec_dct = NULL;

    if (!rgb) {
        DPRINTF("[pipe_decode] 像素重建失败: %s\n", item->filepath);
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;  /* 解码失败不中断流水线, 下游方法自行处理 */
    }

    item->dec_data = rgb;
    item->dec_w    = w;
    item->dec_h    = h;

    DPRINTF("[pipe_decode] 已解码 (RGB): %s (%dx%d)\n", item->filepath, w, h);
    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
