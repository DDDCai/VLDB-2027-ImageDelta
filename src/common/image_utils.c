/**
 * image_utils.c - 图像处理公共工具函数
 *
 * 提供跨模块复用的图像处理函数:
 *   - JPEG 解码为 YCbCr 像素
 *   - JPEG 头部提取
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"

/* ============================================================
 *  JPEG 解码为 YCbCr 像素
 * ============================================================ */

/**
 * jpeg_decode_to_pixels - 从内存 JPEG 数据解码为 YCbCr 像素
 *
 * 使用 raw_data_out 模式解码, 不上采样色度
 * 
 * @data:       JPEG 数据指针
 * @data_len:   JPEG 数据长度
 * @image_out:  [输出] 解码后的图像结构 (需用 image_destroy 释放)
 * 返回:        0 成功, -1 失败
 */
int jpeg_decode_to_pixels(const uint8_t *data, size_t data_len,
                           image_t **image_out)
{
    if (!data || data_len == 0 || !image_out)
        return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, data_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 仅支持 1=灰度 / 3=YCbCr。4 分量 (CMYK/YCCK) 在
     * raw_data_out 模式下 libjpeg 按 num_components 索引行指针数组,
     * 只提供 3 路会发生越界写 (段错误), 直接拒绝。 */
    if (cinfo.num_components < 1 || cinfo.num_components > 3) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 采样一致性: 本函数的色度缓冲与输出平面均按 comp_info[1] (Cb)
     * 的几何分配, 隐含 Cb/Cr 采样因子相同 (所有标准 4:2:0/4:2:2/4:4:4
     * 均满足)。Cb 与 Cr 不同的非常规 JPEG (如 OpenImages 的 Cr=2x2/
     * Cb=1x1) 会使 Cr 实际解码尺寸 (宽×高各 2 倍) 远超缓冲 → libjpeg
     * 解码越界写破坏堆 (曾致 restore SIGABRT: free corrupted unsorted
     * chunks), 直接拒绝, 调用方按失败处理 (压缩端跳图/恢复端计 errors)。 */
    if (cinfo.num_components == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor)) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    cinfo.out_color_space     = JCS_YCbCr;
    cinfo.raw_data_out        = TRUE;
    cinfo.do_fancy_upsampling = FALSE;

    if (!jpeg_start_decompress(&cinfo)) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 1=灰度, 3=YCbCr。comp_info/coef_arrays 由 libjpeg
     * 按 num_components 分配, 访问必须以 ncomp 为界, 越界是未定义行为
     * (此前灰度图段错误的根源)。 */
    int ncomp = (cinfo.num_components >= 1 && cinfo.num_components <= 3)
                ? cinfo.num_components : 1;

    int width        = (int)cinfo.output_width;
    int height       = (int)cinfo.output_height;
    int chroma_width  = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_width : 0;
    int chroma_height = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_height : 0;

    image_t *img = image_create(width, height, chroma_width, chroma_height);
    if (!img) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;
    uint8_t *y_ptr  = img->data;
    uint8_t *cb_ptr = img->data + y_size;
    uint8_t *cr_ptr = img->data + y_size + cb_size;

    int max_v_samp = cinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;

    int y_row_stride  = cinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = (ncomp >= 2) ? cinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
    int cb_samp = (ncomp >= 2) ? cinfo.comp_info[1].v_samp_factor : 0;
    int cb_valid_lines = cb_samp * DCTSIZE;

    size_t y_buf_size  = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_size = (size_t)lines_per_mcu * cb_row_stride;

    uint8_t *y_buf  = malloc(y_buf_size);
    uint8_t *cb_buf = (ncomp >= 2) ? malloc(cb_buf_size) : NULL;
    uint8_t *cr_buf = (ncomp >= 2) ? malloc(cb_buf_size) : NULL;
    if (!y_buf || (ncomp >= 2 && (!cb_buf || !cr_buf))) {
        free(y_buf); free(cb_buf); free(cr_buf);
        image_destroy(img);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    JSAMPROW *y_row_ptrs  = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    if (!y_row_ptrs || !cb_row_ptrs || !cr_row_ptrs) {
        free(y_buf); free(cb_buf); free(cr_buf);
        free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);
        image_destroy(img);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    JSAMPARRAY scanlines[3] = { y_row_ptrs, cb_row_ptrs, cr_row_ptrs };
    int y_row = 0, cb_row = 0;

    while (cinfo.output_scanline < cinfo.output_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_row_ptrs[i]  = y_buf  + (size_t)i * y_row_stride;
            cb_row_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
            cr_row_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
        }

        jpeg_read_raw_data(&cinfo, scanlines, lines_per_mcu);

        int y_lines = lines_per_mcu;
        if (y_row + y_lines > height) y_lines = height - y_row;
        for (int i = 0; i < y_lines; i++)
            memcpy(y_ptr + (size_t)(y_row + i) * width, y_row_ptrs[i], width);

        int cb_lines = cb_valid_lines;
        if (cb_row + cb_lines > chroma_height) cb_lines = chroma_height - cb_row;
        for (int i = 0; ncomp >= 2 && i < cb_lines; i++) {
            memcpy(cb_ptr + (size_t)(cb_row + i) * chroma_width, cb_row_ptrs[i], chroma_width);
            memcpy(cr_ptr + (size_t)(cb_row + i) * chroma_width, cr_row_ptrs[i], chroma_width);
        }

        y_row  += lines_per_mcu;
        cb_row += cb_valid_lines;
    }

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *image_out = img;
    return 0;
}

/**
 * jpeg_decode_file_to_pixels - 从文件解码 JPEG 为 YCbCr 像素
 *
 * 使用 raw_data_out 模式解码, 不上采样色度
 * 
 * @filepath:    JPEG 文件路径
 * @image_out:   [输出] 解码后的图像结构 (需用 image_destroy 释放)
 * 返回:         0 成功, -1 失败
 */
int jpeg_decode_file_to_pixels(const char *filepath, image_t **image_out)
{
    if (!filepath || !image_out)
        return -1;

    FILE *fp = fopen(filepath, "rb");
    if (!fp) {
        fprintf(stderr, "[image_utils] 无法打开文件: %s\n", filepath);
        return -1;
    }

    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (file_size <= 0) {
        fclose(fp);
        return -1;
    }

    uint8_t *data = g_malloc((size_t)file_size);
    if (!data) {
        fclose(fp);
        return -1;
    }

    size_t nread = fread(data, 1, (size_t)file_size, fp);
    fclose(fp);
    if ((long)nread != file_size) {
        g_free(data);
        return -1;
    }

    int ret = jpeg_decode_to_pixels(data, (size_t)file_size, image_out);
    g_free(data);
    return ret;
}

/* ============================================================
 *  JPEG 量化表提取
 * ============================================================ */

/* 前向声明 (jpeg_extract_head 定义在后面) */
int jpeg_extract_head(const uint8_t *data, size_t data_len,
                      uint8_t **head_out, size_t *head_len_out);

/**
 * jpeg_extract_quant_tables - 从 JPEG 头部提取量化表
 *
 * 解析 DQT 段 (0xFF 0xDB), 提取表值到 q_tables[4][64]。
 * 每个表 64 个值, 按 zigzag 顺序。
 */
int jpeg_extract_quant_tables(const uint8_t *head, size_t head_len,
                               uint16_t q_tables[4][64])
{
    if (!head || head_len < 4) return -1;
    if (!q_tables) return -1;

    memset(q_tables, 0, 4 * 64 * sizeof(uint16_t));
    int found = 0;
    size_t pos = 2;  /* 跳过 SOI */

    while (pos + 3 < head_len) {
        if (head[pos] != 0xFF) { pos++; continue; }
        uint8_t marker = head[pos + 1];
        if (marker == 0xFF) { pos++; continue; }
        if (marker >= 0xD0 && marker <= 0xD7) { pos += 2; continue; }
        if (marker == 0xDA) break;  /* SOS, 停止 */

        if (pos + 3 >= head_len) return -1;
        uint16_t seg_len = ((uint16_t)head[pos + 2] << 8) | head[pos + 3];
        if (seg_len < 2 || pos + 2 + seg_len > head_len) return -1;

        if (marker == 0xDB) {
            /* DQT 段 */
            size_t data_pos = pos + 4;
            size_t seg_end  = pos + 2 + seg_len;
            while (data_pos < seg_end) {
                if (data_pos >= head_len) break;
                uint8_t info   = head[data_pos++];
                int precision  = (info >> 4) & 0x0F;  /* 0=8bit, 1=16bit */
                int table_id   = info & 0x0F;
                if (table_id >= 4 || data_pos + 64 > seg_end) break;

                for (int i = 0; i < 64; i++) {
                    if (precision == 0) {
                        q_tables[table_id][i] = head[data_pos++];
                    } else {
                        if (data_pos + 1 >= seg_end) break;
                        q_tables[table_id][i] = ((uint16_t)head[data_pos] << 8)
                                                | head[data_pos + 1];
                        data_pos += 2;
                    }
                }
                found++;
            }
        }
        pos += 2 + seg_len;
    }
    return found;
}

/**
 * jpeg_get_num_components - 获取 JPEG head 的分量数 (1=灰度, 3=YCbCr)
 *
 * 供 diff/compress/restore 按分量数感知处理 (少分量图的缺失分量
 * 槽位块数为 0, 量化表等按占位处理)。解析失败返回 -1。
 */
int jpeg_get_num_components(const uint8_t *head, size_t head_len)
{
    if (!head || head_len < 4) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);

    size_t fake_len = head_len + 2;
    uint8_t *fake = g_malloc(fake_len);
    if (!fake) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    memcpy(fake, head, head_len);
    fake[head_len] = 0xFF;
    fake[head_len + 1] = 0xD9;

    jpeg_mem_src(&cinfo, fake, fake_len);
    int ret = -1;
    if (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK &&
        cinfo.num_components >= 1 && cinfo.num_components <= 3)
        ret = cinfo.num_components;

    jpeg_destroy_decompress(&cinfo);
    g_free(fake);
    return ret;
}

/**
 * jpeg_q_table_undefined - 量化表是否未定义 (全零)
 *
 * jpeg_extract_quant_tables 对提取缓冲 memset 0, 文件未定义的表槽位
 * 保持全零; 合法量化表不可能全零 (至少 DC 频率值 ≥ 1), 全零即"未定义"。
 * 直接 memcpy 未定义表会给 requant 留下除零 (SIGFPE) 隐患。
 */
static int jpeg_q_table_undefined(const uint16_t q[64])
{
    for (int i = 0; i < 64; i++) {
        if (q[i] != 0) return 0;
    }
    return 1;
}

/**
 * jpeg_get_component_quant_table - 获取指定分量的量化表
 *
 * 先调用 jpeg_extract_quant_tables 提取所有表,
 * 再解析 SOF 段找到该分量的表 ID, 复制对应表到 q_table_out。
 * SOF 识别 0xC0/0xC1/0xC2 (baseline / 扩展顺序 / progressive)。
 * 分量 Tq 指向未定义表 (或 SOF 解析失败) 时回退第一张已定义表;
 * 全部未定义返回 -1 (调用方降级, 不产生全零量化表)。
 */
int jpeg_get_component_quant_table(const uint8_t *head, size_t head_len,
                                    int comp_idx, uint16_t q_table_out[64])
{
    if (!head || head_len < 4 || comp_idx < 0 || comp_idx > 2 || !q_table_out)
        return -1;

    /* 第1步: 提取所有量化表 */
    uint16_t q_tables[4][64];
    if (jpeg_extract_quant_tables(head, head_len, q_tables) <= 0)
        return -1;

    /* 第2步: 解析 SOF 段, 找到 comp_idx 对应的表 ID */
    int table_ids[3] = {-1, -1, -1};
    size_t pos = 2;
    while (pos + 3 < head_len) {
        if (head[pos] != 0xFF) { pos++; continue; }
        uint8_t marker = head[pos + 1];
        if (marker == 0xFF) { pos++; continue; }
        if (marker >= 0xD0 && marker <= 0xD7) { pos += 2; continue; }
        if (marker == 0xDA) break;

        if (pos + 3 >= head_len) return -1;
        uint16_t seg_len = ((uint16_t)head[pos + 2] << 8) | head[pos + 3];
        if (seg_len < 2 || pos + 2 + seg_len > head_len) return -1;

        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            /* SOF 段 */
            size_t data_pos = pos + 4;  /* 跳过 marker + length */
            if (data_pos + 6 > pos + 2 + seg_len) return -1;
            data_pos += 1;  /* precision */
            data_pos += 2;  /* height */
            data_pos += 2;  /* width */
            int nb = head[data_pos++];  /* 分量数 */
            if (nb < 1 || nb > 3) nb = 3;
            for (int i = 0; i < nb && i < 3 && data_pos + 2 < pos + 2 + seg_len; i++) {
                data_pos++;  /* component ID */
                data_pos++;  /* sampling factors */
                int tq = head[data_pos++];
                table_ids[i] = tq;
            }
            break;
        }
        pos += 2 + seg_len;
    }

    int tq_id = table_ids[comp_idx];
    if (tq_id < 0 || tq_id > 3 || jpeg_q_table_undefined(q_tables[tq_id])) {
        /* 回退: 分量 Tq 未采集到 (SOF 非 C0~C2 / 段解析失败) 或其指向的
         * 表未在 DQT 定义 (extract 缓冲为全零)。取第一张已定义表——单表
         * 图 (Y/色度共用 Tq=0) 的色度槽位即落到此路径, 共用该表语义正确;
         * 不回退而直接 memcpy 全零表 → requant 对 cur_Q[i] 除零 SIGFPE
         * (真实数据集 tb 已触发: Cb 表路径, diff_adaptive.c:97)。
         * 全部未定义 (无有效 DQT) 返回 -1, 调用方按提取失败降级。 */
        tq_id = -1;
        for (int t = 0; t < 4; t++) {
            if (!jpeg_q_table_undefined(q_tables[t])) {
                tq_id = t;
                break;
            }
        }
        if (tq_id < 0) return -1;
    }
    memcpy(q_table_out, q_tables[tq_id], 64 * sizeof(uint16_t));
    return 0;
}

/**
 * jpeg_extract_head_from_file - 从文件提取 JPEG 头部 (SOI ~ SOS)
 */
int jpeg_extract_head_from_file(const char *filepath,
                                 uint8_t **head_out, size_t *head_len_out)
{
    if (!filepath || !head_out || !head_len_out) return -1;

    FILE *fp = fopen(filepath, "rb");
    if (!fp) return -1;

    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0 || fsize > 100 * 1024 * 1024) { fclose(fp); return -1; }

    uint8_t *data = g_malloc((size_t)fsize);
    if (!data) { fclose(fp); return -1; }

    size_t nread = fread(data, 1, (size_t)fsize, fp);
    fclose(fp);
    if ((long)nread != fsize) { g_free(data); return -1; }

    int ret = jpeg_extract_head(data, (size_t)fsize, head_out, head_len_out);
    g_free(data);
    return ret;
}

/* ============================================================
 *  JPEG 头部提取
 * ============================================================ */

/**
 * jpeg_extract_head - 提取 JPEG 头部数据 (SOI ~ SOS 标记前)
 *
 * JPEG 头部包含所有解码所需的元信息: 量化表、Huffman 表、帧参数等
 * 恢复时需要用这些信息重新编码 DCT 系数
 * 头部范围: 从 SOI (FFD8) 到 SOS 标记的数据开始位置 (含 SOS 标记本身, 不含扫描数据)
 *
 * @data:         JPEG 数据指针
 * @data_len:     JPEG 数据长度
 * @head_out:     [输出] 提取的头部数据 (需用 g_free 释放)
 * @head_len_out: [输出] 头部数据长度
 * 返回:          0 成功, -1 失败
 */
int jpeg_extract_head(const uint8_t *data, size_t data_len,
                      uint8_t **head_out, size_t *head_len_out)
{
    if (!data || data_len < 4 || !head_out || !head_len_out)
        return -1;

    if (data[0] != 0xFF || data[1] != 0xD8)
        return -1;  /* 不是有效 JPEG */

    size_t pos = 2;  /* 跳过 SOI */
    while (pos + 1 < data_len) {
        if (data[pos] != 0xFF) {
            pos++;
            continue;
        }

        uint8_t marker = data[pos + 1];

        /* 跳过填充字节 */
        if (marker == 0xFF) {
            pos++;
            continue;
        }
        /* 跳过 RST 标记 (无长度) */
        if (marker >= 0xD0 && marker <= 0xD7) {
            pos += 2;
            continue;
        }

        /* SOS 标记: 头部到此结束 (含 SOS 标记+长度+分量, 不含扫描数据) */
        if (marker == 0xDA) {
            if (pos + 3 >= data_len) return -1;
            uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
            size_t head_end = pos + 2 + seg_len;
            if (head_end > data_len) return -1;

            *head_out = g_malloc(head_end);
            if (!*head_out) return -1;
            memcpy(*head_out, data, head_end);
            *head_len_out = head_end;
            return 0;
        }

        /* 其他标记: 读取长度并跳过 */
        if (pos + 3 >= data_len) return -1;
        uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
        if (seg_len < 2) return -1;
        pos += 2 + seg_len;
    }

    return -1;  /* 未找到 SOS */
}

/* ============================================================
 *  单次熵解码: 同时提取 DCT 系数与 YCbCr 像素
 *
 *  libjpeg 常规流程中, 读取 DCT 系数 (jpeg_read_coefficients) 与像素解码
 *  (jpeg_read_raw_data/scanlines) 是两次独立的熵解码, 而熵解码是整个解码
 *  过程中最耗时的一步。本实现把两次合并为一次:
 *    1. jpeg_read_coefficients() 把量化 DCT 系数读入虚拟数组 (熵解码一次)
 *    2. 手动初始化 libjpeg 的 IDCT 引擎 (jinit_inverse_dct, 已从 libjpeg 导出),
 *       逐块做逆量化+IDCT, 直接得到与 raw_data_out 模式位级一致的不上采样平面
 * ============================================================ */

/*
 * 复刻 libjpeg-turbo 1.5.2 jpegint.h 中 struct jpeg_inverse_dct 的布局,
 * 用于访问 jinit_inverse_dct() 初始化的 IDCT 控制器。
 * (cinfo->idct 在 jpeglib.h 中仅是不完整类型指针, 这里按同一内存布局访问)
 */

/* jinit_inverse_dct 是 libjpeg 导出的符号, jpeglib.h 未声明, 这里补声明 */
void jinit_inverse_dct(struct jpeg_decompress_struct *cinfo);

typedef void (*libjpeg_inverse_DCT_method_ptr)(struct jpeg_decompress_struct *cinfo,
                                               jpeg_component_info *compptr,
                                               JCOEFPTR coef_block,
                                               JSAMPARRAY output_buf,
                                               JDIMENSION output_col);

struct jpeg_inverse_dct_replica {
    void (*start_pass)(struct jpeg_decompress_struct *cinfo);
    libjpeg_inverse_DCT_method_ptr inverse_DCT[MAX_COMPONENTS];
};

/**
 * jpeg_init_range_limit - 初始化 sample_range_limit 表 (IDCT 输出范围限制用)
 * 对应 libjpeg jdmaster.c prepare_range_limit_table() 的逻辑。
 */
static void jpeg_init_range_limit(struct jpeg_decompress_struct *cinfo)
{
    JSAMPLE *table;
    int i;

    if (cinfo->sample_range_limit != NULL)
        return;

    table = (JSAMPLE *)(*cinfo->mem->alloc_small)(
        (j_common_ptr)cinfo, JPOOL_IMAGE,
        (5 * (MAXJSAMPLE + 1) + CENTERJSAMPLE) * sizeof(JSAMPLE));
    table += (MAXJSAMPLE + 1);      /* 允许负数下标 */
    cinfo->sample_range_limit = table;

    /* 简单表: x < 0 -> 0 */
    memset(table - (MAXJSAMPLE + 1), 0, (MAXJSAMPLE + 1) * sizeof(JSAMPLE));
    /* 简单表: 0 <= x <= MAXJSAMPLE -> x */
    for (i = 0; i <= MAXJSAMPLE; i++)
        table[i] = (JSAMPLE)i;
    table += CENTERJSAMPLE;         /* 指向 IDCT 后表起始 */
    /* IDCT 后表前半: CENTERJSAMPLE..2*(MAXJSAMPLE+1) -> MAXJSAMPLE */
    for (i = CENTERJSAMPLE; i < 2 * (MAXJSAMPLE + 1); i++)
        table[i] = MAXJSAMPLE;
    /* IDCT 后表后半: 前半段 -> 0 */
    memset(table + (2 * (MAXJSAMPLE + 1)), 0,
           (2 * (MAXJSAMPLE + 1) - CENTERJSAMPLE) * sizeof(JSAMPLE));
    /* 后半段: 负值映射回 [0, CENTERJSAMPLE] */
    memcpy(table + (4 * (MAXJSAMPLE + 1) - CENTERJSAMPLE),
           cinfo->sample_range_limit, CENTERJSAMPLE * sizeof(JSAMPLE));
}

/**
 * jpeg_decode_pixels_impl - 从 DCT 系数重建不上采样 YCbCr 平面 (共享实现)
 *
 * @cinfo:        JPEG 解码器 (须已调用 jpeg_read_header, quant 表/comp_info 就绪)
 * @dct:          dct_coeff_t 系数源 (与 coef_arrays 二选一, 非空优先)
 * @coef_arrays:  jpeg_read_coefficients 返回的虚拟数组 (dct 为 NULL 时使用)
 * @y_only:       1 = 仅重建 Y 平面 (主管道: 色度差量已废除, 不解码色度)
 * @image_out:    [输出] YCbCr 像素 (需用 image_destroy 释放)
 * 返回:          0 成功, -1 失败
 */
static int jpeg_decode_pixels_impl(struct jpeg_decompress_struct *cinfo,
                                   const dct_coeff_t *dct,
                                   jvirt_barray_ptr *coef_arrays,
                                   int y_only,
                                   image_t **image_out)
{
    if (!cinfo || !image_out || (!dct && !coef_arrays))
        return -1;

    /* 1. IDCT 输出范围限制表 (transcode 模式不会自动初始化) */
    jpeg_init_range_limit(cinfo);

    /* 2. 手动 latch 各分量量化表 (复刻 jdinput.c latch_quant_tables):
     *    compptr->quant_table 只在熵解码首个 MCU 时被填充; 仅经
     *    jpeg_read_header 的 cinfo (像素 pipe 场景) 未经历熵解码,
     *    quant_table 为 NULL → IDCT start_pass 跳过构建反量化乘数表
     *    (jddctmgr.c: "if (qtbl == NULL) continue"), 乘数表保持全零,
     *    所有系数乘 0, 输出恒为 CENTERJSAMPLE。此处主动补齐。 */
    for (int ci = 0; ci < cinfo->num_components; ci++) {
        jpeg_component_info *compptr = &cinfo->comp_info[ci];
        if (compptr->quant_table == NULL
            && compptr->quant_tbl_no >= 0
            && compptr->quant_tbl_no < NUM_QUANT_TBLS
            && cinfo->quant_tbl_ptrs[compptr->quant_tbl_no] != NULL) {
            JQUANT_TBL *qtbl = (JQUANT_TBL *)(*cinfo->mem->alloc_small)(
                (j_common_ptr)cinfo, JPOOL_IMAGE, sizeof(JQUANT_TBL));
            memcpy(qtbl, cinfo->quant_tbl_ptrs[compptr->quant_tbl_no],
                   sizeof(JQUANT_TBL));
            compptr->quant_table = qtbl;
        }
    }

    /* 3. IDCT 引擎: jinit_inverse_dct 是 libjpeg 导出的符号 */
    if (cinfo->idct == NULL) {
        jinit_inverse_dct(cinfo);
        ((struct jpeg_inverse_dct_replica *)cinfo->idct)->start_pass(cinfo);
    }

    /* 4. 分配输出图像
     * transcode 模式 (JPEG_LIB_VERSION < 80) 不计算 output_width/height,
     * 此时回退到 image 原始尺寸 (本项目不做 IDCT 缩放) */
    int width  = (int)cinfo->output_width;
    int height = (int)cinfo->output_height;
    if (width == 0)  width  = (int)cinfo->image_width;
    if (height == 0) height = (int)cinfo->image_height;
    int chroma_width  = (cinfo->num_components >= 2)
                        ? (int)cinfo->comp_info[1].downsampled_width : 0;
    int chroma_height = (cinfo->num_components >= 2)
                        ? (int)cinfo->comp_info[1].downsampled_height : 0;

    image_t *img;
    if (y_only) {
        /* 仅亮度模式: 不分配/不解码色度平面 (色度差量已废除,
         * 恢复端色度一律从 cur 原生 DCT 恢复), 省内存与 IDCT 时间 */
        img = image_create_y(width, height, chroma_width, chroma_height);
    } else {
        img = image_create(width, height, chroma_width, chroma_height);
    }
    if (!img)
        return -1;

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;

    uint8_t *planes[3];
    planes[0] = img->data;
    planes[1] = y_only ? NULL : img->data + y_size;
    planes[2] = y_only ? NULL : img->data + y_size + cb_size;

    const int plane_w[3] = { width, chroma_width, chroma_width };
    const int plane_h[3] = { height, chroma_height, chroma_height };

    /* 5. 逐块逆量化+IDCT (系数来源: dct 缓冲或虚拟数组)
     * 分量数感知: comp_info/coef_arrays/dct->coeffs 均按实际 ncomp 分配
     * (灰度图 dct->coeffs[1..2] 为 NULL, 硬编码 3 路会越界读 comp_info
     *  垃圾值并解引用空指针); y_only 模式只处理 Y 平面 */
    JSAMPLE tmp_block[DCTSIZE][DCTSIZE];
    JSAMPROW tmp_rows[DCTSIZE];
    for (int i = 0; i < DCTSIZE; i++)
        tmp_rows[i] = tmp_block[i];

    const struct jpeg_inverse_dct_replica *idct =
        (const struct jpeg_inverse_dct_replica *)cinfo->idct;

    int ncomp_px = (cinfo->num_components >= 1 && cinfo->num_components <= 3)
                   ? cinfo->num_components : 1;
    int nloop = y_only ? 1 : ncomp_px;
    for (int c = 0; c < nloop; c++) {
        jpeg_component_info *compptr = &cinfo->comp_info[c];
        JDIMENSION blocks_per_row = compptr->width_in_blocks;
        JDIMENSION blocks_per_col = compptr->height_in_blocks;
        uint8_t *plane = planes[c];
        int pw = plane_w[c];
        int ph = plane_h[c];

        for (JDIMENSION blk_row = 0; blk_row < blocks_per_col; blk_row++) {
            JBLOCKARRAY row_buf = NULL;
            if (coef_arrays) {
                row_buf = (*cinfo->mem->access_virt_barray)(
                    (j_common_ptr)cinfo, coef_arrays[c], blk_row, 1, FALSE);
            }
            for (JDIMENSION blk_col = 0; blk_col < blocks_per_row; blk_col++) {
                JCOEFPTR block;
                if (dct) {
                    block = (JCOEFPTR)&dct->coeffs[c]
                        [((size_t)blk_row * blocks_per_row + blk_col) * 64];
                } else {
                    block = row_buf[0][blk_col];
                }
                idct->inverse_DCT[c](cinfo, compptr, block, tmp_rows, 0);

                int px = (int)blk_col * DCTSIZE;
                int py = (int)blk_row * DCTSIZE;
                int copy_w = DCTSIZE, copy_h = DCTSIZE;
                if (px + copy_w > pw) copy_w = pw - px;
                if (py + copy_h > ph) copy_h = ph - py;
                if (copy_w <= 0 || copy_h <= 0)
                    continue;

                for (int r = 0; r < copy_h; r++) {
                    memcpy(plane + (size_t)(py + r) * pw + px,
                           tmp_block[r], (size_t)copy_w);
                }
            }
        }
    }

    *image_out = img;
    return 0;
}

/**
 * jpeg_decode_pixels_from_dct - 从已解码的 DCT 虚拟数组重建不上采样 YCbCr 平面
 *
 * @cinfo:        JPEG 解码器 (须已调用 jpeg_read_coefficients)
 * @coef_arrays:  jpeg_read_coefficients 返回的虚拟数组
 * @image_out:    [输出] YCbCr 像素 (需用 image_destroy 释放)
 * 返回:          0 成功, -1 失败
 */
static int jpeg_decode_pixels_from_dct(struct jpeg_decompress_struct *cinfo,
                                       jvirt_barray_ptr *coef_arrays,
                                       image_t **image_out)
{
    return jpeg_decode_pixels_impl(cinfo, NULL, coef_arrays, 1, image_out);
}

/**
 * jpeg_decode_pixels_from_dct_coeffs - 从 dct_coeff_t 缓冲重建不上采样 YCbCr 平面
 *
 * 供"像素解码"独立 pipe 使用: DCT 系数由上游 pipe 以 dct_coeff_t 形式
 * 传递 (熵解码已在上游完成一次), 本函数用 jpeg_head 重建 cinfo 后
 * 逐块逆量化+IDCT, 系数直接读 dct->coeffs, 不再触碰虚拟数组。
 *
 * @cinfo:        JPEG 解码器 (须已调用 jpeg_read_header, quant 表/comp_info 就绪)
 * @dct:          DCT 系数 (熵解码产物, 与 jpeg_read_coefficients 输出逐位一致)
 * @image_out:    [输出] YCbCr 像素 (需用 image_destroy 释放)
 * 返回:          0 成功, -1 失败
 */
int jpeg_decode_pixels_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                       const dct_coeff_t *dct,
                                       image_t **image_out)
{
    return jpeg_decode_pixels_impl(cinfo, dct, NULL, 1, image_out);
}

/**
 * jpeg_decode_pixels3_from_dct_coeffs - 从 dct_coeff_t 缓冲重建三平面
 * YCbCr 像素 (含色度, 不上采样)
 *
 * 供 --base-codec jpegls 的 base 往返使用: item->image 为 y_only (仅 Y),
 * .jls 产物需要 Cb/Cr 平面, 从同一份 item->dct 追加色度 IDCT 即得
 * (与原 JPEG 解码的色度逐位一致, 不经任何文件重读)。
 *
 * @cinfo:      JPEG 解码器 (jpeg_create_decompress + jpeg_read_header 后)
 * @dct:        DCT 系数 (jpeg_read_coefficients 产物)
 * @image_out:  [输出] YCbCr 像素, y_only=0 (需用 image_destroy 释放)
 * 返回:        0 成功, -1 失败 (灰度图无色度时返回 image 但 cw/ch=0,
 *              调用方按 chroma 尺寸判灰度回退)
 */
int jpeg_decode_pixels3_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                        const dct_coeff_t *dct,
                                        image_t **image_out)
{
    return jpeg_decode_pixels_impl(cinfo, dct, NULL, 0, image_out);
}

/**
 * jpeg_decode_dct_and_pixels - 单次熵解码, 同时提取 DCT 系数与 YCbCr 像素
 *
 * 相比分开调用 jpeg_read_dct_coefficients() + 像素解码, 熵解码只执行一次。
 *
 * @cinfo:       JPEG 解码器 (已调用 jpeg_read_header)
 * @dct_out:     [输出] DCT 系数 (可传 NULL 跳过)
 * @image_out:   [输出] YCbCr 像素, 不上采样色度 (可传 NULL 跳过)
 * 返回:         0 成功, -1 失败
 *
 * 注意: 调用后 cinfo 仍需由调用者 jpeg_finish_decompress + jpeg_destroy_decompress。
 */
int jpeg_decode_dct_and_pixels(struct jpeg_decompress_struct *cinfo,
                               dct_coeff_t **dct_out,
                               image_t **image_out)
{
    if (!cinfo)
        return -1;

    /* 分量数感知: dct_coeff_t 固定 3 个分量槽位, 实际分量数以 head 为准
     * (1=灰度, 3=YCbCr)。超出 ncomp 的槽位置 0 块 (blocks=0, coeffs=NULL),
     * 下游以 blocks_w[c]==0 判空跳过。comp_info/coef_arrays 由 libjpeg
     * 按 num_components 分配, 访问必须以 ncomp 为界——越界读是未定义
     * 行为 (此前灰度图 access_virt_barray 段错误的根源)。 */
    int ncomp = (cinfo->num_components >= 1 && cinfo->num_components <= 3)
                ? cinfo->num_components : 3;

    /* 熵解码一次, 量化 DCT 系数进入虚拟数组 */
    jvirt_barray_ptr *coef_arrays = jpeg_read_coefficients(cinfo);
    if (!coef_arrays) {
        fprintf(stderr, "[image_utils] jpeg_read_coefficients 失败\n");
        return -1;
    }

    /* 从虚拟数组复制系数到 dct_coeff_t */
    if (dct_out) {
        int blocks_w[3], blocks_h[3];
        for (int c = 0; c < 3; c++) {
            if (c < ncomp) {
                blocks_w[c] = cinfo->comp_info[c].width_in_blocks;
                blocks_h[c] = cinfo->comp_info[c].height_in_blocks;
            } else {
                blocks_w[c] = 0;   /* 灰度等少分量图: 空槽位 */
                blocks_h[c] = 0;
            }
        }

        dct_coeff_t *dct = dct_coeff_create(blocks_w, blocks_h);
        if (!dct) {
            fprintf(stderr, "[image_utils] dct_coeff_create 失败\n");
            return -1;
        }

        for (int c = 0; c < ncomp; c++) {
            JDIMENSION blocks_per_row = cinfo->comp_info[c].width_in_blocks;
            for (JDIMENSION blk_row = 0;
                 blk_row < cinfo->comp_info[c].height_in_blocks; blk_row++) {
                JBLOCKARRAY row_buf = (*cinfo->mem->access_virt_barray)(
                    (j_common_ptr)cinfo, coef_arrays[c], blk_row, 1, FALSE);
                for (JDIMENSION blk_col = 0; blk_col < blocks_per_row; blk_col++) {
                    int16_t *dst = &dct->coeffs[c][((size_t)blk_row * blocks_per_row + blk_col) * 64];
                    memcpy(dst, row_buf[0][blk_col], 64 * sizeof(JCOEF));
                }
            }
        }
        *dct_out = dct;
    }

    /* 从同一份系数重建像素 (不上采样色度, 与 raw_data_out 输出一致) */
    if (image_out) {
        if (jpeg_decode_pixels_from_dct(cinfo, coef_arrays, image_out) != 0)
            return -1;
    }

    return 0;
}

/* ============================================================
 *  JPEG DCT 系数读取
 * ============================================================ */

/**
 * jpeg_read_dct_coefficients - 从 JPEG 解码器读取量化后 DCT 系数
 *
 * @cinfo:    JPEG 解码器结构体 (已调用 jpeg_read_header)
 * @dct_out:  [输出] 解码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:       0 成功, -1 失败
 *
 * 注意: 调用此函数后, cinfo 仍需由调用者销毁。
 *       内部通过 jpeg_decode_dct_and_pixels() 完成 (单次熵解码)。
 */
int jpeg_read_dct_coefficients(struct jpeg_decompress_struct *cinfo,
                                dct_coeff_t **dct_out)
{
    return jpeg_decode_dct_and_pixels(cinfo, dct_out, NULL);
}

/**
 * jpeg_decode_dct_from_mem - 从内存 JPEG 数据解码 DCT 系数
 *
 * @data:       JPEG 数据指针
 * @data_len:   JPEG 数据长度
 * @dct_out:    [输出] 解码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:         0 成功, -1 失败
 */
int jpeg_decode_dct_from_mem(const uint8_t *data, size_t data_len,
                              dct_coeff_t **dct_out)
{
    if (!data || data_len == 0 || !dct_out)
        return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, data_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    int ret = jpeg_read_dct_coefficients(&cinfo, dct_out);

    if (ret != 0) {
        /* 失败路径只 destroy: 失败可能发生在 read_coefficients 之前
         * (如非 3 分量拦截), cinfo 未进入可 finish 的状态, finish 会
         * 触发 ERREXIT → 默认 error_exit 直接 exit 进程 */
        jpeg_destroy_decompress(&cinfo);
        return ret;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    return ret;
}

/**
 * jpeg_decode_dct_from_file - 从文件解码 DCT 系数
 *
 * @filepath:   JPEG 文件路径
 * @dct_out:   [输出] 解码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:        0 成功, -1 失败
 */
int jpeg_decode_dct_from_file(const char *filepath, dct_coeff_t **dct_out)
{
    if (!filepath || !dct_out)
        return -1;

    FILE *fp = fopen(filepath, "rb");
    if (!fp) {
        fprintf(stderr, "[image_utils] 无法打开文件: %s\n", filepath);
        return -1;
    }

    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (file_size <= 0) {
        fclose(fp);
        return -1;
    }

    uint8_t *data = g_malloc((size_t)file_size);
    if (!data) {
        fclose(fp);
        return -1;
    }

    size_t nread = fread(data, 1, (size_t)file_size, fp);
    fclose(fp);

    if ((long)nread != file_size) {
        g_free(data);
        return -1;
    }

    int ret = jpeg_decode_dct_from_mem(data, (size_t)file_size, dct_out);
    g_free(data);
    return ret;
}

/* ============================================================
 *  像素 → DCT 编码 (直接方法)
 * ============================================================ */

/* 暴露 libjpeg-turbo 压缩侧的 my_coef_controller 私有结构,
 * 以便在 optimize_coding 模式下访问 whole_image[] 获取 DCT 系数。
 * 这与 libjpeg-turbo 1.5.2 的 jccoefct.c 中的定义一致。 */
typedef struct {
    void (*start_pass) (j_compress_ptr cinfo, int pass_mode);
    boolean (*compress_data) (j_compress_ptr cinfo, JSAMPIMAGE input_buf);
    JDIMENSION iMCU_row_num;
    JDIMENSION mcu_ctr;
    int MCU_vert_offset;
    int MCU_rows_per_iMCU_row;
    JBLOCKROW MCU_buffer[C_MAX_BLOCKS_IN_MCU];
    jvirt_barray_ptr whole_image[MAX_COMPONENTS];
} my_coef_controller_direct;

/**
 * jpeg_encode_pixels_to_dct_direct - 将像素编码为 DCT 系数 (直接方法)
 *
 * 核心优化: 在压缩过程中, FDCT+量化产生的 DCT 系数会被存入 whole_image[] 虚拟数组,
 * 我们直接从这个数组读取系数, 而不需要"编码成JPG再解码回来"的迂回路径。
 *
 * 原理: 设置 optimize_coding=TRUE, 让 libjpeg 分配 whole_image[] 缓冲区,
 * 压缩完成后通过 cinfo->coef 的私有结构直接访问 whole_image[],
 * 用 access_virt_barray 读取量化后 DCT 系数。
 *
 * @y/cb/cr:        YCbCr 像素平面数据
 * @y_w/y_h:       Y 分量尺寸
 * @cb_w/cb_h:     Cb/Cr 分量尺寸
 * @jpeg_head:      JPEG 头部数据 (含量化表、Huffman表等)
 * @jpeg_head_len:  JPEG 头部长度
 * @dct_out:       [输出] 编码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:            0 成功, -1 失败
 */
int jpeg_encode_pixels_to_dct_direct(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                   int y_w, int y_h, int cb_w, int cb_h,
                                   const uint8_t *jpeg_head, size_t jpeg_head_len,
                                   dct_coeff_t **dct_out)
{
    /* 分量数感知: 灰度 (cb_w/cb_h==0) 时 cb/cr 允许为 NULL, 走单分量
     * grayscale FDCT, 产物 DCT 分量 1/2 为 0 块空槽位 */
    if (!y || !jpeg_head || jpeg_head_len == 0 || !dct_out ||
        (cb_w > 0 && cb_h > 0 && (!cb || !cr))) {
        fprintf(stderr, "[image_utils] jpeg_encode_pixels_to_dct_direct: 无效参数\n");
        return -1;
    }

    /* 第1步: 用 jpeg_head 获取编码参数 */
    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);

    /* 构造假 JPEG: jpeg_head + 1字节扫描 + EOI */
    size_t fake_len = jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_len);
    if (!fake_jpeg) {
        jpeg_destroy_decompress(&dcinfo);
        return -1;
    }
    memcpy(fake_jpeg, jpeg_head, jpeg_head_len);
    fake_jpeg[jpeg_head_len] = 0x00;
    fake_jpeg[jpeg_head_len + 1] = 0xFF;
    fake_jpeg[jpeg_head_len + 2] = 0xD9;

    jpeg_mem_src(&dcinfo, fake_jpeg, fake_len);
    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[image_utils] 假JPEG头部读取失败\n");
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    /* 注意: 不调用 jpeg_read_coefficients。假 JPEG 的扫描数据只有 1 字节,
     * 熵解码立刻撞上 EOI, libjpeg 报 "Corrupt JPEG data: premature end of
     * data segment" 警告 (链上像素产物反演 base DCT 时每图一条); 且会
     * 污染 dcinfo 的 Huffman/entropy 状态 (同 jpeg_encode_dct_to_mem 的
     * 规避注释)。本函数只需要 dcinfo 的 comp_info/量化表等 header 参数,
     * jpeg_read_header 后即已就绪。 */

    int max_h = dcinfo.max_h_samp_factor;
    int max_v = dcinfo.max_v_samp_factor;
    int ncomp = (dcinfo.num_components >= 1 && dcinfo.num_components <= 3)
                ? dcinfo.num_components : 3;
    int h_samp[3] = {1, 1, 1}, v_samp[3] = {1, 1, 1};
    for (int c = 0; c < ncomp; c++) {
        h_samp[c] = dcinfo.comp_info[c].h_samp_factor;
        v_samp[c] = dcinfo.comp_info[c].v_samp_factor;
    }

    /* 第2步: 创建压缩对象并复制参数, 编码像素为 JPEG */
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *enc_buf = NULL;
    unsigned long enc_buf_sz = 0;
    jpeg_mem_dest(&cinfo, &enc_buf, &enc_buf_sz);
    jpeg_copy_critical_parameters(&dcinfo, &cinfo);

    /* 关键: 设置 optimize_coding=TRUE, 让 libjpeg 分配 whole_image[] 缓冲区,
     * 这样 FDCT+量化后的 DCT 系数会存入 whole_image[], 我们可以直接读取。 */
    cinfo.optimize_coding = TRUE;
    cinfo.progressive_mode = FALSE;

    for (int i = 0; i < 4; i++) {
        if (dcinfo.dc_huff_tbl_ptrs[i] && cinfo.dc_huff_tbl_ptrs[i]) {
            memcpy(cinfo.dc_huff_tbl_ptrs[i], dcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
            cinfo.dc_huff_tbl_ptrs[i]->sent_table = FALSE;
        }
        if (dcinfo.ac_huff_tbl_ptrs[i] && cinfo.ac_huff_tbl_ptrs[i]) {
            memcpy(cinfo.ac_huff_tbl_ptrs[i], dcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
            cinfo.ac_huff_tbl_ptrs[i]->sent_table = FALSE;
        }
    }
    cinfo.restart_interval = dcinfo.restart_interval;

    cinfo.num_components = ncomp;
    cinfo.max_h_samp_factor = max_h;
    cinfo.max_v_samp_factor = max_v;
    cinfo.image_width = (JDIMENSION)y_w;
    cinfo.image_height = (JDIMENSION)y_h;
    cinfo.input_components = ncomp;
    cinfo.in_color_space = (ncomp == 1) ? JCS_GRAYSCALE : JCS_YCbCr;
    cinfo.raw_data_in = TRUE;

    for (int c = 0; c < ncomp; c++) {
        cinfo.comp_info[c].h_samp_factor = h_samp[c];
        cinfo.comp_info[c].v_samp_factor = v_samp[c];
    }

    jpeg_start_compress(&cinfo, TRUE);

    int lines_per_mcu = max_v * DCTSIZE;
    int y_row_stride = cinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = (ncomp >= 2) ? cinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
    int cb_samp = (ncomp >= 2) ? cinfo.comp_info[1].v_samp_factor : 0;

    /* 用 calloc 分配并清零, 确保最后一个 MCU 行中超出图像边界的像素为零 */
    size_t y_buf_sz = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_sz = (size_t)lines_per_mcu * cb_row_stride;
    uint8_t *y_buf = calloc(y_buf_sz, 1);
    uint8_t *cb_buf = (ncomp >= 2) ? calloc(cb_buf_sz, 1) : NULL;
    uint8_t *cr_buf = (ncomp >= 2) ? calloc(cb_buf_sz, 1) : NULL;
    JSAMPROW *y_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPARRAY scanlines[3] = { y_ptrs, cb_ptrs, cr_ptrs };

    int y_row = 0, cb_row = 0;
    while (cinfo.next_scanline < cinfo.image_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_ptrs[i] = y_buf + (size_t)i * y_row_stride;
            if (ncomp >= 2) {
                cb_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
                cr_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
            }
        }
        for (int i = 0; i < lines_per_mcu && y_row + i < y_h; i++) {
            int row = y_row + i;
            int copy_w = y_row_stride < y_w ? y_row_stride : y_w;
            memcpy(y_ptrs[i], y + (size_t)row * y_w, copy_w);
            if (copy_w < y_row_stride)
                memset(y_ptrs[i] + copy_w, 0, y_row_stride - copy_w);
        }
        int cb_lines = cb_samp * DCTSIZE;
        for (int i = 0; ncomp >= 2 && i < cb_lines && cb_row + i < cb_h; i++) {
            int row = cb_row + i;
            int copy_w = cb_row_stride < cb_w ? cb_row_stride : cb_w;
            memcpy(cb_ptrs[i], cb + (size_t)row * cb_w, copy_w);
            if (copy_w < cb_row_stride)
                memset(cb_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
            memcpy(cr_ptrs[i], cr + (size_t)row * cb_w, copy_w);
            if (copy_w < cb_row_stride)
                memset(cr_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
        }
        jpeg_write_raw_data(&cinfo, scanlines, lines_per_mcu);
        y_row += lines_per_mcu;
        cb_row += cb_samp * DCTSIZE;
    }

    /* 第3步: 直接从压缩器内部 whole_image[] 读取 DCT 系数
     * 关键: 必须在 jpeg_finish_compress 之前读取! */
    my_coef_controller_direct *coef_priv = (my_coef_controller_direct *)cinfo.coef;
    jvirt_barray_ptr *whole_img = coef_priv->whole_image;

    int bw[3], bh[3];
    for (int c = 0; c < 3; c++) {
        bw[c] = (c < ncomp) ? cinfo.comp_info[c].width_in_blocks : 0;
        bh[c] = (c < ncomp) ? cinfo.comp_info[c].height_in_blocks : 0;
    }

    dct_coeff_t *sim_dct = dct_coeff_create(bw, bh);
    if (!sim_dct) {
        jpeg_destroy_compress(&cinfo);
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        free(y_buf); free(cb_buf); free(cr_buf);
        free(y_ptrs); free(cb_ptrs); free(cr_ptrs);
        g_free(enc_buf);
        return -1;
    }

    for (int c = 0; c < ncomp; c++) {
        JDIMENSION bpr = cinfo.comp_info[c].width_in_blocks;
        for (int row = 0; row < bh[c]; row++) {
            JBLOCKARRAY rbuf = cinfo.mem->access_virt_barray(
                (j_common_ptr)&cinfo, whole_img[c], row, 1, FALSE);
            for (int col = 0; col < (int)bpr; col++) {
                int16_t *dst = &sim_dct->coeffs[c][((size_t)row * bpr + col) * 64];
                memcpy(dst, rbuf[0][col], 64 * sizeof(JCOEF));
            }
        }
    }

    /* 系数已读取完毕, 不再需要 jpeg_finish_compress */
    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);
    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_ptrs); free(cb_ptrs); free(cr_ptrs);
    g_free(enc_buf);

    *dct_out = sim_dct;
    return 0;
}

/* ============================================================
 *  DCT → JPEG 编码
 * ============================================================ */

/* 暴露 jvirt_barray_control 结构 (libjpeg-turbo 私有结构) */
struct jvirt_barray_control {
    JBLOCKARRAY mem_buffer;
    JDIMENSION rows_in_array;
    JDIMENSION blocksperrow;
    JDIMENSION maxaccess;
    JDIMENSION rows_in_mem;
    JDIMENSION rowsperchunk;
    JDIMENSION cur_start_row;
    JDIMENSION first_undef_row;
    boolean pre_zero;
    boolean dirty;
    boolean b_s_open;
    jvirt_barray_ptr next;
};

/**
 * jpeg_encode_dct_to_mem - 将 DCT 系数编码为 JPEG 数据 (内存输出)
 *
 * 当 kept_bmps 为 NULL 时, 编码所有 DCT 块;
 * 当 kept_bmps 不为 NULL 时, 只编码标记为保留的块。
 */
int jpeg_encode_dct_to_mem(const dct_coeff_t *dct,
                          const uint8_t *jpeg_head, size_t jpeg_head_len,
                          const uint8_t *kept_bmps[3],
                          const int bmp_cols_arr[3], const int bmp_rows_arr[3],
                          int include_header, int optimize_coding,
                          uint8_t **out_data, size_t *out_len)
{
    if (!dct || !jpeg_head || jpeg_head_len == 0) {
        fprintf(stderr, "[image_utils] jpeg_encode_dct_to_mem: 无 DCT 或 JPEG 头部\n");
        return -1;
    }

    /* ---- 第1步: 用 jpeg_head 构造假 JPEG, 获取编码参数 ---- */
    size_t fake_len = jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_len);
    if (!fake_jpeg) return -1;
    memcpy(fake_jpeg, jpeg_head, jpeg_head_len);
    fake_jpeg[jpeg_head_len] = 0x00;
    fake_jpeg[jpeg_head_len + 1] = 0xFF;
    fake_jpeg[jpeg_head_len + 2] = 0xD9;

    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);
    jpeg_mem_src(&dcinfo, fake_jpeg, fake_len);

    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[image_utils] 假JPEG头部读取失败\n");
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    /* 注意: 不调用 jpeg_read_coefficients。假 JPEG 的 scan 数据只有 0x00,
     * jpeg_read_coefficients 会消费它并污染 dcinfo 的 Huffman 解码状态,
     * 导致 jpeg_copy_critical_parameters 传给编码器被污染的参数。 */
    /* ---- 第2步: 解析分量数与采样因子 ----
     * comp_info 由 libjpeg 按 num_components 分配, 访问必须以 ncomp
     * 为界 (灰度 head 只有 1 个分量槽, 越界读是未定义行为) */
    int ncomp = (dcinfo.num_components >= 1 && dcinfo.num_components <= 3)
                ? dcinfo.num_components : 3;
    int max_h = dcinfo.max_h_samp_factor;
    int max_v = dcinfo.max_v_samp_factor;
    int h_samp[3] = {1, 1, 1}, v_samp[3] = {1, 1, 1};
    for (int c = 0; c < ncomp; c++) {
        h_samp[c] = dcinfo.comp_info[c].h_samp_factor;
        v_samp[c] = dcinfo.comp_info[c].v_samp_factor;
    }

    /* ---- 第3步: 创建压缩对象并复制参数 ---- */
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *outbuf = NULL;
    unsigned long outbuf_size = 0;
    jpeg_mem_dest(&cinfo, &outbuf, &outbuf_size);

    jpeg_copy_critical_parameters(&dcinfo, &cinfo);

    /* 如果 base 是渐进式 JPEG, copy_critical_parameters 会复制 progressive_mode,
     * 导致 jpeg_finish_compress 死循环, 必须禁用 */
    cinfo.progressive_mode = FALSE;

    if (dcinfo.progressive_mode) {
        /* ---- 渐进式 head (SOF2) ----
         * 用渐进式编码 (progressive_mode + jpeg_simple_progression) 保证像素无损,
         * 并拷贝 head 的 Huffman 表 (与基线分支相同的先例), 使熵编码尽量接近原始。
         * encode_jpeg_from_dct 会拼接原始 head 的 APP 元数据段, 保留 EXIF 等。
         * optimize_coding=TRUE 时表由本图符号频率重新生成 (必覆盖), 跳过拷贝。 */
        cinfo.progressive_mode = TRUE;
        cinfo.optimize_coding = optimize_coding ? TRUE : FALSE;
        jpeg_simple_progression(&cinfo);

        if (!optimize_coding) {
            /* 拷贝 head 的 Huffman 表 (与基线分支相同的先例) */
            for (int i = 0; i < 4; i++) {
                /* jpeg_set_defaults 只分配标准槽 0/1; head 使用非标准槽
                 * (2/3) 时必须先分配, 否则拷贝被跳过, 编码器按 SOS 分配
                 * 引用空槽 → "Huffman table 0xNN was not defined" */
                if (dcinfo.dc_huff_tbl_ptrs[i]) {
                    if (!cinfo.dc_huff_tbl_ptrs[i])
                        cinfo.dc_huff_tbl_ptrs[i] =
                            jpeg_alloc_huff_table((j_common_ptr)&cinfo);
                    memcpy(cinfo.dc_huff_tbl_ptrs[i], dcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
                    cinfo.dc_huff_tbl_ptrs[i]->sent_table = FALSE;
                }
                if (dcinfo.ac_huff_tbl_ptrs[i]) {
                    if (!cinfo.ac_huff_tbl_ptrs[i])
                        cinfo.ac_huff_tbl_ptrs[i] =
                            jpeg_alloc_huff_table((j_common_ptr)&cinfo);
                    memcpy(cinfo.ac_huff_tbl_ptrs[i], dcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
                    cinfo.ac_huff_tbl_ptrs[i]->sent_table = FALSE;
                }
            }
        }
    } else {
        /* ---- 基线 head (SOF0) ----
         * 复制 head 的 Huffman 表, 使扫描数据用与 head 相同的表熵编码,
         * 这样 encode_jpeg_from_dct 用 head 替换头部后整个文件与原始一致
         * (文件级无损)。
         * optimize_coding=TRUE 时表由本图符号频率重新生成 (必覆盖): 用于
         * 编码内容 != 原图系数的场景 (kept 块清零改变 DC 差分链), head 的
         * 窄优化表可能缺符号, libjpeg 对缺码符号静默丢码字 (ehufsi=0 的
         * PUT_BITS(code,0)) 导致熵流错位。 */
        if (optimize_coding) {
            cinfo.optimize_coding = TRUE;
        } else {
            for (int i = 0; i < 4; i++) {
                /* jpeg_set_defaults 只分配标准槽 0/1; head 使用非标准槽
                 * (2/3) 时必须先分配, 否则拷贝被跳过, 编码器按 SOS 分配
                 * 引用空槽 → "Huffman table 0xNN was not defined" */
                if (dcinfo.dc_huff_tbl_ptrs[i]) {
                    if (!cinfo.dc_huff_tbl_ptrs[i])
                        cinfo.dc_huff_tbl_ptrs[i] =
                            jpeg_alloc_huff_table((j_common_ptr)&cinfo);
                    memcpy(cinfo.dc_huff_tbl_ptrs[i], dcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
                    cinfo.dc_huff_tbl_ptrs[i]->sent_table = FALSE;
                }
                if (dcinfo.ac_huff_tbl_ptrs[i]) {
                    if (!cinfo.ac_huff_tbl_ptrs[i])
                        cinfo.ac_huff_tbl_ptrs[i] =
                            jpeg_alloc_huff_table((j_common_ptr)&cinfo);
                    memcpy(cinfo.ac_huff_tbl_ptrs[i], dcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
                    cinfo.ac_huff_tbl_ptrs[i]->sent_table = FALSE;
                }
            }
        }
    }
    cinfo.restart_interval = dcinfo.restart_interval;

    /* ---- 第4步: 修正压缩器参数匹配 dct ----
     * 分量数以 head 为准 (jpeg_copy_critical_parameters 已按 head 的
     * num_components 复制 comp_info), 灰度 head → 单分量编码,
     * 保证恢复文件与原图格式结构一致 (字节级无损的前提) */
    cinfo.num_components = ncomp;
    cinfo.max_h_samp_factor = max_h;
    cinfo.max_v_samp_factor = max_v;
    cinfo.image_width = dcinfo.image_width;
    cinfo.image_height = dcinfo.image_height;

    for (int c = 0; c < ncomp; c++) {
        cinfo.comp_info[c].h_samp_factor = h_samp[c];
        cinfo.comp_info[c].v_samp_factor = v_samp[c];
    }

    /* ---- 第4.5步: 从 head 的 SOS 恢复哈夫曼表号分配 ----
     * jpeg_copy_critical_parameters 不复制各分量的 dc/ac 表号 (编码器默认
     * 用 jpeg_set_colorspace 的标准分配 Y=0/0, Cb=Cr=1/1)。optimize_coding=0
     * 时输出拼接保留 head 的 DHT 与 SOS, 若原图使用非标准分配 (如三色度
     * 各用独立 AC 表 (0,1)(0,2)(0,3)), 编码器熵流与 head 的 SOS 表号不一致,
     * 解码端按 head SOS 的表号读码 → 熵流错位, 图像损坏。
     * 此处按 head SOS 的 (Td,Ta) 逐分量设置分配, 使编码码流与 head 完全
     * 一致 (字节级无损的前提; optimize_coding=1 时优化表也生成到这些槽,
     * 编码器自产 SOS 同样自洽, 无副作用)。 */
    {
        size_t pos = 2;
        while (pos + 3 < jpeg_head_len) {
            if (jpeg_head[pos] != 0xFF) { pos++; continue; }
            uint8_t m = jpeg_head[pos + 1];
            if (m == 0xFF) { pos++; continue; }
            if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }
            if (m == 0xDA) {
                int ns = jpeg_head[pos + 4];
                for (int s = 0; s < ns; s++) {
                    uint8_t sel = jpeg_head[pos + 5 + 2 * s];
                    uint8_t td  = jpeg_head[pos + 6 + 2 * s] >> 4;
                    uint8_t ta  = jpeg_head[pos + 6 + 2 * s] & 0x0F;
                    for (int c = 0; c < ncomp; c++) {
                        if (cinfo.comp_info[c].component_id == sel) {
                            cinfo.comp_info[c].dc_tbl_no = td;
                            cinfo.comp_info[c].ac_tbl_no = ta;
                            break;
                        }
                    }
                }
                break;
            }
            uint16_t seg_len = ((uint16_t)jpeg_head[pos + 2] << 8) | jpeg_head[pos + 3];
            if (seg_len < 2) break;
            pos += 2 + seg_len;
        }
    }

    /* ---- 第5步: 构造伪 jvirt_barray_control 数组 ---- */
    jvirt_barray_ptr coe[3] = {NULL, NULL, NULL};
    JBLOCKROW data_bufs[3] = {NULL, NULL, NULL};
    JBLOCKROW *jbrow_ptrs[3] = {NULL, NULL, NULL};

    for (int c = 0; c < ncomp; c++) {
        JDIMENSION bw = (JDIMENSION)dct->blocks_w[c];
        JDIMENSION bh = (JDIMENSION)dct->blocks_h[c];

        if (bw == 0 || bh == 0 || !dct->coeffs[c]) goto encode_fail;

        JDIMENSION padded_bw = bw;
        JDIMENSION padded_bh = bh;
        int h_samp_c = h_samp[c];
        if (padded_bw % (JDIMENSION)h_samp_c != 0)
            padded_bw += (JDIMENSION)h_samp_c - padded_bw % (JDIMENSION)h_samp_c;
        if (padded_bh % (JDIMENSION)max_v != 0)
            padded_bh += (JDIMENSION)max_v - padded_bh % (JDIMENSION)max_v;

        size_t total_blocks = (size_t)padded_bh * padded_bw;
        JBLOCKROW data_buf = (JBLOCKROW)g_malloc0(total_blocks * sizeof(JBLOCK));
        if (!data_buf) goto encode_fail;
        data_bufs[c] = data_buf;

        /* 拷贝 DCT 系数到平坦缓冲区 */
        if (!kept_bmps) {
            /* 编码所有块 (restore.c 模式) */
            for (JDIMENSION row = 0; row < bh; row++) {
                for (JDIMENSION col = 0; col < bw; col++) {
                    const int16_t *src = &dct->coeffs[c][((size_t)row * bw + col) * 64];
                    memcpy(data_buf[(size_t)row * padded_bw + col], src, 64 * sizeof(JCOEF));
                }
            }
        } else {
            /* 只编码位图标记的 DCT 块 (位图按块网格索引, 每 DCT 块 8x8 像素;
             * 网格尺寸 ceil(像素/8) ≤ padded 块数, MCU padding 块不进 kept) */
            int bmp_cols = bmp_cols_arr[c];
            int bmp_rows = bmp_rows_arr[c];

            for (int by = 0; by < bmp_rows && by < (int)bh; by++) {
                for (int bx = 0; bx < bmp_cols && bx < (int)bw; bx++) {
                    int idx = by * bmp_cols + bx;
                    if (!(kept_bmps[c][idx / 8] & (1 << (idx % 8))))
                        continue;

                    const int16_t *src = &dct->coeffs[c][((size_t)by * bw + bx) * 64];
                    memcpy(data_buf[(size_t)by * padded_bw + bx], src, 64 * sizeof(JCOEF));
                }
            }
        }

        JBLOCKROW *jbrow = (JBLOCKROW *)g_malloc(padded_bh * sizeof(JBLOCKROW));
        if (!jbrow) goto encode_fail;
        jbrow_ptrs[c] = jbrow;
        for (JDIMENSION row = 0; row < padded_bh; row++)
            jbrow[row] = &data_buf[(size_t)row * padded_bw];

        coe[c] = (jvirt_barray_ptr)g_malloc0(sizeof(struct jvirt_barray_control));
        if (!coe[c]) goto encode_fail;

        coe[c]->mem_buffer      = (JBLOCKARRAY)jbrow;
        coe[c]->blocksperrow    = padded_bw;
        coe[c]->rows_in_array   = padded_bh;
        coe[c]->maxaccess       = max_v;
        coe[c]->rows_in_mem     = padded_bh;
        coe[c]->rowsperchunk    = padded_bh;
        coe[c]->first_undef_row = padded_bh;
        coe[c]->pre_zero        = 1;
        coe[c]->dirty           = 0;
    }

    for (int c = ncomp - 1; c > 0; c--)
        coe[c]->next = coe[c - 1];
    coe[0]->next = NULL;

    /* ---- 第6步: 编码 JPEG ---- */
    jpeg_write_coefficients(&cinfo, coe);
    jpeg_finish_compress(&cinfo);

    jpeg_destroy_compress(&cinfo);
    /* jpeg_copy_critical_parameters 共享了 dcinfo 的内部 barray,
     * 不能调用 jpeg_finish_decompress, 直接 destroy */
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);

    /* 根据 include_header 参数决定是否包含头部 */
    if (include_header) {
        *out_data = outbuf;
        *out_len = (size_t)outbuf_size;
    } else {
        /* 只返回扫描数据 (SOS 标记之后的数据) */
        extern size_t check_jpeg_header(const uint8_t *jpeg_data, size_t jpeg_len, uint8_t marker);
        size_t scan_start = check_jpeg_header(outbuf, (size_t)outbuf_size, 0xDA);
        if (scan_start == 0) {
            fprintf(stderr, "[image_utils] 编码输出中未找到 SOS 标记\n");
            g_free(outbuf);
            goto encode_fail;
        }
        size_t scan_len = (size_t)outbuf_size - scan_start;
        uint8_t *scan_only = g_malloc(scan_len);
        if (!scan_only) {
            g_free(outbuf);
            goto encode_fail;
        }
        memcpy(scan_only, outbuf + scan_start, scan_len);
        g_free(outbuf);
        *out_data = scan_only;
        *out_len = scan_len;
    }

    for (int c = 0; c < 3; c++) {
        g_free(coe[c]);
        g_free(jbrow_ptrs[c]);
        g_free(data_bufs[c]);
    }
    return 0;

encode_fail:
    for (int c = 0; c < 3; c++) {
        g_free(coe[c]);
        g_free(jbrow_ptrs[c]);
        g_free(data_bufs[c]);
    }
    jpeg_destroy_compress(&cinfo);
    /* dcinfo 已共享内部 barray (见正常路径注释): 不能 finish, 直接 destroy */
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);
    g_free(outbuf);
    return -1;
}
