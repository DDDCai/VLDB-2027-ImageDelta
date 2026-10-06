#ifndef SEARCH_INTERNAL_H
#define SEARCH_INTERNAL_H

#include <stddef.h>
#include <glib.h>
#include "image_dedup.h"

/* ============================================================
 *  search 模块内部共享声明 (仅 src/search/ 与 pipe_search.c 使用)
 *
 *  模块划分 (pipe_search.c 为阶段骨架, 编排下列子模块):
 *    search_item_table.c : g_item_table / 引用计数 / 内存估算 / LRU 逐出
 *    search_index.c      : NUM_FEATURES 个特征索引表 + 常驻特征副本
 *    search_reload.c     : reload 打回机制 (pending 集合/黑名单/在途计数)
 *    search_transform.c  : 变换检测预计算 (8 种 D4 rot/flip 投票)
 *
 *  锁约定: g_search_mutex 保护上述全部共享状态。
 *  "要求持锁" 的函数在锁内调用; search_item_table_release 内部自行
 *  加锁, 持锁期间不得调用 (非递归锁会自死锁)。
 * ============================================================ */

/* 全局互斥锁 (search_item_table.c 定义) */
extern GMutex g_search_mutex;

/* ============================================================
 *  特征索引 + 常驻特征副本 (search_index.c)
 * ============================================================ */

/* 常驻特征副本: 与特征索引同生命周期, 永不逐出。
 * g_feat_tables 的索引 (feature → GList<filepath>) 从不逐出, 但 diff
 * 阶段的偏移/变换检测读的是 base item 结构体上的特征字段副本——该副本
 * 随 item 被 LRU 逐出销毁而丢失, 而 reload 只恢复像素/DCT/JPEG 头
 * (calloc 全零特征字段)。此处保存副本, reload 时查表恢复,
 * 保证不同 ITEM_TABLE_MAX_MEMORY 下结果一致。
 *
 * 同时保存 base 优选比较字段 (state/chain_depth/lum_quant_sum/pixel_count):
 * 并列最优候选 tie-break 时, 被 LRU 逐出的候选 (item 不在表中)
 * 也能从副本取得比较信息。 */
typedef struct {
    feature_t    features[NUM_FEATURES];
    int16_t      feat_x[NUM_FEATURES];
    int16_t      feat_y[NUM_FEATURES];
    item_state_t state;          /* 压缩状态 (search 预判态, reload 恢复用) */
    int          chain_depth;    /* 差量链层数 (write 权威化同步, §7.7) */
    uint64_t     lum_quant_sum;  /* 亮度量化表总和 (小 = 质量高) */
    uint64_t     pixel_count;    /* Y 像素尺寸 width×height (大 = 优先) */
    int32_t      width;          /* Y 平面宽 (0 = 无像素数据, imdedup);
                                  * 变换检测的 reload 前预判依赖 */
    int32_t      height;         /* Y 平面高 */
    uint32_t     child_count;    /* 已被 settle 为 base 的次数 (§7.9)。
                                 * 永不回退的保守计数: search 阶段认定差量
                                 * 即 +1, 即使 write 阶段反压缩放弃也保留
                                 * (base_path 引用关系已不可回改)。记录在
                                 * 常驻副本 (永不逐出), 供角色交换安全门
                                 * 判定"是否存在子代引用"。 */
    uint8_t      base_jpegls;    /* --base-codec jpegls: 本图按 JPEG-LS
                                 * base 处理 (settle 前往返成功, 表项像素
                                 * = .jls 解码端一致恢复像素)。reload 时
                                 * 据此从 .jls 产物重建 (而非 .cmp/原图);
                                 * 随 item->base_jpegls 于 publish 记录,
                                 * 与 state=LOSSY 组合成判定依据。 */
} item_feature_record_t;

/* base 候选优劣比较信息 (item 在表中的实时值, 或被逐出者的常驻副本) */
typedef struct {
    item_state_t state;
    int          chain_depth;    /* 差量链层数 (小 = 链短 = 优先, §7.7) */
    uint64_t     lum_quant_sum;
    uint64_t     pixel_count;
} base_quality_info_t;

/* 候选优劣比较: 返回 TRUE = a 优于 b。
 * 规则 (逐级比较): 链纯度 (无损 > 有损, 最高优先级——保证 DCT_SUB
 * 无损链的可用性) → 差量链层数 (小者优先, 保证有损链/恢复链最短,
 * §7.7) → 质量 (亮度量化表总和越小质量越高——高质量 base 的差量
 * 方向收益最大, §7.9) → 尺寸 (Y 像素面积 w×h 越大越优先——大图做
 * base 对裁剪变体的覆盖冗余更大; 不用文件字节数, 它混入了压缩
 * 质量因素)。全部相等返回 FALSE (保持先到先得, 结果稳定)。 */
gboolean search_candidate_better(const base_quality_info_t *a,
                                 const base_quality_info_t *b);

int      search_index_init(void);
void     search_index_cleanup(void);

/* 特征投票匹配 (要求持锁): 每个 feature 在对应索引表中独立匹配
 * (排除自身), 统计各 filepath 命中次数, 取最多者; 最高票并列时按
 * search_candidate_better 规则选优 (无损 > 低层数 > 高质量 > 大尺寸),
 * 被逐出的候选经常驻特征副本参与比较。
 * 返回 best 的票数 (0 = 无匹配); best_filepath 恒被填写 (无匹配为空串)。 */
int      search_index_vote_best(const pipe_item_t *item,
                                char *best_filepath, size_t best_size);

/* 入库配套: 特征加入全部索引表 + 保存常驻特征副本 (要求持锁)。
 * 副本已存在时 (reload/交换后的重 publish) 继承其 child_count。
 * 单桶长度受 FEATURE_BUCKET_MAX_LEN 封顶: 桶满后拒收新图片 (该特征值已被
 * 大量图片共享, 无区分度), 使单次投票代价与数据集规模解耦——这是 search
 * 持锁时长 (以及 diff/write 等锁时长) 不再随链条深度增长的前提。 */
void     search_index_publish(pipe_item_t *item);

/* 从全部特征索引表移除 item 的特征条目, 并删除常驻特征副本
 * (要求持锁)。供角色交换打回重匹配使用: 打回途中该图不可被匹配
 * (避免其 item 已从 g_item_table 移除后被匹配而误触发 reload),
 * 重归 search 入库时经 publish 干净重建。 */
void     search_index_remove(pipe_item_t *item);

/* 子代引用计数 (角色交换安全门, §7.9; 要求持锁):
 * settle 认定 base 时 +1, 永不回退; 记录在常驻副本 (永不逐出)。 */
void     search_index_child_count_inc(const char *filepath);

/* 查询子代引用计数 (要求持锁); 副本缺失返回 UINT32_MAX
 * (按"已被引用"最保守处理, 阻止交换)。 */
uint32_t search_index_child_count_get(const char *filepath);

/* reload 后从常驻副本恢复 item 的特征字段 (要求持锁;
 * 返回 FALSE = 副本缺失, 调用方告警) */
gboolean search_index_record_restore(pipe_item_t *item);

/* 查询常驻特征副本 (要求持锁, 只读); 不存在返回 NULL。
 * 供匹配到已逐出 base 时的 reload 前预判: 副本含特征字段/宽高/state,
 * reload 后的正式判定信息源与此相同 (record_restore 亦从副本恢复),
 * 预判结果与重查判定恒一致。 */
const item_feature_record_t *search_index_record_find(const char *filepath);

/* 反压缩放弃的锁内仲裁 (闭环差量, search_index.c 实现): LOSSY 项存在
 * 子代引用 (child_count != 0) 时否决放弃 (强制写 cmp, 保证子代捕获的
 * 解码端一致参考有效), 否则锁内权威化 state = LOSSLESS 并返回 TRUE。
 * 调用方返回 TRUE 后须执行 search_write_fallback_publish (副作用) 并
 * 释放 item->recon_y。 */
gboolean search_write_try_abandon(pipe_item_t *item);

/* 调试辅助: 输出与 best_filepath 匹配的特征值 (16 进制) 与窗口位置
 * (要求持锁; DEBUG_PRINTF=0 时为空操作) */
void     search_index_debug_dump_matched(const pipe_item_t *item,
                                         const char *best_filepath);

/* ============================================================
 *  item_table / 引用计数 / LRU (search_item_table.c)
 * ============================================================ */

int          search_item_table_init(void);
void         search_item_table_cleanup(void);

/* 查表 (要求持锁, 不加引用) */
pipe_item_t *search_item_table_find(const char *filepath);

/* 查表 + 引用++ + 移到 LRU 链头 (要求持锁); 不存在返回 NULL */
pipe_item_t *search_item_table_hold(const char *filepath);

/* item 正常入库: ref_count = 2 (表 + pipeline), 移到 LRU 链头,
 * 计入内存统计; 越过高水位则 LRU 逐出至低水位——锁内只做摘除 (O(条数)),
 * 大块内存销毁移交后台回收线程锁外完成 (要求持锁) */
void         search_item_table_store(pipe_item_t *item);

/* 精确移除单个 item (要求持锁): 释放表持有的引用 (ref_count--),
 * 扣减内存统计。item 本身不销毁 (调用方通过其他引用继续持有)。
 * 供角色交换打回重匹配使用: 先移出表, 重归 search 入库时干净 store,
 * 避免对已在表中的 item 重复 store (ref/内存双计)。 */
void         search_item_table_remove(pipe_item_t *item);

/* 查表并增加引用 (自行加锁; 供 diff 端 take_held_base 回退路径使用)。
 * base 不在表中返回 NULL——reload 打回机制保证正常流程下 diff 到达时
 * base 必已重新入库, NULL 由调用方按现有失败路径降级。 */
pipe_item_t *search_item_table_acquire(const char *filepath);

/* 释放引用, 降为 0 时销毁 (内部自行加锁, 不得持锁调用)。
 * 不在此触发逐出: release 常落在 reload 完成、打回 cur 尚未回到 search
 * 的窗口内, 此刻逐出会抽走刚 reload 的 base → reload 活锁 */
void         search_item_table_release(pipe_item_t *item);

/* ============================================================
 *  reload 打回机制 (search_reload.c)
 * ============================================================ */

int      search_reload_init(void);
void     search_reload_cleanup(void);

/* base 是否在 reload 失败黑名单 (要求持锁) */
gboolean search_reload_base_failed(const char *filepath);

/* cur 打回登记 (要求持锁):
 * 首个触发者将 base 加入 pending 集合并返回 TRUE (调用方随后需依次发送
 * RELOAD_REQ_BASE + RELOAD_REQ_CUR); 后续触发者 (base 正在 reload)
 * 返回 FALSE (只发 CUR 请求)。同时把 cur 标记为 RELOAD_CUR 并计在途数。 */
gboolean search_reload_kick_cur(pipe_item_t *cur, const char *base_filepath);

/* 纯重匹配打回登记 (要求持锁): 把 cur 标记为 RELOAD_CUR 并计在途数,
 * 不涉及任何 base 的 reload (不发 BASE 请求、不动 pending 集合)。
 * 供角色交换使用: 原 base 打回重归 search 重新投票匹配, 以捕获打回
 * 窗口期间新入库的更优 base。调用方随后锁外发送 RELOAD_REQ_CUR。 */
void     search_reload_kick_rematch(pipe_item_t *cur);

/* 向 read 发送 reload 请求 (要求未持锁)。反馈队列容量远大于流水线在途
 * item 总量 (见 RELOAD_QUEUE_LIMIT), push 不会阻塞, 不构成
 * search(消费正向)/read(生产正向) 的环死锁。 */
void     search_reload_send_request(int type, const char *base_filepath,
                                    pipe_item_t *cur);

/* RELOAD_BASE 分支: base 经 read 重读 + decode 回到 search。
 * 成功 → 从"正在 reload"集合移除、恢复特征字段、重新入库, 终止流转;
 * 失败 → 加入黑名单并销毁 item (打回重查的 cur 命中黑名单后视为
 * 未匹配, 自动收敛)。返回 PIPE_STAGE_CONSUMED。 */
int      search_reload_handle_base(pipe_item_t *item);

/* 打回在途 cur 计数-- (要求持锁) */
void     search_reload_inflight_dec(void);

/* 收敛判断: 无未完成 reload 且无在途打回 cur (要求持锁) */
gboolean search_reload_settled(void);

/* ============================================================
 *  变换检测预计算 (search_transform.c)
 * ============================================================ */

/* 遍历 D4 对称群全部 8 个 (rot, flip) 变换 (4 旋转 × {无, 水平翻转};
 * 垂直翻转 = rot=2 + flip=1, 冗余的 12 种枚举已归一化), 变换 base 特征
 * 坐标与 cur 做差投票, 选出最优 (rot, flip, offset)。仅依赖双方特征字段
 * 与 base 宽高, 无需 DCT/像素数据——因此可在 search 阶段预计算, diff 端
 * 直接消费。返回: 最佳 (offset, rot, flip) 的得票数 (0 = 无匹配)。 */
int      search_transform_detect(const pipe_item_t *cur, const pipe_item_t *base,
                                 int *out_rot, int *out_flip,
                                 int16_t *out_ox, int16_t *out_oy);

/* 同 search_transform_detect, 但 base 侧输入取自常驻特征副本 (已逐出
 * base 的 reload 前预判): 检测仅依赖特征字段与宽高, 副本字段与 reload
 * 恢复后的 item 字段逐位相同, 两入口结果恒一致。宽高为 0 (无像素数据)
 * 时调用方应跳过检测 (与 item->image == NULL 的门控语义对应)。 */
int      search_transform_detect_record(const pipe_item_t *cur,
                                        const item_feature_record_t *rec,
                                        int *out_rot, int *out_flip,
                                        int16_t *out_ox, int16_t *out_oy);

#endif /* SEARCH_INTERNAL_H */
