/**
 * xdelta_format.c - .cmp 文件格式 (写端 = pipe_xdelta, 读端 = restore)
 *
 * 布局 (小端):
 *   偏移 0    magic   "XDLT"          4B
 *   偏移 4    version u16             2B
 *   偏移 6    type    u8              1B   (XDLT_TYPE_DELTA)
 *   偏移 7    reserved u8             1B
 *   偏移 8    orig_size u64           8B   (差量解压后的原始文件大小)
 *   偏移 16   base_rel_len u16        2B
 *   偏移 18   base_rel_path          变长 (base 相对输入目录的路径)
 *   之后      delta_len u64           8B   (差量载荷字节数)
 *   最后      差量载荷
 *
 * 恢复端只需要 base 的相对路径 (据此在输出目录找 base 的 .cmp, 或找
 * base 保留的 .jpg), 不需要任何特征索引 —— 这是与 pxdedup 索引式恢复
 * 的主要区别。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xdelta.h"

#define HDR_FIXED_LEN  (4 + 2 + 1 + 1 + 8 + 2 + 8)   /* 26 */

static inline void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

static inline uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint64_t get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

size_t xdlt_hdr_size(const char *base_rel_path)
{
    size_t n = base_rel_path ? strlen(base_rel_path) : 0;
    if (n > 0xFFFF) n = 0xFFFF;
    return HDR_FIXED_LEN + n;
}

uint8_t *xdlt_cmp_build(const char *base_rel_path, const uint8_t *payload,
                        size_t payload_len, size_t orig_size,
                        size_t *out_len)
{
    if (!base_rel_path || !payload || !out_len)
        return NULL;

    size_t blen = strlen(base_rel_path);
    if (blen == 0 || blen > 0xFFFF)
        return NULL;

    size_t hdr = HDR_FIXED_LEN + blen;
    size_t total = hdr + payload_len;
    if (total < payload_len)   /* 溢出防御 */
        return NULL;

    uint8_t *buf = g_malloc(total);
    if (!buf) return NULL;

    memcpy(buf, XDLT_MAGIC, XDLT_MAGIC_LEN);
    put_u16(buf + 4, (uint16_t)XDLT_VERSION);
    buf[6] = XDLT_TYPE_DELTA;
    buf[7] = 0;
    put_u64(buf + 8, (uint64_t)orig_size);
    put_u16(buf + 16, (uint16_t)blen);
    memcpy(buf + 18, base_rel_path, blen);
    put_u64(buf + 18 + blen, (uint64_t)payload_len);
    memcpy(buf + hdr, payload, payload_len);

    *out_len = total;
    return buf;
}

int xdlt_cmp_parse(const uint8_t *buf, size_t len, xdlt_cmp_t *out)
{
    if (!buf || !out || len < HDR_FIXED_LEN)
        return -1;

    if (memcmp(buf, XDLT_MAGIC, XDLT_MAGIC_LEN) != 0)
        return -1;

    uint16_t version = get_u16(buf + 4);
    if (version != XDLT_VERSION)
        return -1;

    if (buf[6] != XDLT_TYPE_DELTA)
        return -1;

    uint16_t blen = get_u16(buf + 16);
    if (blen == 0 || blen >= MAX_PATH_LEN)
        return -1;

    size_t var_off = 18;
    if (var_off + (size_t)blen + 8 > len)
        return -1;

    uint64_t delta_len = get_u64(buf + var_off + blen);
    size_t   hdr = HDR_FIXED_LEN + (size_t)blen;
    if (delta_len > len - hdr)
        return -1;

    uint64_t orig_size = get_u64(buf + 8);
    if (orig_size == 0)
        return -1;   /* 防御: 原始大小不可能为 0 */

    out->version  = version;
    out->type     = buf[6];
    out->orig_size = orig_size;
    memcpy(out->base_rel_path, buf + var_off, blen);
    out->base_rel_path[blen] = '\0';
    out->payload     = buf + hdr;
    out->payload_len = (size_t)delta_len;
    return 0;
}
