# recompress - JPEG 重压缩框架 Makefile

CC       = gcc
JPEG_TURBO_DIR = ../libjpeg-turbo-1.5.2/install-simd
PROJECT_ROOT = $(abspath ..)

DEBUG_PRINTF ?= 0

# AI 重压缩 (cheng/mlic) 子进程用的 Python 解释器: 必须带 torch/numpy
# (本机为 conda sdxl 环境, 系统 python3 无 torch)。
# 覆盖方式: make -C recompress AI_PYTHON=/path/to/python 或环境变量
AI_PYTHON ?= /home/dc/miniconda3/envs/sdxl/bin/python

CFLAGS   = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
           -DPYTHON_BIN=\"$(AI_PYTHON)\" \
           -DCHENG_SCRIPT=\"$(CURDIR)/pants_helper.py\" \
           -DMLIC_SCRIPT=\"$(CURDIR)/mlic_helper.py\" \
           -DMLIC_MODELS_DIR=\"$(CURDIR)/models\" \
           -DDLPR_SCRIPT=\"$(CURDIR)/dlpr_helper.py\" \
           -DDLPR_MODELS_DIR=\"$(CURDIR)/models/DLPR\" \
           -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" \
           -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
           -I. -I$(JPEG_TURBO_DIR)/include \
           $(shell pkg-config --cflags glib-2.0) \
           $(shell pkg-config --cflags libpng)

LDFLAGS  = -L$(JPEG_TURBO_DIR)/lib \
           -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' \
           $(shell pkg-config --libs glib-2.0) \
           $(shell pkg-config --libs libpng) \
           -ljpeg -lz -lm -lpthread

# JPEG XL 本地目录: ../libjxl-0.7.2/install
JXL_DIR = ../libjxl-0.7.2/install
CFLAGS  += -I$(JXL_DIR)/include
LDFLAGS += -L$(JXL_DIR)/lib \
           -Wl,-rpath,'$$ORIGIN/../$(JXL_DIR)/lib' \
           -ljxl -ljxl_threads -lhwy

# CharLS (JPEG-LS) 本地目录: ../charls-2.4.4/install
CHARLS_DIR = ../charls-2.4.4/install
CFLAGS  += -I$(CHARLS_DIR)/include
LDFLAGS += -L$(CHARLS_DIR)/lib64 \
           -Wl,-rpath,'$$ORIGIN/../$(CHARLS_DIR)/lib64' \
           -lcharls

SRCS = main.c pipeline.c pipe_read.c pipe_decode.c pipe_recompress.c pipe_write.c \
       jpeg_utils.c png_utils.c \
       method_naive.c method_jxl.c method_jxl_restore.c method_cheng.c method_cheng_restore.c \
       method_mlic.c method_mlic_restore.c method_dlpr.c method_dlpr_restore.c \
       method_jpegls.c method_jpegls_restore.c exp_stats.c
OBJS = $(SRCS:%.c=obj/%.o)
TARGET = bin/recompress

.PHONY: all dirs clean

all: dirs $(TARGET)

dirs:
	@mkdir -p obj bin

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)
	@echo "[OK] $(TARGET) built"

obj/%.o: %.c recompress.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf obj bin
