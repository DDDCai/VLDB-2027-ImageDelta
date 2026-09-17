/**
 * jhead_delta.h - jpeg_head 的 xdelta3 差量化 (以 base head 为源)
 *
 * 动机: 相似图片 (同源相机/同软件导出) 的 JPEG 头部 (DQT/DHT/SOF +
 * APP 元数据段) 高度相似, 原样逐份存储时 jpeg_head 占 cmp 输出的
 * 两成以上 (实测 24%)。匹配到 base 后, 用 xdelta3 以 base head 为源
 * 对 cur head 做差量编码, 通常只剩少量指令字节。
 *
 * 无意义压缩保护: 差量存储形态 (4B 原长字段 + 载荷) 比原始 head 少
 * 不到 1/JHEAD_DELTA_MIN_GAIN_DIV 时回退原样存储——与 xdelta 子项目
 * pipe_xdelta.c 的反压缩检查 (差量不小于原文件即放弃) 同一思想。
 *
 * 正确性不变量 (压缩端门控保证): 差量的解码源 = 恢复端 base 产物的
 * head, 必须与压缩端 diff 阶段持有的 base_item->jpeg_head 逐字节一致。
 * 恢复端 base head 的三个来源均满足:
 *   1) base_path 指 jpg (base 原样保留 / 放弃压缩): 原图 head;
 *   2) base_path 指 cmp (递归恢复): base cmp 存储的 head (本身可为
 *      差量, 递归解码精确);
 *   3) rset 命中文件通道 (输出目录已重建的 base jpg): 无损链 DCT_SUB
 *      + 基线 head 的重建文件级字节一致 (encode_jpeg_from_dct 基线
 *      分支以原 head 替换编码输出头部)。
 * 因此仅在 base 处于纯无损链 (state==ITEM_LOSSLESS) 且 base head 为
 * 基线 (无 SOF2) 时启用差量——有损/SQ/旋转路径的重建 jpg 会替换 DHT,
 * 渐进式 head 的重建会替换 SOF2 起的段, 均不再是逐字节一致。
 * 编码端 XD3_ADLER32 在流内写入目标校验和, 解码端自动校验, 解码源
 * 不符时报错而非产出损坏的 head。
 */
#ifndef JHEAD_DELTA_H
#define JHEAD_DELTA_H

#include "image_dedup.h"

/**
 * jhead_delta_encode - diff 阶段差量化 cur 的 jpeg_head (尽力而为)
 *
 * 在 diff 成功产出差量 (item 将被压缩) 且 base 满足上述正确性门控时,
 * 以 base_item->jpeg_head 为源做 xd3 编码; 收益不足门槛则不保留
 * (item->jpeg_head_delta 保持 NULL, cmp 原样存储 head)。
 * 任何失败路径都静默回退原样存储, 不影响压缩主流程。
 */
void jhead_delta_encode(pipe_item_t *item, const pipe_item_t *base_item);

/**
 * jhead_xdelta_decode - 恢复端解码差量化的 jpeg_head
 *
 * @delta:      xdelta 载荷 (cmp jpeg_head 段)
 * @delta_len:  载荷字节数
 * @orig_len:   原始 head 长度 (cmp 中的 u32 原长字段)
 * @base_head:  解码源 (恢复端 base 产物的 head)
 * @base_len:   解码源长度
 * @head_out:   [输出] 解码出的原始 head (g_malloc, 调用方 g_free)
 *
 * 返回 0 成功; -1 失败 (含流内 adler32 校验失败 = 解码源不符)。
 */
int jhead_xdelta_decode(const uint8_t *delta, size_t delta_len,
                        uint32_t orig_len,
                        const uint8_t *base_head, size_t base_len,
                        uint8_t **head_out);

#endif /* JHEAD_DELTA_H */
