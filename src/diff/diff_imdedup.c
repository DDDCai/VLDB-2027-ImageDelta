#include "diff_common.h"

/* ============================================================
 *  DCT块去重 (DIFF_METHOD_IMDEDUP)
 * ============================================================ */

/* ============================================================
 *  DCT块去重
 * ============================================================ */

static void imdedup_glist_destroy(gpointer list)
{
    g_list_free_full((GList *)list, g_free);
}

/* 指令格式:
 *   复制指令: [type=0:1B] [length:2B LE] [base_linear_offset:4B LE]  = 7 字节
 *   原始指令: [type=1:1B] [length:2B LE]                              = 3 字节
 * 指令流中, cur的DCT块被3个分量线性展开:
 *   Y块从0开始编号, Cb块紧随其后, Cr块再紧随其后
 *   线性偏移 = component_offset + row * blocks_w + col
 *   component_offset[0] = 0
 *   component_offset[1] = blocks_w[0] * blocks_h[0]
 *   component_offset[2] = blocks_w[0] * blocks_h[0] + blocks_w[1] * blocks_h[1]
 */

#define CMD_COPY    0
#define CMD_UNIQUE  1
#define CMD_HDR_COPY_LEN   7  /* type(1) + length(2) + offset(4) */
#define CMD_HDR_UNIQUE_LEN 3  /* type(1) + length(2) */

/**
 * block_dc_hash - 计算单个8x8 DCT块的DCHash
 *
 * 选取块的前4个DCT系数(DC及低频), 抽取每个系数的后8比特
 * 拼成32比特哈希。DCT系数用不满16比特, 高8比特为无用0,
 * 故只取后8比特 (int16_t 符号扩展后需 & 0xFF 取低字节)。
 */
static uint32_t block_dc_hash(const int16_t *block)
{
    uint32_t h = 0;
    for (int i = 0; i < 4; i++)
        h |= ((uint32_t)(block[i] & 0xFF)) << (8 * i);
    return h;
}

/**
 * build_block_index - 为base的DCT块建立哈希索引
 *
 * 对每个分量: 连续相同块只索引第一个, 跳过相邻重复
 * hash_table: DCHash → GList of linear_block_indices (uint32_t*)
 */
static GHashTable *build_block_index(const dct_coeff_t *dct)
{
    GHashTable *idx = g_hash_table_new_full(
        g_int_hash, g_int_equal,
        g_free,            /* key destroy */
        imdedup_glist_destroy    /* value destroy */
    );

    int comp_offsets[3];
    comp_offsets[0] = 0;
    comp_offsets[1] = dct->blocks_w[0] * dct->blocks_h[0];
    comp_offsets[2] = comp_offsets[1] + dct->blocks_w[1] * dct->blocks_h[1];

    for (int c = 0; c < 3; c++) {
        int bw = dct->blocks_w[c];
        int bh = dct->blocks_h[c];
        const int16_t *coeffs = dct->coeffs[c];
        int prev_same = 0;  /* 前一个块是否与更前的块相同 */
        uint32_t prev_hash = 0;  /* 前一个块的哈希 */

        for (int by = 0; by < bh; by++) {
            for (int bx = 0; bx < bw; bx++) {
                int linear = comp_offsets[c] + by * bw + bx;
                const int16_t *block = &coeffs[((size_t)by * bw + bx) * 64];
                uint32_t hash = block_dc_hash(block);

                /* 检查是否与相邻前一个块相同 (只比较哈希即可) */
                int is_same_as_prev = (bx > 0 || by > 0) && (hash == prev_hash);

                if (is_same_as_prev && prev_same) {
                    /* 连续第2个及之后的相同块, 跳过 */
                    continue;
                }

                /* 插入索引 */
                uint32_t *key = g_new(uint32_t, 1);
                *key = hash;
                uint32_t *val = g_new(uint32_t, 1);
                *val = (uint32_t)linear;

                GList *existing = g_hash_table_lookup(idx, key);
                if (existing) {
                    gpointer old_key = NULL;
                    g_hash_table_lookup_extended(idx, key, &old_key, NULL);
                    g_hash_table_steal(idx, key);
                    if (old_key) g_free(old_key);

                    GList *new_list = g_list_append(existing, val);
                    g_hash_table_insert(idx, key, new_list);
                } else {
                    GList *new_list = g_list_append(NULL, val);
                    g_hash_table_insert(idx, key, new_list);
                }

                prev_same = is_same_as_prev;
                prev_hash = hash;
            }
        }
    }

    return idx;
}

/**
 * find_best_match - 在base中为cur[block_linear]找最长匹配
 */
static void find_best_match(const dct_coeff_t *cur_dct,
                              uint32_t linear,
                              GHashTable *base_idx,
                              const dct_coeff_t *base_dct,
                              int total_blocks,
                              uint32_t *match_offset,
                              int *match_len)
{
    /* 确定当前块属于哪个分量及其在分量内的位置 */
    int comp = -1, in_comp_offset = (int)linear;
    int comp_offsets[3];
    comp_offsets[0] = 0;
    comp_offsets[1] = cur_dct->blocks_w[0] * cur_dct->blocks_h[0];
    comp_offsets[2] = comp_offsets[1] + cur_dct->blocks_w[1] * cur_dct->blocks_h[1];

    for (int c = 0; c < 3; c++) {
        if (in_comp_offset < comp_offsets[c] + cur_dct->blocks_w[c] * cur_dct->blocks_h[c]) {
            comp = c;
            in_comp_offset -= comp_offsets[c];
            break;
        }
    }
    if (comp < 0) { *match_offset = 0; *match_len = 0; return; }

    int bw = cur_dct->blocks_w[comp];
    int bh = cur_dct->blocks_h[comp];
    int block_row = in_comp_offset / bw;
    int block_col = in_comp_offset % bw;
    const int16_t *cur_block = &cur_dct->coeffs[comp][((size_t)block_row * bw + block_col) * 64];

    uint32_t hash = block_dc_hash(cur_block);
    GList *candidates = g_hash_table_lookup(base_idx, &hash);
    if (!candidates) { *match_offset = 0; *match_len = 0; return; }

    /* base分量偏移 */
    int base_comp_offsets[3];
    base_comp_offsets[0] = 0;
    base_comp_offsets[1] = base_dct->blocks_w[0] * base_dct->blocks_h[0];
    base_comp_offsets[2] = base_comp_offsets[1] + base_dct->blocks_w[1] * base_dct->blocks_h[1];

    uint32_t best_offset = 0;
    int best_len = 0;

    for (GList *l = candidates; l; l = l->next) {
        uint32_t base_linear = *(uint32_t *)l->data;

        /* 确定base块所在分量 */
        int base_comp = -1, base_in_comp = (int)base_linear;
        for (int c = 0; c < 3; c++) {
            if (base_in_comp < base_comp_offsets[c] + base_dct->blocks_w[c] * base_dct->blocks_h[c]) {
                base_comp = c;
                base_in_comp -= base_comp_offsets[c];
                break;
            }
        }
        if (base_comp != comp) continue;  /* 不同分量不匹配 */

        int base_bw = base_dct->blocks_w[comp];
        int base_bh = base_dct->blocks_h[comp];
        int base_row = base_in_comp / base_bw;
        int base_col = base_in_comp % base_bw;

        /* 验证第一个块 */
        const int16_t *base_block = &base_dct->coeffs[comp][((size_t)base_row * base_bw + base_col) * 64];
        if (memcmp(cur_block, base_block, 64 * sizeof(int16_t)) != 0)
            continue;

        /* 向后延伸匹配 (同行, 从当前列开始) */
        int len = 1;
        int max_len = bw - block_col;  /* cur同行剩余块数 */
        int base_max_len = base_bw - base_col;
        if (max_len > base_max_len) max_len = base_max_len;
        /* 也不能超过当前行的剩余块数 */
        int cur_remaining = total_blocks - (int)linear;
        if (max_len > cur_remaining) max_len = cur_remaining;

        for (int i = 1; i < max_len; i++) {
            /* cur的下一个块 (同行, 同分量) */
            int ci = in_comp_offset + i;
            if (ci >= bw * bh) break;
            const int16_t *cb = &cur_dct->coeffs[comp][((size_t)ci) * 64];

            /* base的下一个块 */
            int bi = base_in_comp + i;
            if (bi >= base_bw * base_bh) break;
            const int16_t *bb = &base_dct->coeffs[comp][((size_t)bi) * 64];

            if (memcmp(cb, bb, 64 * sizeof(int16_t)) != 0)
                break;
            len++;
        }

        if (len > best_len) {
            best_len = len;
            best_offset = base_linear;
        }
    }

    *match_offset = best_offset;
    *match_len = best_len;
}

/**
 * emit_copy - 向指令流追加复制指令
 */
static void emit_copy(GByteArray *cmds, uint32_t base_offset, int length)
{
    uint8_t hdr[CMD_HDR_COPY_LEN];
    hdr[0] = CMD_COPY;
    hdr[1] = (uint8_t)(length & 0xFF);
    hdr[2] = (uint8_t)((length >> 8) & 0xFF);
    hdr[3] = (uint8_t)(base_offset & 0xFF);
    hdr[4] = (uint8_t)((base_offset >> 8) & 0xFF);
    hdr[5] = (uint8_t)((base_offset >> 16) & 0xFF);
    hdr[6] = (uint8_t)((base_offset >> 24) & 0xFF);
    g_byte_array_append(cmds, hdr, CMD_HDR_COPY_LEN);
}

/**
 * emit_unique - 向指令流追加原始块指令
 */
static void emit_unique(GByteArray *cmds, int length)
{
    uint8_t hdr[CMD_HDR_UNIQUE_LEN];
    hdr[0] = CMD_UNIQUE;
    hdr[1] = (uint8_t)(length & 0xFF);
    hdr[2] = (uint8_t)((length >> 8) & 0xFF);
    g_byte_array_append(cmds, hdr, CMD_HDR_UNIQUE_LEN);
}

/**
 * imdedup_has_same_coord_feature - 检查 cur 与 base 是否存在坐标相同的特征
 *
 * 特征一一对应: 每个特征由一种固定线性变换选出 (第 k 个特征 = 第 k 种
 * 线性变换的最小候选), 因此 cur 的第 k 个特征只与 base 的第 k 个特征比较,
 * 与 compass / detect_crop_offset 一致。若某对特征值相等且坐标相同,
 * 说明两图块对齐且内容高度相似, 可跳过建索引/搜索最佳匹配,
 * 直接从头逐块比较生成指令。
 * 被 LRU 逐出后重载的 base 未做特征选择 (特征全零), feature_equal 自然排除。
 */
static int imdedup_has_same_coord_feature(const pipe_item_t *cur,
                                          const pipe_item_t *base)
{
    for (int i = 0; i < NUM_FEATURES; i++) {
        if (cur->feat_x[i] < 0 || cur->feat_y[i] < 0)
            continue;
        if (base->feat_x[i] < 0 || base->feat_y[i] < 0)
            continue;
        /* 第 i 种线性变换选出的特征值必须相等 */
        if (!feature_equal(&cur->features[i], &base->features[i]))
            continue;
        /* 一一对应: 第 i 个特征只与 base 的第 i 个特征比较坐标 */
        if (cur->feat_x[i] == base->feat_x[i] &&
            cur->feat_y[i] == base->feat_y[i])
            return 1;
    }
    return 0;
}

/**
 * imdedup_direct_diff - 直接从头逐块比较, 生成指令流与 unique_bitmap
 *
 * 前提: cur 与 base 的块网格完全一致 (线性布局相同, COPY 的 base_offset
 * 与 cur 线性位置一一对应)。逐块 memcmp: 相同 → COPY (同行尽量延伸),
 * 不同 → UNIQUE。指令格式与 find_best_match 路径一致,
 * 供 compress/restore 原样消费, 输出可无损恢复。
 */
static void imdedup_direct_diff(const dct_coeff_t *cur_dct,
                                const dct_coeff_t *base_dct,
                                int total_blocks,
                                GByteArray *cmds,
                                uint8_t *unique_bitmap,
                                int *copy_count,
                                int *unique_count)
{
    int comp_offsets[3];
    comp_offsets[0] = 0;
    comp_offsets[1] = cur_dct->blocks_w[0] * cur_dct->blocks_h[0];
    comp_offsets[2] = comp_offsets[1] + cur_dct->blocks_w[1] * cur_dct->blocks_h[1];

    int pos = 0;
    while (pos < total_blocks) {
        /* 线性 pos → 分量内偏移 */
        int c = 0, in_comp = pos;
        if (pos >= comp_offsets[2])      { c = 2; in_comp = pos - comp_offsets[2]; }
        else if (pos >= comp_offsets[1]) { c = 1; in_comp = pos - comp_offsets[1]; }
        int bw = cur_dct->blocks_w[c];
        int col = in_comp % bw;

        const int16_t *cb = &cur_dct->coeffs[c][(size_t)in_comp * 64];
        const int16_t *bb = &base_dct->coeffs[c][(size_t)in_comp * 64];

        if (memcmp(cb, bb, 64 * sizeof(int16_t)) == 0) {
            /* COPY 运行: 同行向后延伸 */
            int len = 1;
            int max_run = bw - col;
            int remaining = total_blocks - pos;
            if (max_run > remaining) max_run = remaining;
            for (int i = 1; i < max_run; i++) {
                const int16_t *ccb = &cur_dct->coeffs[c][(size_t)(in_comp + i) * 64];
                const int16_t *bbb = &base_dct->coeffs[c][(size_t)(in_comp + i) * 64];
                if (memcmp(ccb, bbb, 64 * sizeof(int16_t)) != 0)
                    break;
                len++;
            }
            emit_copy(cmds, (uint32_t)pos, len);
            *copy_count += len;
            pos += len;
        } else {
            /* UNIQUE 运行: 收集连续不同块 (上限 65535) */
            int run_len = 0;
            while (pos < total_blocks && run_len < 65535) {
                int cc = 0, ci = pos;
                if (pos >= comp_offsets[2])      { cc = 2; ci = pos - comp_offsets[2]; }
                else if (pos >= comp_offsets[1]) { cc = 1; ci = pos - comp_offsets[1]; }
                const int16_t *cblk = &cur_dct->coeffs[cc][(size_t)ci * 64];
                const int16_t *bblk = &base_dct->coeffs[cc][(size_t)ci * 64];
                if (memcmp(cblk, bblk, 64 * sizeof(int16_t)) == 0)
                    break;
                unique_bitmap[pos / 8] |= (1U << (pos % 8));
                run_len++;
                pos++;
            }
            emit_unique(cmds, run_len);
            *unique_count += run_len;
        }
    }
}

int diff_imdedup_process(pipe_item_t *item)
{
    if (!item) return -1;

    if (item->match_filepath[0] == '\0') {
        item->diff.commands       = NULL;  item->diff.commands_len    = 0;
        item->diff.unique_bitmap  = NULL;  item->diff.unique_bitmap_len = 0;
        item->diff.unique_jpeg    = NULL;  item->diff.unique_jpeg_len = 0;
        item->diff.compressed     = NULL;  item->diff.compressed_len  = 0;
        DPRINTF("[pipe_diff] 无相似图片, 跳过差量计算\n");
        return 0;
    }

    pipe_item_t *base_item = pipe_search_get_item(item->match_filepath);
    if (!base_item || !base_item->dct) {
        fprintf(stderr, "[pipe_diff] 无法获取 base DCT 系数: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        item->diff.commands       = NULL;  item->diff.commands_len    = 0;
        item->diff.unique_bitmap  = NULL;  item->diff.unique_bitmap_len = 0;
        item->diff.unique_jpeg    = NULL;  item->diff.unique_jpeg_len = 0;
        item->diff.compressed     = NULL;  item->diff.compressed_len  = 0;
        return -1;
    }

    if (!item->dct) {
        fprintf(stderr, "[pipe_diff] 当前图片无 DCT 系数: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    const dct_coeff_t *cur_dct  = item->dct;
    const dct_coeff_t *base_dct = base_item->dct;

    /* 计算总块数 */
    int total_blocks = cur_dct->blocks_w[0] * cur_dct->blocks_h[0]
                     + cur_dct->blocks_w[1] * cur_dct->blocks_h[1]
                     + cur_dct->blocks_w[2] * cur_dct->blocks_h[2];

    /* 快速路径判定: base 与 cur 块网格一致, 且存在坐标相同、值相等的特征。
     * 说明两图块对齐且内容高度相似, 无需建块索引/搜索最佳匹配,
     * 直接从头逐块比较生成指令即可 (大幅加速)。 */
    int same_grid = 1;
    for (int c = 0; c < 3; c++) {
        if (cur_dct->blocks_w[c] != base_dct->blocks_w[c] ||
            cur_dct->blocks_h[c] != base_dct->blocks_h[c]) {
            same_grid = 0;
            break;
        }
    }
    int feat_coord_match = imdedup_has_same_coord_feature(item, base_item);
    int use_direct = same_grid && feat_coord_match;

    /* 生成指令流和 unique_bitmap */
    GByteArray *cmds = g_byte_array_new();
    int unique_count = 0;   /* 非重复块总数 */
    int copy_count = 0;     /* 复制块总数 */
    size_t bitmap_len = ((size_t)total_blocks + 7) / 8;
    uint8_t *unique_bitmap = (uint8_t *)calloc(bitmap_len, 1);
    if (!unique_bitmap) {
        g_byte_array_free(cmds, TRUE);
        pipe_search_put_item(base_item);
        return -1;
    }

    if (use_direct) {
        /* 直接逐块比较: 不建索引, 不搜索最佳匹配 */
        imdedup_direct_diff(cur_dct, base_dct, total_blocks,
                            cmds, unique_bitmap, &copy_count, &unique_count);
    } else {
        /* 构建 base 块哈希索引 */
        GHashTable *base_idx = build_block_index(base_dct);

        int pos = 0;
        uint32_t next_match_offset = 0;
        int next_match_len = 0;
        int has_pending_match = 0;
        while (pos < total_blocks) {
            uint32_t match_offset = 0;
            int match_len = 0;
            if (has_pending_match) {
                match_offset = next_match_offset;
                match_len = next_match_len;
                has_pending_match = 0;
            } else {
                find_best_match(cur_dct, (uint32_t)pos, base_idx, base_dct,
                                 total_blocks, &match_offset, &match_len);
            }

            if (match_len > 0) {
                /* 复制指令 */
                emit_copy(cmds, match_offset, match_len);
                copy_count += match_len;
                pos += match_len;
            } else {
                /* 原始块: 向后收集连续的非匹配块 */
                int run_len = 0;
                while (pos < total_blocks && run_len < 65535) {
                    uint32_t mo = 0;
                    int ml = 0;
                    find_best_match(cur_dct, (uint32_t)pos, base_idx, base_dct,
                                     total_blocks, &mo, &ml);
                    if (ml > 0) {
                        next_match_offset = mo;
                        next_match_len = ml;
                        has_pending_match = 1;
                        break;
                    }
                    /* 标记 unique_bitmap */
                    unique_bitmap[pos / 8] |= (1 << (pos % 8));
                    run_len++;
                    pos++;
                }
                emit_unique(cmds, run_len);
                unique_count += run_len;
            }
        }

        g_hash_table_destroy(base_idx);
    }

    /* 将指令流从 GByteArray 复制到普通缓冲区 */
    item->diff.commands_len = cmds->len;
    item->diff.commands = g_malloc(cmds->len);
    if (!item->diff.commands) {
        g_byte_array_free(cmds, TRUE);
        pipe_search_put_item(base_item);
        return -1;
    }
    memcpy(item->diff.commands, cmds->data, cmds->len);
    g_byte_array_free(cmds, TRUE);

    item->diff.unique_jpeg    = NULL;
    item->diff.unique_jpeg_len = 0;
    item->diff.unique_bitmap    = unique_bitmap;
    item->diff.unique_bitmap_len = bitmap_len;
    item->diff.compressed     = NULL;
    item->diff.compressed_len = 0;

    DPRINTF("[pipe_diff] IMDEDUP DCT块去重完成 (match=%s, total=%d, copy=%d, unique=%d, cmds=%zu bytes)\n",
           item->match_filepath, total_blocks, copy_count, unique_count,
           (size_t)item->diff.commands_len);

    pipe_search_put_item(base_item);
    return 0;
}

int diff_imdedup_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: IMDEDUP DCT块去重)\n");
    return 0;
}
void diff_imdedup_cleanup(void) {}
