/**
 * pipe_decode.c - Stage 2: JPEG 解码为 RGB 像素
 *
 * 调用 jpeg_decode_to_rgb() 将 raw_data (JPEG) 解码为连续 RGB 像素，
 * 存入 item->dec_data / dec_w / dec_h。失败时 dec_w = 0。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recompress.h"

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成\n");
    return 0;
}

int pipe_decode_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    /* 非 JPEG 数据跳过解码 (例如 jxl_restore 的输入是 .jxl) */
    if (item->raw_size < 2 || item->raw_data[0] != 0xFF || item->raw_data[1] != 0xD8) {
        DPRINTF("[pipe_decode] 非 JPEG 数据, 跳过: %s\n", item->filepath);
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;
    }

    uint8_t *rgb = NULL;
    int w = 0, h = 0;

    int ret = jpeg_decode_to_rgb(item->raw_data, item->raw_size, &rgb, &w, &h);
    if (ret != 0 || !rgb) {
        DPRINTF("[pipe_decode] 解码失败: %s\n", item->filepath);
        item->dec_data = NULL;
        item->dec_w    = 0;
        item->dec_h    = 0;
        return 0;  /* 解码失败不中断流水线, 下游方法自行处理 */
    }

    item->dec_data = rgb;
    item->dec_w    = w;
    item->dec_h    = h;

    DPRINTF("[pipe_decode] 已解码: %s (%dx%d RGB)\n",
            item->filepath, w, h);
    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
