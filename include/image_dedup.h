#ifndef IMAGE_DEDUP_H
#define IMAGE_DEDUP_H

#include <stddef.h>
#include <stdint.h>
#include <glib.h>

/* 项目根目录 (编译时由 Makefile -D 传入) */
#ifndef PROJECT_ROOT_DIR
#define PROJECT_ROOT_DIR "."
#endif

/* 调试打印开关 */
#ifndef DEBUG_PRINTF
#define DEBUG_PRINTF 1
#endif

/* ============================================================
 *  通用类型与常量定义
 * ============================================================ */

#define MAX_PATH_LEN      512
#define FEATURE_DIM       8       /* 特征向量维度 (8 字节 = 64-bit hash) */

/* 每张图提取的特征个数 (config.mk 可调)。
 * 约束: 1..64——特征线性变换参数表 g_lin_k/g_lin_b (feature_common.c)
 * 各备有 64 组 (k,b), 且有 _Static_assert 保证表长 ≥ NUM_FEATURES。
 * 改变该值会改变特征索引/匹配行为, 产出的 cmp 与既有特征索引不兼容,
 * 需重跑压缩。 */
#ifndef NUM_FEATURES
#define NUM_FEATURES      8
#endif
/* 特征窗口大小: 每图按 FEATURE_WIN_SIZE x FEATURE_WIN_SIZE 划窗 (固定值) */
#ifndef FEATURE_WIN_SIZE
#define FEATURE_WIN_SIZE 64
#endif
#define PIPE_QUEUE_LIMIT  256     /* 管道间队列最大深度 */

/* 相似图匹配阈值: 与最相似 base 匹配的特征数达到该值才认为相似。
 * 低于阈值的 cur 不被差量压缩, 作为 base 原样保留。
 * 可取 1..NUM_FEATURES (默认 1 = 保持原行为)。 */
#ifndef SEARCH_MATCH_THRESHOLD
#define SEARCH_MATCH_THRESHOLD  2
#endif

/* 特征量化除数: 提特征时窗口 y 像素先除以该值再量化 (固定值) */
#ifndef QUANT_DIV
#define QUANT_DIV  1
#endif

/* 选择性差量固定参数:
 * SELECTIVE_THRESHOLD_FACTOR: 每像素预估码率阈值 =
 *   orig_jpg_size*8/total_pixels * 该因子;
 * SELECTIVE_ENTROPY_THRESHOLD: 旧熵阈值, 已弃用 (恒取 0.1) */
#ifndef SELECTIVE_THRESHOLD_FACTOR
#define SELECTIVE_THRESHOLD_FACTOR  1
#endif
#ifndef SELECTIVE_ENTROPY_THRESHOLD
#define SELECTIVE_ENTROPY_THRESHOLD  0.1
#endif

/* g_item_table 内存上限 */
#ifndef ITEM_TABLE_MAX_MEMORY
#define ITEM_TABLE_MAX_MEMORY  (64ULL * 1024 * 1024 * 1024)
#endif

/* 特征索引单桶最大长度 (config.mk 可调)。
 * 索引结构: 特征值 → 该值下所有图片的 filepath 列表 ("桶")。投票时对
 * NUM_FEATURES 个特征值各查一次桶并逐条计数, 故单次投票代价正比于桶长。
 * aHash 对亮度缩放不变, 平滑/渐变/背景这类内容在不同图片里只产生少数几种
 * "通用位图" → 某些特征值会被大量无关图片共享 (实测 3000 张子集里最长桶
 * 384 条, 占 13%): 桶长随数据集规模线性增长, 投票退化为 O(N), search 持
 * g_search_mutex 的时间随之线性增长, 并把 diff/write 一起拖慢。
 * 达到上限后**不再向该桶添加图片**: 这类特征值已无区分度 (对桶内每张图
 * 各贡献 1 票均匀噪声), 继续堆积只增代价。先到先得, 结果确定。 */
#ifndef FEATURE_BUCKET_MAX_LEN
#define FEATURE_BUCKET_MAX_LEN  64
#endif

/* LRU 逐出水位 (占内存上限的百分比, config.mk 可调):
 * 占用超过高水位即触发逐出, 逐出到低水位为止 (而非原"一次逐出 50%"的
 * 贴顶锯齿)。高水位留出余量, 使逐出发生时 search 临界区只做 O(条数) 的
 * 摘除; 低水位不宜过低——缓存越小, 被逐出的 base 再次被匹配到时触发的
 * reload 越多 (重读 + 重解码 + cur 整圈打回), 是"缓存命中率 ↔ 内存"的
 * 权衡点。约束: 低水位 < 高水位 (search_item_table.c 有 _Static_assert)。 */
#ifndef ITEM_TABLE_HIGH_WATERMARK_PCT
#define ITEM_TABLE_HIGH_WATERMARK_PCT  90
#endif
#ifndef ITEM_TABLE_LOW_WATERMARK_PCT
#define ITEM_TABLE_LOW_WATERMARK_PCT   50
#endif

/* 差量链最大层数 M (§7.7, config.mk 可调): 未压缩原图 = 第 1 层, 以第 n 层为 base 的
 * 图 = 第 n+1 层。第 M 层的图不得加入特征索引 (不允许再被当作 base,
 * 因此也不必存入 g_item_table)。层数记录只会虚高不会虚低 (write 回退
 * 修正滞后传播), 故 M 始终是链长的硬上界。 */
#ifndef CHAIN_MAX_DEPTH
#define CHAIN_MAX_DEPTH  8
#endif

/* 运行模式 */
typedef enum {
    MODE_COMPRESS = 0,
    MODE_RESTORE  = 1
} run_mode_t;

/* 差量压缩策略模式 (CLI -m 选项, 仅压缩运行时生效):
 *   AUTO  = 动态选择 (默认): 满足无损条件 (恒等变换 + DCT 对齐 + base 非
 *           有损链) 走 DCT_SUB, 否则降级 SIGNED_QUANT——现状行为;
 *   DCT   = 纯 DCT 模式: 仅当满足动态选择时的无损条件才走 DCT_SUB,
 *           否则直接不压缩 (视为未匹配, 按 base 保留), 不降级像素差量;
 *   PIXEL = 纯像素模式: 匹配成功一律走 SIGNED_QUANT 像素差量压缩,
 *           即使满足无损条件也不走 DCT_SUB。
 * 模式只影响 search 预判 (item->state), state 与落盘 diff.flags 一一
 * 对应的既有不变量保持不变, 恢复端按 flags 分派, 不感知此模式。 */
typedef enum {
    COMPRESS_MODE_AUTO  = 0,   /* 动态选择 (默认) */
    COMPRESS_MODE_DCT   = 1,   /* 纯 DCT 模式 */
    COMPRESS_MODE_PIXEL = 2,   /* 纯像素模式 */
} compress_mode_t;

/* 当前压缩策略 (main 解析 CLI 设置, 默认动态选择; pipeline.c 定义) */
extern compress_mode_t g_compress_mode;

/* base 图 JPEG-XL 压缩开关 (CLI --jxl-base, 默认关闭; pipeline.c 定义)。
 * 仅压缩运行时生效: 开启后所有 base 图 (无差量) 在 compress 阶段被
 * JPEG-XL 无损重压缩, write 阶段落盘 .jxl; 反压缩放弃图同样退化为
 * JXL 落盘 —— 该模式下每张图的最终形态只有 .cmp / .jxl 两种。
 * 统计口径: 被压缩的图 (cmp 与 jxl) 一律计入非base (非base压缩率
 * 含 jxl 收益), 只有最终保留原图的才计入 base/base_images.txt。
 * 恢复端按 cmp 头 base_path 的 .jxl 扩展名自动先解码 base 再恢复,
 * 无需任何开关。 */
extern int g_compress_base_jxl;

/* base 图压缩编码 (CLI --base-codec; pipeline.c 定义, 派生并同步
 * g_compress_base_jxl 以控制既有 jxl 分支的爆炸半径)。
 * jpegls 模式: base 图在 search 阶段判定为 base 的时刻 (settle 前,
 * 锁外) 就地完成 JPEG-LS 编码→解码往返 (Near = DELTA_QUANT_DIV - 1),
 * item_table 存放带误差的恢复像素 (闭环: 表项 ⟺ 解码端一致), 编码
 * 位流缓存随 item 到 compress 复用, write 落盘 .jls。子代一律走
 * SIGNED_QUANT 像素域差量 (jls base 视为有损态); 反压缩放弃图保留
 * 原图 (与默认模式一致)。仅支持像素解码方法 (need_pixel_decode=1)。 */
typedef enum {
    BASE_CODEC_NONE   = 0,   /* base 原图保留 (默认) */
    BASE_CODEC_JXL    = 1,   /* base JPEG-XL 无损重压缩 (--jxl-base 等价) */
    BASE_CODEC_JPEGLS = 2,   /* base JPEG-LS 近无损压缩 (Near=DIV-1) */
} base_codec_t;
extern base_codec_t g_base_codec;

/* cmp 文件格式常量 */
#define CMP_MAGIC       "IDED"
#define CMP_MAGIC_LEN   4
#define CMP_VERSION     7          /* v7: 新项目格式, 统一 diff_t */

/* cmp flags 位掩码 (bit0 历史上为 PIXEL_LAYOUT_OPTIMIZED, 功能已移除, 不再使用) */
#define CMP_FLAG_ADAPTIVE_DCT_SUB        0x0002  /* 自适应方法使用了 DCT_SUB 路径 */

/* Compass 方法: 旋转/翻转编码 (bits 2-3: 旋转, bits 4-5: 翻转) */
#define CMP_FLAG_COMPASS_ROT_MASK   0x000C  /* 0/1/2/3 = 顺时针 0°/90°/180°/270° */
#define CMP_FLAG_COMPASS_ROT_SHIFT  2
#define CMP_FLAG_COMPASS_FLIP_MASK  0x0030  /* 0/1 = 无/水平翻转 (垂直翻转 = rot=2 + flip=1) */
#define CMP_FLAG_COMPASS_FLIP_SHIFT 4

/* bit6: kept 数据为 JPEG-LS 三流容器 (KJLS, Near=DELTA_QUANT_DIV-1),
 * 存于 kept_jpeg 槽位; 未置位 = 旧格式自包含 JPEG。仅 SQ 路径使用 */
#define CMP_FLAG_KEPT_JLS           0x0040

/* ============================================================
 *  总方法开关 (替代原来的 FEATURE_METHOD / DIFF_METHOD / COMPRESS_METHOD)
 *
 *  每个总方法自动确定 feature / diff / compress 的具体实现。
 *  新增方法只需在 method_table 中注册即可。
 * ============================================================ */

/* 方法 ID 定义
 * 注意: ID 编号与历史版本一致 (旧实验方法已删除, 其编号不复用),
 * 已产出的 .cmp 文件按此 ID 分发恢复。 */
#define METHOD_IMDEDUP           3   /* DCT块去重 + zstd */
#define METHOD_COMPASS          10   /* 旋转/翻转自适应: 特征投票检测变换, 再走 adaptive 双路径 */
#define METHOD_LOCALFEAT        11   /* 局部特征基线 (XFeat/SIFT): 在线提特征 + 向量索引检索,
                                      * 差量/压缩/恢复复用 compass 全链路 */

#ifndef METHOD
#define METHOD  METHOD_COMPASS
#endif

/* DELTA_QUANT 差量量化因子 (diff /= DELTA_QUANT_DIV 后再做熵值分类) */
#ifndef DELTA_QUANT_DIV
#define DELTA_QUANT_DIV 1
#endif

/* ============================================================
 *  方法注册表 (函数指针类型)
 * ============================================================ */

/* 前向声明 */
typedef struct pipe_item_s pipe_item_t;
typedef struct image_s image_t;
typedef struct dct_coeff_s dct_coeff_t;
typedef struct feature_s feature_t;
typedef struct pipe_queue_s pipe_queue_t;   /* 有界异步队列 (定义于 pipeline.c, 带背压) */

/* ---- Feature 函数指针 ---- */
typedef int  (*feature_init_fn)(void);
typedef void (*feature_cleanup_fn)(void);
typedef int  (*feature_process_fn)(pipe_item_t *item);

/* ---- 外部匹配结果 (METHOD_LOCALFEAT) ----
 * 语义与 compass 的 trans_* 一致: cur 坐标 + (ox,oy) = base 坐标。
 * valid=1 时 settle 直接消费, 不再走 search_transform_detect。 */
typedef struct {
    int valid;
    int votes;
    int rot;
    int flip;
    int ox;
    int oy;
} lf_match_t;

/* 外部匹配器 (feature 侧提特征, search 侧检索); 返回票数, 0 = 未命中。
 * 必须在 g_search_mutex 之外调用。 */
typedef int (*match_fn_t)(pipe_item_t *item, char *best_filepath,
                          size_t best_size, lf_match_t *out);

/* ---- Diff 函数指针 ---- */
typedef int  (*diff_init_fn)(void);
typedef void (*diff_cleanup_fn)(void);
typedef int  (*diff_process_fn)(pipe_item_t *item);

/* ---- Compress 函数指针 ---- */
typedef int  (*compress_init_fn)(void);
typedef void (*compress_cleanup_fn)(void);
typedef int  (*compress_process_fn)(pipe_item_t *item);

/* 方法描述结构 */
typedef struct {
    int              method_id;        /* METHOD_xxx */
    const char      *name;             /* 方法名称字符串 */
    const char      *description;      /* 方法描述 */

    /* Feature 子方法 */
    feature_init_fn     feat_init;
    feature_cleanup_fn  feat_cleanup;
    feature_process_fn  feat_process;
    int                 need_pixel_decode;  /* feature 是否需要像素数据 */

    /* Diff 子方法 */
    diff_init_fn        diff_init;
    diff_cleanup_fn     diff_cleanup;
    diff_process_fn     diff_process;
    int                 diff_need_pixel;    /* diff 是否需要像素数据 */
    int                 diff_need_dct;      /* diff 是否需要 DCT 数据 */

    /* Compress 子方法 */
    compress_init_fn    comp_init;
    compress_cleanup_fn comp_cleanup;
    compress_process_fn comp_process;

    /* 外部匹配器 (METHOD_LOCALFEAT): 非空时 search 用它替代哈希投票,
     * 且必须在持锁前调用。feature/match 均由 worker 承担。 */
    match_fn_t          match_fn;
    /* 像素解码是否需要三平面 (RGB 来源): 1 = 解码 Cb/Cr (y_only=0),
     * 供局部特征把 YCbCr 转 RGB。compass 恒为 0 (仅 Y, 省 IDCT)。 */
    int                 need_rgb_decode;

    /* 压缩器 ID (写入 cmp 文件, 用于恢复时选择解压算法) */
    int                 compress_method_id;
} method_desc_t;

/* 获取当前方法描述 (由 method_registry.c 提供) */
const method_desc_t *method_get_current(void);

/* 根据 method_id 获取方法描述 */
const method_desc_t *method_get_by_id(int method_id);

/* ============================================================
 *  调试打印宏
 * ============================================================ */

#if DEBUG_PRINTF
#define DPRINTF(...) do { printf(__VA_ARGS__); } while(0)
#else
#define DPRINTF(...) do { ((void)0); } while(0)
#endif

#include "common/exp_stats.h"

/* ============================================================
 *  数据结构定义
 * ============================================================ */

/* JPEG 图像数据结构 (YCbCr 4:2:0 平面格式) */
struct image_s {
    uint8_t *data;          /* YCbCr 像素数据:
                               y_only=1 时仅 Y 平面 [height * width];
                               y_only=0 时三平面连续存储:
                               Y  [height * width]
                               Cb [chroma_height * chroma_width]
                               Cr [chroma_height * chroma_width] */
    int      width;
    int      height;
    int      chroma_width;
    int      chroma_height;
    uint8_t  y_only;        /* 1 = 仅亮度平面 (色度不解码, 像素差量已废除色度) */
};

/* DCT 系数数据结构 */
struct dct_coeff_s {
    int16_t *coeffs[3];    /* [comp][block_row * blocks_per_row * 64 + block_col * 64] */
    int      blocks_w[3];
    int      blocks_h[3];
};

/* 特征向量 */
struct feature_s {
    uint8_t vector[FEATURE_DIM];
};

/* ---- 统一的 diff_t (不再条件编译) ---- */
typedef struct {
    /* 通用差量数据 (像素域 / DCT域 / 选择性像素 均使用) */
    uint8_t *y_diff;        /* Y 分量差量数据 */
    size_t   y_diff_len;
    uint8_t *cb_diff;       /* Cb 分量差量数据 */
    size_t   cb_diff_len;
    uint8_t *cr_diff;       /* Cr 分量差量数据 */
    size_t   cr_diff_len;

    /* 选择性差量额外数据 (compass SIGNED_QUANT 路径使用,
     * 其他路径这些字段为 NULL/0) */
    uint8_t *kept_bitmap;   /* 位图: 1=该 DCT 块保留原样 (kept_jpeg 原样保存), 0=走像素差量 */
    size_t   kept_bitmap_len;
    uint8_t *kept_jpeg;     /* 保留区域数据: 旧格式 = DCT 块 JPEG 编码;
                             * CMP_FLAG_KEPT_JLS 置位时 = KJLS 容器
                             * (JPEG-LS 三流, 见 jpegls_codec.h) */
    size_t   kept_jpeg_len;
    uint8_t *kept_jls;      /* [diff 阶段 KJLS 产码缓存] 编码→解码往返的
                             * 位流 (diff 产, compress 消费后转移至
                             * kept_jpeg 槽位; 与 jls_bitstream 同款
                             * 产码前移模式) */
    size_t   kept_jls_len;
    int      bmp_cols[3];   /* 各分量块网格列数 (ceil(像素宽/8), 每块 8x8 像素) */
    int      bmp_rows[3];   /* 各分量块网格行数 */
    int      kept_count;    /* 保留块总数 */

    /* DCT残差: 像素差量区域的 原始DCT XOR 模拟DCT (保留区域填0)
     * 用于实现无损恢复 (PIXEL_SELECTIVE / PIXEL_ENTROPY 使用,
     * 其他方法这些字段为 NULL/0) */
    int16_t *y_dct_res;
    size_t   y_dct_res_len;
    int16_t *cb_dct_res;
    size_t   cb_dct_res_len;
    int16_t *cr_dct_res;
    size_t   cr_dct_res_len;

    /* IMDEDUP 额外数据 (其他方法这些字段为 NULL/0) */
    uint8_t *commands;       /* 指令流数据 */
    size_t   commands_len;
    uint8_t *unique_bitmap;  /* 位图: 1=该块是unique */
    size_t   unique_bitmap_len;
    uint8_t *unique_jpeg;    /* 非重复DCT块的JPEG编码 */
    size_t   unique_jpeg_len;

    /* 裁剪偏移 */
    int16_t  offset_x;
    int16_t  offset_y;
    uint16_t flags;          /* CMP_FLAG_xxx 位掩码 */

    /* 压缩后数据 */
    uint8_t *compressed;
    size_t   compressed_len;
} diff_t;

/* 图片压缩状态 (二态 = 链纯度)。
 * search 阶段预判, write 阶段权威化: 预判有损但反压缩放弃 (或无差量)
 * → 权威化为 ITEM_LOSSLESS (原图保留同样是纯无损链)。原图保留与无损
 * 差量 (DCT_SUB) 统一为 ITEM_LOSSLESS: state 即链纯度,
 * state == ITEM_LOSSLESS ⟺ 该图处于纯无损链 (可承诺字节级恢复),
 * 链规则 ("DCT_SUB 只以无损为 base") 判定用 state != ITEM_LOSSY;
 * "是否 base 图 (无差量)" 由 match_filepath / diff.compressed 区分,
 * 不再占用 state。数值序 LOSSLESS(0) < LOSSY(1), 供候选比较"小者优"。 */
typedef enum {
    ITEM_LOSSLESS = 0,   /* 无损: 原图保留 或 无损差量 DCT_SUB (纯无损链) */
    ITEM_LOSSY    = 1,   /* 有损: SIGNED_QUANT/旋转翻转 或 base 链有损 */
} item_state_t;

/* 管道中传递的条目 */
struct pipe_item_s {
    char      filepath[MAX_PATH_LEN];
    char      rel_path[MAX_PATH_LEN];   /* 相对 input_dir 的路径 (含子目录+文件名), 供保留目录结构输出 */
    uint8_t  *raw_data;
    size_t    raw_size;
    image_t  *image;
    dct_coeff_t *dct;

    /* 线性变换选择候选集 (feature 阶段产出, select 阶段消费后释放并置 NULL) */
    uint64_t *candidates;
    int       cand_count;      /* 候选数量 (小图/失败时 0) */
    int       cand_scan_w;     /* 候选网格宽 (坐标换算用) */
    int       cand_scan_h;     /* 候选网格高 */
    int       cand_col_major;  /* 1=列主序 (window), 0=行主序 (imdedup) */

    feature_t features[NUM_FEATURES];
    int16_t   feat_x[NUM_FEATURES];
    int16_t   feat_y[NUM_FEATURES];
    char      match_filepath[MAX_PATH_LEN];
    diff_t    diff;
    char      output_path[MAX_PATH_LEN];
    const char *output_dir;
    uint8_t  *jpeg_head;
    size_t    jpeg_head_len;
    size_t    orig_jpg_size;
    /* LRU 链节点 (search_item_table.c 的 g_lru 维护): 在 g_item_table
     * 中 ⟺ 非空。store/hold 移到链头 (链头 = 最近访问), 逐出/remove
     * O(1) 摘链; item 销毁前必须已摘链 (value_destroy 兜底防御)。 */
    GList    *lru_link;
    /* 入表时的内存估算缓存 (store 时 pipe_item_estimate_memory 一次):
     * image/dct/jpeg_head 在表期间不可变, 逐出/remove 直接扣减不重算 */
    size_t    est_mem;
    gint      ref_count;
    int       reload_state;    /* reload_state_t: reload 打回机制状态 */

    /* 亮度分量量化表总和 (dct_decode 阶段从 header 采集)。
     * 总和越大 = 量化越狠 = 质量越低。search 阶段用于 base 优选:
     * 并列候选 tie-break 与 base/cur 角色交换的"高质量"比较。 */
    uint64_t  lum_quant_sum;

    /* Y 像素面积 (SOF 宽×高, dct_decode 阶段从 header 采集)。
     * search base 优选的尺寸 tie-break 依据; 与 lum_quant_sum 同款
     * 预采集, 不解码像素的方法 (IMDEDUP) 也获得非零值, 不依赖 image。 */
    uint64_t  pixel_count;

    /* JPEG 分量数 (dct_decode 阶段从 cinfo 采集): 1=灰度, 3=YCbCr。
     * 解码时已知的事实随 item 传播 (§7.3 预计算同款思想), 下游
     * diff/compress 直接消费, 不重复解析 head。 */
    uint8_t   ncomp;

    /* search 匹配成功时持有的 base 引用 (ref_count 已++, 防止 diff 前
     * 被 LRU 逐出), 由 diff 阶段经 pipe_search_take_held_base 消费 */
    struct pipe_item_s *held_base;

    /* compass 变换检测: search 阶段预计算, diff 阶段直接消费。
     * 约定: match_filepath 非空时有效 (未匹配/votes 不足时 match 被清空)。
     * 检测输入 (双方特征字段) 在 search/diff 两时刻相同且只读, 预计算无损。 */
    int8_t   trans_rot;      /* 0/1/2/3 = 顺时针 0°/90°/180°/270° */
    int8_t   trans_flip;     /* 0=无, 1=水平 (垂直翻转 = rot=2 + flip=1) */
    int16_t  trans_ox;       /* base_t - cur 像素偏移 */
    int16_t  trans_oy;

    /* METHOD_LOCALFEAT: search 阶段由外部匹配器填写的匹配结论
     * (valid=1 时 settle 直接消费, 不再走哈希投票/变换检测)。 */
    lf_match_t lf_match;
    int        lf_nkp;       /* feature 阶段提得的关键点数 (仅日志/统计) */

    /* 压缩状态 (二态 = 链纯度): search 阶段预判, write 阶段权威化
     * (预判有损但反压缩放弃/无差量 → ITEM_LOSSLESS)。统计在 write
     * 计数 (权威口径); 链规则判定用 state != ITEM_LOSSY
     * (见 item_state_t 注释)。g_feat_records 存的是 search 预判态,
     * 供 reload 恢复: 预判与实际的偏差只会是"更无损"
     * (LOSSY→LOSSLESS), 链判定不受影响。 */
    item_state_t state;

    /* 差量链层数 (§7.7): 未压缩 = 第 1 层, 以第 n 层为 base = 第 n+1 层。
     * search 阶段赋值 (base 层数+1), 第 M 层不入特征索引/item_table;
     * write 阶段权威化: 放弃压缩 → 1, base 回退为未压缩 → 2。
     * 修正只改小、不回溯传播, 记录值 ≥ 真实值, M 仍为链长硬上界。 */
    int       chain_depth;

    /* 角色交换重注入标记 (§7.9): 本 item 作为未压缩 base 完成过一次
     * write 后, 因交换被转为差量项重走 diff/compress/write。
     * write 端据此做统计净额修正 (撤销首次 base 计入, 按最终形态重计),
     * 避免同一张图被重复计数。 */
    uint8_t   swapped_recompress;

    /* --jxl-base: compress 阶段为 base 图 (无差量) 产出的 JPEG-XL 产物
     * (diff.compressed 存 JXL 字节, output_path 已置 .jxl 扩展名)。
     * write 阶段据此走 .jxl 落盘分支 (与 cmp 落盘区分), 统计按非base
     * 口径 (被压缩图不计为 base)。每次流转由 compress 阶段权威化清零,
     * 防角色交换重注入项残留。 */
    uint8_t   base_jxl;

    /* --base-codec jpegls: 本图已按 JPEG-LS base 处理 (search 阶段
     * settle 前的往返成功): image->data 已替换为 .jls 解码端一致恢复
     * Y 像素, state=LOSSY, 常驻特征副本记录 base_jpegls (reload 重建
     * 与角色交换安全门依据)。jls_bitstream 为往返产出的 .jls 容器
     * (g_malloc), compress 阶段转移给 diff.compressed (避免二次编码,
     * 保证产物与表内恢复像素逐位对应); 往返失败两者皆空 → 原图保留。
     * 角色交换禁止交换出 base_jpegls 项 (其 image=恢复像素 与 dct=原
     * 系数构成双参考, 见 settle_matched_locked 安全门)。 */
    uint8_t   base_jpegls;
    uint8_t  *jls_bitstream;     /* JPLS 容器位流 (g_malloc; compress 转移) */
    size_t    jls_bitstream_len;

    /* 解码端一致 Y 重建 (闭环差量): 仅 LOSSY 差量项 (SIGNED_QUANT 路径)
     * 非空, diff 阶段以「base 的解码端一致像素」为参考算完差量后, 用恢复
     * 端同一批函数回放生成。生命周期: write 成功 → 与原图交换 (image->data
     * 指向重建, 原图释放); write 放弃 → 释放重建保留原图。malloc 分配
     * (与 image.c 同分配器, 供交换), pipe_item_destroy 兜底释放。 */
    uint8_t  *recon_y;

    /* diff 参考捕获 (search probe 锁内捕获, diff 阶段只读消费):
     * base 的解码端一致 Y 平面 (base->recon_y 或 base->image->data)。
     * 指向 base 的缓冲, 有效性由 held_base 引用 (防逐出) + 子代计数门控
     * (防放弃时释放重建) 保证, 仅在本 item 的 diff 期间消费。 */
    const uint8_t *base_ref_y;
};

/* search 探测结论 (合并 search+diff 线程使用, pipe_search_probe 返回) */
typedef enum {
    SEARCH_PROBE_SETTLED   = 0,   /* 已入库 (未匹配/否决/交换等), 无需差量 */
    SEARCH_PROBE_NEED_DIFF = 2,   /* 差量路径: held_base/base_ref_y/state 已就绪 */
    SEARCH_PROBE_CONSUMED  = 1,   /* 所有权已转移 (打回/reload 终点),
                                   * 数值与 PIPE_STAGE_CONSUMED 一致 */
    SEARCH_PROBE_NEED_SETTLE = 3  /* 已判为 base 但未入库: 调用方锁外执行
                                   * JPEG-LS base 往返 (仅 jpegls 模式;
                                   * 其他模式为直接入库) 后锁内 settle。
                                   * 保证子代 probe 时 base 必已完成往返
                                   * (表项 ⟺ 解码端一致, 单线程有序性) */
} search_probe_result_t;

/* ============================================================
 *  Reload 打回机制 (base 被 LRU 逐出后, 打回流水线头部重载)
 *
 *  search 发现匹配的 base 不在 g_item_table 时:
 *    - 首个触发者: 发 BASE 请求 (base 路径), 并把自己作为 CUR 请求打回
 *    - 后续触发者 (base 正在 reload): 只把自己作为 CUR 请求打回
 *  打回的 cur 重走流水线, 到 search 重新查索引; base 未完成则再次打回,
 *  完成则正常入库。BASE/CUR 在 decode/feature/select 阶段透传
 *  (跳过重复读取/解码/特征计算), RELOAD_BASE 到 search 重新入库后终止。
 * ============================================================ */

typedef enum {
    RELOAD_NONE = 0,   /* 正常首次流经 */
    RELOAD_BASE,       /* 被 reload 的 base: read 重读文件, search 重新入库后终止 */
    RELOAD_CUR         /* 被打回的 cur: 重走流水线 (read/decode/feature/select 透传),
                        * 到 search 重新查索引; base 未完成则再次打回 */
} reload_state_t;

/* pipe 阶段 process 返回值: item 所有权已被本阶段转移 (打回 / 重载入库终止),
 * 调用方不得 push 下游也不得释放 */
#define PIPE_STAGE_CONSUMED  1

/* reload 请求类型 (search → read 的反馈队列元素) */
typedef enum {
    RELOAD_REQ_BASE = 0,   /* base 重载请求: base_filepath 有效, cur = NULL */
    RELOAD_REQ_CUR         /* cur 打回请求: cur 有效, 重新走流水线后重查 */
} reload_req_type_t;

/* reload 请求 (search → read)。base 与 cur 分开发送:
 * 首个触发者先发 BASE 请求 (带路径) 再发 CUR 请求 (带 item),
 * FIFO 保证 base 先被 read 处理、先于 cur 到达 search */
typedef struct {
    int          type;         /* reload_req_type_t */
    char         base_filepath[MAX_PATH_LEN];  /* RELOAD_REQ_BASE: base 路径 */
    pipe_item_t *cur;          /* RELOAD_REQ_CUR: 打回的 cur (所有权转移给 read) */
} reload_request_t;

/* 特殊队列元素 (取静态变量地址, 不会与 item 指针冲突) */
extern const intptr_t g_reload_drain_mark_value;
#define RELOAD_DRAIN_MARK ((gpointer)&g_reload_drain_mark_value)  /* read→…→search: 正常路径耗尽 */
extern const intptr_t g_reload_end_token_value;
#define RELOAD_END_TOKEN  ((gpointer)&g_reload_end_token_value)   /* search→read: 允许收尾 */

/* reload 反馈队列容量。
 *
 * 内存说明: CUR 请求中的 cur 指向完整 item (image+DCT, MB 级), 但打回
 * 不复制数据——item 从正向队列挪到本队列, 总量守恒。系统在途 item 总量
 * 受 queues[1] 入口背压 (8 队列 × PIPE_QUEUE_LIMIT + 8 线程 ≈ 2056) 约束,
 * 故本队列中的 item 峰值 ≤ 2056, 与正常流水线满载缓冲同量级, 不会额外
 * 增长。BASE 请求仅含路径 (~530B)。
 *
 * 容量取 4096 > 2057 的作用是防死锁保险: 若 search push 阻塞, 它不再
 * 消费输入队列, 正向链堵死 → read 堵在 push → 无法消费本队列 → 环死锁。
 * 容量大于在途上界可保证 push 永不阻塞。 */
#define RELOAD_QUEUE_LIMIT  (16 * PIPE_QUEUE_LIMIT)

/* search → read 的 reload 反馈队列 (有界), 定义于 pipeline.c */
extern pipe_queue_t *g_reload_feedback_queue;

/* ============================================================
 *  Pipeline 框架
 * ============================================================ */

typedef int (*pipe_func_t)(pipe_item_t *item);

/* 有界异步队列 (背压): 队列满时生产者阻塞等待有空间 */
struct pipe_queue_s {
    GAsyncQueue *q;
    GMutex       mutex;
    GCond        not_full;
    gint         size;
    gint         capacity;   /* 队列容量 (默认 PIPE_QUEUE_LIMIT, reload 反馈队列更大) */
};

pipe_queue_t *pipe_queue_new(gint capacity);
void pipe_queue_push(pipe_queue_t *pq, gpointer data);
gpointer pipe_queue_pop(pipe_queue_t *pq);
gpointer pipe_queue_try_pop(pipe_queue_t *pq);   /* 空时返回 NULL, 同步维护 size */
void pipe_queue_free(pipe_queue_t *pq);

/* 流水线结束哨兵 */
#define PIPELINE_SENTINEL  ((gpointer)(&g_pipeline_sentinel_value))
extern const intptr_t g_pipeline_sentinel_value;

typedef struct {
    const char      *name;
    pipe_func_t      process;
    GThreadFunc      thread_func;   /* NULL = 用默认 stage_thread_func */
} pipe_stage_t;

typedef struct {
    pipe_stage_t *stages;
    int           count;
    const char   *input_dir;
    const char   *output_dir;
    struct pipe_queue_s **queues;   /* 有界异步队列数组 (count+1 个, 带背压) */
    GThread      **threads;
    gboolean      error_flag;
} pipeline_t;

/* 阶段线程参数 (stage_thread_func / 自定义 thread_func 通用) */
typedef struct {
    pipeline_t *pl;
    int         stage_idx;
} pipe_thread_arg_t;

pipe_item_t *pipe_item_create(void);
void pipe_item_destroy(pipe_item_t *item);
pipeline_t *pipeline_create(const char *input_dir, const char *output_dir);
int pipeline_run(pipeline_t *pl);
void pipeline_destroy(pipeline_t *pl);

/* ============================================================
 *  Pipe 阶段函数声明
 * ============================================================ */

/* Pipe 1: read (自定义线程: 从路径队列/reload 请求队列取目标, reload 优先) */
gpointer pipe_read_stage_thread(gpointer arg);
int pipe_read_init(const char *input_dir);
void pipe_read_cleanup(void);

/* Pipe 2/3: decode (拆为 dct_decode + pixel_decode 两 pipe) */
int pipe_decode_dct_process(pipe_item_t *item);
int pipe_decode_pixel_process(pipe_item_t *item);
int pipe_decode_init(void);
void pipe_decode_cleanup(void);

/* Pipe 3: feature (通过方法注册表分发; 只产出 candidates, 不做线性变换) */
int pipe_feature_process(pipe_item_t *item);
int pipe_feature_init(void);
void pipe_feature_cleanup(void);

/* Pipe 4: select (统一线性变换 + 特征选择, 消费 item->candidates) */
int pipe_select_process(pipe_item_t *item);
int pipe_select_init(void);
void pipe_select_cleanup(void);

/* Pipe 5+6 合并: search + diff (自定义线程: 处理 reload 打回, 收尾同步
 * read; 常规项在锁内 probe → 锁外 diff → 锁内 commit, 消除 search/diff
 * 两个 stage 队列间的开环窗口) */
gpointer pipe_search_stage_thread(gpointer arg);
/* rematch_out: 角色交换 (§7.9) 产生的重匹配项 (被取代的原 base, 已置
 * RELOAD_CUR), 所有权交还调用方锁外发送 RELOAD_REQ_CUR 打回流水线
 * 头部——不持 g_search_mutex 做队列操作。无交换时置 NULL。
 * 返回 search_probe_result_t: SETTLED (已入库) / NEED_DIFF (差量路径
 * 就绪, 由合并线程执行 pipe_diff_process + 锁内 commit) /
 * NEED_SETTLE (已判为 base, 由合并线程经 pipe_search_settle_base
 * 锁外 JPEG-LS 往返后锁内 settle) / CONSUMED。 */
search_probe_result_t pipe_search_probe(pipe_item_t *item,
                                        pipe_item_t **reinjected_out);
/* NEED_SETTLE 的配套入库: 锁外执行 --base-codec jpegls 的 base 往返
 * (编码→解码, item_table 替换为解码端一致恢复像素并缓存 .jls 位流;
 * 非 jpegls 模式为空操作), 随后锁内 settle (publish + store)。
 * 单线程有序性保证任何子代 probe 时 base 必已完成往返——结构性消除
 * "子代把未处理 base 当参考"的竞态。 */
void pipe_search_settle_base(pipe_item_t *item);
int pipe_search_init(void);
void pipe_search_cleanup(void);
pipe_item_t *pipe_search_get_item(const char *filepath);
pipe_item_t *pipe_search_take_held_base(pipe_item_t *cur);
void pipe_search_put_item(pipe_item_t *item);

/* Pipe 7: diff (通过方法注册表分发) */
int pipe_diff_process(pipe_item_t *item);
int pipe_diff_init(void);
void pipe_diff_cleanup(void);

/* Pipe 8: compress (通过方法注册表分发) */
int pipe_compress_process(pipe_item_t *item);
int pipe_compress_init(void);
void pipe_compress_cleanup(void);

/* Pipe 9: write */
int pipe_write_process(pipe_item_t *item, const char *output_dir);
int pipe_write_init(void);
void pipe_write_cleanup(void);

/* 差量链 write 阶段回调 (§7.7, search 模块实现, 内部自行加锁):
 * fallback_publish: 放弃压缩 → 层数权威化为 1; 原第 M 层者 (search 阶段
 *   未入索引/未入表) 以第 1 层身份补入特征索引 + 常驻副本 + g_item_table;
 * fix_depth: base 回退为未压缩 (其 cmp 不存在) → 层数权威化为 depth (2)。 */
void search_write_fallback_publish(pipe_item_t *item);
void search_write_fix_depth(pipe_item_t *item, int depth);

/* 反压缩放弃的锁内仲裁 (search_index.c 实现, 内部自行加锁):
 * 返回 TRUE = 允许放弃 (state 已权威化 LOSSLESS, 调用方须随后执行
 * fallback_publish 并释放 recon_y); FALSE = 子代引用重建参考, 强制写 cmp */
gboolean search_write_try_abandon(pipe_item_t *item);

/* ============================================================
 *  辅助工具
 * ============================================================ */

image_t *image_create(int width, int height, int chroma_width, int chroma_height);
image_t *image_create_y(int width, int height, int chroma_width, int chroma_height);
void image_destroy(image_t *img);
/* 用新的 Y 平面替换图像亮度 (接管 new_y 所有权; 内部区分 y_only 单平面与
 * YCbCr 三平面布局)。write 的重建像素交换 / reload 的恢复像素替换共用。 */
void image_replace_y(image_t *img, uint8_t *new_y);
dct_coeff_t *dct_coeff_create(const int blocks_w[3], const int blocks_h[3]);
void dct_coeff_destroy(dct_coeff_t *dct);
gboolean feature_equal(const feature_t *a, const feature_t *b);
guint feature_hash(const feature_t *f);
int ensure_dir_exists(const char *dir_path);
const char *get_filename_from_path(const char *path);

/* ============================================================
 *  恢复模式
 * ============================================================ */

/* pipeline 全局目录 (pipeline_run 赋值)。write 阶段按 input_dir 剥离
 * base 的 rel_path、按 output_dir 定位 base 的 cmp 落盘路径,
 * 用于 cmp 头中 base_path 的形态改写 (rewrite_base_path_to_cmp) */
extern const char *g_pipeline_input_dir;
extern const char *g_pipeline_output_dir;

int restore_run(const char *input_dir, const char *output_dir);

/* 顶层 .jxl 恢复 (--jxl-base 模式的 base 图): JXL 解码还原原始 JPEG
 * 字节流 (与原图逐字节一致) 并按 rel 落盘 (<output_dir>/<rel 去 .jxl
 * 加 .jpg>, 自动创建父目录)。恢复主流程与 bench_restore 的 jxl 计时
 * 路径共用。返回 0 成功, -1 失败。 */
int restore_jxl_entry(const char *jxl_path, const char *rel,
                      const char *output_dir);

/* 顶层 .jls 恢复 (--base-codec jpegls 模式的 base 图): 三平面 CharLS
 * 解码, 用容器内保存的原 JPEG head 重编码 jpg 落盘 (<output_dir>/<rel
 * 去 .jls 加 .jpg>)。返回 0 成功, -1 失败。 */
int restore_jls_entry(const char *jls_path, const char *rel,
                      const char *output_dir);

/* 取单张 cmp 的解码端一致 Y 平面 (闭环差量: reload 重建用)。
 * 以独立 run 语义恢复 cmp_path (链上 base 递归内存重建, 不落盘任何
 * jpg), 成功后拷出重建像素的 Y 平面 (w*h 字节, malloc 分配, 调用方
 * free)。input_dir 用于推导链上 base 的相对路径 (剥离前缀语义同
 * restore_run 的输入根)。失败返回 -1 (out_y 不写入)。
 * 仅压缩端合并 search+diff 线程串行调用 (内部改写 restore.c 的 run
 * 全局, 非线程安全); 恢复模式 (restore_run) 与本函数互斥使用。 */
int restore_cmp_y_plane(const char *cmp_path, const char *input_dir,
                        uint8_t **out_y, int *out_w, int *out_h);

/* bench_abs_delta 统计钩子 (restore.c 定义, 默认 NULL): 非空时每个顶层
 * 恢复请求成功后回调一次, 传参为重编码前的内存还原产物与 rel 路径。
 * 开 g_restore_decode_top_pixels 时 DCT 产物 (compass DCT_SUB /
 * imdedup) 已由恢复端 IDCT 补齐, img 恒为真实还原像素 (dct 亦可能非空,
 * 仅作补充信息); 未开像素口径时 DCT_SUB 路径 img 为 NULL。钩子只读,
 * 不取得所有权。 */
extern void (*restore_stats_hook)(const char *rel_path, const image_t *img,
                                  const dct_coeff_t *dct);

/* 顶层恢复图 JPEG 编码落盘开关 (restore.c 定义, 默认 1 = 常规恢复语义;
 * bench_abs_delta 置 0: 顶层恢复只产出内存像素供统计, 跳过重编码与
 * 落盘——统计口径本就是重编码前像素, 编码写盘纯属开销) */
extern int g_restore_write_top;

/* bench 统一时延口径 "恢复 = 解码出像素" 的开关 (restore.c 定义,
 * 默认 0 = 常规恢复语义)。置 1 后, 顶层恢复产物为 DCT 的方法
 * (imdedup, 以及 compass 的 DCT_SUB 路径) 先 IDCT 解码出像素, 并把
 * 像素产出时刻写入 g_restore_pixel_ready_ms —— bench 的时延样本止于
 * 该时刻 (编码/落盘只为 iqa 产出恢复 jpg, 不计入恢复时延); compass
 * DCT_SUB 的像素同时交给 restore_stats_hook 供 |Δ|/iqa 实测。 */
extern int    g_restore_decode_top_pixels;

/* 最近一次顶层恢复的 "像素产出" 时刻 (CLOCK_MONOTONIC, ms;
 * 0 = 本次恢复未做 DCT→像素解码, bench 应以恢复返回时刻计时) */
extern double g_restore_pixel_ready_ms;

/* cmp 数据解析结构 (统一, 供恢复模式使用) */
typedef struct {
    uint16_t version;
    uint16_t diff_method;       /* 原始 METHOD ID, 用于分发恢复函数 */
    uint16_t compress_method;
    char     base_path[MAX_PATH_LEN];
    uint8_t *jpeg_head;
    size_t   jpeg_head_len;
    uint8_t  ncomp;             /* head 分量数 (解析时采集): 1=灰度, 3=YCbCr */
    int      cur_blocks_w[3];
    int      cur_blocks_h[3];
    int16_t  offset_x;
    int16_t  offset_y;
    uint16_t flags;
    /* 通用差量压缩数据 */
    uint8_t *y_comp;      size_t y_comp_len;
    uint8_t *cb_comp;     size_t cb_comp_len;
    uint8_t *cr_comp;     size_t cr_comp_len;
    /* 选择性差量额外数据 */
    uint8_t *kept_bitmap;  size_t kept_bitmap_len;
    uint8_t *kept_jpeg;    size_t kept_jpeg_len;
    uint8_t *y_dct_res_comp;   size_t y_dct_res_comp_len;
    uint8_t *cb_dct_res_comp;  size_t cb_dct_res_comp_len;
    uint8_t *cr_dct_res_comp;  size_t cr_dct_res_comp_len;
    /* IMDEDUP 额外数据 */
    uint8_t *cmds_comp;    size_t cmds_comp_len;
    uint8_t *unique_jpeg_data; size_t unique_jpeg_len;
} cmp_data_t;

int  cmp_parse(const char *cmp_path, cmp_data_t *cmp);
void cmp_data_free(cmp_data_t *cmp);

#endif /* IMAGE_DEDUP_H */
