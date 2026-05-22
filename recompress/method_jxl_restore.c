/**
 * method_jxl_restore.c - 从 JXL 中恢复原始 JPEG
 *
 * JxlEncoderAddJPEGFrame 在 DCT 域无损重压缩 JPEG → JXL,
 * JxlDecoder 可将原始 JPEG 字节流完整恢复出来。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jxl/decode.h>

#include "recompress.h"

int method_jxl_restore_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    DPRINTF("[jxl_restore] 处理: %s (%zu bytes)\n", item->filepath, item->raw_size);

    /* 创建解码器, 订阅 JPEG 重建事件 */
    JxlDecoder *dec = JxlDecoderCreate(NULL);
    if (!dec) {
        fprintf(stderr, "[jxl_restore] 创建解码器失败: %s\n", item->filepath);
        return -1;
    }
    JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_JPEG_RECONSTRUCTION | JXL_DEC_FULL_IMAGE);

    JxlDecoderSetInput(dec, item->raw_data, item->raw_size);
    JxlDecoderCloseInput(dec);

    uint8_t *jpeg_data = NULL;
    size_t   jpeg_size = 0;
    size_t   buf_size  = 0;

    JxlDecoderStatus status;
    while ((status = JxlDecoderProcessInput(dec)) != JXL_DEC_SUCCESS) {
        if (status == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info;
            JxlDecoderGetBasicInfo(dec, &info);
        } else if (status == JXL_DEC_JPEG_RECONSTRUCTION) {
            /* JPEG 重建数据就绪, 分配缓冲区 */
            buf_size = item->raw_size * 2 + 65536;  /* 通常足够 */
            jpeg_data = malloc(buf_size);
            if (!jpeg_data) {
                JxlDecoderDestroy(dec);
                return -1;
            }
            if (JxlDecoderSetJPEGBuffer(dec, jpeg_data, buf_size) != JXL_DEC_SUCCESS) {
                fprintf(stderr, "[jxl_restore] SetJPEGBuffer 失败: %s\n", item->filepath);
                free(jpeg_data);
                JxlDecoderDestroy(dec);
                return -1;
            }
        } else if (status == JXL_DEC_JPEG_NEED_MORE_OUTPUT) {
            /* 缓冲区不够, 扩大 */
            size_t remaining = JxlDecoderReleaseJPEGBuffer(dec);
            size_t used = buf_size - remaining;
            size_t new_size = buf_size * 2;
            uint8_t *new_data = realloc(jpeg_data, new_size);
            if (!new_data) { free(jpeg_data); JxlDecoderDestroy(dec); return -1; }
            jpeg_data = new_data;
            if (JxlDecoderSetJPEGBuffer(dec, jpeg_data + used, new_size - used) != JXL_DEC_SUCCESS) {
                fprintf(stderr, "[jxl_restore] 扩大缓冲区失败: %s\n", item->filepath);
                free(jpeg_data);
                JxlDecoderDestroy(dec);
                return -1;
            }
            buf_size = new_size;
        } else if (status == JXL_DEC_ERROR) {
            fprintf(stderr, "[jxl_restore] 解码错误: %s\n", item->filepath);
            free(jpeg_data);
            JxlDecoderDestroy(dec);
            return -1;
        }
        /* 其他事件忽略, 继续循环 */
    }

    /* 计算实际写入的 JPEG 大小 */
    jpeg_size = buf_size - JxlDecoderReleaseJPEGBuffer(dec);
    JxlDecoderDestroy(dec);

    if (!jpeg_data || jpeg_size == 0) {
        fprintf(stderr, "[jxl_restore] 重建输出为空: %s\n", item->filepath);
        free(jpeg_data);
        return -1;
    }

    DPRINTF("[jxl_restore] 恢复 JPEG: %zu bytes (JXL %zu bytes, %.1f%%)\n",
            jpeg_size, item->raw_size,
            100.0 * (double)jpeg_size / (double)item->raw_size);

    item->cmp_data = jpeg_data;
    item->cmp_len  = jpeg_size;

    /* 设置输出文件名: <原名>.jpg */
    {
        const char *filename = strrchr(item->filepath, '/');
        if (!filename) filename = item->filepath; else filename++;
        snprintf(item->output_path, MAX_PATH_LEN, "%s", filename);
        char *dot = strrchr(item->output_path, '.');
        if (dot) *dot = '\0';
        strncat(item->output_path, ".jpg", MAX_PATH_LEN - strlen(item->output_path) - 1);
    }

    return 0;
}
