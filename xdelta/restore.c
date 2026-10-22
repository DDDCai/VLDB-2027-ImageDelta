/**
 * restore.c - 恢复模式
 *
 * 流程: 遍历压缩输出目录
 *   .cmp  → 解析头 → 递归取 base 原始字节 → xd3_decode_memory → 写 <rel>.jpg
 *   .jpg  → 回退保留的原图, 直接硬链接/复制到恢复目录 (保证恢复目录完整,
 *           可与输入数据集逐字节比对)
 *
 * base 原始字节的递归解析 (resolve_image) 是恢复端的核心: 差量链上任一层
 * 的 base 若自身也是差量 (被压缩过), 就先递归恢复它 —— 与参考实现
 * delta_decompress_a_chunk 的递归一致。已恢复的内容按字节数上限做 LRU
 * 缓存 (一个 base 常被多个文件引用, 避免重复递归解码)。
 *
 * 本工具无损: 恢复结果应与输入文件逐字节一致。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>
#include "xdelta.h"
#include "lru_cache.h"
#include "xd3_wrap.h"

/* 已恢复内容缓存上限 */
#ifndef XDELTA_RESTORE_MEMO_MAX
#define XDELTA_RESTORE_MEMO_MAX  (4ULL * 1024 * 1024 * 1024)
#endif

static lru_cache_t *g_memo   = NULL;
static const char  *g_in_dir  = NULL;
static const char  *g_out_dir = NULL;
static int g_restored = 0;   /* 由 .cmp 恢复的文件数 */
static int g_copied   = 0;   /* 回退保留原图 (链接/复制) 的文件数 */
static int g_errors   = 0;

static int is_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && strcasecmp(dot, ext) == 0;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* 读整个文件 (调用方 g_free); 失败返回 NULL */
static uint8_t *read_file_all(const char *path, size_t *len_out)
{
    *len_out = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t *data = g_malloc((size_t)size);
    if (!data) {
        fclose(fp);
        return NULL;
    }

    if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        g_free(data);
        return NULL;
    }
    fclose(fp);

    *len_out = (size_t)size;
    return data;
}

/* 写整个文件 (自动创建父目录); 返回 0 成功 */
static int write_file_all(const char *rel, const uint8_t *data, size_t len)
{
    char out_path[MAX_PATH_LEN * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", g_out_dir, rel);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[restore] 输出路径过长: %s/%s\n", g_out_dir, rel);
        return -1;
    }

    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[restore] 无法创建文件: %s\n", out_path);
        return -1;
    }
    size_t written = fwrite(data, 1, len, fp);
    fclose(fp);

    if (written != len) {
        fprintf(stderr, "[restore] 写入不完整: %s (%zu/%zu)\n", out_path, written, len);
        return -1;
    }
    return 0;
}

/* 回退保留的原图: 优先硬链接, 失败则字节复制 */
static int link_or_copy_file(const char *rel)
{
    char src[MAX_PATH_LEN * 2], dst[MAX_PATH_LEN * 2];
    snprintf(src, sizeof(src), "%s/%s", g_in_dir, rel);
    snprintf(dst, sizeof(dst), "%s/%s", g_out_dir, rel);

    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", dst);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    if (link(src, dst) == 0)
        return 0;
    if (errno == EEXIST) {
        if (unlink(dst) == 0 && link(src, dst) == 0)
            return 0;
    }

    /* 字节复制回退 (跨设备/不支持硬链接) */
    size_t len = 0;
    uint8_t *data = read_file_all(src, &len);
    if (!data) {
        fprintf(stderr, "[restore] 无法读取: %s\n", src);
        return -1;
    }
    int ret = write_file_all(rel, data, len);
    g_free(data);
    return ret;
}

static uint8_t *decode_cmp(const char *cmp_rel, size_t *len_out);

/**
 * resolve_image - 取图片 rel (相对输入目录) 的原始字节
 *
 * 顺序: 缓存命中 → <rel>.cmp 递归解码 → <rel>.jpg → <rel> 原名兜底。
 * 返回数据默认由缓存持有; *need_free = 1 时 (数据未入缓存) 由调用方释放。
 */
static uint8_t *resolve_image(const char *rel, size_t *len_out, int *need_free)
{
    *len_out = 0;
    *need_free = 0;

    uint8_t *cached = lru_cache_get(g_memo, rel, len_out);
    if (cached) return cached;

    char full[MAX_PATH_LEN * 2];
    char alt[MAX_PATH_LEN];

    /* ① base 自身是差量文件: 同路径 .cmp */
    path_replace_ext(rel, ".cmp", alt, sizeof(alt));
    snprintf(full, sizeof(full), "%s/%s", g_in_dir, alt);
    if (file_exists(full)) {
        size_t len = 0;
        uint8_t *bytes = decode_cmp(alt, &len);
        if (!bytes) return NULL;
        if (lru_cache_put(g_memo, rel, bytes, len) != 0)
            *need_free = 1;
        *len_out = len;
        return bytes;
    }

    /* ② base 保留原图 (扩展名统一为 .jpg) */
    path_replace_ext(rel, ".jpg", alt, sizeof(alt));
    snprintf(full, sizeof(full), "%s/%s", g_in_dir, alt);
    uint8_t *bytes = read_file_all(full, len_out);
    if (bytes) {
        if (lru_cache_put(g_memo, rel, bytes, *len_out) != 0)
            *need_free = 1;
        return bytes;
    }

    /* ③ 原始扩展名兜底 (例如 .jpeg) */
    snprintf(full, sizeof(full), "%s/%s", g_in_dir, rel);
    bytes = read_file_all(full, len_out);
    if (bytes) {
        if (lru_cache_put(g_memo, rel, bytes, *len_out) != 0)
            *need_free = 1;
        return bytes;
    }

    fprintf(stderr, "[restore] 无法定位 base: %s\n", rel);
    return NULL;
}

/**
 * decode_cmp - 递归解码一个 .cmp 文件 (cmp_rel 相对输入目录)
 * 返回原始字节 (需 g_free); 失败返回 NULL
 */
static uint8_t *decode_cmp(const char *cmp_rel, size_t *len_out)
{
    *len_out = 0;

    char full[MAX_PATH_LEN * 2];
    snprintf(full, sizeof(full), "%s/%s", g_in_dir, cmp_rel);

    size_t clen = 0;
    uint8_t *cbuf = read_file_all(full, &clen);
    if (!cbuf) {
        fprintf(stderr, "[restore] 无法读取 .cmp: %s\n", full);
        return NULL;
    }

    xdlt_cmp_t hdr;
    if (xdlt_cmp_parse(cbuf, clen, &hdr) != 0) {
        fprintf(stderr, "[restore] .cmp 头无效: %s\n", full);
        g_free(cbuf);
        return NULL;
    }

    /* 递归取 base 原始字节 */
    size_t base_len = 0;
    int    base_need_free = 0;
    uint8_t *base = resolve_image(hdr.base_rel_path, &base_len, &base_need_free);
    if (!base) {
        g_free(cbuf);
        return NULL;
    }

    size_t out_cap = (size_t)hdr.orig_size;
    uint8_t *out = g_malloc(out_cap ? out_cap : 1);
    if (!out) {
        if (base_need_free) g_free(base);
        g_free(cbuf);
        return NULL;
    }

    usize_t out_size = (usize_t)out_cap;
    /* flags=0: 流内带校验和 (编码端 XD3_ADLER32) 时解码端自动校验 */
    int ret = xd3_decode_memory(hdr.payload, (usize_t)hdr.payload_len,
                                base, (usize_t)base_len,
                                out, &out_size, (usize_t)out_cap, 0);
    if (base_need_free)
        g_free(base);
    g_free(cbuf);

    if (ret != 0) {
        fprintf(stderr, "[restore] 解码失败 (%s): %s\n", xd3_strerror(ret), full);
        g_free(out);
        return NULL;
    }
    if ((uint64_t)out_size != hdr.orig_size) {
        fprintf(stderr, "[restore] 解码长度不符: %s (%lu != %lu)\n", full,
                (unsigned long)out_size, (unsigned long)hdr.orig_size);
        g_free(out);
        return NULL;
    }

    *len_out = (size_t)out_size;
    return out;
}

/* 恢复一个 .cmp: 输出同名 .jpg */
static int restore_one_cmp(const char *cmp_rel)
{
    char jpg_rel[MAX_PATH_LEN];
    path_replace_ext(cmp_rel, ".jpg", jpg_rel, sizeof(jpg_rel));

    size_t len = 0;
    int    need_free = 0;
    uint8_t *bytes = resolve_image(jpg_rel, &len, &need_free);
    if (!bytes)
        return -1;

    int ret = write_file_all(jpg_rel, bytes, len);
    if (need_free)
        g_free(bytes);
    return ret;
}

/* ============================================================
 *  单图恢复 (供 bench_restore_xdelta 用)
 * ============================================================ */

/**
 * restore_run_single - 只恢复 rel_cmp 这一个文件
 *
 * 读该 .cmp → 递归解开 base 链 (链上文件只在内存中还原, **不落盘**,
 * 即 "中间被引用文件不恢复") → xd3 解码 → 写 <out>/<rel>.jpg。
 * 每次调用独立创建/销毁记忆化缓存: 调用之间无跨图复用, 即 "只恢复该图"
 * 的冷恢复, 与 bench_restore_pxdedup 的单图口径一致。
 */
int restore_run_single(const char *rel_cmp, const char *input_dir,
                       const char *output_dir)
{
    if (!rel_cmp || !input_dir || !output_dir) return -1;
    if (!is_ext(rel_cmp, ".cmp")) {
        fprintf(stderr, "[restore] 单图恢复输入必须是 .cmp: %s\n", rel_cmp);
        return -1;
    }

    g_in_dir  = input_dir;
    g_out_dir = output_dir;
    g_restored = g_copied = g_errors = 0;

    g_memo = lru_cache_new((size_t)XDELTA_RESTORE_MEMO_MAX);
    if (!g_memo) {
        fprintf(stderr, "[restore] 缓存初始化失败\n");
        return -1;
    }

    ensure_dir_exists(output_dir);

    int ret = restore_one_cmp(rel_cmp);

    lru_cache_free(g_memo);
    g_memo = NULL;
    return ret;
}

/**
 * restore_run_single_mem - 只恢复 rel_cmp 这一个文件到内存
 *
 * 与 restore_run_single 同一条解码路径 (base 链只在内存解开), 但不写
 * <out>/<rel>.jpg, 而是把还原后的 JPEG 字节拷贝给调用方 (g_malloc)。
 * 供 bench "恢复出 jpg 后立即解码出像素" 且不需要落盘/ iqa 的场景。
 */
int restore_run_single_mem(const char *rel_cmp, const char *input_dir,
                           uint8_t **out_data, size_t *out_len)
{
    if (!rel_cmp || !input_dir || !out_data || !out_len) return -1;
    *out_data = NULL;
    *out_len  = 0;
    if (!is_ext(rel_cmp, ".cmp")) {
        fprintf(stderr, "[restore] 单图恢复输入必须是 .cmp: %s\n", rel_cmp);
        return -1;
    }

    g_in_dir  = input_dir;
    g_out_dir = NULL;
    g_restored = g_copied = g_errors = 0;

    g_memo = lru_cache_new((size_t)XDELTA_RESTORE_MEMO_MAX);
    if (!g_memo) {
        fprintf(stderr, "[restore] 缓存初始化失败\n");
        return -1;
    }

    /* 按恢复目标 rel 取字节: resolve_image 优先解 .cmp, 其次读保留原图 */
    char jpg_rel[MAX_PATH_LEN];
    path_replace_ext(rel_cmp, ".jpg", jpg_rel, sizeof(jpg_rel));

    size_t len = 0;
    int    need_free = 0;
    uint8_t *bytes = resolve_image(jpg_rel, &len, &need_free);

    int ret = -1;
    if (bytes) {
        uint8_t *copy = g_malloc(len ? len : 1);
        if (copy) {
            memcpy(copy, bytes, len);
            *out_data = copy;
            *out_len  = len;
            ret = 0;
        }
        if (need_free) g_free(bytes);
    }

    lru_cache_free(g_memo);
    g_memo = NULL;
    return ret;
}

/**
 * restore_count_chain - 统计一个 .cmp 的 base 链跳数 (引用文件数)
 *
 * 1 = base 是保留原图 (链在此结束); 2 = base 自身也是差量, 再引一层...
 * 返回跳数; 读取/解析失败返回 -1。只读 .cmp 头, 不做解码 —— bench 在
 * 计时前做静态统计, 不扰动时延测量。
 */
int restore_count_chain(const char *rel_cmp, const char *input_dir)
{
    if (!rel_cmp || !input_dir) return -1;

    char cur[MAX_PATH_LEN];
    if (strlen(rel_cmp) >= sizeof(cur)) return -1;
    snprintf(cur, sizeof(cur), "%s", rel_cmp);

    for (int hops = 1; hops <= XDELTA_CHAIN_MAX_DEPTH + 2; hops++) {
        char full[MAX_PATH_LEN * 2];
        snprintf(full, sizeof(full), "%s/%s", input_dir, cur);

        size_t clen = 0;
        uint8_t *cbuf = read_file_all(full, &clen);
        if (!cbuf) return -1;

        xdlt_cmp_t hdr;
        int parsed = (xdlt_cmp_parse(cbuf, clen, &hdr) == 0);
        g_free(cbuf);
        if (!parsed) return -1;

        /* base 自身也是差量文件 (同路径 .cmp 存在) → 链继续 */
        char base_cmp[MAX_PATH_LEN];
        path_replace_ext(hdr.base_rel_path, ".cmp", base_cmp, sizeof(base_cmp));
        if (strlen(base_cmp) >= sizeof(cur)) return -1;

        char base_full[MAX_PATH_LEN * 2];
        snprintf(base_full, sizeof(base_full), "%s/%s", input_dir, base_cmp);
        if (!file_exists(base_full))
            return hops;   /* base 是保留原图, 链在此结束 */

        snprintf(cur, sizeof(cur), "%s", base_cmp);
    }

    return -1;   /* 超过链深上限: 视为异常 */
}

/* ============================================================
 *  目录递归遍历
 * ============================================================ */

#define RSTACK_INIT_CAP   1024
#define RSTACK_GROW_STEP  1024
static DIR   *g_rdir       = NULL;
static char   g_rcur_dir[MAX_PATH_LEN];
static char **g_rstack     = NULL;
static int    g_rstack_cap = 0;
static int    g_rstack_top = -1;

static void rdir_push(const char *path)
{
    if (g_rstack_top + 1 >= g_rstack_cap) {
        int new_cap = g_rstack_cap + RSTACK_GROW_STEP;
        char **ns = realloc(g_rstack, (size_t)new_cap * sizeof(char *));
        if (!ns) {
            fprintf(stderr, "[restore] 目录栈扩容失败, 忽略: %s\n", path);
            return;
        }
        g_rstack = ns;
        g_rstack_cap = new_cap;
    }
    g_rstack[++g_rstack_top] = strdup(path);
    if (!g_rstack[g_rstack_top]) {
        fprintf(stderr, "[restore] 目录路径分配失败, 忽略: %s\n", path);
        g_rstack_top--;
    }
}

static int rdir_pop(char *out, size_t out_size)
{
    if (g_rstack_top < 0) return -1;
    char *p = g_rstack[g_rstack_top];
    g_rstack_top--;
    if (p) {
        strncpy(out, p, out_size - 1);
        out[out_size - 1] = '\0';
        free(p);
        return 0;
    }
    return -1;
}

static int rdir_open_next(void)
{
    char next[MAX_PATH_LEN];
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    if (rdir_pop(next, sizeof(next)) != 0) return -1;
    g_rdir = opendir(next);
    if (!g_rdir) { perror("[restore] opendir 失败"); return -1; }
    strncpy(g_rcur_dir, next, MAX_PATH_LEN - 1);
    g_rcur_dir[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

static void rdir_cleanup(void)
{
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    for (int i = 0; i <= g_rstack_top; i++) { free(g_rstack[i]); g_rstack[i] = NULL; }
    free(g_rstack);
    g_rstack = NULL;
    g_rstack_top = -1;
    g_rstack_cap = 0;
}

int restore_run(const char *input_dir, const char *output_dir)
{
    if (!input_dir || !output_dir) return -1;

    DPRINTF("[restore] 开始恢复: %s → %s\n", input_dir, output_dir);

    ensure_dir_exists(output_dir);

    g_in_dir  = input_dir;
    g_out_dir = output_dir;
    g_restored = g_copied = g_errors = 0;
    g_memo = lru_cache_new((size_t)XDELTA_RESTORE_MEMO_MAX);
    if (!g_memo) {
        fprintf(stderr, "[restore] 缓存初始化失败\n");
        return -1;
    }

    size_t root_len = strlen(input_dir);
    g_rstack_top = -1;
    g_rstack_cap = RSTACK_INIT_CAP;
    g_rstack = malloc((size_t)g_rstack_cap * sizeof(char *));
    if (!g_rstack) {
        fprintf(stderr, "[restore] 目录栈初始化失败\n");
        lru_cache_free(g_memo);
        g_memo = NULL;
        return -1;
    }
    rdir_push(input_dir);
    if (rdir_open_next() != 0) {
        fprintf(stderr, "[restore] 无法打开输入目录: %s\n", input_dir);
        rdir_cleanup();
        lru_cache_free(g_memo);
        g_memo = NULL;
        return -1;
    }

    struct dirent *entry;
    for (;;) {
        while ((entry = readdir(g_rdir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;

            char full_path[MAX_PATH_LEN * 2];
            snprintf(full_path, sizeof(full_path), "%s/%s", g_rcur_dir, entry->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0)
                continue;

            if (S_ISDIR(st.st_mode)) {
                rdir_push(full_path);
                continue;
            }
            if (!S_ISREG(st.st_mode))
                continue;

            /* 相对输入目录的路径 */
            const char *rel = full_path + root_len;
            while (*rel == '/') rel++;
            if (*rel == '\0' || strlen(rel) >= MAX_PATH_LEN)
                continue;

            if (is_ext(entry->d_name, ".cmp")) {
                if (restore_one_cmp(rel) == 0)
                    g_restored++;
                else
                    g_errors++;
            } else if (is_ext(entry->d_name, ".jpg") || is_ext(entry->d_name, ".jpeg")) {
                /* 回退保留的原图: 直接进恢复目录, 保证恢复目录完整 */
                if (link_or_copy_file(rel) == 0)
                    g_copied++;
                else
                    g_errors++;
            }
        }

        if (rdir_open_next() != 0)
            break;
    }

    rdir_cleanup();

    DPRINTF("[restore] 恢复完成: %d 个 .cmp → jpg, %d 个原图直接保留, %d 个失败\n",
            g_restored, g_copied, g_errors);

    lru_cache_free(g_memo);
    g_memo = NULL;

    return g_errors == 0 ? 0 : -1;
}
