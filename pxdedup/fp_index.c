/**
 * fp_index.c - 全局指纹索引 (三路独立 GHashTable, 无 LRU)
 *
 * 三路各维护一个 GHashTable (GBytes → fp_entry_t*) + GMutex.
 * 条目仅存路由信息 (fp, 源文件, 块位置), 不存像素数据.
 * 指纹碰撞概率极低 (SHA-1), 故无需 GList, 每个指纹仅一个条目.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glib.h"
#include "pxdedup.h"

/* 三路独立索引: GHashTable<GBytes*, fp_entry_t*> */
static GHashTable *g_fp_idx[NUM_COMPONENTS] = {NULL, NULL, NULL};
static GMutex      g_fp_mutex[NUM_COMPONENTS];

static GBytes *fp_to_bytes(const fp_t *fp)
{
    return g_bytes_new(fp->data, FP_HASH_LEN);
}

/* fp_entry_t 的销毁回调: 释放动态分配的 source_file + 结构体本身 */
static void fp_entry_free(gpointer data)
{
    fp_entry_t *e = (fp_entry_t *)data;
    if (!e) return;
    free(e->source_file);
    free(e);
}

/* ============================================================
 *  索引操作
 * ============================================================ */

void fp_index_init(void)
{
    for (int c = 0; c < NUM_COMPONENTS; c++) {
        g_fp_idx[c] = g_hash_table_new_full(g_bytes_hash, g_bytes_equal,
                                             (GDestroyNotify)g_bytes_unref,
                                             fp_entry_free);
        g_mutex_init(&g_fp_mutex[c]);
    }
    DPRINTF("[fp_index] 三路指纹索引已初始化\n");
}

void fp_index_cleanup(void)
{
    for (int c = 0; c < NUM_COMPONENTS; c++) {
        if (g_fp_idx[c]) {
            g_hash_table_destroy(g_fp_idx[c]);
            g_fp_idx[c] = NULL;
        }
        g_mutex_clear(&g_fp_mutex[c]);
    }
    DPRINTF("[fp_index] 三路指纹索引已释放\n");
}

/* 查询某一路索引的当前条目数 (供统计用) */
uint32_t fp_index_entry_count(int component)
{
    if (component < 0 || component >= NUM_COMPONENTS || !g_fp_idx[component])
        return 0;
    return (uint32_t)g_hash_table_size(g_fp_idx[component]);
}

int fp_index_lookup(const fp_t *fp, int component, fp_entry_t **entry_out)
{
    if (!fp || component < 0 || component >= NUM_COMPONENTS || !entry_out)
        return -1;

    g_mutex_lock(&g_fp_mutex[component]);

    GBytes *key = fp_to_bytes(fp);
    fp_entry_t *entry = (fp_entry_t *)g_hash_table_lookup(g_fp_idx[component], key);
    g_bytes_unref(key);

    if (entry) {
        *entry_out = entry;
        g_mutex_unlock(&g_fp_mutex[component]);
        return 0;
    }

    g_mutex_unlock(&g_fp_mutex[component]);
    return -1;
}

void fp_index_insert(const fp_t *fp, int component,
                     const char *source_file, int block_x, int block_y,
                     int pixel_w, int pixel_h)
{
    if (!fp || component < 0 || component >= NUM_COMPONENTS || !source_file)
        return;

    g_mutex_lock(&g_fp_mutex[component]);

    /* 先查重: 指纹已存在则释放临时 key 直接返回, 避免 entry/key 泄漏 */
    GBytes *key = fp_to_bytes(fp);
    if (g_hash_table_contains(g_fp_idx[component], key)) {
        g_bytes_unref(key);
        g_mutex_unlock(&g_fp_mutex[component]);
        return;
    }

    fp_entry_t *entry = malloc(sizeof(fp_entry_t));
    if (!entry) {
        g_bytes_unref(key);
        g_mutex_unlock(&g_fp_mutex[component]);
        return;
    }

    entry->source_file = strdup(source_file);
    if (!entry->source_file) {
        free(entry);
        g_bytes_unref(key);
        g_mutex_unlock(&g_fp_mutex[component]);
        return;
    }

    memcpy(&entry->fp, fp, sizeof(fp_t));
    entry->block_x   = block_x;
    entry->block_y   = block_y;
    entry->pixel_w   = pixel_w;
    entry->pixel_h   = pixel_h;
    entry->component = component;

    g_hash_table_insert(g_fp_idx[component], key, entry);
    g_mutex_unlock(&g_fp_mutex[component]);
}

/* ============================================================
 *  序列化 / 反序列化
 * ============================================================ */

static int32_t read_i32(const uint8_t *p)
{
    return ((int32_t)p[3] << 24) | ((int32_t)p[2] << 16) |
           ((int32_t)p[1] << 8)  | p[0];
}

static int16_t read_i16(const uint8_t *p)
{
    return (int16_t)(((uint16_t)p[1] << 8) | p[0]);
}

static void write_i32(uint8_t *p, int32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);        p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void write_i16(uint8_t *p, int16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);        p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static const char *comp_names[NUM_COMPONENTS] = { "Y", "Cb", "Cr" };

int fp_index_serialize(const char *output_dir)
{
    if (!output_dir) return -1;

    for (int c = 0; c < NUM_COMPONENTS; c++) {
        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/fp_index_%s.dat", output_dir, comp_names[c]);

        g_mutex_lock(&g_fp_mutex[c]);

        int32_t count = (int32_t)g_hash_table_size(g_fp_idx[c]);

        FILE *fp_out = fopen(path, "wb");
        if (!fp_out) {
            fprintf(stderr, "[fp_index] 无法创建序列化文件: %s\n", path);
            g_mutex_unlock(&g_fp_mutex[c]);
            return -1;
        }

        uint8_t hdr[4];
        write_i32(hdr, count);
        fwrite(hdr, 1, 4, fp_out);

        /* 遍历所有条目 */
        GHashTableIter iter;
        gpointer key, value;
        g_hash_table_iter_init(&iter, g_fp_idx[c]);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            fp_entry_t *e = (fp_entry_t *)value;
            fwrite(e->fp.data, 1, FP_HASH_LEN, fp_out);

            uint8_t meta[7];
            meta[0] = (uint8_t)e->component;
            write_i16(meta + 1, (int16_t)e->block_x);
            write_i16(meta + 3, (int16_t)e->block_y);
            write_i16(meta + 5, (int16_t)e->pixel_w);
            fwrite(meta, 1, 7, fp_out);

            uint8_t len_buf[2];
            int16_t slen = (int16_t)strlen(e->source_file);
            write_i16(len_buf, slen);
            fwrite(len_buf, 1, 2, fp_out);
            fwrite(e->source_file, 1, (size_t)slen, fp_out);
        }

        fclose(fp_out);
        g_mutex_unlock(&g_fp_mutex[c]);

        DPRINTF("[fp_index] 序列化 %s: %d 条 → %s\n", comp_names[c], count, path);
    }

    return 0;
}

int fp_index_deserialize(const char *output_dir)
{
    if (!output_dir) return -1;

    for (int c = 0; c < NUM_COMPONENTS; c++) {
        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/fp_index_%s.dat", output_dir, comp_names[c]);

        FILE *fp_in = fopen(path, "rb");
        if (!fp_in) {
            DPRINTF("[fp_index] 索引文件不存在, 跳过: %s\n", path);
            continue;
        }

        uint8_t hdr[4];
        if (fread(hdr, 1, 4, fp_in) != 4) { fclose(fp_in); return -1; }
        int32_t count = read_i32(hdr);

        g_mutex_lock(&g_fp_mutex[c]);

        for (int32_t i = 0; i < count; i++) {
            fp_entry_t *entry = malloc(sizeof(fp_entry_t));
            if (!entry) { fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1; }

            if (fread(entry->fp.data, 1, FP_HASH_LEN, fp_in) != FP_HASH_LEN) {
                free(entry); fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }

            uint8_t meta[7];
            if (fread(meta, 1, 7, fp_in) != 7) {
                free(entry); fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }
            entry->component = (int)meta[0];
            entry->block_x   = (int)read_i16(meta + 1);
            entry->block_y   = (int)read_i16(meta + 3);
            entry->pixel_w   = (int)read_i16(meta + 5);
            entry->pixel_h   = 50;

            uint8_t len_buf[2];
            if (fread(len_buf, 1, 2, fp_in) != 2) {
                free(entry); fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }
            int16_t slen = read_i16(len_buf);
            if (slen <= 0 || slen >= MAX_PATH_LEN) {
                free(entry); fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }
            entry->source_file = malloc((size_t)slen + 1);
            if (!entry->source_file) {
                free(entry); fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }
            if (fread(entry->source_file, 1, (size_t)slen, fp_in) != (size_t)slen) {
                free(entry->source_file); free(entry);
                fclose(fp_in); g_mutex_unlock(&g_fp_mutex[c]); return -1;
            }
            entry->source_file[slen] = '\0';

            GBytes *key = fp_to_bytes(&entry->fp);
            g_hash_table_insert(g_fp_idx[c], key, entry);
        }

        g_mutex_unlock(&g_fp_mutex[c]);
        fclose(fp_in);

        DPRINTF("[fp_index] 反序列化 %s: %d 条 ← %s\n", comp_names[c], count, path);
    }

    return 0;
}
