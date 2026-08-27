# Adaptive 方法（METHOD_ADAPTIVE, ID=9）全解析

> 设计哲学：**看情况选择最划算的差量方式**——当 cur 与 base 的 DCT 块对齐时走"字节级无损"的 DCT 域减法；不对齐时退化到"带符号有损量化"的像素域差量。两条路径通过 `diff.flags` 里的 `CMP_FLAG_ADAPTIVE_DCT_SUB` 位在 cmp 文件中区分，恢复时据此选路。

---

## 0. 总体架构脑图

```mermaid
flowchart TD
    subgraph Feature["① Feature 模块 (复用 feature_window)"]
        A1["Y 平面像素 ÷QUANT_DIV=16"]
        A2["64×64 窗口 → 8×8 子窗口 (SUB_WIN=8)"]
        A3["aHash: 子窗口和 > 均值 → 64-bit"]
        A4["8 组 (k,b) 线性变换取最大 → 8 特征 + 位置"]
        A1 --> A2 --> A3 --> A4
    end

    subgraph Search["② Search 阶段 (pipe_search)"]
        B1["8 个独立哈希表, 投票选 base"]
        B2["记录 match_filepath + base 的 image/dct/jpeg_head"]
    end

    subgraph Diff["③ Diff 模块 (diff_adaptive.c)"]
        C0["detect_crop_offset 投票得偏移"]
        C0 --> C1{"offset % 8 == 0 ?"}
        C1 -->|"是: DCT 块对齐"| DCTSUB["路径A: DCT_SUB 无损"]
        C1 -->|"否"| SQ["路径B: SIGNED_QUANT 有损"]
        DCTSUB --> F1["flag=ADAPTIVE_DCT_SUB"]
        SQ --> F2["flag=0"]
    end

    subgraph Compress["④ Compress 模块 (compress_adaptive.c)"]
        D1{"flags 含 ADAPTIVE_DCT_SUB?"}
        D1 -->|"是"| CP1["路径A: JPEG 熵编码 DCT 差量 → y_comp"]
        D1 -->|"否"| CP2["路径B: kept DCT 编码 + RLE + zstd"]
    end

    subgraph Restore["⑤ Restore (restore_adaptive.c)"]
        E1{"flags 含 ADAPTIVE_DCT_SUB?"}
        E1 -->|"是"| R1["JPEG解码差量 + base_uni + 逐系数相加"]
        E1 -->|"否"| R2["zstd+RLE 解压 → signed反量化 → base+diff → fill kept"]
    end

    Feature --> Search --> Diff --> Compress --> Restore
```

---

## 1. Feature 模块（复用 `feature_window`）

方法注册表中：`feat_init=feature_window_init`，`need_pixel_decode=1`（需要像素，feature 阶段输入 Y 平面）。feature 阶段由图像级流水线 `fp_feature_stage_thread` 处理（单线程同步路径 `feature_window_process` 已移除）。

### 1.1 像素量化
- 只取 **Y 平面**（色度不参与特征）。
- `quant[i] = y_data[i] / QUANT_DIV`，`QUANT_DIV=16` → 动态范围压到 0~15，对噪声/小幅亮度波动鲁棒。

### 1.2 滑动窗口 aHash
- 窗口 `FEATURE_WIN_SIZE=64`，切分成 **8×8 = 64 个子窗口**，每个子窗口 8×8 像素（`SUB_WIN = FEATURE_WIN_SIZE/8 = 8`）。
- 窗口左上角滑动全图：`scan_w = img_w−64+1`，`scan_h = img_h−64+1`，所有位置都产出一个 64-bit hash 进候选集。
- **aHash 计算**：子窗口像素和 `sub_sums[8][8]` → 全窗口总和 `total` → 均值 `avg = total/64` → 逐子窗口比较 `sub_sum > avg ? 1 : 0` 拼 64 bit。
- **滚动优化**：
  - `ctx->extra` 缓存 total，窗口下移 8 行时 `total = extra − old_row_sum + new_row_sum` 增量更新，避免重扫全窗。
  - `row_offset` 循环缓冲寻址，物理行覆盖、逻辑行 `(row_offset + k) & 7`。
  - 每列 sx 维护 8 个 ctx（`slide_step=SUB_WIN`），`sy % 8` 分时复用，每次只更新一个 ctx。

### 1.3 线性变换选特征（max-hash）
- 8 组预置仿射参数 `(g_lin_k[f], g_lin_b[f])`。
- 对候选集每个 hash 算 `tf = k×hash + b (mod 2^64)`，**取 tf 最大的候选窗口**作为特征 f：
  - 特征值 = `max_tf`（不是原始 hash）；
  - `feat_x/feat_y` = 该窗口左上角坐标（col-major：`x = idx/scan_h, y = idx%scan_h`）。
- 设计意图：两张相似图的"相同内容窗口"产生相同 hash，同一投影下会选中同一窗口 → 特征精确相等 → search 阶段直接哈希精确匹配；8 组不同投影容忍局部内容变化。

### 1.4 特殊情形
- 图太小（`w<64 || h<64`）→ 返回 -1，特征全 0、位置 -1（无位置信息的特征在偏移检测中被跳过）。

---

## 2. Diff 模块（`diff_adaptive.c`）

### 2.0 入口检查 `diff_adaptive_process`
1. `selective_init_check`：无 `match_filepath` → 作为 base 直接跳过差量；有则取 base_item。
2. 硬性要求：cur 有 dct、base 有 image 且 dct、双方都有 jpeg_head，缺一即失败。

### 2.1 裁剪偏移检测 `detect_crop_offset`
- **按特征索引一一匹配**：只比较 `cur.features[i]` 与 `base.features[i]`（同一投影下的特征才可比），且要求双方都有位置信息。
- 匹配上的特征 → 投一票 `offset = base_feat_pos − cur_feat_pos`（像素）。
- 取**众数**（出现次数最多的 (ox,oy) 对）作为最终偏移；无匹配则 `(0,0)` 左上角对齐。

### 2.2 路径选择
`dct_aligned = (offset_x_px % 8 == 0) && (offset_y_px % 8 == 0)`——8 是 DCT 块边长，对齐意味着 base 的 DCT 块边界与 cur 完全重合。

---

### 路径 A：DCT_SUB（无损）

**目标**：把 base 的 DCT 系数映射到 cur 的量化空间（`base_uni`），使 `diff = cur − base_uni` 之后恢复只需纯加法且**字节级精确**。

| # | 小设计 | 细节 |
|---|--------|------|
| A1 | 提取量化表 | `jpeg_get_component_quant_table` 从双方 jpeg_head 提取 3 分量的 `cur_Q[3][64]`、`base_Q[3][64]` |
| A2 | 块级偏移 | `offset_bx = offset_x_px / 8`，`offset_by = offset_y_px / 8`（像素偏移转 DCT 块偏移） |
| A3 | 差量布局 | 先 `memcpy` 全部 cur 系数 → **非重叠块 diff = cur**（base 那边没有对应块） |
| A4 | 重叠块统一量化 | `raw = base[i] × base_Q[i]`（反量化）→ `base_uni = round(raw / cur_Q[i])`（向 cur 量化空间重新量化，正负分别四舍五入）→ `diff[i] = cur[i] − base_uni[i]` |
| A5 | 色度保护 | Cb/Cr 仅当 **cur/base 块数相同** 且 **块偏移为 0** 时才做 DCT 差量；否则**保留 cur 原始系数**（色度偏移量化关系复杂，强做差量无收益） |
| A6 | 字段清理 | 清空 `kept_bitmap/kept_jpeg/y_dct_res/...` 等选择性差量字段（本路径不用） |
| A7 | 标志 | `flags \|= CMP_FLAG_ADAPTIVE_DCT_SUB` |
| A8 | 输出语义 | `y_diff/cb_diff/cr_diff` 存的是 **int16_t DCT 系数数组**（按 cur 块结构，`len = blocks×64×2B`），不再是像素差量 |

---

### 路径 B：SIGNED_QUANT（有损）

**目标**：DCT 不对齐时，改在像素域做带符号量化差量，单字节同时保留差量符号，避免负数精度损失。

| # | 小设计 | 细节 |
|---|--------|------|
| B1 | int16 像素差量 | `selective_compute_pixel_diff_s16`：按偏移做 `cur − base`（s16 保留符号），越界区 `diff = cur` |
| B2 | 像素布局优化（可选） | 条件：`OPTIMIZE_PIXEL_LAYOUT` 开 && 偏移非 8 倍数 && 有 jpeg_head。用 `create_fitted_base_image`：把 base 重叠区像素放进 cur 尺寸缓冲区（非重叠区填 128 中性灰），再用 **cur 的 jpeg_head 做 DCT 往返**，使 base 经历与 cur 相同的量化 → 偏移归 0 后差量显著变小；成功则置 `CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED` |
| B3 | 色度采样模式门控 | 宽/高两轴分别分类：全采样（色度=亮度）或半采样（色度=⌊luma/2⌋ 或 ⌈luma/2⌉，兼容裁剪产生的奇数边长取整差）；两图两轴一致才算色度差量，任一轴不一致或无法归类则 `*out_chroma_keep_all=1`：cb/cr 差量置 0，色度全部子图强制 kept（整分量从 cur 原生 DCT 恢复）。全程**不做**上/下采样，恢复端 `apply_base_plus_diff_signed` 同样无适配分支 |
| B4 | 子图网格 | `SELECTIVE_SUBGRID_SIZE=32`：`sg_cols=⌈w/32⌉`，`sg_rows=⌈h/32⌉`，Y/Cb/Cr 三平面各自网格，位图 `bmp_len=⌈sg_count/8⌉` |
| B5 | 溢出扫描 | `scan_subgrid_overflow`：子图内任一点 `|diff|>127`（int8 放不下）→ 该子图标记 kept（走 DCT 恢复）；完全在重叠区外的子图也强制 kept |
| B6 | 量化压缩 | `convert_non_kept_to_uint8`：非 kept 子图 `diff_u8 = (int8_t)(d / DELTA_QUANT_DIV)`（`DELTA_QUANT_DIV=10`，有符号除法向零舍入后截断 int8），**kept 区域填 0** |
| B7 | 熵值 OR-合并 | `entropy_classify_subgrids_merge`：对量化后的 uint8 diff 扫 256-bin 直方图 → Shannon 熵 → **动态阈值** `threshold = orig_jpg_size×8/total_pixels × SELECTIVE_THRESHOLD_FACTOR`（原图每像素位数）；`熵 > 阈值 → kept`；Y 用正阈值，Cb/Cr 用**负阈值**（色度几乎全 kept，note 中"不处理色度"的设计）；结果 **OR** 合并进已有 bitmap（不覆盖溢出扫描的结果） |
| B8 | 清零 kept 区域 | `selective_zero_kept_regions`：kept 子图的差量填 0，只留下"低熵、值得用像素差量表达"的区域，方便 RLE 压零 |
| B9 | 收尾 | `selective_finalize_output`：设置 diff 结构（kept_bitmap/sg 网格/kept_count 等）+ 累计差量直方图统计 |
| B10 | 标志 | `flags = 0`（无 ADAPTIVE_DCT_SUB；若有布局优化则含 PIXEL_LAYOUT_OPTIMIZED） |

---

## 3. Compress 模块（`compress_adaptive.c`）

入口 `compress_adaptive_process` 按 `item->diff.flags` 分派。两者共同前置：`y_diff` 为空（新图/base）→ 跳过不压缩。

---

### 路径 A：DCT_SUB（`compress_adaptive_dct_sub`）

| # | 小设计 | 细节 |
|---|--------|------|
| C1 | 熵编码选择 | **用 `jpeg_set_defaults` 的默认 Huffman 表**，而不是原 head 的自定义表——原图自定义表在 include_header=0 时有 `sent_table` 问题；配 `optimize_coding=TRUE`（最佳编码） |
| C2 | 采样因子回灌 | `jpeg_set_defaults` 默认 4:4:4，需从**原 JPEG 头**读取 `max_h/max_v_samp_factor` 和各分量 `h/v_samp_factor` 覆盖回去（把 jpeg_head 补 `FFD9` 尾临时拼成完整 JPEG 喂给解压器） |
| C3 | 构造虚拟系数数组 | 把 int16 diff 拷进 `JBLOCK`（64×JCOEF），块数补齐到采样因子倍数（`pbw/pbh`），手工构造 `jvirt_barray`（设置 `pre_zero=1`、链式 next 指向） |
| C4 | 输出 | `jpeg_write_coefficients` → 完整 JPEG 存 **y_comp**（`include_header=0` 等效，head 已在 cmp 头里）；cb_comp/cr_comp 空 |
| C5 | CMP 布局 | header + y_comp(JPEG) + selective 段全 0 |
| C6 | 收益 | DCT 差量集中在 0 附近，JPEG 熵编码天然吃低熵；恢复时 y_comp 直接 JPEG 解码得 delta_dct |

---

### 路径 B：SIGNED_QUANT（`compress_adaptive_signed_quant`）

| # | 小设计 | 细节 |
|---|--------|------|
| D1 | kept DCT 编码 | `selective_encode_kept_dct`：把 kept 子图的原始 DCT 块按 bitmap 挑出，`jpeg_encode_dct_to_mem`（include_header=0）编码成 kept_jpeg |
| D2 | 游程编码 | `rle_encode_all_planes`：Y/Cb/Cr 三平面各自 `rle_encode_zeros`——**专门压零游程**（`0, len` 形式，len>255 分片，255 满片后补 0 终止标记防歧义） |
| D3 | zstd | 三平面 RLE 流分别 `ZSTD_compress`（`ZSTD_COMPRESS_LEVEL`） |
| D4 | CMP 布局 | header + y/cb/cr 压缩流 + `kept_bitmap（u32 stored_len + u32 orig_len + zstd 载荷；stored==orig 时为 raw 回退，无收益不增大）` + kept_jpeg；**无 DCT 残差**（有损方法不需要） |
| D5 | 统计 | `finalize_compress` 累加各 section 大小到 exp_stats |

---

## 4. Restore 模块（背景速览）

`restore_by_adaptive` 按同一 flag 选路：

- **DCT_SUB 恢复**：JPEG 解码 y_comp → delta_dct；对 base 系数做 `base_uni`（反量化→cur_Q 重量化，非重叠区填 0，即 diff 的逆）；`cur = delta + base_uni`；色度沿用 diff 阶段"保留原值"对应逻辑（尺寸/偏移不满足时 delta 即完整 cur）；最后 `encode_jpeg_from_dct`（用 cur 的 jpeg_head）。
- **SIGNED_QUANT 恢复**：zstd+RLE 解压 → `diff = (int8_t)diff × DELTA_QUANT_DIV` 反量化 → `base + diff` 恢复像素（含布局优化/采样率适配的逆）→ 解码 kept_jpeg 填回 kept 区域 → 用 cur jpeg_head 编码。

---

## 5. 参数速查表

| 参数 | 默认值 | 作用 | 定义处 |
|------|--------|------|--------|
| `QUANT_DIV` | 16 | 特征像素量化 | Makefile |
| `FEATURE_WIN_SIZE` | 64 | 特征窗口边长 | Makefile |
| `SELECTIVE_SUBGRID_SIZE` | 32 | 子图网格边长（像素） | Makefile |
| `DELTA_QUANT_DIV` | 10 | signed 差量量化因子 | Makefile |
| `SELECTIVE_THRESHOLD_FACTOR` | 1 | 熵阈值缩放因子 | Makefile |
| `OPTIMIZE_PIXEL_LAYOUT` | 0 | 是否启用像素布局优化 | Makefile |
| `CMP_FLAG_ADAPTIVE_DCT_SUB` | 0x0002 | 标记 DCT_SUB 路径 | image_dedup.h |
| `CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED` | 0x0001 | 标记布局优化 | image_dedup.h |
| `OVERFLOW_THRESHOLD` | 127 | int8 溢出判定 | diff_common.h |
