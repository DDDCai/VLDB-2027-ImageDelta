/**
 * pipe_decode.c - Pipe 2/3: 解码 JPEG 图片 (纯计算, 无I/O)
 *
 * 原单阶段 decode (单次熵解码同时产出 DCT 系数与像素) 拆为两个 pipe:
 *
 *   pipe_decode_dct_process (dct_decode):
 *     熵解码一次 → 量化 DCT 系数存入 item->dct; 提取 JPEG 头; 释放 raw_data。
 *   pipe_decode_pixel_process (pixel_decode):
 *     需要像素时用 item->jpeg_head 重建 cinfo, 从 item->dct 逐块
 *     逆量化+IDCT 重建不上采样 YCbCr 平面 (熵解码只做一次, 在上游);
 *     不需要像素时空走 (原样传递, 不做事)。
 *
 * 拆分动机: decode 原是全局瓶颈 (103220 真实图 83.7s), 拆成两 pipe 后
 * 各半 ≈ 40~45s, 与 feature 内部阶段重叠流动。
 */
#include <stdio.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成 (dct_decode + pixel_decode 两阶段)\n");
    return 0;
}

/**
 * pipe_decode_dct_process - Pipe 2: JPEG 熵解码 → 量化 DCT 系数
 *
 * 从 item->raw_data 单次熵解码读出量化后 DCT 系数 (jpeg_read_coefficients),
 * 复制到 item->dct 供后续 diff/restore/像素重建使用; 同时提取 JPEG 头
 * (item->jpeg_head, 供像素 pipe 重建 cinfo 与恢复模式重编码)。
 * 完成后释放原始文件数据。
 */
int pipe_decode_dct_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* reload 打回的 cur 数据完整 (dct 已在), 透传 */
    if (item->reload_state == RELOAD_CUR)
        return 0;

    if (!item->raw_data || item->raw_size == 0) {
        fprintf(stderr, "[pipe_dct_decode] 无效的原始数据: %s\n", item->filepath);
        return -1;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->raw_data, item->raw_size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[pipe_dct_decode] JPEG 头部读取失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 仅支持 1=灰度 / 3=YCbCr。4 分量 (CMYK/YCCK) 无法按
     * YCbCr 语义处理 (强行 clamp 会把 CMY 当 YCbCr 产生色彩错乱的输出),
     * 直接拒绝, 由 pipeline 失败路径跳过该图。 */
    if (cinfo.num_components < 1 || cinfo.num_components > 3) {
        fprintf(stderr, "[pipe_dct_decode] 不支持的分量数 %d (仅支持灰度/YCbCr), 跳过: %s\n",
                cinfo.num_components, item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 采样一致性: 本管线的色度几何 (image_t 平面 / kept_jpeg 恢复侧的
     * libjpeg raw 解码) 均假设 Cb/Cr 采样因子相同——所有标准 4:2:0/
     * 4:2:2/4:4:4 满足。Cb 与 Cr 不同的非常规 JPEG (如 OpenImages 的
     * Cr=2x2/Cb=1x1) 压缩端虽可 DCT 编码, 但恢复端 kept 像素解码会
     * 失败 (jpeg_decode_to_pixels 拒绝, 见其注释) → 产物不可恢复。
     * 压缩必须保证可恢复, 在 decode 入口即跳过。 */
    if (cinfo.num_components == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor)) {
        fprintf(stderr, "[pipe_dct_decode] 不支持的色度采样 (Cb h%dv%d != Cr h%dv%d), 跳过: %s\n",
                cinfo.comp_info[1].h_samp_factor, cinfo.comp_info[1].v_samp_factor,
                cinfo.comp_info[2].h_samp_factor, cinfo.comp_info[2].v_samp_factor,
                item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数在此采集 (1=灰度, 3=YCbCr): 解码时已知的事实随 item 传播,
     * 下游 diff/compress 直接消费, 不再重复解析 head */
    item->ncomp = (uint8_t)cinfo.num_components;

    /* base 优选元数据同款预采集 (纯 header 信息, 不解码像素):
     *   - lum_quant_sum: Y 分量量化表总和 (越大 = 量化越狠 = 质量越低);
     *   - pixel_count:   Y 像素面积 (SOF 宽×高), 尺寸 tie-break 依据。
     * 在此统一采集后, 像素解码阶段空走的方法 (IMDEDUP) 也获得非零
     * 值——原先它们两项恒为 0, base 优选的质量/尺寸级退化为先到先得。 */
    {
        int tbl_no = cinfo.comp_info[0].quant_tbl_no;
        const JQUANT_TBL *tbl = (tbl_no >= 0 && tbl_no < NUM_QUANT_TBLS)
                              ? cinfo.quant_tbl_ptrs[tbl_no] : NULL;
        uint64_t sum = 0;
        if (tbl) {
            for (int i = 0; i < 64; i++)
                sum += tbl->quantval[i];
        } else {
            fprintf(stderr, "[pipe_dct_decode] 亮度量化表缺失: %s\n", item->filepath);
        }
        item->lum_quant_sum = sum;
        item->pixel_count = (uint64_t)cinfo.image_width
                          * (uint64_t)cinfo.image_height;
    }

    /* 提取 JPEG 头部 (像素 pipe 重建 cinfo / 恢复模式重编码用) */
    if (jpeg_extract_head(item->raw_data, item->raw_size,
                          &item->jpeg_head, &item->jpeg_head_len) != 0) {
        fprintf(stderr, "[pipe_dct_decode] JPEG 头部提取失败: %s\n", item->filepath);
        item->jpeg_head = NULL;
        item->jpeg_head_len = 0;
    }

    /* 单次熵解码, 量化 DCT 系数进入 item->dct */
    if (jpeg_read_dct_coefficients(&cinfo, &item->dct) != 0) {
        fprintf(stderr, "[pipe_dct_decode] DCT 解码失败: %s\n", item->filepath);
        /* 失败路径只 destroy: jpeg_finish_decompress 要求解码已完整推进
         * (如 read_coefficients 之前的失败, cinfo 仍处 DSTATE_READY,
         * finish 会触发 libjpeg ERREXIT "improper call in state 202" →
         * 默认 error_exit 直接 exit 整个进程)。destroy 在任何状态合法。 */
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    /* 解码完成, 释放原始文件数据 */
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
 * pipe_decode_pixel_process - Pipe 3: DCT 系数 → YCbCr 像素 (不上采样色度)
 *
 * 仅当当前方法需要像素 (need_pixel_decode || diff_need_pixel) 时执行:
 * 用 item->jpeg_head 重建解压 cinfo (quant 表/comp_info 就绪), 再对
 * item->dct 逐块逆量化+IDCT 重建平面——熵解码不在此重复, 结果与
 * 原融合版 (单次熵解码 + 手动 IDCT) 逐位一致。
 * 不需要像素时空走 (不做事, 原样传递), 供 IMDEDUP 等纯 DCT 方法。
 */
int pipe_decode_pixel_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* reload 打回的 cur 像素已重建, 透传 */
    if (item->reload_state == RELOAD_CUR)
        return 0;

    const method_desc_t *m = method_get_current();
    int need_pixel = (m && (m->need_pixel_decode || m->diff_need_pixel));
    if (!need_pixel)
        return 0;   /* 空走: 不需要像素 */

    if (!item->dct || !item->jpeg_head || item->jpeg_head_len == 0) {
        fprintf(stderr, "[pipe_pixel_decode] 缺少 DCT 系数或 JPEG 头: %s\n",
                item->filepath);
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

    /* 注: lum_quant_sum / pixel_count 已在 dct_decode 阶段预采集
     * (纯 header 信息, 不解码像素), 此处不再重复计算 */

    /* METHOD_LOCALFEAT: 三平面解码 (y_only=0), 供局部特征转 RGB。
     * 代价 (色度 IDCT, 4:2:0 下像素量 ×1.5) 计入该基线自身。 */
    int ret;
    if (m->need_rgb_decode)
        ret = jpeg_decode_pixels3_from_dct_coeffs(&cinfo, item->dct, &item->image);
    else
        ret = jpeg_decode_pixels_from_dct_coeffs(&cinfo, item->dct, &item->image);

    jpeg_destroy_decompress(&cinfo);

    if (ret != 0) {
        fprintf(stderr, "[pipe_pixel_decode] 像素重建失败: %s\n", item->filepath);
        return -1;
    }

    DPRINTF("[pipe_pixel_decode] 像素重建完成: %s (Y:%dx%d, Cb/Cr:%dx%d, y_only=%d)\n",
            item->filepath,
            item->image->width, item->image->height,
            item->image->chroma_width, item->image->chroma_height,
            item->image->y_only);
    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
