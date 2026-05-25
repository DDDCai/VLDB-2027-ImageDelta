/**
 * pipe_read.c - Stage 1: 读取 JPEG 文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "recompress.h"

static DIR           *g_dir       = NULL;
static struct dirent *g_entry     = NULL;
static char           g_input_dir[MAX_PATH_LEN];

static int is_supported_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".jpg")   == 0 ||
            strcasecmp(ext, ".jpeg")  == 0 ||
            strcasecmp(ext, ".jxl")   == 0 ||
            strcasecmp(ext, ".cheng") == 0 ||
            strcasecmp(ext, ".mlic")  == 0);
}

int pipe_read_init(const char *input_dir)
{
    strncpy(g_input_dir, input_dir, MAX_PATH_LEN - 1);
    g_input_dir[MAX_PATH_LEN - 1] = '\0';

    g_dir = opendir(g_input_dir);
    if (!g_dir) {
        perror("[pipe_read] opendir 失败");
        return -1;
    }

    DPRINTF("[pipe_read] 初始化完成, 输入目录: %s\n", g_input_dir);
    return 0;
}

int pipe_read_process(pipe_item_t *item)
{
    if (!g_dir) return -1;

    while ((g_entry = readdir(g_dir)) != NULL) {
        if (!is_supported_file(g_entry->d_name))
            continue;

        snprintf(item->filepath, MAX_PATH_LEN, "%s/%s", g_input_dir, g_entry->d_name);

        struct stat st;
        if (stat(item->filepath, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        FILE *fp = fopen(item->filepath, "rb");
        if (!fp) {
            perror("[pipe_read] fopen 失败");
            return -1;
        }

        fseek(fp, 0, SEEK_END);
        long file_size = ftell(fp);
        fseek(fp, 0, SEEK_SET);

        if (file_size <= 0) {
            fprintf(stderr, "[pipe_read] 文件为空: %s\n", item->filepath);
            fclose(fp);
            return -1;
        }

        item->raw_data = g_malloc((size_t)file_size);
        if (!item->raw_data) {
            fclose(fp);
            return -1;
        }

        size_t nread = fread(item->raw_data, 1, (size_t)file_size, fp);
        fclose(fp);

        if ((long)nread != file_size) {
            fprintf(stderr, "[pipe_read] 读取不完整: %s\n", item->filepath);
            g_free(item->raw_data);
            item->raw_data = NULL;
            return -1;
        }

        item->raw_size  = nread;
        item->orig_size = (size_t)file_size;

        DPRINTF("[pipe_read] 读取文件: %s (%zu bytes)\n", item->filepath, item->raw_size);
        return 0;
    }

    DPRINTF("[pipe_read] 目录遍历完毕, 无更多文件\n");
    return 1;  /* 返回非0表示结束 */
}

void pipe_read_cleanup(void)
{
    if (g_dir) {
        closedir(g_dir);
        g_dir = NULL;
    }
    DPRINTF("[pipe_read] 资源已释放\n");
}
