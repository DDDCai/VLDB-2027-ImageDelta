/**
 * utils.c - 辅助工具函数
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "image_dedup.h"

gboolean feature_equal(const feature_t *a, const feature_t *b)
{
    if (!a || !b) return FALSE;
    return memcmp(a->vector, b->vector, FEATURE_DIM) == 0;
}

guint feature_hash(const feature_t *f)
{
    if (!f) return 0;
    uint64_t val = 0;
    for (int i = 0; i < FEATURE_DIM; i++)
        val |= ((uint64_t)f->vector[i]) << (i * 8);
    return g_int64_hash(&val);
}

int ensure_dir_exists(const char *dir_path)
{
    if (!dir_path) return -1;

    struct stat st;
    if (stat(dir_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 0;
        fprintf(stderr, "[utils] '%s' 已存在但不是目录\n", dir_path);
        return -1;
    }

    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", dir_path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0) {
        perror("[utils] mkdir 失败");
        return -1;
    }
    return 0;
}

const char *get_filename_from_path(const char *path)
{
    if (!path) return NULL;
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    const char *sep = slash > backslash ? slash : backslash;
    return sep ? sep + 1 : path;
}
