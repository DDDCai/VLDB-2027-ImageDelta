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
NUM_FEATURES ?= 16

# 差量链最大层数 M (§7.7): 未压缩 = 第 1 层, 以第 n 层为 base = 第 n+1 层;
# 第 M 层的图不入特征索引 (不允许再被当作 base)
CHAIN_MAX_DEPTH ?= 8

# 选择性差量: 像素差量量化除数 (diff 阶段除, restore 阶段乘回)
DELTA_QUANT_DIV ?= 10

# 特征窗口计算并行化 (OpenMP, 按窗口列并行; 0=关闭, 1=开启)
USE_OPENMP ?= 0

# OpenMP 线程数 (编译期宏, 经 -DCOMPASS_NTHREADS 传入; 0=不干预, 用 OpenMP 默认)
COMPASS_NTHREADS ?= 16

# 特征计算 SIMD 加速 (统一开关: 0=全部标量 1=启用 SIMD 路径)
# 编译进 AVX512 版本, 运行时检测 CPU, 不支持自动回退标量
USE_SIMD ?= 1

# Debug 开关
DEBUG_DIFF_DISTRIBUTION ?= 0
DEBUG_SECTION_SIZE ?= 0
DEBUG_PRINTF ?= 0
