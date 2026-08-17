/**
 * method_jxl.c - JPEG XL 再压缩方法
 *
 * 直接在 DCT 域重压缩, 无需解码到像素.
 * 使用 JxlEncoderAddJPEGFrame 传入原始 JPEG 字节.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>

#include "recompress.h"

static int g_jxl_effort = 7;  /* 默认 effort 7 (libjxl 默认) */

int method_jxl_init(int quality)
{
    /* effort 合法范围 1-9 (libjxl), 越大压缩率越高但越慢 */
    if (quality < 1) quality = 1;
    if (quality > 9) quality = 9;
    g_jxl_effort = quality;
    DPRINTF("[jxl] effort=%d\n", g_jxl_effort);
    return 0;
}

void method_jxl_fini(void)
{
    g_jxl_effort = 7;
}

int method_jxl_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    DPRINTF("[jxl] 处理: %s (%zu bytes)\n", item->filepath, item->raw_size);

    /* 创建编码器 */
    JxlEncoder *encoder = JxlEncoderCreate(NULL);
    if (!encoder) {
        fprintf(stderr, "[jxl] 创建 JxlEncoder 失败: %s\n", item->filepath);
        return -1;
    }

    /* 启用多线程 */
    void *runner = JxlThreadParallelRunnerCreate(NULL,
        JxlThreadParallelRunnerDefaultNumWorkerThreads());
    if (runner)
        JxlEncoderSetParallelRunner(encoder, JxlThreadParallelRunner, runner);

    /* 编码帧设置 (effort 7, 无需 SetBasicInfo/SetColorEncoding) */
    JxlEncoderStoreJPEGMetadata(encoder, JXL_TRUE);
    JxlEncoderFrameSettings *frame_settings =
        JxlEncoderFrameSettingsCreate(encoder, NULL);
    JxlEncoderFrameSettingsSetOption(frame_settings, JXL_ENC_FRAME_SETTING_EFFORT, g_jxl_effort);

    /* 直接传入原始 JPEG 字节, 在 DCT 域重压缩 */
    if (JxlEncoderAddJPEGFrame(frame_settings, item->raw_data, item->raw_size)
        != JXL_ENC_SUCCESS) {
        JxlEncoderDestroy(encoder);
        if (runner) JxlThreadParallelRunnerDestroy(runner);
        fprintf(stderr, "[jxl] 添加 JPEG 帧失败: %s\n", item->filepath);
        return -1;
    }

    JxlEncoderCloseInput(encoder);

    /* 收集编码输出 */
    uint8_t *jxl_data = NULL;
    size_t   jxl_size = 0;
    uint8_t  tmp[4096];
    JxlEncoderStatus status;
    do {
        uint8_t *next_out = tmp;
        size_t    avail_out = sizeof(tmp);
        status = JxlEncoderProcessOutput(encoder, &next_out, &avail_out);
        size_t written = sizeof(tmp) - avail_out;
        if (written > 0) {
            uint8_t *new_data = realloc(jxl_data, jxl_size + written);
            if (!new_data) {
                free(jxl_data);
                JxlEncoderDestroy(encoder);
                if (runner) JxlThreadParallelRunnerDestroy(runner);
                return -1;
            }
            memcpy(new_data + jxl_size, tmp, written);
            jxl_data = new_data;
            jxl_size += written;
        }
    } while (status != JXL_ENC_SUCCESS);

    JxlEncoderDestroy(encoder);
    if (runner) JxlThreadParallelRunnerDestroy(runner);

    if (!jxl_data || jxl_size == 0) {
        fprintf(stderr, "[jxl] 编码输出为空: %s\n", item->filepath);
        return -1;
    }

    DPRINTF("[jxl] JXL 编码: %zu bytes (原始 %zu bytes, %.1f%%)\n",
            jxl_size, item->orig_size,
            100.0 * (double)jxl_size / (double)item->orig_size);

    /* 如果 JXL 比原 JPEG 大或相同, 回退 */
    if (jxl_size >= item->orig_size) {
        DPRINTF("[jxl] %s: JXL 未减小, 回退原文件\n", item->filepath);
        free(jxl_data);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
    } else {
        item->cmp_data = jxl_data;
        item->cmp_len  = jxl_size;
    }

    /* 设置输出文件名: <原名>.jxl (保留子目录结构) */
    set_output_path_ext(item, ".jxl");

    return 0;
}
