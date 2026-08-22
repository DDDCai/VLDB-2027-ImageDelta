CC = gcc
JPEG_TURBO_DIR = libjpeg-turbo-1.5.2/install
CFLAGS = -Wall -Wextra -std=c11 -O3 -mpopcnt -D_DEFAULT_SOURCE -Iinclude -I$(JPEG_TURBO_DIR)/include $(shell pkg-config --cflags glib-2.0) -MMD -MP
LDFLAGS = -L$(JPEG_TURBO_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' -ljpeg -lz -lm -lzstd $(shell pkg-config --libs glib-2.0)

PROJECT_ROOT ?= $(shell pwd)

# ============================================================
#  总方法开关 (替代原来的 FEATURE_METHOD / DIFF_METHOD / COMPRESS_METHOD)
#  可选值:
#    0 = METHOD_PIXEL_SUB         (像素减法 + zstd)
#    1 = METHOD_DCT_XOR           (DCT域XOR + zstd)
#    2 = METHOD_PIXEL_ENTROPY     (选择性像素-熵值 + zstd)
#    3 = METHOD_IMDEDUP           (DCT块去重 + zstd)
#    4 = METHOD_PIXEL_SUB_PNG     (像素减法 + PNG_pred+zstd)
#    5 = METHOD_DELTA_JPEG        (选择性像素-熵值 + JPEG差量)
#    6 = METHOD_DELTA_QUANT       (量化差量-熵值 + zstd)
#    7 = METHOD_DELTA_SIGNED_QUANT(带符号有损量化差量-熵值 + zstd)
#    8 = METHOD_DCT_SUB           (DCT域减法差量 + zstd)
#    9 = METHOD_ADAPTIVE          (自适应: DCT对齐→DCT_SUB, 否则→SIGNED_QUANT)
# ============================================================
METHOD ?= 2

# 特征提取参数
QUANT_DIV ?= 2
FEATURE_WIN_SIZE ?= 64
SEARCH_MATCH_THRESHOLD ?= 2

# 选择性差量参数
SELECTIVE_THRESHOLD_FACTOR ?= 1
SELECTIVE_ENTROPY_THRESHOLD ?= 0.1 # useless
SELECTIVE_SUBGRID_SIZE ?= 32
DELTA_QUANT_DIV ?= 10

# 像素布局优化
OPTIMIZE_PIXEL_LAYOUT ?= 0

# 特征窗口计算并行化 (OpenMP, 按窗口列并行; 0=关闭, 1=开启)
USE_OPENMP ?= 0

# OpenMP 线程数 (编译期宏, 经 -DCOMPASS_NTHREADS 传入; 0=不干预, 用 OpenMP 默认)
COMPASS_NTHREADS ?= 16

# 特征提取分层耗时统计 (调试, 0=关 1=开; 开启后每张图打印 breakdown)
FEATURE_PROFILE ?= 1

# 特征计算 SIMD 加速 (统一开关: 0=全部标量 1=启用 SIMD 路径)
# 编译进 AVX512 版本, 运行时检测 CPU, 不支持自动回退标量
USE_SIMD ?= 1

# Debug 开关
DEBUG_DIFF_VISUALIZE ?= 0
DEBUG_DIFF_DISTRIBUTION ?= 0
DEBUG_SECTION_SIZE ?= 0
DEBUG_PRINTF ?= 0

CFLAGS += -DMETHOD=$(METHOD) \
            -DDEBUG_DIFF_VISUALIZE=$(DEBUG_DIFF_VISUALIZE) \
            -DDEBUG_DIFF_DISTRIBUTION=$(DEBUG_DIFF_DISTRIBUTION) \
            -DDEBUG_SECTION_SIZE=$(DEBUG_SECTION_SIZE) \
            -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
            -DSELECTIVE_THRESHOLD_FACTOR=$(SELECTIVE_THRESHOLD_FACTOR) \
            -DSELECTIVE_ENTROPY_THRESHOLD=$(SELECTIVE_ENTROPY_THRESHOLD) \
            -DSELECTIVE_SUBGRID_SIZE=$(SELECTIVE_SUBGRID_SIZE) \
            -DDELTA_QUANT_DIV=$(DELTA_QUANT_DIV) \
            -DOPTIMIZE_PIXEL_LAYOUT=$(OPTIMIZE_PIXEL_LAYOUT) \
            -DQUANT_DIV=$(QUANT_DIV) \
            -DFEATURE_WIN_SIZE=$(FEATURE_WIN_SIZE) \
            -DSEARCH_MATCH_THRESHOLD=$(SEARCH_MATCH_THRESHOLD) \
            -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" $(if $(ITEM_TABLE_MAX_MEMORY),-DITEM_TABLE_MAX_MEMORY=$(ITEM_TABLE_MAX_MEMORY))

ifeq ($(USE_OPENMP),1)
CFLAGS += -fopenmp -DCOMPASS_NTHREADS=$(COMPASS_NTHREADS)
LDFLAGS += -fopenmp
endif

ifeq ($(FEATURE_PROFILE),1)
CFLAGS += -DFEATURE_PROFILE=1
endif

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
       $(SRC_DIR)/pipe_search.c \
       $(SRC_DIR)/pipe_diff.c \
       $(SRC_DIR)/pipe_compress.c \
       $(SRC_DIR)/pipe_write.c \
       $(SRC_DIR)/restore.c \
       $(SRC_DIR)/common/image.c \
       $(SRC_DIR)/common/image_utils.c \
       $(SRC_DIR)/common/utils.c \
       $(SRC_DIR)/common/exp_stats.c \
       $(SRC_DIR)/common/selective_common.c \
       $(SRC_DIR)/feature/feature_common.c \
       $(SRC_DIR)/feature/feature_window.c \
       $(SRC_DIR)/feature/feature_imdedup.c \
       $(SRC_DIR)/diff/diff_common.c \
       $(SRC_DIR)/diff/diff_pixel.c \
       $(SRC_DIR)/diff/diff_dct.c \
       $(SRC_DIR)/diff/diff_selective.c \
       $(SRC_DIR)/diff/diff_entropy.c \
       $(SRC_DIR)/diff/diff_quant.c \
       $(SRC_DIR)/diff/diff_signed_quant.c \
       $(SRC_DIR)/diff/diff_imdedup.c \
       $(SRC_DIR)/diff/diff_dct_sub.c \
       $(SRC_DIR)/diff/diff_adaptive.c \
       $(SRC_DIR)/diff/diff_compass.c \
       $(SRC_DIR)/compress/compress_common.c \
       $(SRC_DIR)/compress/compress_format.c \
       $(SRC_DIR)/compress/compress_pixel_sub.c \
       $(SRC_DIR)/compress/compress_dct_xor.c \
       $(SRC_DIR)/compress/compress_pixel_entropy.c \
       $(SRC_DIR)/compress/compress_pixel_sub_png.c \
       $(SRC_DIR)/compress/compress_imdedup.c \
       $(SRC_DIR)/compress/compress_delta_jpeg.c \
       $(SRC_DIR)/compress/compress_adaptive.c \
       $(SRC_DIR)/restore/restore_common.c \
       $(SRC_DIR)/restore/restore_pixel.c \
       $(SRC_DIR)/restore/restore_pixel_png.c \
       $(SRC_DIR)/restore/restore_dct.c \
       $(SRC_DIR)/restore/restore_selective.c \
       $(SRC_DIR)/restore/restore_imdedup.c \
       $(SRC_DIR)/restore/restore_delta_jpeg.c \
       $(SRC_DIR)/restore/restore_quant.c \
       $(SRC_DIR)/restore/restore_signed_quant.c \
       $(SRC_DIR)/restore/restore_dct_sub.c \
       $(SRC_DIR)/restore/restore_adaptive.c \
       $(SRC_DIR)/restore/restore_compass.c

OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(SRCS))
TARGET = $(BIN_DIR)/image_dedup

# ============================================================
#  IQA (Image Quality Assessment) 工具
# ============================================================
IQA_SRC_DIR  = iqa
IQA_OBJ_DIR  = obj/iqa
IQA_SRCS = $(IQA_SRC_DIR)/main.c \
           $(IQA_SRC_DIR)/iqa_psnr.c \
           $(IQA_SRC_DIR)/iqa_ssim.c
IQA_OBJS = $(patsubst $(IQA_SRC_DIR)/%.c, $(IQA_OBJ_DIR)/%.o, $(IQA_SRCS))
IQA_TARGET = $(BIN_DIR)/iqa
IQA_CFLAGS = -Wall -Wextra -std=c11 -O2 -D_DEFAULT_SOURCE \
             -I$(IQA_SRC_DIR) -I$(JPEG_TURBO_DIR)/include
IQA_LDFLAGS = -L$(JPEG_TURBO_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' -ljpeg -lm

.PHONY: all clean clangd iqa
all: dirs $(TARGET)

dirs:
	mkdir -p $(OBJ_DIR) $(BIN_DIR) $(OBJ_DIR)/diff $(OBJ_DIR)/compress $(OBJ_DIR)/feature $(OBJ_DIR)/restore $(OBJ_DIR)/common $(IQA_OBJ_DIR)

$(IQA_OBJ_DIR)/%.o: $(IQA_SRC_DIR)/%.c
	$(CC) $(IQA_CFLAGS) -c -o $@ $<

$(IQA_TARGET): $(IQA_OBJS)
	$(CC) $(IQA_CFLAGS) -o $@ $^ $(IQA_LDFLAGS)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

# 引入头文件依赖 (由 -MMD -MP 生成 .d 文件), 改头文件时自动重编译依赖源文件
-include $(OBJS:.o=.d)

# 从当前 CFLAGS 生成 clangd 配置文件 (.clangd), 使用绝对路径
clangd:
	@{ \
	  echo "CompileFlags:"; \
	  echo "  Add:"; \
	  echo "    - -x"; \
	  echo "    - c"; \
	  echo "    - -Wall"; \
	  echo "    - -Wextra"; \
	  echo "    - -std=c11"; \
	  echo "    - -O2"; \
	  echo "    - -D_DEFAULT_SOURCE"; \
	  echo "    - -I$(PROJECT_ROOT)/include"; \
	  echo "    - -I$(PROJECT_ROOT)/$(JPEG_TURBO_DIR)/include"; \
	  pkg-config --cflags glib-2.0 2>/dev/null | tr ' ' '\n' | while read -r flag; do \
	    [ -n "$$flag" ] && echo "    - $$flag"; \
	  done; \
	  echo "    - -DMETHOD=$(METHOD)"; \
	  echo "    - -DDEBUG_DIFF_VISUALIZE=$(DEBUG_DIFF_VISUALIZE)"; \
	  echo "    - -DDEBUG_DIFF_DISTRIBUTION=$(DEBUG_DIFF_DISTRIBUTION)"; \
	  echo "    - -DDEBUG_SECTION_SIZE=$(DEBUG_SECTION_SIZE)"; \
	  echo "    - -DDEBUG_PRINTF=$(DEBUG_PRINTF)"; \
	  echo "    - -DSELECTIVE_THRESHOLD_FACTOR=$(SELECTIVE_THRESHOLD_FACTOR)"; \
	  echo "    - -DSELECTIVE_ENTROPY_THRESHOLD=$(SELECTIVE_ENTROPY_THRESHOLD)"; \
	  echo "    - -DSELECTIVE_SUBGRID_SIZE=$(SELECTIVE_SUBGRID_SIZE)"; \
	  echo "    - -DDELTA_QUANT_DIV=$(DELTA_QUANT_DIV)"; \
	  echo "    - -DOPTIMIZE_PIXEL_LAYOUT=$(OPTIMIZE_PIXEL_LAYOUT)"; \
	  echo "    - -DQUANT_DIV=$(QUANT_DIV)"; \
	  echo "    - -DFEATURE_WIN_SIZE=$(FEATURE_WIN_SIZE)"; \
	  echo "    - -DSEARCH_MATCH_THRESHOLD=$(SEARCH_MATCH_THRESHOLD)"; \
	  echo "    - -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\""; \
	  echo "    - -DCOMPASS_NTHREADS=$(COMPASS_NTHREADS)"; \
	} > .clangd

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
