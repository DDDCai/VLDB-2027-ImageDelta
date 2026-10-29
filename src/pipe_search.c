/**
 * pipe_search.c - Pipe 5+6 合并: 搜索相似图片 + 差量计算 (阶段骨架)
 *
 * 职责: 编排 "特征匹配 → base 选取 → 打回/入库" 的主流程, 并在合并
 * 线程内串接差量计算 (probe → 锁外 diff → 锁内 commit), 使「表项 ⟺
 * 已 diff ⟺ 解码端一致重建就绪」成为结构性不变量 (闭环差量的前提:
 * 子代 probe 捕获的 base 参考恒为解码端一致像素)。队列流转与收尾同步
 * 沿用原 search 阶段。具体实现拆分在 src/search/ 下
 * (模块地图见 search/search_internal.h):
 *
 *   search_item_table.c : g_item_table / 引用计数 / 内存估算 / LRU 逐出
 *   search_index.c      : NUM_FEATURES 个特征索引表 + 常驻特征副本
 *   search_reload.c     : reload 打回机制 (pending 集合/黑名单/在途计数)
 *   search_transform.c  : 变换检测预计算 (8 种 D4 rot/flip 投票)
 *
 * 匹配规则: 使用 NUM_FEATURES 个独立哈希表, 每个 feature 索引一个表,
 * 统计每个 filepath 在所有匹配结果中出现的次数, 选出现次数最多者;
 * 达到 SEARCH_MATCH_THRESHOLD 才认为相似, 否则作为 base 入库。
 * 并列最高票按"高质量 > 无损 > 低层数 > 大尺寸"选优;
 * cur 质量更优且 base 为未引用的原图时触发角色交换 (§7.9):
 * cur 转为 base 入库, 原 base 打回流水线头部 (RELOAD_CUR 纯队列搬运)
 * 重归 search 重新投票匹配——打回窗口期间可能有更优 base 入库。
 *
 * reload 打回机制 (详见 search_reload.c): 匹配到的 base 被 LRU 逐出时,
 * cur 打回流水线头部, base 经 read 重读后回到本阶段重新入库。
 * 打回前先用常驻特征副本预判可压缩性 (§7.2): 预判为"不可靠匹配/不可
 * 压缩"时直接按未匹配入库, 免去必然白费的 reload (base 读取+解码 +
 * cur 整圈打回)。打回的 cur 始终在流水线队列中受背压约束, 不额外驻留
 * 内存。
 *
 * 对外 API (pipe_search_get_item / take_held_base / put_item) 供 diff
 * 路径 (selective_init_check) 获取/归还 base item, 转调
 * search_item_table.c。
 */
#include <stdio.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "localfeat.h"
#include "search/search_internal.h"
#include "common/image_utils.h"
#include "common/jpegls_codec.h"

#define VOTES_THRESHOLD 2

/* ============================================================
 *  入库编排
 * ============================================================ */

/**
 * settle_item_locked - 将 item 正常入库 (要求持有 g_search_mutex)
 *
 * 1. 差量链限制 (§7.7): 层数 < M 才入库——特征加入 NUM_FEATURES 个
 *    索引哈希表 + 保存常驻特征副本 (永不逐出), 存入 g_item_table
 *    (ref_count=2: 表 + pipeline), 超限则 LRU 逐出。
 *    第 M 层的图不允许再被当作 base: 不加入特征索引 (不会成为任何
 *    候选), 也无需存入 g_item_table (不会被匹配/查表, 省内存); item
 *    由 write 末尾的 release 回收 (ref_count 0 → 销毁)。若 write 阶段
 *    放弃压缩, 经 search_write_fallback_publish 以第 1 层身份补入库。
 */
static void settle_item_locked(pipe_item_t *item)
{
    if (item->chain_depth < CHAIN_MAX_DEPTH) {
        search_index_publish(item);
        search_item_table_store(item);
    } else {
        DPRINTF("[pipe_search] %s 已达差量链最高层 (%d), 不加入特征索引\n",
                item->filepath, item->chain_depth);
    }
}

/**
 * search_jpegls_base_roundtrip - JPEG-LS base 往返 (--base-codec jpegls)
 *
 * 本图已被判定为 base (probe 各 settle 分支), 在锁外完成:
 *   1. 从 item->dct + jpeg_head 追加色度 IDCT 重建三平面像素
 *      (item->image 为 y_only, .jls 产物需要 Cb/Cr; 与原 JPEG 解码
 *      逐位一致, 不经文件重读);
 *   2. 三平面 CharLS 编码 (Near = DELTA_QUANT_DIV - 1) 组装 JPLS
 *      容器并缓存 (compress 阶段复用, 避免二次编码且保证产物与
 *      表内恢复像素逐位对应);
 *   3. 解码容器取回恢复 Y, 替换 item->image->data —— 表项像素即为
 *      解码端一致像素 (闭环差量: 子代 base_ref_y = 恢复 Y), 置
 *      state=LOSSY (子代自动走 SIGNED_QUANT 像素域)。
 *
 * 任一环节失败 (缺 head/灰度/编码解码失败/维度不符) 均保持 item
 * 原样返回: state 维持 LOSSLESS、无位流缓存 → compress/write 走
 * 原图保留语义 (与 compress_base_jxl 失败路径同口径)。
 *
 * 反压缩判据 (与 recompress/method_jpegls.c 同口径): JPEG-LS 近无损
 * 不保证优于原 JPEG —— 输入本身已高压缩时 (imagepulsev2 等) .jls 常
 * 达原图 1.2~1.6 倍。故编码后先在锁外比较 jls_len 与 orig_jpg_size,
 * 不小于原图即放弃 JLS base 保留原图。判据必须落在 settle 之前:
 * 一旦 publish, 子代已按"恢复像素 + 有损链"捕获参考并走 SIGNED_QUANT,
 * 再改 base 形态会破坏闭环 (子代参考与落盘产物脱节)。
 *
 * 时序 (核心): 本函数在 probe 返回 NEED_SETTLE 后、settle (publish+
 * store) 前的锁外窗口执行。search+diff 为单线程, 任何子代的 probe
 * 都晚于本 base 的 settle —— 子代捕获的 base_ref_y 必为恢复像素,
 * "base 尚未 JPEG-LS 处理完即被子代引用"的竞态被结构性消除, 无需
 * 任何等待机制 (reload 的 base 经 .jls 重建, 见 search_reload.c)。
 *
 * 交换安全: base_jpegls 项的 image=恢复像素 而 dct=原 JPEG 系数,
 * 构成双参考 —— 角色交换禁止交换出此类 base (settle_matched_locked
 * 安全门), 故本状态不会被带回差量路径。
 */
static void search_jpegls_base_roundtrip(pipe_item_t *item)
{
    if (g_base_codec != BASE_CODEC_JPEGLS)
        return;
    item->base_jpegls = 0;   /* 每次流转权威化 (防流转残留) */

    if (!item->image || !item->image->y_only || !item->dct ||
        !item->jpeg_head || item->jpeg_head_len == 0 ||
        item->ncomp != 3) {
        DPRINTF("[pipe_search] jpegls base 往返跳过 (缺 head/灰度/无像素), 原图保留: %s\n",
                item->filepath);
        return;
    }

    /* 1. 三平面像素重建 (Y 复用 item->image 同源 IDCT, 追加色度) */
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->jpeg_head, item->jpeg_head_len);

    image_t *full = NULL;
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK ||
        jpeg_decode_pixels3_from_dct_coeffs(&cinfo, item->dct, &full) != 0 ||
        !full) {
        jpeg_destroy_decompress(&cinfo);
        DPRINTF("[pipe_search] jpegls base 三平面重建失败, 原图保留: %s\n",
                item->filepath);
        return;
    }
    jpeg_destroy_decompress(&cinfo);

    if (full->chroma_width <= 0 || full->chroma_height <= 0) {
        image_destroy(full);   /* 灰度: CharLS 三平面不适用, 原图保留 */
        return;
    }

    int w = full->width, h = full->height;
    int cw = full->chroma_width, ch = full->chroma_height;
    size_t y_size = (size_t)w * h;
    size_t c_size = (size_t)cw * ch;

    /* 2. 三平面 CharLS 编码 (Near = DELTA_QUANT_DIV - 1, 参数化) */
    uint8_t *jls = NULL;
    size_t jls_len = 0;
    int rc = jpegls_encode_tri(full->data, w, h,
                               full->data + y_size,
                               full->data + y_size + c_size,
                               cw, ch,
                               item->jpeg_head, item->jpeg_head_len,
                               DELTA_QUANT_DIV - 1,
                               &jls, &jls_len);
    image_destroy(full);
    if (rc != 0) {
        DPRINTF("[pipe_search] jpegls base 编码失败, 原图保留: %s\n",
                item->filepath);
        return;
    }

    /* 2b. 反压缩判据: .jls 不小于原图 → 放弃 (原图保留, 无损链)。
     * 必须在 settle/解码前判定: 放弃后不置 LOSSY/位流, 子代按原图
     * 参考走 DCT_SUB (恒等对齐) 或 SIGNED_QUANT, 闭环自洽;
     * 若已 publish 再放弃, 子代参考将与落盘原图差一个 Near。
     * orig_jpg_size 为 0 (异常/未读入) 时无从比较, 沿用 JLS。 */
    if (item->orig_jpg_size > 0 && jls_len >= item->orig_jpg_size) {
        DPRINTF("[pipe_search] jpegls base 无收益 (.jls %zu >= 原图 %zu bytes), "
                "放弃 JLS, 原图保留: %s\n",
                jls_len, item->orig_jpg_size, item->filepath);
        g_free(jls);
        return;
    }

    /* 3. 解码取回恢复 Y (malloc 分配, 与 image_create_y 分配器一致) */
    uint8_t *recon_y = NULL;
    int rw = 0, rh = 0;
    if (jpegls_decode_y(jls, jls_len, &recon_y, &rw, &rh) != 0 ||
        rw != w || rh != h) {
        free(recon_y);
        g_free(jls);
        DPRINTF("[pipe_search] jpegls base 解码失败/维度不符, 原图保留: %s\n",
                item->filepath);
        return;
    }

    /* 4. 表项像素替换为解码端一致恢复 Y + 置有损态 + 缓存位流 */
    free(item->image->data);
    item->image->data = recon_y;
    item->state = ITEM_LOSSY;
    item->base_jpegls = 1;
    item->jls_bitstream = jls;
    item->jls_bitstream_len = jls_len;

    DPRINTF("[pipe_search] jpegls base 往返完成 (恢复像素入表, 位流 %zu bytes, near=%d): %s\n",
            jls_len, DELTA_QUANT_DIV - 1, item->filepath);
}

/**
 * pipe_search_settle_base - NEED_SETTLE 配套入库
 *
 * 锁外执行 JPEG-LS base 往返 (编码/解码重活, 不持锁), 随后锁内
 * settle (publish + store)。非 jpegls 模式下往返为空操作, 行为与
 * 原 "probe 内立即 settle" 完全一致 (仅 settle 时刻后移到同一线程
 * 的下一条语句, 无可观测差异)。
 */
void pipe_search_settle_base(pipe_item_t *item)
{
    if (!item) return;
    search_jpegls_base_roundtrip(item);
    g_mutex_lock(&g_search_mutex);
    settle_item_locked(item);
    g_mutex_unlock(&g_search_mutex);
}

/**
 * settle_matched_locked - 匹配成功的处理 (要求持有 g_search_mutex)
 *
 * 1. 持有 base 引用 (held_base, ref_count 已++, 防止 cur 在 diff 前
 *    被 LRU 逐出; diff 阶段经 take_held_base 消费)
 * 2. 变换检测预计算: votes < VOTES_THRESHOLD → 视为未匹配 (差量链规则要求选 base
 *    时即判定链性质, 判定必须在 search 闭合)
 * 3. 角色交换 (§7.9): cur 质量更优且 base 为未引用的原图 → 交换,
 *    cur 转为 base 入库, 原 base 原地转为差量项经 *reinjected_out
 *    交还调用方锁外重注入
 * 4. 压缩状态二态预判 (宽松链策略; 按 CLI -m 压缩策略分派: 纯 DCT
 *    模式下无损条件不满足同样视为未匹配直接不压缩, 纯像素模式一律
 *    预判有损)
 * 5. 分叉: 差量路径只做预备 (base_ref_y 捕获 + child_count++), 不入库
 *    —— 入库推迟到 diff 完成后的 commit (入库 ⟺ 已 diff ⟺ 重建就绪,
 *    期间 item 不在索引/表, 不可被匹配/逐出); 其余分支照旧立即入库
 *
 * 返回: TRUE = 差量路径 (调用方执行 diff + commit); FALSE = 已判为
 * base (调用方经 pipe_search_settle_base 锁外往返后入库)。
 *
 * votes < VOTES_THRESHOLD 或纯 DCT 模式下无损条件不满足时 (以及角色
 * 交换弃用原 base 时), 弃用的 base 引用经 *dropped_base_out 交还调用方,
 * 必须在锁外释放 (search_item_table_release 内部会加锁, 锁内调用 =
 * 非递归锁自死锁, search 全程持锁)。
 */
static gboolean settle_matched_locked(pipe_item_t *item, const char *best_filepath,
                                      pipe_item_t **dropped_base_out,
                                      pipe_item_t **reinjected_out)
{
    *dropped_base_out = NULL;
    *reinjected_out = NULL;
    item->base_ref_y = NULL;   /* 差量参考每轮重新捕获 (清流转残留) */

    /* base 可用: 立即持有引用 (防止 cur 在 diff 前被 LRU 逐出 base) */
    item->held_base = search_item_table_hold(best_filepath);

    /* 变换检测预计算: 检测仅依赖双方特征字段, 与 diff 端原判定逐条一致;
     * votes 不足 → 视为未匹配, match 清空, diff 端经 selective_init_check
     * 跳过差量。
     * 检测依赖 base 宽高 (base->image): 不解码像素的方法 (IMDEDUP,
     * need_pixel_decode=0) 无 image → 跳过检测与 votes 门控, 视为全部
     * 投票有效——其选 base 逻辑就是"最多匹配" (trans_* 字段保持 0,
     * diff_imdedup 不消费)。 */
    int rot = 0, flip = 0;
    int16_t tox = 0, toy = 0;
    int votes = NUM_FEATURES;
    if (item->lf_match.valid) {
        /* 外部匹配器 (METHOD_LOCALFEAT) 已给出变换与票数: 不再做哈希投票。
         * 票数门控在 probe 已按 SEARCH_MATCH_THRESHOLD 完成, 此处只搬运。 */
        rot  = item->lf_match.rot;
        flip = item->lf_match.flip;
        tox  = (int16_t)item->lf_match.ox;
        toy  = (int16_t)item->lf_match.oy;
        votes = item->lf_match.votes;
    } else if (item->held_base->image) {
        votes = search_transform_detect(item, item->held_base,
                                        &rot, &flip, &tox, &toy);
        if (votes < VOTES_THRESHOLD) {
            DPRINTF("[pipe_search] %s → 变换检测不可靠 (票数=%d), 视为未匹配, 按 base 保留\n",
                    item->filepath, votes);
            item->match_filepath[0] = '\0';
            item->state = ITEM_LOSSLESS;       /* 原图保留: 无损链 */
            item->chain_depth = 1;             /* 原图: 第 1 层 */
            *dropped_base_out = item->held_base;
            item->held_base = NULL;
            return FALSE;   /* NEED_SETTLE: 调用方锁外往返后入库 */
        }
    }

    /* 局部特征: worker 给的平移来自关键点位置 (1/8 网格量化, ±3px 抖动),
     * 用两图 Y 平面的 SAD 搜索精化到精确整数像素——否则差量逐像素对不齐,
     * 基线会因为与检测器无关的原因崩掉。成本计入本方法。 */
    if (item->lf_match.valid && item->image && item->held_base->image) {
        int rx = tox, ry = toy;
        lf_refine_offset(item->image, item->held_base->image, rot, flip,
                         &rx, &ry);
        tox = (int16_t)rx;
        toy = (int16_t)ry;
    }

    item->trans_rot  = (int8_t)rot;
    item->trans_flip = (int8_t)flip;
    item->trans_ox   = tox;
    item->trans_oy   = toy;

    /* ---- 角色交换 (§7.9): 差量方向不对称的流式修复 ----
     * 高质量 cur 对低质量 base 的差量 ≈ 全部高频细节 (接近反压缩临界),
     * 低质量对高质量的差量 ≈ 量化噪声 (高度可压)——cur 质量更优时交换
     * base/cur 角色: cur 以未压缩 base 入库, 原 base 打回流水线头部
     * (RELOAD_CUR, 纯队列搬运零重算) 重归 search **重新投票匹配**。
     *
     * 为什么打回重匹配而非就地绑定 cur 为 base: 打回窗口期间可能有
     * 更高质量的图到来并入库 (甚至与 cur 再发生交换), 预绑定会锁定
     * 当时的次优 base——重归 search 后由完整的匹配+交换判定流程在
     * 当时的全局索引上重新决策, base 单调向最优收敛。
     *
     * 安全门 (全部满足才交换):
     *   a. cur 质量严格更优 (lum_quant_sum 更小);
     *   b. base->match_filepath 空 = 从未被差量压缩 (原图形态);
     *   c. base->chain_depth == 1 (排除 reload 回来的差量图——重读的
     *      item match 恒空, 靠层数区分);
     *   d. 副本 child_count == 0 (无任何子代 base_path 引用——计数
     *      永不回退, 含 search 预判差量但 write 放弃的保守残留);
     *   e. base->ref_count == 2 = 表(1) + 本 cur 的 held(1): 第一次
     *      流转的 pipeline 引用已在 write 末尾释放——保证 base 的首次
     *      write 已完成 (item 静止在表中、diff 数据已清), 打回是独占
     *      的第二次流转; 否则同一对象会同时处于两个下游队列, 被两个
     *      阶段线程并发处理 (数据竞争);
     *   f. 双方都有 image (变换检测需要宽高; imdedup 不解码像素,
     *      不交换);
     *   g. (原base→cur) 方向的变换检测 votes 达标 (重匹配的差量可行
     *      性由重归 search 后的完整流程判定, 此处仅作前置预估);
     *   h. 交换对须为恒等对齐 (DCT_SUB) 且非纯像素模式: 方向不对称的
     *      收益只存在于 DCT_SUB——无损差量从"cur 全部高频细节"变为
     *      "量化噪声" (极小); SQ 有损路径的像素差量 |cur−base| 方向
     *      近对称, 且熵分类动态阈值正比于 cur 原图大小, 高质量 cur
     *      阈值更高差量反而更小, 交换可能负收益。
     *
     * 引用配平: cur 弃用对原 base 的持有引用 (锁外释放); 原 base 先从
     * 表移除 (表引用释放) 再 ++ref_count 作为打回流转的 pipeline 引用
     * (重归 search 入库 store 时正好 1→2, 记账连续; write 末尾释放)。
     *
     * 索引/副本移除: 打回途中原 base 不可被匹配——item 已移出表, 若
     * 仍留在索引中被其他 cur 匹配会误触发 reload 打回, 与本打回冲突
     * (同一 item 双身)。重归 search 入库时经 publish/store 干净重建,
     * child_count 无信息丢失 (门控 d 恒为 0)。
     *
     * 死锁规避: 打回项经 *reinjected_out 交还调用方锁外发送——
     * 与现有 reload 请求的锁外发送模式一致 (持 g_search_mutex 时做
     * 队列操作是隐患; 反馈队列大容量, push 不阻塞)。 */
    /* 外部匹配器分支不交换: 反向变换需要额外的 worker 往返, 且交换语义
     * 依赖 compass 的特征投票。禁用后 XFeat 分支偏保守 (少一个优化点),
     * 不影响正确性, 实验口径中如实记录。 */
    if (!item->lf_match.valid &&
        item->lum_quant_sum < item->held_base->lum_quant_sum &&
        item->held_base->match_filepath[0] == '\0' &&
        item->held_base->chain_depth == 1 &&
        item->held_base->ref_count == 2 &&   /* 表(1)+held(1): 首次 write 已完成 */
        item->held_base->image != NULL && item->image != NULL &&
        item->held_base->base_jpegls == 0 && /* jpegls base 不交换: 其 image=恢复像素
                                              * 与 dct=原系数构成双参考, 交换回差量
                                              * 路径会破坏闭环一致性 */
        search_index_child_count_get(best_filepath) == 0) {
        pipe_item_t *old_base = item->held_base;
        int rot2 = 0, flip2 = 0;
        int16_t tox2 = 0, toy2 = 0;
        int votes2 = search_transform_detect(old_base, item,
                                             &rot2, &flip2, &tox2, &toy2);
        int swapped_lossless = (rot2 == 0 && flip2 == 0 &&
                                tox2 % 8 == 0 && toy2 % 8 == 0);
        /* 交换仅当交换对走 DCT_SUB (无损方向收益), 纯像素模式不交换 */
        gboolean mode_ok = (g_compress_mode != COMPRESS_MODE_PIXEL) &&
                           swapped_lossless;

        if (votes2 >= VOTES_THRESHOLD && mode_ok) {
            DPRINTF("[pipe_search] %s → 角色交换: cur 质量更优 (quant_sum %lu < %lu), "
                    "cur 转为 base, 原 base 打回重匹配 (votes=%d)\n",
                    item->filepath, (unsigned long)item->lum_quant_sum,
                    (unsigned long)old_base->lum_quant_sum, votes2);

            /* ① cur (高质量) 转为未压缩 base: 原图保留 = 无损链, 第 1 层
             * (入库推迟到 NEED_SETTLE: 锁外 JPEG-LS 往返后 settle) */
            item->match_filepath[0] = '\0';
            item->trans_rot = item->trans_flip = 0;
            item->trans_ox = item->trans_oy = 0;
            item->state = ITEM_LOSSLESS;
            item->chain_depth = 1;

            /* ② 原 base 打回重匹配: 移出索引与表 (保持原图 state/层数
             * 语义), ++ref_count 为打回流转的 pipeline 引用 (remove 后
             * ref = held(1), ++ 后 = 2; 重归 search 入库 store 正好
             * 1→2 连续记账), 置统计修正标记与在途计数 */
            search_index_remove(old_base);
            search_item_table_remove(old_base);
            old_base->ref_count++;
            old_base->swapped_recompress = 1;   /* write 端统计净额修正标记 */
            search_reload_kick_rematch(old_base);
            g_exp_stats.swap_images++;

            /* ③ 弃用 cur 对原 base 的持有引用 + 交还打回项 (锁外发送) */
            *dropped_base_out = old_base;
            item->held_base = NULL;
            *reinjected_out = old_base;
            return FALSE;
        }
    }

    /* 差量链层数 (§7.7): base 层数 + 1。base 的层数可能已被 write 阶段
     * 权威化 (回退修正), 此处取到的是当前最新值; 若 base 的 write 尚未
     * 发生, 记录层数只会虚高 (保守, 见文档 §7.7 已知缺陷) */
    item->chain_depth = item->held_base->chain_depth + 1;

    /* 压缩状态预判 (宽松链策略), 按 CLI -m 压缩策略分派 (§7.4 扩展):
     * - AUTO (默认, 动态选择): 无损路径 (恒等变换 + DCT 对齐) 且 base 非
     *   有损链 → DCT_SUB (LOSSLESS); 否则降级 SIGNED_QUANT (LOSSY)。
     * - DCT (纯 DCT 模式): 仅无损条件全部满足才走 DCT_SUB; 否则不降级
     *   像素差量, 视为未匹配直接不压缩 (清 match → diff 端经
     *   selective_init_check 跳过, compress 跳过, write 按 base 统计),
     *   与 votes<2 的处理路径一致 (base 引用同样锁外释放)。
     * - PIXEL (纯像素模式): 匹配成功一律走 SIGNED_QUANT (LOSSY),
     *   即使满足无损条件也不走 DCT_SUB。
     * 预判偏差 (diff 失败/反压缩) 只会向"无损"修正 (write 权威化) */
    int lossless_path = (rot == 0 && flip == 0 &&
                         tox % 8 == 0 && toy % 8 == 0);

    if (g_compress_mode == COMPRESS_MODE_DCT &&
        !(lossless_path && item->held_base->state != ITEM_LOSSY)) {
        DPRINTF("[pipe_search] %s → 纯DCT模式: 无损条件不满足 (rot=%d flip=%d offset=(%d,%d) base有损=%d), 视为未匹配, 按 base 保留\n",
                item->filepath, rot, flip, tox, toy,
                item->held_base->state == ITEM_LOSSY);
        item->match_filepath[0] = '\0';
        item->state = ITEM_LOSSLESS;       /* 原图保留: 无损链 */
        item->chain_depth = 1;             /* 原图: 第 1 层 */
        *dropped_base_out = item->held_base;
        item->held_base = NULL;
        return FALSE;   /* NEED_SETTLE: 调用方锁外往返后入库 */
    }

    if (g_compress_mode == COMPRESS_MODE_PIXEL)
        item->state = ITEM_LOSSY;          /* 纯像素模式: 一律有损 (SIGNED_QUANT) */
    else if (lossless_path && item->held_base->state != ITEM_LOSSY)
        item->state = ITEM_LOSSLESS;
    else
        item->state = ITEM_LOSSY;

    /* 闭环差量参考捕获 (锁内): base 的解码端一致 Y。base 有损且重建就绪
     * (表项 ⟺ 已 diff ⟺ 重建就绪) → 用重建; 无损链 / 重建缺失 → 原图
     * (无损项解码端像素 = 原图; 重建缺失为 OOM 级退化)。
     * 指针有效性: held_base 引用防逐出; 子代计数门控防"放弃时释放重建"。 */
    if (item->held_base->state == ITEM_LOSSY && item->held_base->recon_y)
        item->base_ref_y = item->held_base->recon_y;
    else if (item->held_base->image)
        item->base_ref_y = item->held_base->image->data;

    /* 正常差量路径: base 子代引用计数 +1 (§7.9, 永不回退的保守计数:
     * 即使后续 write 反压缩放弃也保留——它将作为角色交换的安全门;
     * 闭环下同时是 write 放弃仲裁的门控: 有子代捕获过参考的 LOSSY 项
     * 不得放弃)。不入库——commit 推迟到 diff 完成后。 */
    search_index_child_count_inc(best_filepath);

    return TRUE;
}

/* ============================================================
 *  Pipe 接口
 * ============================================================ */

int pipe_search_init(void)
{
    g_mutex_init(&g_search_mutex);

    if (search_item_table_init() != 0 ||
        search_index_init() != 0 ||
        search_reload_init() != 0) {
        fprintf(stderr, "[pipe_search] 子模块初始化失败\n");
        return -1;
    }

    DPRINTF("[pipe_search] 初始化完成, 使用 %d 个独立哈希表索引, "
           "内存上限 %.1f GB\n",
           NUM_FEATURES,
           (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024));
    return 0;
}

/**
 * pipe_search_probe - 锁内探测 (合并 search+diff 线程的第一步)
 *
 * 完成 vote → 分派: 未匹配/否决/交换分支完成 base 语义置位 (match
 * 清空 / state / 层数) 后返回 NEED_SETTLE (由调用方经
 * pipe_search_settle_base 锁外 JPEG-LS 往返后锁内入库; 非 jpegls
 * 模式下等价于立即入库); 正常差量分支完成预备 (held_base / trans_* /
 * state / chain_depth / base_ref_y / child_count++) 并返回 NEED_DIFF
 * (item 不入库, 由调用方锁外执行 pipe_diff_process 后锁内 commit);
 * 打回/reload 分支返回 CONSUMED (所有权转移)。
 */
search_probe_result_t pipe_search_probe(pipe_item_t *item,
                                        pipe_item_t **reinjected_out)
{
    if (!item) return SEARCH_PROBE_CONSUMED;
    *reinjected_out = NULL;

    /* reload 完成的 base: 重新入库并终止流转, 不进入下游 */
    if (item->reload_state == RELOAD_BASE)
        return search_reload_handle_base(item) == PIPE_STAGE_CONSUMED
               ? SEARCH_PROBE_CONSUMED : SEARCH_PROBE_SETTLED;

    /* ⓪ 外部匹配器 (METHOD_LOCALFEAT) 必须在持锁前调用: worker 往返是
     * 毫秒级, 持 g_search_mutex 会把 diff/write 一起拖住。search 为单线程,
     * 调用期间没有其他 probe 改变索引可见性, "先匹配后加锁" 语义安全;
     * 索引可见性由 PUBLISH 时机决定 (仅已 settle/commit 的图可被匹配)。 */
    const method_desc_t *meth = method_get_current();
    char ext_best[MAX_PATH_LEN] = "";
    int ext_votes = -1;
    if (meth && meth->match_fn) {
        item->lf_match.valid = 0;
        ext_votes = meth->match_fn(item, ext_best, sizeof ext_best, &item->lf_match);
        if (ext_votes < 0) ext_votes = 0;
    }

    g_mutex_lock(&g_search_mutex);

    /* 打回在途的 cur 到达 (经 read→decode→select 回流), 释放在途计数;
     * 恢复正常语义 (重查后按普通 item settle/流转) */
    if (item->reload_state == RELOAD_CUR) {
        search_reload_inflight_dec();
        item->reload_state = RELOAD_NONE;
    }

    /* ① 特征索引投票匹配: 每个 feature 在自己的表中独立匹配 (排除
     * 自身), 取命中次数最多的 filepath。
     * 外部匹配器分支直接消费锁定前得到的结论, 跳过哈希投票。 */
    char best_filepath[MAX_PATH_LEN] = "";
    int best_count;
    if (meth && meth->match_fn) {
        memcpy(best_filepath, ext_best, sizeof best_filepath);
        best_filepath[sizeof(best_filepath) - 1] = '\0';
        best_count = ext_votes;
    } else {
        best_count = search_index_vote_best(item, best_filepath,
                                            sizeof(best_filepath));
    }

    /* ② 未达阈值: 未匹配, 清空 match, 作为 base 入库。
     * 不在锁内立即 settle: 返回 NEED_SETTLE 由合并线程锁外完成
     * JPEG-LS base 往返后再锁内入库 (见 pipe_search_settle_base)。 */
    if (best_count < SEARCH_MATCH_THRESHOLD) {
        item->match_filepath[0] = '\0';
        item->state = ITEM_LOSSLESS;
        item->chain_depth = 1;             /* 原图: 第 1 层 (§7.7) */
        item->base_ref_y = NULL;
        DPRINTF("[pipe_search] 当前图: %s → 未找到可靠相似图片 (匹配特征数=%d, 阈值=%d), 作为 base 入库\n",
               item->filepath, best_count, SEARCH_MATCH_THRESHOLD);
        g_mutex_unlock(&g_search_mutex);
        return SEARCH_PROBE_NEED_SETTLE;
    }

    strncpy(item->match_filepath, best_filepath, MAX_PATH_LEN - 1);
    item->match_filepath[MAX_PATH_LEN - 1] = '\0';
    DPRINTF("[pipe_search] 当前图: %s → 找到最相似图片 (匹配特征数=%d/%d, 阈值=%d): %s\n",
           item->filepath, best_count, NUM_FEATURES, SEARCH_MATCH_THRESHOLD, best_filepath);
    if (!(meth && meth->match_fn))
        search_index_debug_dump_matched(item, best_filepath);

    /* ③ base 可用 (在 g_item_table 中): 持有引用 + 变换检测预计算 +
     * 角色交换判定 + 压缩状态预判 + (差量路径) 参考捕获 */
    if (search_item_table_find(best_filepath)) {
        pipe_item_t *dropped_base = NULL;
        gboolean need_diff = settle_matched_locked(item, best_filepath,
                                                   &dropped_base, reinjected_out);
        g_mutex_unlock(&g_search_mutex);
        if (dropped_base)   /* 弃用的 base 引用, 锁外释放 */
            search_item_table_release(dropped_base);
        /* FALSE 分支 (votes 不足/角色交换转 base/纯 DCT 否决) 均为
         * "本图成为 base": NEED_SETTLE 锁外往返后入库 */
        return need_diff ? SEARCH_PROBE_NEED_DIFF : SEARCH_PROBE_NEED_SETTLE;
    }

    /* ④ base 曾 reload 失败 (黑名单): 视为未匹配, 按 base 保留 */
    if (search_reload_base_failed(best_filepath)) {
        DPRINTF("[pipe_search] 匹配的 base 曾 reload 失败, 视为未匹配: %s\n",
                best_filepath);
        item->match_filepath[0] = '\0';
        item->state = ITEM_LOSSLESS;
        item->chain_depth = 1;             /* 原图: 第 1 层 (§7.7) */
        item->base_ref_y = NULL;
        g_mutex_unlock(&g_search_mutex);
        return SEARCH_PROBE_NEED_SETTLE;
    }

    /* ④' reload 前预判 (常驻特征副本, 零 IO 成本): 可压缩性判定所需的
     * 全部信息——特征字段、宽高、state——都在副本中, 且 reload 后的
     * 正式判定信息源与此相同 (特征与 state 经 record_restore 从副本
     * 恢复, 宽高是同文件的确定性解码值), 预判结果 = 重查后的判定结果。
     * 预判为"不可靠匹配" (votes 不足, 各模式同理) 或"纯 DCT 模式下
     * 不可压缩" (无损条件不满足) 时直接按未匹配入库: 该 reload 必然
     * 白费 (重查后同样否决), 免去 base 的读取+解码与 cur 的整圈打回。
     * 预判通过仍走打回, 重查后的完整判定流程 (角色交换/state 分派等)
     * 保持不变。宽高为 0 (imdedup 无像素, 对应 image==NULL 门控) 时
     * 无从检测, 维持原打回路径。
     * 时序安全: 被逐出 item 的 write 必已完成 (逐出仅取 ref_count==1),
     * 其副本 state 在逐出后不再被 write 路径修改, 预判读到的即权威值。 */
    /* 外部匹配器分支跳过本预判: 常驻副本里没有描述子 (特征在 worker),
     * 用零特征跑变换检测必然 0 票, 会把所有 reload 误判为不可压缩。
     * 直接走完整 reload 路径, 代价是多一次重读+解码 (保守, 不影响正确性)。 */
    const item_feature_record_t *rec =
        (meth && meth->match_fn) ? NULL : search_index_record_find(best_filepath);
    if (rec && rec->width > 0 && rec->height > 0) {
        int rot = 0, flip = 0;
        int16_t tox = 0, toy = 0;
        int votes = search_transform_detect_record(item, rec,
                                                   &rot, &flip, &tox, &toy);
        int lossless_path = (rot == 0 && flip == 0 &&
                             tox % 8 == 0 && toy % 8 == 0);
        gboolean reject =
            (votes < VOTES_THRESHOLD) ||
            (g_compress_mode == COMPRESS_MODE_DCT &&
             !(lossless_path && rec->state != ITEM_LOSSY));

        if (reject) {
            DPRINTF("[pipe_search] %s → reload 前预判不可压缩 (votes=%d, "
                    "lossless=%d, base有损=%d), 免 reload 按未匹配入库: %s\n",
                    item->filepath, votes, lossless_path,
                    rec->state == ITEM_LOSSY, best_filepath);
            item->match_filepath[0] = '\0';
            item->state = ITEM_LOSSLESS;   /* 原图保留: 无损链 */
            item->chain_depth = 1;         /* 原图: 第 1 层 (§7.7) */
            item->base_ref_y = NULL;
            g_mutex_unlock(&g_search_mutex);
            return SEARCH_PROBE_NEED_SETTLE;
        }
    }

    /* ⑤ base 被逐出/正在 reload: cur 打回重走流水线 (不加入特征索引,
     * 待 base reload 完成后重查, 防止期间有更相似的图加入)。
     * 首个触发者额外发 BASE 请求; 后续触发者只打回 cur 自身。
     * base 未完成期间 cur 可能多轮打回, 每轮仅是队列搬运 (全程透传),
     * 数量受流水线各队列背压约束, 不会堆积爆内存。 */
    gboolean first = search_reload_kick_cur(item, best_filepath);
    g_mutex_unlock(&g_search_mutex);

    /* BASE 请求先入队 (FIFO 保证 base 先于 cur 被 read 处理) */
    if (first)
        search_reload_send_request(RELOAD_REQ_BASE, best_filepath, NULL);
    search_reload_send_request(RELOAD_REQ_CUR, NULL, item);

    DPRINTF("[pipe_search] %s, cur 打回重走流水线: cur=%s (base=%s)\n",
            first ? "base 已被逐出" : "base reload 进行中",
            item->filepath, best_filepath);
    return SEARCH_PROBE_CONSUMED;
}

/* ============================================================
 *  对外 API (供 diff 阶段获取/归还 base item)
 * ============================================================ */

pipe_item_t *pipe_search_get_item(const char *filepath)
{
    return search_item_table_acquire(filepath);
}

/**
 * pipe_search_take_held_base - 获取 diff 用的 base item
 *
 * 优先取 search 匹配时持有的引用 (held_base, ref_count 已++,
 * 所有权转移给调用者, 用完 pipe_search_put_item 释放);
 * 兼容路径: 无持有引用时查表。
 */
pipe_item_t *pipe_search_take_held_base(pipe_item_t *cur)
{
    if (!cur) return NULL;

    if (cur->held_base) {
        pipe_item_t *base = cur->held_base;
        cur->held_base = NULL;
        return base;
    }
    return pipe_search_get_item(cur->match_filepath);
}

void pipe_search_put_item(pipe_item_t *item)
{
    search_item_table_release(item);
}

/* ============================================================
 *  阶段线程
 * ============================================================ */

/**
 * pipe_search_stage_thread - search+diff 合并阶段自定义线程
 *
 * 常规 item 流转: 锁内 probe (匹配/预备) → 锁外 pipe_diff_process →
 * 锁内 commit (publish + store, 入库即就绪)。差量必须在锁外执行
 * (重活), commit 必须在锁内 (索引/表/副本一致性)。
 *
 * 除常规 item 外还处理:
 *   - RELOAD_DRAIN_MARK: 上游 read 已耗尽正常路径 (标记不向下游传递)
 *   - 转回的 RELOAD_CUR / reload 完成的 RELOAD_BASE (probe 内部分流)
 * 收尾条件: 正常路径耗尽 且 "正在 reload"集合为空 且 无在途打回 cur
 * 且 输入队列已空。满足后向 read 发 END_TOKEN, 向下游发哨兵, 线程退出。
 */
gpointer pipe_search_stage_thread(gpointer arg)
{
    pipe_thread_arg_t *ta = (pipe_thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    int idx = ta->stage_idx;
    pipe_queue_t *in_q  = pl->queues[idx];
    pipe_queue_t *out_q = pl->queues[idx + 1];

    DPRINTF("[pipeline] 阶段 %d (search+diff) 启动\n", idx);

    gboolean drain_seen = FALSE;
    gboolean settled    = FALSE;

    while (!settled) {
        gpointer p = pipe_queue_pop(in_q);

        if (p == PIPELINE_SENTINEL) {
            /* 防御: 仅在上游异常收尾时出现, 转发哨兵并退出 */
            fprintf(stderr, "[pipe_search] 异常收到哨兵, 提前收尾\n");
            pipe_queue_push(out_q, PIPELINE_SENTINEL);
            break;
        }

        if (p == RELOAD_DRAIN_MARK) {
            drain_seen = TRUE;
            DPRINTF("[pipe_search] 正常输入耗尽, 等待未完成的 reload 收敛\n");
        } else {
            pipe_item_t *item = (pipe_item_t *)p;
            /* per-item 计时: probe + diff + commit 合并口径 (含空闲等待
             * 无, 差量为 CPU 重活, 该行占比即 search+diff 总开销) */
            uint64_t t = exp_stats_pipe_start(idx);
            pipe_item_t *rematch = NULL;
            int ret = 0;
            search_probe_result_t pr = pipe_search_probe(item, &rematch);

            if (pr == SEARCH_PROBE_NEED_DIFF) {
                /* 差量在锁外执行 (重活, 不阻塞其他线程的锁竞争)。
                 * 期间 item 不在索引/表: 不可被匹配、不可被逐出;
                 * base 由 held_base 引用保护, 且 probe 已 child_count++
                 * 门控其放弃路径 (base_ref_y 不会失效)。 */
                int dret = pipe_diff_process(item);
                if (dret == 0) {
                    /* commit (锁内): publish + store (ref_count=2)。
                     * "入库即就绪"结构性不变量: 表项 ⟺ 已 diff ⟺
                     * 解码端一致重建就绪, 子代 probe 捕获的参考恒有效。 */
                    g_mutex_lock(&g_search_mutex);
                    settle_item_locked(item);
                    g_mutex_unlock(&g_search_mutex);
                } else {
                    ret = dret;
                }
            } else if (pr == SEARCH_PROBE_NEED_SETTLE) {
                /* base 入库 (锁外 JPEG-LS 往返 → 锁内 settle)。
                 * search+diff 单线程有序性: 任何子代 probe 都晚于本
                 * settle —— 子代捕获的 base 参考必为往返后的解码端
                 * 一致恢复像素, 无需任何等待机制。 */
                pipe_search_settle_base(item);
            } else if (pr == SEARCH_PROBE_CONSUMED) {
                ret = PIPE_STAGE_CONSUMED;
            } else if (pr != SEARCH_PROBE_SETTLED) {
                ret = -1;
            }
            exp_stats_pipe_end(idx, t);

            if (ret == PIPE_STAGE_CONSUMED) {
                /* item 所有权已转移 (打回/重载入库终止), 不 push 不释放。
                 * 注意: 转移后 pending 状态可能已清空 (如最后一个 reload
                 * 完成且无等待者), 因此 CONSUMED 同样需要做结束检查。 */
            } else if (ret != 0) {
                fprintf(stderr, "[pipeline] 阶段 %d (search+diff) 处理失败: %s\n",
                        idx, item->filepath);
                /* 差量失败且未 commit (ref_count==0): 销毁, 不流入下游。
                 * 不降级入库是有意的——闭环差量下, "已匹配但无 cmp"的
                 * 表项会让子代把差量算在重建参考上, 而解码端只能按 jpg
                 * 原图重建 base, 参考不一致 (差量失败图自身已无产出)。 */
                if (item->ref_count > 0)
                    pipe_search_put_item(item);
                else
                    pipe_item_destroy(item);
            } else {
                /* 角色交换 (§7.9) 的重匹配项 (被取代的原 base): 锁外
                 * 发送打回请求——read 优先消费, item 原样透传 (数据完整,
                 * 跳过读取/解码/特征) 回 search 重新投票匹配。与现有
                 * reload 请求的锁外发送模式一致 (不持 g_search_mutex)。 */
                if (rematch)
                    search_reload_send_request(RELOAD_REQ_CUR, NULL, rematch);
                pipe_queue_push(out_q, item);
            }
        }

        /* 结束检查: 每轮循环都做。
         * 条件: 正常路径耗尽 且 无未完成 reload 且 无在途打回 cur 且 输入队列已空。
         * - 队列空: 打回重查的 cur 还可能在本队列中排队, 不可省;
         * - inflight==0: 打回的 cur 可能在 reload 请求队列或 decode→select
         *   途中, 集合与输入队列都覆盖不到, 不可省。 */
        if (drain_seen) {
            g_mutex_lock(&g_search_mutex);
            gboolean settled_now = search_reload_settled();
            g_mutex_unlock(&g_search_mutex);
            if (settled_now && g_async_queue_length(in_q->q) <= 0) {
                settled = TRUE;
                DPRINTF("[pipe_search] 所有 reload 已收敛, 通知 read 收尾\n");
            }
        }
    }

    if (settled) {
        /* 通知 read 可以发哨兵结束; 自己向下游发哨兵 */
        pipe_queue_push(g_reload_feedback_queue, RELOAD_END_TOKEN);
        pipe_queue_push(out_q, PIPELINE_SENTINEL);
    }

    DPRINTF("[pipeline] 阶段 %d (search+diff) 结束\n", idx);
    return NULL;
}

void pipe_search_cleanup(void)
{
    /* 顺序: reload 状态 → 特征索引 → item_table (含 g_search_mutex 清理) */
    search_reload_cleanup();
    search_index_cleanup();
    search_item_table_cleanup();
}
