/**
 * pipe_write.c - 写入输出文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "image_dedup.h"
#include "common/jxl_codec.h"

static const char *g_output_dir = NULL;

/* ============================================================
 *  base 图片路径记录 (仅 compass 方法)
 *
 *  compass 实验需要 base 图清单 (最终保留原图、未压缩的图)。write 阶段
 *  是 base 判定的权威位置 (无差量 / 反压缩放弃均在此计入 base_images),
 *  故在此累计 base 图片绝对路径, 流水线结束时写入
 *  <输出目录>/base_images.txt (与 compress.log 同级, 每行一个绝对路径)。
 * ============================================================ */
static GPtrArray *g_base_paths    = NULL;   /* char* 元素, g_free 释放 */
static gboolean   g_base_paths_on = FALSE;  /* 仅 compass 方法启用 */

/* 绝对路径归一化。g_canonicalize_filename 自 glib 2.58 起才提供, 本机 glib
 * 2.56 无该符号 (编译隐式声明、链接报 undefined reference), 故改用 realpath:
 * realpath 会解析软链并要求路径存在, base 图在 write 阶段已成功读取, 正常
 * 情况下存在; 失败时退回原样 (已是绝对路径) 或拼接 cwd, 保证结果仍为绝对
 * 路径。两种来源均可用 g_free 释放 (realpath 底层为 malloc)。 */
static char *canonicalize_filepath(const char *path)
{
    if (!path || !*path) return NULL;

    char *abs = realpath(path, NULL);
    if (abs) return abs;

    if (path[0] == '/') return g_strdup(path);

    char *cwd = g_get_current_dir();
    abs = g_build_filename(cwd, path, NULL);
    g_free(cwd);
    return abs;
}

/* 记录一条 base 图片绝对路径 (write 阶段单线程调用, 无需加锁)。
 * item->filepath 通常已是绝对路径 (pipeline 输入目录为绝对路径),
 * 仍统一经 canonicalize_filepath 归一化, 保证落盘恒为绝对路径 */
static void record_base_path(const pipe_item_t *item)
{
    if (!g_base_paths_on || !g_base_paths) return;
    char *abs = canonicalize_filepath(item->filepath);
    if (!abs) return;
    g_ptr_array_add(g_base_paths, abs);
}

/* 流水线结束: base 图片绝对路径清单写入 <输出目录>/base_images.txt */
static void flush_base_paths(void)
{
    const char *odir = g_pipeline_output_dir;
    if (!g_base_paths || !odir) return;

    char path[MAX_PATH_LEN * 2];
    int n = snprintf(path, sizeof(path), "%s/base_images.txt", odir);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        fprintf(stderr, "[pipe_write] base 路径记录文件名过长: %s\n", odir);
        return;
    }

    ensure_dir_exists(odir);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "[pipe_write] 无法写入 base 路径记录: %s\n", path);
        return;
    }
    for (guint i = 0; i < g_base_paths->len; i++)
        fprintf(fp, "%s\n", (const char *)g_ptr_array_index(g_base_paths, i));
    fclose(fp);

    DPRINTF("[pipe_write] base 图片路径记录: %s (%u 条)\n",
            path, g_base_paths->len);
}

/* 释放 item->diff 的所有中间数据 (含 compressed)。
 * write 阶段结束后 diff 中间数据已完成使命, 不再需要。
 * item 之后可能作为 base 缓存在 g_item_table 中, 提前释放可显著
 * 降低缓存内存占用 (这些字段不计入 pipe_item_estimate_memory)。 */
static void diff_clear_all(pipe_item_t *item)
{
    g_free(item->diff.y_diff);        item->diff.y_diff = NULL;
    g_free(item->diff.cb_diff);       item->diff.cb_diff = NULL;
    g_free(item->diff.cr_diff);       item->diff.cr_diff = NULL;
    g_free(item->diff.kept_bitmap);   item->diff.kept_bitmap = NULL;
    g_free(item->diff.kept_jpeg);     item->diff.kept_jpeg = NULL;
    g_free(item->diff.kept_jls);      item->diff.kept_jls = NULL;
    item->diff.kept_jls_len = 0;
    g_free(item->diff.y_dct_res);     item->diff.y_dct_res = NULL;
    g_free(item->diff.cb_dct_res);    item->diff.cb_dct_res = NULL;
    g_free(item->diff.cr_dct_res);    item->diff.cr_dct_res = NULL;
    g_free(item->diff.commands);      item->diff.commands = NULL;
    g_free(item->diff.unique_bitmap); item->diff.unique_bitmap = NULL;
    g_free(item->diff.unique_jpeg);   item->diff.unique_jpeg = NULL;
    g_free(item->diff.compressed);    item->diff.compressed = NULL;
    item->diff.y_diff_len = 0;
    item->diff.cb_diff_len = 0;
    item->diff.cr_diff_len = 0;
    item->diff.kept_bitmap_len = 0;
    item->diff.kept_jpeg_len = 0;
    item->diff.y_dct_res_len = 0;
    item->diff.cb_dct_res_len = 0;
    item->diff.cr_dct_res_len = 0;
    item->diff.commands_len = 0;
    item->diff.unique_bitmap_len = 0;
    item->diff.unique_jpeg_len = 0;
    item->diff.compressed_len = 0;
}

int pipe_write_init(void)
{
    /* base 图片路径记录: compass 与 localfeat 基线都启用
     * (实验分析用: bench_abs_delta 依赖它把保留原图也计入恢复时延/|Δ|) */
    const method_desc_t *m = method_get_current();
    if (m && (m->method_id == METHOD_COMPASS ||
              m->method_id == METHOD_LOCALFEAT)) {
        g_base_paths = g_ptr_array_new_with_free_func(g_free);
        g_base_paths_on = TRUE;
    }
    return 0;
}

void pipe_write_cleanup(void)
{
    if (g_base_paths) {
        flush_base_paths();
        g_ptr_array_free(g_base_paths, TRUE);
        g_base_paths = NULL;
    }
    g_base_paths_on = FALSE;
    g_output_dir = NULL;
}

/* cmp 头布局: magic(4) + version(2) + method_id(2) + compress_method_id(2)
 * + base_path_len(4, 偏移10, LE) + base_path(偏移14, 变长) + ... */
#define CMP_HDR_BASE_PATH_LEN_OFF 10
#define CMP_HDR_BASE_PATH_OFF     14

static inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/**
 * locate_base_cmp - 计算 base 的 cmp 落盘路径并检查其存在性
 *
 * write 阶段单线程 FIFO 保证 base 先于其引用者被本阶段处理, 因此 stat
 * base 的 cmp 落盘路径即可确定 base 的最终形态, 无需回退表。
 * 返回 TRUE = base 的 cmp 已存在 (base 已压缩); FALSE = base 保留 jpg
 * (base图/反压缩放弃/write IO失败) 或路径信息缺失。
 * 供 base_path 形态改写与差量链层数修正 (§7.7) 共用。
 */
static gboolean locate_base_cmp(pipe_item_t *item, const char *odir,
                                char *base_cmp, size_t cap)
{
    if (item->match_filepath[0] == '\0') return FALSE;
    if (!odir || !g_pipeline_input_dir) return FALSE;

    /* base 的 rel_path: match_filepath 剥离 input_dir 前缀 */
    const char *rel = item->match_filepath;
    size_t ilen = strlen(g_pipeline_input_dir);
    if (strncmp(rel, g_pipeline_input_dir, ilen) == 0) {
        rel += ilen;
        while (*rel == '/') rel++;
    }

    /* base 的 cmp 落盘路径: rel 的 .jpg/.jpeg → .cmp, 前缀输出目录 */
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    if (dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0))
        rlen = (size_t)(dot - rel);
    int n = snprintf(base_cmp, cap, "%s/%.*s.cmp", odir, (int)rlen, rel);
    if (n < 0 || (size_t)n >= cap) return FALSE;

    struct stat st;
    return stat(base_cmp, &st) == 0;
}

/**
 * locate_base_artifact - 定位 base 的最终落盘产物 (cmp / .jxl / .jls)
 *
 * 与 locate_base_cmp 相同的 rel 推导; 依次探测 base 的 .cmp 与
 * (--base-codec 模式下) .jxl / .jls。命中返回 TRUE 并把产物绝对路径
 * 写入 base_artifact, 供 cur 的 base_path 形态改写。
 * 仅用于 base_path 改写; 层数权威化 (fix_depth) 必须保持 cmp-only
 * 语义 —— .jxl/.jls base 无差量父代, 链层数仍为第 1 层。
 */
static gboolean locate_base_artifact(pipe_item_t *item, const char *odir,
                                     char *base_artifact, size_t cap)
{
    if (locate_base_cmp(item, odir, base_artifact, cap))
        return TRUE;
    /* base 产物扩展名按当前压缩模式确定 (单次运行内产物形态一致) */
    const char *ext = NULL;
    if (g_compress_base_jxl)                ext = ".jxl";
    else if (g_base_codec == BASE_CODEC_JPEGLS) ext = ".jls";
    if (!ext) return FALSE;
    if (item->match_filepath[0] == '\0') return FALSE;
    if (!odir || !g_pipeline_input_dir) return FALSE;

    const char *rel = item->match_filepath;
    size_t ilen = strlen(g_pipeline_input_dir);
    if (strncmp(rel, g_pipeline_input_dir, ilen) == 0) {
        rel += ilen;
        while (*rel == '/') rel++;
    }

    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    if (dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0))
        rlen = (size_t)(dot - rel);
    int n = snprintf(base_artifact, cap, "%s/%.*s%s",
                     odir, (int)rlen, rel, ext);
    if (n < 0 || (size_t)n >= cap) return FALSE;

    struct stat st;
    return stat(base_artifact, &st) == 0;
}

/**
 * rewrite_base_path_to_cmp - 形态记录: base 已写成 cmp 时改写 cur 的 base_path
 *
 * base 的 cmp 存在 → base 已压缩, 其 jpg 将来可能被删除 → cur 的
 * base_path 改写为 base 的 cmp 路径 (恢复端据此先恢复 base 再恢复 cur);
 * 不存在 → base 保留 jpg → 保持 compress 阶段写入的原始 jpg 路径
 * (match_filepath) 不动。--jxl-base 模式下 base 的 .jxl 同样视为已压缩
 * 形态, base_path 改写为 .jxl 路径 (恢复端按扩展名先解码 base)。
 *
 * base_path 是变长字段, 改写需重组 buffer (base_path 之后各段整体搬移),
 * base_path_len 同步更新。改写失败 (内存不足) 不致命: base_path 仍指 jpg,
 * 实验场景下 jpg 存在, 恢复不受影响。
 */
static void rewrite_base_path_to_cmp(pipe_item_t *item, const char *odir)
{
    if (!item->diff.compressed || item->diff.compressed_len == 0) return;

    uint8_t *buf = item->diff.compressed;
    size_t total = item->diff.compressed_len;
    if (total < CMP_HDR_BASE_PATH_OFF ||
        memcmp(buf, CMP_MAGIC, CMP_MAGIC_LEN) != 0)
        return;

    char base_cmp[MAX_PATH_LEN * 2];
    if (!locate_base_artifact(item, odir, base_cmp, sizeof(base_cmp)))
        return;   /* base 未写成 cmp/jxl (保留 jpg), base_path 不动 */

    uint32_t old_len;
    memcpy(&old_len, buf + CMP_HDR_BASE_PATH_LEN_OFF, 4);   /* LE 读 */
    if ((size_t)CMP_HDR_BASE_PATH_OFF + old_len > total) return;  /* 防御 */

    uint32_t new_len = (uint32_t)strlen(base_cmp);
    size_t tail = total - CMP_HDR_BASE_PATH_OFF - old_len;
    size_t new_total = CMP_HDR_BASE_PATH_OFF + (size_t)new_len + tail;

    uint8_t *nb = g_malloc(new_total);
    if (!nb) return;
    memcpy(nb, buf, CMP_HDR_BASE_PATH_LEN_OFF);
    put_u32_le(nb + CMP_HDR_BASE_PATH_LEN_OFF, new_len);
    memcpy(nb + CMP_HDR_BASE_PATH_OFF, base_cmp, new_len);
    memcpy(nb + CMP_HDR_BASE_PATH_OFF + new_len,
           buf + CMP_HDR_BASE_PATH_OFF + old_len, tail);
    g_free(buf);
    item->diff.compressed = nb;
    item->diff.compressed_len = new_total;

    DPRINTF("[pipe_write] base 已压缩为 cmp, base_path 改写: %s\n", base_cmp);
}

/* ============================================================
 *  --jxl-base: base 图 JPEG-XL 落盘支持
 * ============================================================ */

/**
 * remove_stale_base_jxl - 角色交换 (§7.9) 后清理首次 base write 的陈旧 .jxl
 *
 * --jxl-base 模式下重注入项的首次 base write 已落盘 <rel>.jxl; 第二次
 * 流转成功落盘 .cmp 后该产物作废 (同一图不允许 cmp/jxl 双形态), 删除
 * 并返回其大小 (供 output_total 净额修正)。不存在返回 orig_jpg_size
 * (防御: 退回默认口径的修正基数)。
 */
static uint64_t remove_stale_base_jxl(pipe_item_t *item, const char *odir)
{
    const char *base = (item->rel_path[0] != '\0')
                       ? item->rel_path
                       : get_filename_from_path(item->filepath);
    if (!base || !odir) return item->orig_jpg_size;

    size_t blen = strlen(base);
    const char *dot = strrchr(base, '.');
    if (dot) blen = (size_t)(dot - base);

    char jxl_path[MAX_PATH_LEN * 2];
    int n = snprintf(jxl_path, sizeof(jxl_path), "%s/%.*s.jxl",
                     odir, (int)blen, base);
    if (n < 0 || (size_t)n >= sizeof(jxl_path)) return item->orig_jpg_size;

    struct stat st;
    if (stat(jxl_path, &st) != 0) return item->orig_jpg_size;
    remove(jxl_path);
    DPRINTF("[pipe_write] 角色交换: 删除首次 base write 的陈旧 .jxl: %s\n",
            jxl_path);
    return (uint64_t)st.st_size;
}

/**
 * write_base_file - 通用 base 产物落盘 (.jxl / .jls)
 * @data:     产物数据 (仅写盘, 不取得所有权)
 * @rel_base: rel_path 或文件名 (扩展名替换为 @ext)
 * @ext:      产物扩展名 (".jxl" / ".jls")
 * 返回:      写入字节数, 失败返回 0
 */
static size_t write_base_file(pipe_item_t *item, const uint8_t *data,
                              size_t data_len, const char *rel_base,
                              const char *odir, const char *ext)
{
    (void)item;   /* 预留: 与 base 分支共用签名, 当前仅用 rel/odir */
    if (!data || data_len == 0 || !rel_base || !odir || !ext) return 0;

    size_t blen = strlen(rel_base);
    const char *dot = strrchr(rel_base, '.');
    if (dot) blen = (size_t)(dot - rel_base);
    if (blen == 0 || blen > MAX_PATH_LEN - 5) return 0;

    char out_path[MAX_PATH_LEN * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%.*s%s",
                     odir, (int)blen, rel_base, ext);
    if (n < 0 || (size_t)n >= sizeof(out_path)) return 0;

    /* 创建父目录 (rel_base 可能含子目录结构) */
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
        fprintf(stderr, "[pipe_write] 无法创建 base 产物文件: %s\n", out_path);
        return 0;
    }
    size_t written = fwrite(data, 1, data_len, fp);
    fclose(fp);
    if (written != data_len) {
        fprintf(stderr, "[pipe_write] base 产物写入不完整: %s (%zu/%zu)\n",
                out_path, written, data_len);
        return 0;
    }

    DPRINTF("[pipe_write] 已写入 base 产物: %s (%zu bytes)\n", out_path, written);
    return written;
}

/**
 * write_abandon_jxl - 反压缩放弃图的 JPEG-XL 退化落盘 (--jxl-base)
 *
 * 默认模式放弃压缩 = 原图保留 (既非 cmp 亦非 jxl); --jxl-base 模式下
 * 最终形态只允许 .cmp/.jxl 两种, 放弃的差量图退化为 JXL 落盘 (JXL
 * 解码与原图逐字节一致, 子代 base_path 改写后的恢复不受影响)。
 * compress 阶段原始字节已释放, 此处重读 item->filepath。
 * 返回写入字节数, 失败返回 0 (回退原图保留语义)。
 */
static size_t write_abandon_jxl(pipe_item_t *item, const char *odir)
{
    size_t jpg_len = 0;
    uint8_t *jpg = jxl_read_file(item->filepath, &jpg_len);
    if (!jpg) {
        fprintf(stderr, "[pipe_write] 放弃图原图读取失败, 回退原图保留: %s\n",
                item->filepath);
        return 0;
    }

    uint8_t *jxl = NULL;
    size_t jxl_len = 0;
    int rc = jxl_encode_jpeg(jpg, jpg_len, &jxl, &jxl_len);
    g_free(jpg);
    if (rc != 0) {
        fprintf(stderr, "[pipe_write] 放弃图 JXL 编码失败, 回退原图保留: %s\n",
                item->filepath);
        return 0;
    }

    const char *rel_base = (item->rel_path[0] != '\0')
                           ? item->rel_path
                           : get_filename_from_path(item->filepath);
    size_t written = write_base_file(item, jxl, jxl_len, rel_base, odir, ".jxl");
    g_free(jxl);
    return written;
}

int pipe_write_process(pipe_item_t *item, const char *output_dir)
{
    if (!item) return -1;

    /* --jxl-base: base 图在 compress 阶段的 JPEG-XL 产物 (item->base_jxl
     * 标记, output_path 已置 .jxl) → 落盘 .jxl。统计按 base 口径
     * (orig 计原图、output 计 jxl); 角色交换重注入项 (§7.9) 首次 base
     * write 已计过且产物内容相同, 跳过统计防双计。 */
    if (item->base_jxl && item->diff.compressed && item->diff.compressed_len > 0) {
        const char *odir = output_dir ? output_dir : g_output_dir;
        if (!odir) odir = item->output_dir;
        if (!odir) {
            fprintf(stderr, "[pipe_write] 无输出目录\n");
            return -1;
        }

        size_t written = write_base_file(item, item->diff.compressed,
                                        item->diff.compressed_len,
                                        (item->rel_path[0] != '\0')
                                            ? item->rel_path
                                            : get_filename_from_path(item->filepath),
                                        odir, ".jxl");
        if (written == 0) {
            fprintf(stderr, "[pipe_write] base jxl 写盘失败, 回退原图保留: %s\n",
                    item->filepath);
            g_free(item->diff.compressed);   /* 释放 jxl 产物缓冲 */
            item->diff.compressed = NULL;    /* 交由下方 base 分支按原图保留 */
            item->diff.compressed_len = 0;
        } else {
            item->state = ITEM_LOSSLESS;    /* jxl 无损 = 纯无损链 */
            search_write_fallback_publish(item);
            if (!item->swapped_recompress) {
                g_exp_stats.orig_total   += item->orig_jpg_size;
                g_exp_stats.output_total += item->diff.compressed_len;
                /* --jxl-base: base 已被压缩 → 不计入 base (只有未压缩图
                 * 才计为 base), 按非base口径统计 (jxl 无损 → 无损压缩数) */
                g_exp_stats.nonbase_orig   += item->orig_jpg_size;
                g_exp_stats.nonbase_output += item->diff.compressed_len;
                g_exp_stats.nonbase_images++;
                g_exp_stats.lossless_images++;
                g_exp_stats.total_images++;
                /* 已是输出产物, 不记 base_images.txt (该清单语义 = 保留原图) */
            }
            DPRINTF("[pipe_write] base 图片 (jxl): %s\n",
                    get_filename_from_path(item->filepath));
            diff_clear_all(item);
            return 0;
        }
    }

    /* --base-codec jpegls: base 图在 search 阶段往返的 .jls 位流
     * (compress 阶段已转移至 diff.compressed) → 落盘 .jls。
     * 与 jxl 的差异: base 为有损产物 —— state 保持 LOSSY (settle 时已
     * 按 LOSSY + base_jpegls 入索引/副本, 子代走 SIGNED_QUANT, 此处不
     * 经 fallback_publish 重权威化); 统计按非base + 有损口径 (被压缩
     * 图不计为 base)。角色交换不可能到达此处 (jls base 被交换安全门
     * 排除, swapped_recompress 恒 0), 双计防御分支保留以对齐 jxl。 */
    if (item->base_jpegls && item->diff.compressed && item->diff.compressed_len > 0) {
        const char *odir = output_dir ? output_dir : g_output_dir;
        if (!odir) odir = item->output_dir;
        if (!odir) {
            fprintf(stderr, "[pipe_write] 无输出目录\n");
            return -1;
        }

        size_t written = write_base_file(item, item->diff.compressed,
                                         item->diff.compressed_len,
                                         (item->rel_path[0] != '\0')
                                             ? item->rel_path
                                             : get_filename_from_path(item->filepath),
                                         odir, ".jls");
        if (written == 0) {
            /* 落盘失败回退原图保留: 清 base 标记后交由下方 base 分支
             * 权威化 (state→LOSSLESS + fallback_publish 刷新副本)。
             * 已知有界退化: 表项像素仍为恢复像素 (与原图差 <= Near),
             * 其未来子代的参考误差以 Near 为界; 磁盘故障级场景,
             * 与 cmp 写失败同级, 不再追加恢复逻辑。 */
            fprintf(stderr, "[pipe_write] base jls 写盘失败, 回退原图保留: %s\n",
                    item->filepath);
            g_free(item->diff.compressed);
            item->diff.compressed = NULL;
            item->diff.compressed_len = 0;
            item->base_jpegls = 0;
        } else {
            if (!item->swapped_recompress) {
                g_exp_stats.orig_total   += item->orig_jpg_size;
                g_exp_stats.output_total += item->diff.compressed_len;
                g_exp_stats.nonbase_orig   += item->orig_jpg_size;
                g_exp_stats.nonbase_output += item->diff.compressed_len;
                g_exp_stats.nonbase_images++;
                g_exp_stats.lossy_images++;   /* jpegls base = 有损压缩 */
                g_exp_stats.total_images++;
                /* 已是输出产物, 不记 base_images.txt (该清单语义 = 保留原图) */
            }
            DPRINTF("[pipe_write] base 图片 (jls): %s\n",
                    get_filename_from_path(item->filepath));
            diff_clear_all(item);
            return 0;
        }
    }

    /* base 图片 (无差量): 不写输出文件, 但仍计入统计数据 */
    if (!item->diff.compressed || item->diff.compressed_len == 0) {
        item->state = ITEM_LOSSLESS;       /* write 权威化: 原图保留 = 无损链 */
        /* 差量链层数权威化 (§7.7): 未压缩 = 第 1 层; 原第 M 层者补入索引 */
        search_write_fallback_publish(item);
        /* 角色交换重注入项 (§7.9) 再走无差量 (diff skip/放弃) → 最终
         * 形态仍是原图, 首次 write 已按 base 计过, 跳过统计防双计 */
        if (!item->swapped_recompress) {
            g_exp_stats.orig_total   += item->orig_jpg_size;
            g_exp_stats.output_total += item->orig_jpg_size;  /* base 保持原样 */
            g_exp_stats.base_images++;
            g_exp_stats.total_images++;
            record_base_path(item);       /* base 绝对路径清单 (仅 compass) */
        }
        DPRINTF("[pipe_write] base 图片, 跳过: %s\n",
                get_filename_from_path(item->filepath));
        diff_clear_all(item);
        return 0;
    }

    /* 反压缩检查: 生成 cmp 后、写入前比较 cmp 与原图大小,
     * 若 cmp 不小于原图则放弃压缩, 不写输出文件 (视为原样保留)。
     * 放弃仲裁为锁内判定 (search_write_try_abandon): 闭环差量下有子代
     * 捕获过解码端重建参考的 LOSSY 项不得放弃 (否则子代参考与解码端
     * 脱节) → 否决时强制写 cmp, 继续走下方写路径。
     * 层数 < M 的图 search 阶段已入索引/表, 放弃压缩不影响其作为
     * base 候选 (层数权威化为 1); 第 M 层图在此回退补入库 (§7.7)。 */
    if (item->diff.compressed_len >= item->orig_jpg_size &&
        search_write_try_abandon(item)) {
        DPRINTF("[pipe_write] cmp (%zu bytes) >= 原图 (%zu bytes), 放弃压缩: %s\n",
                item->diff.compressed_len, item->orig_jpg_size,
                get_filename_from_path(item->filepath));
        /* 统计上视同 base: 保持原样、不产生 cmp 输出, 计入 base 图片数,
         * 不计入非base压缩率 (避免同一张图既算 base 又算非base) */
        /* 差量链层数权威化 (§7.7): 放弃压缩 = 未压缩 = 第 1 层;
         * 原第 M 层者 (search 未入索引) 在此以第 1 层身份补入索引/表 */
        search_write_fallback_publish(item);
        /* 释放解码端重建, 保留原图 (放弃 ⟹ 解码端 = jpg 解码 = 原图;
         * --jxl-base 下 jxl 解码同样逐字节等于原图, 子代引用不受影响) */
        free(item->recon_y);
        item->recon_y = NULL;
        /* 角色交换重注入项 (§7.9) 反压缩放弃 → 最终形态仍是首次 base
         * write 的产物 (默认模式原图 / --jxl-base 模式已有 .jxl),
         * 跳过写盘与统计防双计 */
        if (!item->swapped_recompress) {
            /* --jxl-base: 放弃图退化为 JPEG-XL 落盘 (该模式下最终形态
             * 只允许 .cmp/.jxl 两种), output 计 jxl 大小; 落盘失败回退
             * 原图保留语义 (output 计原图大小, 与默认口径一致) */
            size_t jxl_written = 0;
            if (g_compress_base_jxl) {
                const char *aodir = output_dir ? output_dir : g_output_dir;
                if (!aodir) aodir = item->output_dir;
                if (aodir) jxl_written = write_abandon_jxl(item, aodir);
            }
            g_exp_stats.orig_total   += item->orig_jpg_size;
            g_exp_stats.output_total += jxl_written ? (uint64_t)jxl_written
                                                    : item->orig_jpg_size;
            if (jxl_written) {
                /* --jxl-base: 放弃图已被压缩 (jxl) → 非base口径 + 无损,
                 * 不计入 base (只有未压缩图才计为 base) */
                g_exp_stats.nonbase_orig   += item->orig_jpg_size;
                g_exp_stats.nonbase_output += jxl_written;
                g_exp_stats.nonbase_images++;
                g_exp_stats.lossless_images++;
            } else {
                g_exp_stats.base_images++;   /* 原图保留 = 未压缩 = base */
                record_base_path(item);      /* base 绝对路径清单 (仅 compass) */
            }
            g_exp_stats.fallback_images++;
            g_exp_stats.total_images++;
        }
        diff_clear_all(item);
        return 0;
    }
    /* 放弃被否决 (子代引用重建参考): state 保持 LOSSY, 强制写 cmp */

    const char *odir = output_dir ? output_dir : g_output_dir;
    if (!odir) {
        odir = item->output_dir;
    }
    if (!odir) {
        fprintf(stderr, "[pipe_write] 无输出目录\n");
        return -1;
    }

    /* 形态记录: base 已写成 cmp (--jxl-base 下含 .jxl) 时把 cur 的
     * base_path 改写为 base 的产物路径 */
    rewrite_base_path_to_cmp(item, odir);

    char out_path[MAX_PATH_LEN];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", odir, item->output_path);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[pipe_write] 输出路径过长: %s/%s\n", odir, item->output_path);
        return -1;
    }

    /* 创建输出文件的父目录 (output_path 可能含子目录结构, 需逐级创建) */
    {
        char dir[MAX_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[pipe_write] 无法创建文件: %s\n", out_path);
        return -1;
    }

    size_t written = fwrite(item->diff.compressed, 1, item->diff.compressed_len, fp);
    fclose(fp);

    if (written != item->diff.compressed_len) {
        fprintf(stderr, "[pipe_write] 写入不完整: %s (%zu/%zu)\n",
                out_path, written, item->diff.compressed_len);
        return -1;
    }

    /* 差量链层数修正 (§7.7): base 未写成 cmp (回退保留原图 = 第 1 层)
     * → 自身真实层数必为 2; 记录层数不为 2 说明 base 是回退图,
     * 权威化修正 (只改小, 孙代层数不回溯——已知缺陷, 见文档 §7.7)。
     * base 已压缩 (cmp 存在) 时层数不变, 无需修正。 */
    {
        char base_cmp[MAX_PATH_LEN * 2];
        if (!locate_base_cmp(item, odir, base_cmp, sizeof(base_cmp)))
            search_write_fix_depth(item, 2);
    }

    /* 角色交换重注入项 (§7.9) 成功落盘: 统计净额修正——撤销首次
     * write 的计入, 按最终 cmp 形态重计; orig/total 已各计一次, 不再
     * 累加。--jxl-base: 首次 base write 落盘的 .jxl 被最终 cmp 取代,
     * 删除陈旧产物并按其实际大小修正 (默认模式首次未落盘, 基数为
     * 原图大小)。 */
    if (item->swapped_recompress) {
        uint64_t stale = item->orig_jpg_size;
        if (g_compress_base_jxl)
            stale = remove_stale_base_jxl(item, odir);
        g_exp_stats.output_total += (uint64_t)item->diff.compressed_len - stale;
        if (g_compress_base_jxl) {
            /* 首次 base write (.jxl) 已按非base口径计入: 撤销后由下方
             * 通用行按 cmp 重计 (stale = 首次计入的 jxl 大小) */
            g_exp_stats.nonbase_orig   -= item->orig_jpg_size;
            g_exp_stats.nonbase_output -= stale;
            g_exp_stats.nonbase_images--;
            g_exp_stats.lossless_images--;
        } else {
            g_exp_stats.base_images--;   /* 默认模式: 撤销首次 base 计入 */
        }
    } else {
        g_exp_stats.orig_total += item->orig_jpg_size;
        g_exp_stats.output_total += item->diff.compressed_len;
        g_exp_stats.total_images++;
    }
    g_exp_stats.nonbase_orig += item->orig_jpg_size;
    g_exp_stats.nonbase_output += item->diff.compressed_len;
    g_exp_stats.nonbase_images++;

    /* 压缩状态统计 (write 权威口径): 无差量的原图已计入 base_images */
    if (item->state == ITEM_LOSSY)
        g_exp_stats.lossy_images++;
    else
        g_exp_stats.lossless_images++;

    /* 闭环内存纪律: 写成功的 LOSSY 项 → 释放原图 Y, image->data 指向
     * 解码端重建 (稳态每表项只留 1 份 Y, 且表项像素 = 解码端像素)。
     * 子代捕获规则统一 (LOSSY 且重建存在 → 恒取重建指针), 故任何子代
     * 都不可能持有"输家" (原图) 缓冲; 若重建生成失败 (recon_y 为 NULL)
     * 则无从交换, 保持原图 (OOM 级退化, 见 diff_adaptive.c)。 */
    if (item->recon_y && item->image) {
        image_replace_y(item->image, item->recon_y);
        item->recon_y = NULL;
    }

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);

    /* 释放所有 diff 中间数据 (含 compressed) */
    diff_clear_all(item);

    return 0;
}
