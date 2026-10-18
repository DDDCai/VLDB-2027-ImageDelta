/**
 * compress_adaptive.c - 自适应压缩 (compass 共享压缩器)
 *
 * METHOD_ADAPTIVE 作为独立方法已删除, 本文件现由 METHOD_COMPASS 使用。
 * 根据 diff 阶段设置的标志, 动态选择压缩方式:
 *
 *   CMP_FLAG_ADAPTIVE_DCT_SUB 已设置:
 *      diff 数据是 int16_t DCT 系数数组 (完整的 DCT 图)。
 *      用 jpeg_set_defaults 的默认 Huffman 表做 JPEG 熵编码
 *      (include_header=0 时原图自定义表有 sent_table 问题),
 *      量化表从原图复制 (DCT 差量在原量化空间)。
 */
#include <setjmp.h>
#include "compress_common.h"
#include "common/selective_common.h"

/* libjpeg 错误捕获: 避免 DCT 差量编码溢出 (JERR_BAD_DCT_COEF) 时直接 exit 终止进程 */
struct jpeg_error_jmp {
    struct jpeg_error_mgr mgr;
    jmp_buf  jb;
    int      failed;
    char     msg[JMSG_LENGTH_MAX];
};

static void jpeg_error_exit(j_common_ptr cinfo)
{
    struct jpeg_error_jmp *ej = (struct jpeg_error_jmp *)cinfo->err;
    ej->failed = 1;
    (*cinfo->err->format_message)(cinfo, ej->msg);
    longjmp(ej->jb, 1);
}

int compress_adaptive_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: adaptive)\n");
    return 0;
}

void compress_adaptive_cleanup(void) { }

int compress_adaptive_dct_sub(pipe_item_t *item, const char *filename)
{
    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] (adaptive/dct_sub) 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    if (!item->dct || !item->jpeg_head) {
        fprintf(stderr, "[pipe_compress:adaptive] 缺少 DCT 或 JPEG 头部\n");
        return -1;
    }

    uint8_t *jpeg_data = NULL;
    unsigned long jpeg_data_len = 0;

    /* JPEG 熵编码 DCT 差量: 用 jpeg_set_defaults 的默认 Huffman 表,
     * 编解码使用同一套表, 保证 round-trip 一致。
     * diff 阶段已对超范围块做了 kept 保护; 此处再加 setjmp 兜底,
     * 若仍有系数触发 JERR_BAD_DCT_COEF, 则降级为 base 原样保留, 避免进程崩溃。 */
    {
        struct jpeg_compress_struct cinfo;
        struct jpeg_error_jmp ej;
        cinfo.err = jpeg_std_error(&ej.mgr);
        ej.mgr.error_exit = jpeg_error_exit;
        ej.failed = 0;

        if (setjmp(ej.jb)) {
            fprintf(stderr, "[pipe_compress:adaptive] DCT差量熵编码失败, 降级为base保留: %s: %s\n",
                    filename, ej.msg);
            if (cinfo.global_state != 0)
                jpeg_destroy_compress(&cinfo);
            item->diff.compressed = NULL;
            item->diff.compressed_len = 0;
            item->output_path[0] = '\0';
            return 0;
        }

        jpeg_create_compress(&cinfo);
        jpeg_mem_dest(&cinfo, &jpeg_data, &jpeg_data_len);

        /* 解析原 JPEG 头: 分量数 (1=灰度, 3=YCbCr) + 采样因子。
         * comp_info 按 num_components 分配, 回灌循环必须以 ncomp 为界 */
        int ncomp;
        int head_max_h, head_max_v;
        int head_h[3] = {1, 1, 1}, head_v[3] = {1, 1, 1};
        {
            size_t fl = item->jpeg_head_len + 3;
            uint8_t *fj = g_malloc(fl);
            memcpy(fj, item->jpeg_head, item->jpeg_head_len);
            fj[item->jpeg_head_len]=0; fj[item->jpeg_head_len+1]=0xFF; fj[item->jpeg_head_len+2]=0xD9;
            struct jpeg_decompress_struct dc;
            struct jpeg_error_mgr dj; dc.err = jpeg_std_error(&dj);
            jpeg_create_decompress(&dc); jpeg_mem_src(&dc, fj, fl);
            jpeg_read_header(&dc, TRUE);
            ncomp = (dc.num_components >= 1 && dc.num_components <= 3)
                    ? dc.num_components : 3;
            head_max_h = dc.max_h_samp_factor;
            head_max_v = dc.max_v_samp_factor;
            for (int c = 0; c < ncomp; c++) {
                head_h[c] = dc.comp_info[c].h_samp_factor;
                head_v[c] = dc.comp_info[c].v_samp_factor;
            }
            jpeg_destroy_decompress(&dc); g_free(fj);
        }

        /* 设置图像参数 (与 DCT 数据一致; 灰度图走单分量 grayscale 编码,
         * 保证差量 JPEG 与 head 的格式结构一致) */
        cinfo.image_width      = (JDIMENSION)(item->dct->blocks_w[0] * DCTSIZE);
        cinfo.image_height     = (JDIMENSION)(item->dct->blocks_h[0] * DCTSIZE);
        cinfo.input_components = ncomp;
        cinfo.in_color_space   = (ncomp == 1) ? JCS_GRAYSCALE : JCS_YCbCr;
        jpeg_set_defaults(&cinfo);
        cinfo.progressive_mode = FALSE;
        cinfo.optimize_coding = TRUE;

        /* 回灌采样因子并覆盖 (jpeg_set_defaults 默认 4:4:4) */
        cinfo.max_h_samp_factor = head_max_h;
        cinfo.max_v_samp_factor = head_max_v;
        for (int c = 0; c < ncomp; c++) {
            cinfo.comp_info[c].h_samp_factor = head_h[c];
            cinfo.comp_info[c].v_samp_factor = head_v[c];
        }

        /* 构造 coef 数组 */
        jvirt_barray_ptr coe[3] = {NULL};
        JBLOCKROW dbs[3] = {NULL}; JBLOCKROW *jbs[3] = {NULL};
        for (int c = 0; c < ncomp; c++) {
            JDIMENSION bw = (JDIMENSION)item->dct->blocks_w[c];
            JDIMENSION bh = (JDIMENSION)item->dct->blocks_h[c];
            int hs = cinfo.comp_info[c].h_samp_factor;
            int mv = cinfo.max_v_samp_factor;
            JDIMENSION pbw = bw, pbh = bh;
            if (pbw % (JDIMENSION)hs) pbw += hs - pbw % hs;
            if (pbh % (JDIMENSION)mv) pbh += mv - pbh % mv;
            dbs[c] = (JBLOCKROW)g_malloc0((size_t)pbh * pbw * sizeof(JBLOCK));
            const int16_t *s = (c==0)?(int16_t*)item->diff.y_diff:(c==1)?(int16_t*)item->diff.cb_diff:(int16_t*)item->diff.cr_diff;
            for (JDIMENSION r=0; r<bh; r++) for (JDIMENSION co=0; co<bw; co++)
                memcpy(dbs[c]+(size_t)r*pbw+co, &s[((size_t)r*bw+co)*64], 64*sizeof(JCOEF));
            jbs[c] = (JBLOCKROW*)g_malloc(pbh*sizeof(JBLOCKROW));
            for (JDIMENSION r=0; r<pbh; r++) jbs[c][r] = &dbs[c][(size_t)r*pbw];
            coe[c] = g_malloc0(sizeof(struct jvirt_barray_control));
            coe[c]->mem_buffer=(JBLOCKARRAY)jbs[c]; coe[c]->blocksperrow=pbw;
            coe[c]->rows_in_array=pbh; coe[c]->maxaccess=mv;
            coe[c]->rows_in_mem=pbh; coe[c]->rowsperchunk=pbh;
            coe[c]->first_undef_row=pbh; coe[c]->pre_zero=1;
        }
        for (int c = ncomp - 1; c > 0; c--)
            coe[c]->next = coe[c - 1];
        coe[0]->next = NULL;
        jpeg_write_coefficients(&cinfo, coe);
        jpeg_finish_compress(&cinfo);
        jpeg_destroy_compress(&cinfo);
        for (int c=0; c<3; c++) { g_free(coe[c]); g_free(jbs[c]); g_free(dbs[c]); }
    }

    if (!jpeg_data) {
        fprintf(stderr, "[pipe_compress:adaptive] JPEG编码失败: %s\n", filename);
        return -1;
    }

    DPRINTF("[pipe_compress:adaptive] JPEG熵编码: %s (%zu bytes)\n", filename, jpeg_data_len);

    /* CMP 组装 (完整 JPEG 存 y_comp, kept_bitmap 存超范围块标记) */
    {
        uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
        uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
        uint32_t kbmp_stored = 0;
        uint8_t *bmp_payload = encode_kept_bitmap(item, &kbmp_stored);
        if (!bmp_payload && item->diff.kept_bitmap_len > 0) {
            g_free(jpeg_data);
            return -1;
        }
        size_t y_len = jpeg_data_len;
        size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
        /* 尾部布局须与 write_cmp_selective_data 实际写入一致:
         *   kept_bitmap: u32 stored + u32 orig + kbmp_stored
         *   kept_jpeg / Y残差 / Cb残差 / Cr残差: 各 1 个长度字段 (数据体为 0)
         * (原式按 5 个 u32 + 8 计数, 比实际多 4 字节 -> cmp 尾部多 4 B 垃圾) */
        size_t total_len = header_size + 4 + base_path_len + 4 + jhead_len + 12 + 4 + 2
                         + 4 + y_len + 4 + 0 + 4 + 0
                         + 8 + kbmp_stored + 4 + 4 + 4 + 4;
        uint8_t *combined = g_malloc(total_len);
        if (!combined) { g_free(bmp_payload); g_free(jpeg_data); return -1; }
        size_t off = 0;
        write_cmp_header(combined, item, base_path_len, jhead_len, &off);
        write_cmp_diff_data(combined, jpeg_data, y_len, NULL, 0, NULL, 0, &off);
        write_cmp_selective_data(combined, item, bmp_payload, kbmp_stored, 0,
                                NULL, 0, NULL, 0, NULL, 0, &off);
        g_free(bmp_payload);
        g_free(jpeg_data);
        finalize_compress(item, combined, total_len, filename,
                         base_path_len, jhead_len, y_len, (size_t)0, (size_t)0,
                         kbmp_stored, 0, 0, 0, 0);
    }
    return 0;
}

int compress_adaptive_signed_quant(pipe_item_t *item, const char *filename)
{
    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] (adaptive/sq) 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    /* kept 数据: diff 阶段已产 KJLS 位流 (近无损往返, CMP_FLAG_KEPT_JLS
     * 已置位) → 转移至 kept_jpeg 槽位 (cmp 布局零改动, 恢复端按 flag
     * 分派解码); diff 阶段逐图比大小后选中的 JPEG DCT 备选已落在
     * kept_jpeg (flag 清零), 直接消费; 都未产成 (CharLS/JPEG 均失败
     * 的兜底) → 走原 JPEG 产码路径。 */
    if (item->diff.flags & CMP_FLAG_KEPT_JLS) {
        item->diff.kept_jpeg     = item->diff.kept_jls;
        item->diff.kept_jpeg_len = item->diff.kept_jls_len;
        item->diff.kept_jls      = NULL;
        item->diff.kept_jls_len  = 0;
    } else if (!item->diff.kept_jpeg &&
               selective_encode_kept_dct(item) != 0) {
        return -1;
    }

    /* 仅 Y 差量 (色度已废除: cb/cr 段写 0 长度, 色度全部走 kept_jpeg 原样保存) */
    size_t y_rle_len = 0;
    uint8_t *y_rle = rle_encode_zeros((const uint8_t *)item->diff.y_diff,
                                       item->diff.y_diff_len, &y_rle_len);
    if (!y_rle) {
        fprintf(stderr, "[pipe_compress] Y 差量 RLE 编码失败: %s\n", filename);
        return -1;
    }

    size_t y_comp_len = 0, cb_comp_len = 0, cr_comp_len = 0;
    uint8_t *y_comp = NULL, *cb_comp = NULL, *cr_comp = NULL;
    y_comp = compress_plane(y_rle, y_rle_len, &y_comp_len);
    g_free(y_rle);
    if (!y_comp) {
        g_free(y_comp);
        return -1;
    }

    uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
    uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
    uint32_t kbmp_stored = 0;
    uint8_t *bmp_payload = encode_kept_bitmap(item, &kbmp_stored);
    if (!bmp_payload && item->diff.kept_bitmap_len > 0) {
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
    size_t total_len = header_size
        + 4 + base_path_len + 4 + jhead_len + 12 + 4 + 2
        + 4 + y_comp_len + 4 + cb_comp_len + 4 + cr_comp_len;
    uint32_t kjpeg_len = (uint32_t)item->diff.kept_jpeg_len;
    total_len += 8 + kbmp_stored + 4 + kjpeg_len + 4 + 0 + 4 + 0 + 4 + 0;

    uint8_t *combined = g_malloc(total_len);
    if (!combined) {
        g_free(bmp_payload);
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len, cb_comp, cb_comp_len,
                        cr_comp, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, bmp_payload, kbmp_stored, kjpeg_len,
                            NULL, 0, NULL, 0, NULL, 0, &offset);
    g_free(bmp_payload);
    g_free(y_comp); g_free(cb_comp); g_free(cr_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len, cb_comp_len, cr_comp_len,
                     kbmp_stored, kjpeg_len, 0, 0, 0);
    return 0;
}

int compress_adaptive_process(pipe_item_t *item)
{
    const char *filename = get_filename_from_path(item->filepath);
    if (!filename) { fprintf(stderr, "[pipe_compress] 无法提取文件名\n"); return -1; }

    /* base_jxl 由 compress 阶段每次流转权威化: 角色交换重注入项 (§7.9)
     * 复用同一 item 对象, 首次 base 流转设置的标记不得残留到第二次
     * (差量) 流转, 否则 write 会把 cmp 产物误当 jxl 落盘 */
    item->base_jxl = 0;

    /* base 图 (无差量): 默认不处理 (compressed=NULL, write 按原图保留,
     * 即 base 直接不计入压缩输出); --base-codec jxl (--jxl-base) 开启时
     * JPEG-XL 无损重压缩, --base-codec jpegls 时复用 search 阶段往返
     * 位流落盘 .jls —— 压缩模式下所有图片都被压缩 */
    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->base_jpegls = 0;   /* 每次流转权威化 (防重注入项残留) */
        if (g_compress_base_jxl)
            return compress_base_jxl(item, filename);
        if (g_base_codec == BASE_CODEC_JPEGLS)
            return compress_base_jpegls(item, filename);
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] (adaptive) 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    if (item->diff.flags & CMP_FLAG_ADAPTIVE_DCT_SUB)
        return compress_adaptive_dct_sub(item, filename);
    else
        return compress_adaptive_signed_quant(item, filename);
}
