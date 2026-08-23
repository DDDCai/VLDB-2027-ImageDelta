CC = gcc
JPEG_TURBO_DIR = ../libjpeg-turbo-1.5.2/install-simd
PROJECT_ROOT = $(abspath ..)

DEBUG_PRINTF ?= 0

CFLAGS = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
         -I. -I$(JPEG_TURBO_DIR)/include \
         -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" \
         -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
         $(shell pkg-config --cflags glib-2.0)
LDFLAGS = -L$(JPEG_TURBO_DIR)/lib \
          -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' \
          -ljpeg -lz -lm \
          $(shell pkg-config --libs glib-2.0)

BIN_DIR = bin
OBJ_DIR = obj

SRCS = main.c \
       pipeline.c \
       pipe_read.c \
       pipe_decode.c \
       pipe_fp.c \
       pipe_dedup.c \
       pipe_compress.c \
       pipe_write.c \
       jpeg_utils.c \
       fp_index.c \
       restore.c \
       exp_stats.c

OBJS = $(patsubst %.c, $(OBJ_DIR)/%.o, $(SRCS))
TARGET = $(BIN_DIR)/pxdedup

.PHONY: all clean dirs

all: dirs $(TARGET)

dirs:
	mkdir -p $(OBJ_DIR) $(BIN_DIR)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OBJ_DIR)/%.o: %.c pxdedup.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
