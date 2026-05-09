/**
 * pipe_read.c - Pipe 1: 读取 JPEG 文件 (I/O 阶段)
 *
 * 遍历 input_dir, 逐个读取 .jpg/.jpeg 文件路径及完整文件内容到内存
 * 这样 pipe_decode 可以直接解码内存数据, 不触发磁盘 I/O
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "image_dedup.h"

/* 内部状态: 目录遍历 */
static DIR           *g_dir       = NULL;
static struct dirent *g_entry     = NULL;
static char           g_input_dir[MAX_PATH_LEN];

/* 判断文件名是否为 JPEG 后缀 */
static int is_jpeg_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0);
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

    /* 在目录中寻找下一个 JPEG 文件 */
    while ((g_entry = readdir(g_dir)) != NULL) {
        if (!is_jpeg_file(g_entry->d_name))
            continue;

        /* 拼接完整路径 */
        snprintf(item->filepath, MAX_PATH_LEN, "%s/%s",
                 g_input_dir, g_entry->d_name);

        /* 使用 stat 确认是普通文件 */
        struct stat st;
        if (stat(item->filepath, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        /* 读取整个文件到内存 */
        FILE *fp = fopen(item->filepath, "rb");
        if (!fp) {
            perror("[pipe_read] fopen 失败");
            return -1;
        }

        fseek(fp, 0, SEEK_END);
        long file_size = ftell(fp);
        fseek(fp, 0, SEEK_SET);

        if (file_size <= 0) {
            fprintf(stderr, "[pipe_read] 文件为空或获取大小失败: %s\n", item->filepath);
            fclose(fp);
            return -1;
        }

        item->raw_data = g_malloc((size_t)file_size);
        if (!item->raw_data) {
            fprintf(stderr, "[pipe_read] 内存分配失败 (%ld bytes): %s\n",
                    file_size, item->filepath);
            fclose(fp);
            return -1;
        }

        size_t nread = fread(item->raw_data, 1, (size_t)file_size, fp);
        fclose(fp);

        if ((long)nread != file_size) {
            fprintf(stderr, "[pipe_read] 读取不完整: 期望 %ld, 实际 %zu: %s\n",
                    file_size, nread, item->filepath);
            g_free(item->raw_data);
            item->raw_data = NULL;
            return -1;
        }

        item->raw_size = nread;
        item->orig_jpg_size = nread;

        DPRINTF("[pipe_read] 读取文件: %s (%zu bytes)\n", item->filepath, item->raw_size);
        return 0;
    }

    /* 没有更多文件 */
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
