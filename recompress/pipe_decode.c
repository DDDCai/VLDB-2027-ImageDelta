/**
 * pipe_decode.c - Stage 2: JPEG 解码
 *
 * 按方法需求解码:
 *   - decode_dct=1 (naive): 解码到量化后 DCT 系数, 存入 item->dec_dct
 *   - decode_dct=0 (cheng/mlic): 解码为 RGB 像素, 存入 item->dec_data
 * 失败时对应字段为空, 由下游方法自行处理。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    DPRINTF("[pipe_decode] 初始化完成\n");
    return 0;
}

int pipe_decode_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    /* 方法不需要解码 (jxl 等直接处理原始字节): 透传 */
    if (!g_needs_decode) {
        item->dec_dct = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;
    }

    /* 非 JPEG 数据跳过解码 (例如 restore 的输入是 .jxl) */
    if (item->raw_size < 2 || item->raw_data[0] != 0xFF || item->raw_data[1] != 0xD8) {
        DPRINTF("[pipe_decode] 非 JPEG 数据, 跳过: %s\n", item->filepath);
        item->dec_dct = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;
    }

    if (g_decode_dct) {
        /* 解码到量化后 DCT 系数 (naive 方法: DCT 域重新量化转码) */
        dct_coeff_t *dct = NULL;
        if (jpeg_decode_to_dct(item->raw_data, item->raw_size, &dct) != 0 || !dct) {
            DPRINTF("[pipe_decode] DCT 解码失败: %s\n", item->filepath);
            item->dec_dct = NULL;
            return 0;  /* 解码失败不中断流水线, 下游方法自行处理 */
        }
        item->dec_dct = dct;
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

    /* 解码为 RGB 像素 (cheng/mlic 方法: AI 模型输入) */
    uint8_t *rgb = NULL;
    int w = 0, h = 0;

    int ret = jpeg_decode_to_rgb(item->raw_data, item->raw_size, &rgb, &w, &h);
    if (ret != 0 || !rgb) {
        DPRINTF("[pipe_decode] 解码失败: %s\n", item->filepath);
        item->dec_dct = NULL;
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;  /* 解码失败不中断流水线, 下游方法自行处理 */
    }

    item->dec_dct = NULL;
    item->dec_data = rgb;
    item->dec_w    = w;
    item->dec_h    = h;

    DPRINTF("[pipe_decode] 已解码 (RGB): %s (%dx%d)\n",
            item->filepath, w, h);
    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
