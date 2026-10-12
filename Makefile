CC = gcc
# libjpeg-turbo 统一固定使用 SIMD 版 (不受 USE_SIMD 控制, 恒为加速版)
JPEG_TURBO_DIR = libjpeg-turbo-1.5.2/install-simd
# JPEG XL 本地目录 (--jxl-base 的 base 图无损重压缩, 与 recompress 同源)
JXL_DIR = libjxl-0.7.2/install
# CharLS (JPEG-LS) 本地目录 (--base-codec jpegls 的 base 图近无损压缩,
# 与 recompress 同源)
CHARLS_DIR = charls-2.4.4/install
CFLAGS = -Wall -Wextra -std=c11 -O3 -mpopcnt -D_DEFAULT_SOURCE -Iinclude -I$(JPEG_TURBO_DIR)/include -I$(JXL_DIR)/include -I$(CHARLS_DIR)/include $(shell pkg-config --cflags glib-2.0) -MMD -MP
LDFLAGS = -L$(JPEG_TURBO_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' -ljpeg -lz -lm -lzstd $(shell pkg-config --libs glib-2.0) \
          -L$(JXL_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JXL_DIR)/lib' -ljxl -ljxl_threads -lhwy \
          -L$(CHARLS_DIR)/lib64 -Wl,-rpath,'$$ORIGIN/../$(CHARLS_DIR)/lib64' -lcharls

PROJECT_ROOT ?= $(shell pwd)

# ============================================================
#  可调实验参数统一放在 config.mk: 调参只改 config.mk,
#  不要再修改本 Makefile。命令行 `make VAR=value` 仍可临时覆盖。
# ============================================================
include config.mk

# 默认目标显式指定: 下方 BUILD_FLAGS_STAMP 规则在 all 之前定义,
# 若不指定 .DEFAULT_GOAL, make 无参数时的默认目标会错位成 stamp
# (只跑 mkdir + 检查戳文件, 源码改动不触发重编)
.DEFAULT_GOAL := all

# 注: QUANT_DIV / FEATURE_WIN_SIZE / SEARCH_MATCH_THRESHOLD /
#     SELECTIVE_THRESHOLD_FACTOR / SELECTIVE_ENTROPY_THRESHOLD 等固定宏
#     已移入 include/image_dedup.h, 不再经命令行传入
CFLAGS += -DMETHOD=$(METHOD) \
            -DDEBUG_DIFF_DISTRIBUTION=$(DEBUG_DIFF_DISTRIBUTION) \
            -DDEBUG_SECTION_SIZE=$(DEBUG_SECTION_SIZE) \
            -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
            -DDELTA_QUANT_DIV=$(DELTA_QUANT_DIV) \
            -DNUM_FEATURES=$(NUM_FEATURES) \
            -DCHAIN_MAX_DEPTH=$(CHAIN_MAX_DEPTH) \
            -DFEATURE_BUCKET_MAX_LEN=$(FEATURE_BUCKET_MAX_LEN) \
            -DITEM_TABLE_HIGH_WATERMARK_PCT=$(ITEM_TABLE_HIGH_WATERMARK_PCT) \
            -DITEM_TABLE_LOW_WATERMARK_PCT=$(ITEM_TABLE_LOW_WATERMARK_PCT) \
            -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" $(if $(ITEM_TABLE_MAX_MEMORY),-DITEM_TABLE_MAX_MEMORY=$(ITEM_TABLE_MAX_MEMORY))

ifeq ($(USE_OPENMP),1)
CFLAGS += -fopenmp -DCOMPASS_NTHREADS=$(COMPASS_NTHREADS)
LDFLAGS += -fopenmp
endif

# USE_SIMD 仅控制项目自身特征计算的 SIMD 路径 (libjpeg 恒使用 SIMD 版)
ifeq ($(USE_SIMD),1)
CFLAGS += -DFEATURE_SIMD=1
endif

SRC_DIR = src
OBJ_DIR = obj
BIN_DIR = bin

SRCS = $(SRC_DIR)/main.c \
       $(SRC_DIR)/method_registry.c \
       $(SRC_DIR)/pipeline.c \
       $(SRC_DIR)/pipe_read.c \
       $(SRC_DIR)/pipe_decode.c \
       $(SRC_DIR)/pipe_feature.c \
       $(SRC_DIR)/pipe_select.c \
       $(SRC_DIR)/pipe_search.c \
       $(SRC_DIR)/search/search_item_table.c \
       $(SRC_DIR)/search/search_index.c \
       $(SRC_DIR)/search/search_reload.c \
       $(SRC_DIR)/search/search_transform.c \
       $(SRC_DIR)/pipe_diff.c \
       $(SRC_DIR)/pipe_compress.c \
       $(SRC_DIR)/pipe_write.c \
       $(SRC_DIR)/restore.c \
       $(SRC_DIR)/common/image.c \
       $(SRC_DIR)/common/image_utils.c \
       $(SRC_DIR)/common/jxl_codec.c \
       $(SRC_DIR)/common/jpegls_codec.c \
       $(SRC_DIR)/common/utils.c \
       $(SRC_DIR)/common/exp_stats.c \
       $(SRC_DIR)/common/selective_common.c \
       $(SRC_DIR)/feature/feature_common.c \
       $(SRC_DIR)/feature/feature_window.c \
       $(SRC_DIR)/feature/feature_imdedup.c \
       $(SRC_DIR)/diff/diff_common.c \
       $(SRC_DIR)/diff/diff_selective.c \
       $(SRC_DIR)/diff/diff_adaptive.c \
       $(SRC_DIR)/diff/diff_imdedup.c \
       $(SRC_DIR)/diff/diff_compass.c \
       $(SRC_DIR)/compress/compress_common.c \
       $(SRC_DIR)/compress/compress_format.c \
       $(SRC_DIR)/compress/compress_imdedup.c \
       $(SRC_DIR)/compress/compress_adaptive.c \
       $(SRC_DIR)/restore/restore_common.c \
       $(SRC_DIR)/restore/restore_imdedup.c \
       $(SRC_DIR)/restore/restore_adaptive.c \
       $(SRC_DIR)/restore/restore_compass.c

OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(SRCS))
TARGET = $(BIN_DIR)/image_dedup

# ============================================================
#  编译配置戳: make 不跟踪 -D 宏变化 (修改 config.mk 或命令行
#  覆盖 VAR= 后, 增量编译会误判"无需重编"而沿用旧二进制)。
#  把所有影响编译的宏值写入戳文件:
#    内容变化 -> 戳更新 -> 全部对象自动重编;
#    内容不变 -> 戳 mtime 不动 -> 不触发无谓重编。
#
#  先决条件用 .PHONY 的 FORCE (而非 config.mk/Makefile): 命令行
#  `make VAR=value` 覆盖不改动 config.mk/Makefile 的 mtime, 若以它们
#  为依赖, 戳规则根本不会执行 → VAR= 静默失效 (测出来的仍是旧配置的
#  结果, 实验白跑)。挂 FORCE 后戳规则每次都跑, 内容相同则 cmp 成功、
#  不改 mtime (不触发无谓重编), 内容变化才更新戳并按需全量重编。
# ============================================================
BUILD_FLAGS_STAMP = $(OBJ_DIR)/.build_flags

.PHONY: FORCE
FORCE:

$(BUILD_FLAGS_STAMP): FORCE config.mk Makefile | dirs
	@printf '%s\n' '$(METHOD) $(NUM_FEATURES) $(CHAIN_MAX_DEPTH) $(DELTA_QUANT_DIV) $(DEBUG_DIFF_DISTRIBUTION) $(DEBUG_SECTION_SIZE) $(DEBUG_PRINTF) $(USE_OPENMP) $(COMPASS_NTHREADS) $(USE_SIMD) $(ITEM_TABLE_MAX_MEMORY) $(ITEM_TABLE_HIGH_WATERMARK_PCT) $(ITEM_TABLE_LOW_WATERMARK_PCT) $(FEATURE_BUCKET_MAX_LEN) $(PROJECT_ROOT_DIR)' > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

$(OBJS): $(BUILD_FLAGS_STAMP)

# 注: IQA 工具由 exp_scripts/iqa.sh 负责编译, 不在此 Makefile 构建

.PHONY: all clean iqa bench_restore bench_abs_delta bench_restore_jxl bench_abs_delta_pxdedup bench_abs_delta_jpegls bench_abs_delta_jpeg bench_restore_pxdedup bench_restore_recompress bench_mlic_absq bench_restore_xdelta bench_restore_jpeg pxdedup-objs recompress-objs xdelta-objs dirs
all: dirs $(TARGET)

# 显式拦截: 避免命中 make 内置的 "%: %.sh" 隐式规则
iqa:
	@echo "IQA 工具请使用 exp_scripts/iqa.sh 编译 (例如: bash exp_scripts/iqa.sh -i <dir> -o <dir> -m psnr)"
	@exit 1

dirs:
	mkdir -p $(OBJ_DIR) $(BIN_DIR) $(OBJ_DIR)/diff $(OBJ_DIR)/compress $(OBJ_DIR)/feature $(OBJ_DIR)/restore $(OBJ_DIR)/common $(OBJ_DIR)/search

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# 恢复时延 bench (bench/ 目录): 复用主程序全部对象, 仅以 bench_restore.c 替换 main.c
BENCH_SRC = bench/bench_restore.c
BENCH_OBJ = $(OBJ_DIR)/bench_restore.o

bench_restore: $(filter-out $(OBJ_DIR)/main.o,$(OBJS)) $(BENCH_OBJ) | dirs
	$(CC) $(CFLAGS) -o $(BIN_DIR)/$@ $^ $(LDFLAGS)

$(OBJ_DIR)/bench_restore.o: $(BENCH_SRC) $(BUILD_FLAGS_STAMP)
	$(CC) $(CFLAGS) -c -o $@ $<

# 恢复像素绝对差量统计 bench (compass pixel 模式 abs_delta 实验):
# 同 bench_restore 复用主程序全部对象, 仅替换 main。顶层恢复跳过
# 重编码与落盘 (g_restore_write_top=0), 统计在重编码前的内存还原
# 像素上完成 (restore_stats_hook 回调), 免去编码/写盘开销; -r 输出
# 恢复时延统计 (止于得到还原像素), -q 链入 iqa/iqa_psnr.c +
# iqa/iqa_ssim.c (与 bin/iqa 同一实现) 在还原像素 Y 平面与原图解码
# Y 平面上直接计算 iqa (psnr/ssim), 不落盘恢复图
BENCH_AD_SRC = bench/bench_abs_delta.c
BENCH_AD_OBJ = $(OBJ_DIR)/bench_abs_delta.o

bench_abs_delta: $(filter-out $(OBJ_DIR)/main.o,$(OBJS)) $(BENCH_AD_OBJ) \
                 iqa/iqa_psnr.c iqa/iqa_ssim.c | dirs
	$(CC) $(CFLAGS) -o $(BIN_DIR)/$@ $^ $(LDFLAGS)

$(OBJ_DIR)/bench_abs_delta.o: $(BENCH_AD_SRC) $(BUILD_FLAGS_STAMP)
	$(CC) $(CFLAGS) -c -o $@ $<

# jxl 相关实验 (realworld/jxl.sh / abs_delta/jxl_base.sh) 专用恢复 bench:
# 复用主程序全部对象 (.cmp 冷恢复), 仅替换 main。.jxl 的恢复 = JXL 解码出
# 整张图的像素 (RGB8, 全分辨率), 时延止于全部像素产出, 不做 JPEG 重建/
# 编码与落盘; .jxl 不计算 iqa (DCT 域无损), iqa/|Δ| 仅对 .cmp 计算。
# -r 输出四段恢复时延 (含 base/不含 base/仅 cmp/仅 jxl)
BENCH_JXL_SRC = bench/bench_restore_jxl.c
BENCH_JXL_OBJ = $(OBJ_DIR)/bench_restore_jxl.o

bench_restore_jxl: $(filter-out $(OBJ_DIR)/main.o,$(OBJS)) $(BENCH_JXL_OBJ) \
                   iqa/iqa_psnr.c iqa/iqa_ssim.c | dirs
	$(CC) $(CFLAGS) -o $(BIN_DIR)/$@ $^ $(LDFLAGS)

$(OBJ_DIR)/bench_restore_jxl.o: $(BENCH_JXL_SRC) $(BUILD_FLAGS_STAMP)
	$(CC) $(CFLAGS) -c -o $@ $<

# ------------------------------------------------------------
#  pxdedup / recompress 恢复时延 bench: 各自链接子项目对象 (由其
#  Makefile 构建), 仅以 bench 源替换子项目 main.c。三个项目存在
#  大量同名全局符号 (restore_run / image_create / jpeg_* 等, 实现
#  互不兼容), 无法链入同一二进制, 故每方法族一个独立 bench:
#    bench_restore_pxdedup    PXDedup 单图恢复 (链深度 = 指纹引用
#                             的其他文件数, 见 pxdedup/restore.h)
#    bench_restore_recompress jxl/cheng/mlic 单图恢复 (无链深度)
# ------------------------------------------------------------
PXD_SRCS = pipeline.c pipe_read.c pipe_decode.c pipe_fp.c pipe_dedup.c \
           pipe_compress.c pipe_write.c jpeg_utils.c fp_index.c restore.c exp_stats.c
PXD_OBJS = $(addprefix pxdedup/obj/,$(PXD_SRCS:.c=.o))

RC_SRCS = pipeline.c pipe_read.c pipe_decode.c pipe_recompress.c pipe_write.c \
          jpeg_utils.c png_utils.c \
          method_naive.c method_jxl.c method_jxl_restore.c \
          method_cheng.c method_cheng_restore.c method_mlic.c \
          method_mlic_restore.c method_dlpr.c method_dlpr_restore.c \
          method_jpegls.c method_jpegls_restore.c exp_stats.c
RC_OBJS = $(addprefix recompress/obj/,$(RC_SRCS:.c=.o))

XD_SRCS = pipeline.c pipe_read.c pipe_odess.c pipe_select.c fea_index.c \
          pipe_search.c pipe_xdelta.c pipe_write.c lru_cache.c \
          xdelta_format.c restore.c exp_stats.c
XD_OBJS = $(addprefix xdelta/obj/,$(XD_SRCS:.c=.o))

# xdelta 编译期参数 (与 xdelta/Makefile 同名变量): 两处构建 (子项目对象 / bench)
# 由同一组变量驱动, 保证宏一致 (命令行 `make ... XDELTA_CHAIN_MAX_DEPTH=4` 即可)
XDELTA_MATCH_THRESHOLD   ?= 2
XDELTA_FEATURE_BUCKET_MAX ?= 64
XDELTA_CHAIN_MAX_DEPTH   ?= 8
XDELTA_BASE_CACHE_MAX    ?= 2147483648

XDELTA_MAKE_ARGS = XDELTA_MATCH_THRESHOLD=$(XDELTA_MATCH_THRESHOLD) \
                   XDELTA_FEATURE_BUCKET_MAX=$(XDELTA_FEATURE_BUCKET_MAX) \
                   XDELTA_CHAIN_MAX_DEPTH=$(XDELTA_CHAIN_MAX_DEPTH) \
                   XDELTA_BASE_CACHE_MAX=$(XDELTA_BASE_CACHE_MAX)

.PHONY: pxdedup-objs recompress-objs xdelta-objs
pxdedup-objs:
	$(MAKE) -C pxdedup
recompress-objs:
	$(MAKE) -C recompress
xdelta-objs:
	$(MAKE) -C xdelta $(XDELTA_MAKE_ARGS)

# JPEG XL 本地目录 (recompress 方法族链接需要)
JXL_DIR = libjxl-0.7.2/install
# PNG 解码 (recompress --png 与 bench 内置 IQA 原图解码用)
RC_LDFLAGS = $(LDFLAGS) -L$(JXL_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JXL_DIR)/lib' \
             -ljxl -ljxl_threads -lhwy \
             -L$(CHARLS_DIR)/lib64 -Wl,-rpath,'$$ORIGIN/../$(CHARLS_DIR)/lib64' \
             -lcharls -lpthread $(shell pkg-config --libs libpng)

# LPIPS IQA 持久子进程 (bench_restore_recompress 合并模式 alex/vgg/squeeze 用):
# 解释器可用环境变量 IQA_PYTHON 覆盖, 编译期宏仅为默认值
IQA_PYTHON ?= python3

BENCH_PXD_CFLAGS = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
                   -Iinclude -Ipxdedup -I$(JPEG_TURBO_DIR)/include \
                   $(shell pkg-config --cflags glib-2.0)

BENCH_RC_CFLAGS  = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
                   -Iinclude -Irecompress -I$(JPEG_TURBO_DIR)/include \
                   -I$(JXL_DIR)/include -I$(CHARLS_DIR)/include \
                   -DIQA_LPIPS_SCRIPT=\"$(PROJECT_ROOT)/recompress/iqa_lpips_helper.py\" \
                   -DIQA_PYTHON_BIN=\"$(IQA_PYTHON)\" \
                   $(shell pkg-config --cflags glib-2.0) \
                   $(shell pkg-config --cflags libpng)

bench_restore_pxdedup: bench/bench_restore_pxdedup.c pxdedup-objs | dirs
	$(CC) $(BENCH_PXD_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_restore_pxdedup.c $(PXD_OBJS) $(LDFLAGS)

# 恢复像素绝对差量统计 bench (PXDedup abs_delta 实验): 同 bench_restore_pxdedup
# 链接子项目对象, 逐 cmp 冷恢复 (指纹索引常驻), 但顶层跳过重编码与落盘
# (g_restore_write_top=0), 统计在重编码前的内存还原像素上完成
# (restore_stats_hook 回调), 免去编码/写盘开销; -r 另输出恢复时延统计
# (止于得到还原像素), -q 链入 iqa/iqa_psnr.c + iqa/iqa_ssim.c (与 bin/iqa
# 同一实现) 在还原像素 Y 平面与原图解码 Y 平面上直接计算 iqa (psnr/ssim),
# 不落盘恢复图
bench_abs_delta_pxdedup: bench/bench_abs_delta_pxdedup.c iqa/iqa_psnr.c \
                         iqa/iqa_ssim.c pxdedup-objs | dirs
	$(CC) $(BENCH_PXD_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_abs_delta_pxdedup.c iqa/iqa_psnr.c iqa/iqa_ssim.c \
	      $(PXD_OBJS) $(LDFLAGS)

# bench_restore_recompress 额外链入 iqa/ 的 PSNR/SSIM (合并模式内置 IQA
# 与 iqa 二进制逐位一致; 两文件自包含, 直接随链接编译)
bench_restore_recompress: bench/bench_restore_recompress.c recompress-objs | dirs
	$(CC) $(BENCH_RC_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_restore_recompress.c \
	      iqa/iqa_psnr.c iqa/iqa_ssim.c \
	      $(RC_OBJS) $(RC_LDFLAGS)

# 恢复像素绝对差量统计 bench (JPEG-LS abs_delta 实验): 同 bench_restore_recompress
# 链接子项目对象, 逐 .jls 三平面 JPEG-LS 解码, 跳过原 JPEG head 重编码
# 与落盘, 在解码还原像素上统计与原图 raw YCbCr 解码像素的 |Δ| 分布
# (重编码会造成像素二次损失, 统计绝不能在重编码后的图上做); 回退文件
# (保留原 JPEG 字节) 恢复与原图逐位一致, 按全零差量纳入分布; -r 输出
# 恢复时延统计 (止于得到解码还原像素), -q 链入 iqa/iqa_psnr.c +
# iqa/iqa_ssim.c (与 bin/iqa 同一实现) 在解码还原像素 Y 平面上直接计算
# iqa (psnr/ssim), 不落盘恢复图
bench_abs_delta_jpegls: bench/bench_abs_delta_jpegls.c iqa/iqa_psnr.c \
                        iqa/iqa_ssim.c recompress-objs | dirs
	$(CC) $(BENCH_RC_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_abs_delta_jpegls.c iqa/iqa_psnr.c iqa/iqa_ssim.c \
	      $(RC_OBJS) $(RC_LDFLAGS)

# ------------------------------------------------------------
#  mlic 绝对误差上界判定 bench (abs_level 实验):
#  逐 jpg: MLIC 压缩 → 解压出重编码前还原 RGB → 与原图逐像素比较 |Δ|,
#  判定 max|Δ| <= Q: 接受写 .mlic, 否则放弃本次压缩 (保留原 jpg)。
#  与 bench_restore_recompress 同样链接 recompress 对象 (方法/JPEG 工具
#  直接复用, 与恢复端同源), 仅以 bench 源替换子项目 main.c。
# ------------------------------------------------------------
bench_mlic_absq: bench/bench_mlic_absq.c recompress-objs | dirs
	$(CC) $(BENCH_RC_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_mlic_absq.c $(RC_OBJS) $(RC_LDFLAGS)

# ------------------------------------------------------------
#  xdelta (传统文件级差量压缩基线): 单图恢复时延 bench
#  一次只恢复一个 .cmp: base 链上的中间文件只在内存中解开, 不落盘。
#  编译宏与子项目对象同源 (XDELTA_MAKE_ARGS 同一组变量), 不会出现
#  宏不一致导致的结构体布局偏差。
# ------------------------------------------------------------
BENCH_XD_CFLAGS = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE -DDEBUG_PRINTF=0 \
                  -DXDELTA_MATCH_THRESHOLD=$(XDELTA_MATCH_THRESHOLD) \
                  -DXDELTA_FEATURE_BUCKET_MAX=$(XDELTA_FEATURE_BUCKET_MAX) \
                  -DXDELTA_CHAIN_MAX_DEPTH=$(XDELTA_CHAIN_MAX_DEPTH) \
                  -DXDELTA_BASE_CACHE_MAX=$(XDELTA_BASE_CACHE_MAX) \
                  -Ixdelta -Ixdelta/third_party -I$(JPEG_TURBO_DIR)/include \
                  $(shell pkg-config --cflags glib-2.0)
XD_LDFLAGS = $(LDFLAGS) -Lxdelta/third_party -lxdelta -llzma

bench_restore_xdelta: bench/bench_restore_xdelta.c xdelta-objs | dirs
	$(CC) $(BENCH_XD_CFLAGS) -o $(BIN_DIR)/$@ \
	      bench/bench_restore_xdelta.c $(XD_OBJS) $(XD_LDFLAGS)

# ------------------------------------------------------------
#  JPEG 重压缩 (jpeg-re) 恢复时延 bench
#  recompress naive 的输出目录就是最终 jpg (成功重压缩 + 回退保留原图),
#  逐张 "读文件 + libjpeg 解码到像素" 计时; 不重编码、不落盘。
# ------------------------------------------------------------
BENCH_JPEG_CFLAGS = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
                    -I$(JPEG_TURBO_DIR)/include

bench_restore_jpeg: bench/bench_restore_jpeg.c | dirs
	$(CC) $(BENCH_JPEG_CFLAGS) -o $(BIN_DIR)/$@ $< $(LDFLAGS)

# ------------------------------------------------------------
#  JPEG 重压缩 (jpeg-re) 恢复时延 + 恢复像素绝对差量分布统计:
#  单遍解码内完成时延采样 (-r/-C) 与 |Δ| 统计 (-s/-c/-g): 恢复 jpg
#  与原图 jpg 均按 raw YCbCr 解码 (色度不上采样) 后逐像素比较,
#  输出与 bench_abs_delta 同格式的 summary/per_image/hist (原图解码
#  与比较在计时之后, 不计入时延); 回退保留原图逐字节一致, |Δ| 记 0
# ------------------------------------------------------------
bench_abs_delta_jpeg: bench/bench_abs_delta_jpeg.c | dirs
	$(CC) $(BENCH_JPEG_CFLAGS) -o $(BIN_DIR)/$@ $< $(LDFLAGS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

# 引入头文件依赖 (由 -MMD -MP 生成 .d 文件), 改头文件时自动重编译依赖源文件
-include $(OBJS:.o=.d)

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
