CC = gcc
JPEG_TURBO_DIR = libjpeg-turbo-1.5.2/install
CFLAGS = -Wall -Wextra -std=c11 -O2 -D_DEFAULT_SOURCE -Iinclude -I$(JPEG_TURBO_DIR)/include $(shell pkg-config --cflags glib-2.0)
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
# ============================================================
METHOD ?= 2

# 特征提取参数
QUANT_DIV ?= 16
FEATURE_WIN_SIZE ?= 64

# 选择性差量参数
SELECTIVE_THRESHOLD_FACTOR ?= 1
SELECTIVE_ENTROPY_THRESHOLD ?= 0.1 # useless
SELECTIVE_SUBGRID_SIZE ?= 32
DELTA_QUANT_DIV ?= 2

# 像素布局优化
OPTIMIZE_PIXEL_LAYOUT ?= 0

# Debug 开关
DEBUG_DIFF_VISUALIZE ?= 0
DEBUG_DIFF_DISTRIBUTION ?= 1
DEBUG_SECTION_SIZE ?= 1
DEBUG_PRINTF ?= 1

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
            -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" $(if $(ITEM_TABLE_MAX_MEMORY),-DITEM_TABLE_MAX_MEMORY=$(ITEM_TABLE_MAX_MEMORY))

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
       $(SRC_DIR)/diff/diff_imdedup.c \
       $(SRC_DIR)/compress/compress_common.c \
       $(SRC_DIR)/compress/compress_format.c \
       $(SRC_DIR)/compress/compress_pixel_sub.c \
       $(SRC_DIR)/compress/compress_dct_xor.c \
       $(SRC_DIR)/compress/compress_pixel_entropy.c \
       $(SRC_DIR)/compress/compress_pixel_sub_png.c \
       $(SRC_DIR)/compress/compress_imdedup.c \
       $(SRC_DIR)/compress/compress_delta_jpeg.c \
       $(SRC_DIR)/restore/restore_common.c \
       $(SRC_DIR)/restore/restore_pixel.c \
       $(SRC_DIR)/restore/restore_pixel_png.c \
       $(SRC_DIR)/restore/restore_dct.c \
       $(SRC_DIR)/restore/restore_selective.c \
       $(SRC_DIR)/restore/restore_imdedup.c \
       $(SRC_DIR)/restore/restore_delta_jpeg.c \
       $(SRC_DIR)/restore/restore_quant.c

OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(SRCS))
TARGET = $(BIN_DIR)/image_dedup

.PHONY: all clean

all: dirs $(TARGET)

dirs:
	mkdir -p $(OBJ_DIR) $(BIN_DIR) $(OBJ_DIR)/diff $(OBJ_DIR)/compress $(OBJ_DIR)/feature $(OBJ_DIR)/restore $(OBJ_DIR)/common

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
