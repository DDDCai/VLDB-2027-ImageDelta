# ============================================================
#  实验配置文件: 所有需要调整的参数集中在这里, 调参只改本文件
#  - Makefile 自动 include 本文件, 不要再改 Makefile 本身
#  - 命令行 `make VAR=value` 仍可临时覆盖这里的值
# ============================================================

# 总方法开关 (替代原来的 FEATURE_METHOD / DIFF_METHOD / COMPRESS_METHOD)
# 可选值:
#   3  = METHOD_IMDEDUP          (DCT块去重 + zstd)
#   10 = METHOD_COMPASS          (旋转/翻转自适应: 特征投票检测变换,
#                                 再走 adaptive 双路径 DCT_SUB/SIGNED_QUANT)
# 注意: ID 编号与历史版本一致, 其余旧实验方法已删除。
METHOD ?= 10

# 每张图提取的特征个数 (1..32, 见 image_dedup.h 注释; 改变后需重跑压缩)
NUM_FEATURES ?= 32

# 差量链最大层数 M (§7.7): 未压缩 = 第 1 层, 以第 n 层为 base = 第 n+1 层;
# 第 M 层的图不入特征索引 (不允许再被当作 base)
CHAIN_MAX_DEPTH ?= 8

# 选择性差量: 像素差量量化除数 (diff 阶段除, restore 阶段乘回)
DELTA_QUANT_DIV ?= 10

# 特征索引单桶最大长度: 桶 = 同一特征值下的图片列表。达到上限后不再向
# 该桶添加图片 (该特征值已被大量图片共享, 无区分度)。它直接决定单次
# 投票的代价上界 = NUM_FEATURES × 该值, 从而决定 search 持锁时长
# (以及 diff/write 的等锁时长)。调小 = 更快, 但同值候选变少 (极端情况下
# 依赖该特征值凑够票数的匹配会消失, 压缩率可能略降)。
FEATURE_BUCKET_MAX_LEN ?= 64

# g_item_table LRU 逐出水位 (占内存上限的百分比):
#   高水位 = 触发逐出的阈值; 低水位 = 逐出目标 (逐到该水位为止)。
# 高水位留余量避免"贴顶锯齿"; 低水位越低 → 常驻缓存越小 → 被逐出的 base
# 再次被匹配时触发的 reload 越多 (重读+重解码), 是"缓存命中率 ↔ 内存"
# 的权衡点。须满足 低水位 < 高水位 (编译期 _Static_assert 校验)。
# 内存上限 ITEM_TABLE_MAX_MEMORY 由 exp_scripts/build.sh 自动探测传入。
ITEM_TABLE_HIGH_WATERMARK_PCT ?= 90
ITEM_TABLE_LOW_WATERMARK_PCT  ?= 50

# 特征窗口计算并行化 (OpenMP, 按窗口列并行; 0=关闭, 1=开启)
USE_OPENMP ?= 0

# OpenMP 线程数 (编译期宏, 经 -DCOMPASS_NTHREADS 传入; 0=不干预, 用 OpenMP 默认)
COMPASS_NTHREADS ?= 16

# 全局 SIMD 最高等级 (所有特征提取 / hash 拼装 / select 分派统一受此上限约束):
#   0 = scalar  (全部标量, 调试用)
#   1 = SSSE3   (128-bit)
#   2 = AVX2    (256-bit)
#   3 = AVX-512 (512-bit, 默认)
# 运行时仍会检测 CPU 支持; CPU 不支持所选等级时自动回退到更低等级/标量。
SIMD_LEVEL ?= 3

# Compass hash 取向方式 (max8 对照实验):
#   0 = Compass 原版: 4 角 popcount 选起点/方向, 并列 (tie) 丢弃窗口
#   1 = max-8: 每窗口拼装 8 个方向 hash 后取无符号最大, 不做 tie 丢弃
COMPASS_HASH_MODE ?= 0

# Debug 开关
DEBUG_DIFF_DISTRIBUTION ?= 0
DEBUG_SECTION_SIZE ?= 0
DEBUG_PRINTF ?= 0
