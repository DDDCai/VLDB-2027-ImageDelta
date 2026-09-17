/**
 * jhead_delta.c - jpeg_head 的 xdelta3 差量化实现
 *
 * 编码 (jhead_delta_encode): diff 阶段持有 base_item 时调用,
 * 门控 + xd3_encode_memory + 收益检查, 产物存 item->jpeg_head_delta。
 * 解码 (jhead_xdelta_decode): 恢复端以 base 产物 head 为源还原。
 *
 * xdelta 用法对齐子项目先例 (xdelta/pipe_xdelta.c):
 *   xd3_encode_memory(cur_head, base_head, ..., XD3_ADLER32)
 *   差量含头不小于原文件即放弃压缩。
 */
#include <stdio.h>
#include <string.h>
#include "common/jhead_delta.h"
/* xd3_wrap.h 会撤销并重定义 _POSIX_SOURCE, 必须位于系统头之后 */
#include "xd3_wrap.h"

/**
 * jhead_is_baseline - head 是否基线 JPEG (SOS 前无 SOF2)
 *
 * 按 JPEG 标记结构走查 (与 restore_common.c 的渐进式检测同款, 不能
 * 盲扫字节: APP 段内容可能含巧合的 FF C2 序列)。走查异常 (非法段长)
 * 保守返回 0 (视为不可差量化): 该 head 能被 libjpeg 解析, 异常仅见于
 * 理论上的防御路径。
 */
static int jhead_is_baseline(const uint8_t *head, size_t len)
{
    if (!head || len < 4 || head[0] != 0xFF || head[1] != 0xD8)
        return 0;

    size_t pos = 2;
    while (pos + 1 < len) {
        if (head[pos] != 0xFF) { pos++; continue; }
        uint8_t m = head[pos + 1];
        if (m == 0xFF) { pos++; continue; }             /* 填充字节 */
        if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }
        if (m == 0xDA) return 1;                       /* SOS 前无 SOF2 */
        if (pos + 3 >= len) break;
        if (m == 0xC2) return 0;                       /* SOF2: 渐进式 */
        uint16_t seg_len = ((uint16_t)head[pos + 2] << 8) | head[pos + 3];
        if (seg_len < 2) break;
        pos += 2 + seg_len;
    }
    return 0;   /* 走查未完成 (防御): 保守视为不可差量化 */
}

void jhead_delta_encode(pipe_item_t *item, const pipe_item_t *base_item)
{
    g_free(item->jpeg_head_delta);
    item->jpeg_head_delta     = NULL;
    item->jpeg_head_delta_len = 0;

    /* 差量无产出 (diff 失败/跳过, 按 base 保留) → 无 cmp, 无需差量化 */
    if (!item->diff.y_diff || item->diff.y_diff_len == 0)
        return;

    /* 正确性门控 (见 jhead_delta.h 注释):
     * base 纯无损链 + base head 基线 → 恢复端 base head 逐字节一致 */
    if (base_item->state != ITEM_LOSSLESS)
        return;
    if (!item->jpeg_head || item->jpeg_head_len == 0 ||
        !base_item->jpeg_head || base_item->jpeg_head_len == 0)
        return;
    if (!jhead_is_baseline(base_item->jpeg_head, base_item->jpeg_head_len))
        return;

    /* 输出缓冲: 差量上界 ≈ 目标大小 + 指令流开销 (pipe_xdelta.c 同款) */
    size_t cap = item->jpeg_head_len + item->jpeg_head_len / 2 + 65536;
    uint8_t *out = g_malloc(cap);
    if (!out) return;

    usize_t out_size = (usize_t)cap;
    int ret = xd3_encode_memory(item->jpeg_head, (usize_t)item->jpeg_head_len,
                                base_item->jpeg_head,
                                (usize_t)base_item->jpeg_head_len,
                                out, &out_size, (usize_t)cap,
                                XD3_ADLER32);
    if (ret != 0) {
        DPRINTF("[jhead_delta] %s: xdelta 编码失败 (%s), 回退原样存储\n",
                item->filepath, xd3_strerror(ret));
        g_free(out);
        return;
    }

    /* 无意义压缩保护: 存储形态 (4B 原长字段 + 载荷) 须比原始 head
     * 至少省 1/JHEAD_DELTA_MIN_GAIN_DIV, 否则回退原样存储 */
    size_t stored = 4 + (size_t)out_size;
    size_t min_gain = item->jpeg_head_len / JHEAD_DELTA_MIN_GAIN_DIV;
    if (item->jpeg_head_len <= min_gain ||
        stored + min_gain > item->jpeg_head_len) {
        DPRINTF("[jhead_delta] %s: head 差量收益不足 (%zu -> %zu, 门槛省 %zu), "
                "回退原样存储\n",
                item->filepath, item->jpeg_head_len, stored, min_gain);
        g_free(out);
        return;
    }

    item->jpeg_head_delta     = out;
    item->jpeg_head_delta_len = (size_t)out_size;

    DPRINTF("[jhead_delta] %s: head %zu -> %zu bytes (base: %s)\n",
            item->filepath, item->jpeg_head_len, stored,
            base_item->filepath);
}

int jhead_xdelta_decode(const uint8_t *delta, size_t delta_len,
                        uint32_t orig_len,
                        const uint8_t *base_head, size_t base_len,
                        uint8_t **head_out)
{
    if (!delta || delta_len == 0 || orig_len == 0 ||
        !base_head || base_len == 0 || !head_out)
        return -1;

    uint8_t *out = g_malloc(orig_len);
    if (!out) return -1;

    usize_t out_size = (usize_t)orig_len;
    /* flags=0: 流内校验和 (编码端 XD3_ADLER32) 由解码端自动校验,
     * 解码源 (base head) 不符时报错, 不产出静默损坏的 head */
    int ret = xd3_decode_memory(delta, (usize_t)delta_len,
                                base_head, (usize_t)base_len,
                                out, &out_size, (usize_t)orig_len, 0);
    if (ret != 0) {
        fprintf(stderr, "[restore] jpeg_head 差量解码失败 (%s): "
                        "head %u <- base %zu\n",
                xd3_strerror(ret), orig_len, base_len);
        g_free(out);
        return -1;
    }
    if ((size_t)out_size != (size_t)orig_len) {
        fprintf(stderr, "[restore] jpeg_head 差量解码长度不符: %lu != %u\n",
                (unsigned long)out_size, orig_len);
        g_free(out);
        return -1;
    }

    *head_out = out;
    return 0;
}
