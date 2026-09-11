# Compass 方法全解析

> 设计哲学：**看情况选择最划算的差量方式**——当 cur 与 base 的 DCT 块对齐时走"字节级无损"的 DCT 域减法；不对齐时退化到"带符号有损量化"的像素域差量（**仅 Y 平面，色度整分量原样保存**，见 §6）。两条路径通过 `diff.flags` 里的 `CMP_FLAG_ADAPTIVE_DCT_SUB` 位在 cmp 文件中区分，恢复时据此选路。在此之上，系统为每张图维护**压缩状态二态**（无损/有损，即链纯度，见 §7.4）与**差量链层数**（第 M 层不得再当 base，见 §7.7），在 write 阶段做 **base_path 形态记录**（base 已压缩则 cmp 内记录其 cmp 路径，恢复端沿差量链递归消费，见 §7.5），并在匹配成功时按质量方向做 **base/cur 角色交换**（见 §7.9）。

---

## 0. 总体架构脑图

```mermaid
flowchart TD
    subgraph Feature["① Feature 模块 (复用 feature_window)"]
        A1["Y 平面像素 ÷QUANT_DIV=2"]
        A2["64×64 窗口 → 8×8 子窗口 (SUB_WIN=8)"]
        A3["aHash: 子窗口和 > 均值 → 64-bit"]
        A4["8 组 (k,b) 线性变换取最大 → 8 特征 + 位置"]
        A1 --> A2 --> A3 --> A4
    end

    subgraph Search["② Search 阶段 (pipe_search)"]
        B1["8 个独立哈希表, 投票选 base"]
        B2["held_base 引用 (防 diff 前被逐出)"]
        B2B["变换检测预计算: 8 变换 (D4) 投票 → trans_*<br/>votes<2 → 视为未匹配 (§7.3)"]
        B2C["角色交换: cur质量更优且base为未引用原图<br/>→ cur当base, 原base重走差量 (§7.9)"]
        B2C2["压缩状态二态预判 (§7.4)"]
        B2D["差量链层数 = base层数+1 (§7.7)<br/>第 M 层不入索引/不入表"]
        B3["匹配到已逐出的 base → 副本预判 (§7.2)<br/>不可靠/纯DCT不可压 → 免reload按未匹配入库<br/>否则打回流水线 reload"]
        B1 --> B2 --> B2B --> B2C --> B2C2 --> B2D
        B2D --> B3
    end

    subgraph Diff["③ Diff 模块 (diff_adaptive.c)"]
        C0["消费预计算结果: rot/flip/offset"]
        C0 --> C1{"恒等变换 且 offset % 8 == 0 ?"}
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
        E0["base_path 指向 cmp → 先递归恢复 base (§7.5)"]
        E1{"flags 含 ADAPTIVE_DCT_SUB?"}
        E1 -->|"是"| R1["JPEG解码差量 + base_uni + 逐系数相加"]
        E1 -->|"否"| R2["zstd+RLE 解压 → signed反量化 → base+diff → fill kept"]
        E0 --> E1
    end

    Feature --> Search --> Diff --> Compress --> Restore
```

---

## 1. Feature 模块（复用 `feature_window`）

方法注册表中：`feat_init=feature_window_init`，`need_pixel_decode=1`（需要像素，feature 阶段输入 Y 平面）。feature 阶段由图像级流水线 `fp_feature_stage_thread` 处理（单线程同步路径 `feature_window_process` 已移除）。

### 1.1 像素量化
- 只取 **Y 平面**（色度不参与特征）。
- 主管道解码为**仅亮度模式**（`image_t.y_only=1`）：`jpeg_decode_pixels_from_dct_coeffs` 跳过色度块 IDCT、不分配色度平面——色度差量废除后的连带优化，见 §6。reload 打回的 base 走同一条解码管道，同样仅亮度。
- `quant[i] = y_data[i] / QUANT_DIV`，`QUANT_DIV=2`（Makefile 默认，可调）→ 量化粒度 2，保留较细的亮度层级。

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
1. `selective_init_check`：无 `match_filepath` → 作为 base 直接跳过差量；有则经 `pipe_search_take_held_base` 取 base_item——优先消费 **search 匹配成功时持有的引用**（`item->held_base`，`ref_count` 已 ++，防止 cur 在 diff 前被 LRU 逐出 base），无持有引用时回退查表。
2. 硬性要求：cur 有 dct、base 有 image 且 dct、双方都有 jpeg_head，缺一即失败。
3. 变换检测已在 **search 阶段预计算**（`item->trans_rot/flip/ox/oy`，见 §7.3），本阶段直接消费做路径分派；变换投票 <2 的图不会到达这里（search 已按未匹配处理，清空 `match_filepath` 走第 1 条的跳过分支）。

### 2.1 裁剪偏移检测 `detect_crop_offset`
- **按特征索引一一匹配**：只比较 `cur.features[i]` 与 `base.features[i]`（同一投影下的特征才可比），且要求双方都有位置信息。
- 匹配上的特征 → 投一票 `offset = base_feat_pos − cur_feat_pos`（像素）。
- 取**众数**（出现次数最多的 (ox,oy) 对）作为最终偏移。**票数 < 2 时偏移不可靠 → `diff_skip_as_base`：不做差量压缩，按 base 保留**（compress 因 y_diff 为空跳过，write 按 base 统计）。

### 2.2 路径选择
以 **search 预判的 `item->state`** 为准（判定在 search 闭合，见 §7.4）：`ITEM_LOSSLESS`（恒等变换 + DCT 对齐 + base 非有损链）→ 路径 A（DCT_SUB，字节级无损）；`ITEM_LOSSY`（旋转/翻转、DCT 不对齐、或 base 有损——宽松链降级）→ 路径 B（SIGNED_QUANT）。8 是 DCT 块边长，对齐意味着 base 的 DCT 块边界与 cur 完全重合。state 与落盘 `diff.flags` 严格一一对应（LOSSLESS ⟺ ADAPTIVE_DCT_SUB），恢复端可静态判定链纯度。CLI `-m` 压缩策略可在 search 预判层禁用其中一条路径（纯 DCT / 纯像素，见 §7.8），diff/compress/restore 三端不感知。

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
| B1 | int16 像素差量 | `selective_compute_pixel_diff_s16`：按偏移做 `cur − base`（s16 保留符号），越界区 `diff = cur`；**仅 Y 平面**（色度差量已废除，见 §6） |
| B2 | 色度废除 | 像素差量**完全不处理色度**：cb/cr 差量流为空（`cb_diff/cr_diff = NULL, len=0`），cmp 文件中 cb/cr 差量段恒写 0 长度；色度所有子图强制 kept（位图色度段恒全 1），恢复时整分量从 cur 原生 DCT（kept_jpeg）原样填充。理由见 §6 |
| B3 | 块网格 | 位图按 **DCT 块粒度**（每块 8×8 像素）：`bmp_cols=⌈w/8⌉`，`bmp_rows=⌈h/8⌉`，Y/Cb/Cr 三段网格结构保留（色度段供 kept_jpeg/fill_kept_pixels 定位色度块），位图 `bmp_len=⌈块数/8⌉`。**历史演进**：原为 32×32 像素的"子图"（`SELECTIVE_SUBGRID_SIZE` 可调），非零率判定使分类开销与粒度解耦后，判定粒度退化为 DCT 块（判定质量实测等价），子图概念与宏删除；MCU padding 块（≥⌈w/8⌉ 的部分）不进位图。注意 SQ 位图网格为"有效块网格"（⌈像素/8⌉），与 DCT_SUB 路径 A 的超范围块位图（padded 块网格 `blocks_w×blocks_h`）语义不同，两条路径各自自洽 |
| B4 | 溢出扫描 | `scan_subgrid_overflow`：子图内任一点 `\|diff\|>127`（int8 载体放不下）→ 该子图标记 kept（走 DCT 恢复）；完全在重叠区外的子图也强制 kept；仅对 Y 执行 |
| B5 | 量化+非零率分类+清零融合（单遍流式） | `convert_non_kept_to_uint8_classify`（diff_adaptive.c，static）：逐块量化 `diff_u8 = (int8_t)(d / DELTA_QUANT_DIV)`（`DELTA_QUANT_DIV=10`，有符号除法向零舍入后截断 int8）**并顺手统计非零值个数** → 块收尾 O(1) 判定（无直方图、无浮点）→ 超阈值置 kept 位并**即时清零该块**（原 B7 内联）。已提前标记 kept 的块（溢出/重叠区外）跳过量化和判定，OR-merge 语义天然保持；色度段为调用方预置全 1，不进入融合循环。仅 Y。**判定标准演进（熵 → 非零率）**：Shannon 熵是一阶理想码率的代理，需 256-bin 直方图 + log2，每子图固定开销（memset/扫 bin/log2）与子图大小无关——SELECTIVE_SUBGRID_SIZE 32→8 时子图数 ×16，固定开销同倍放大（实测 2400 张 SQ 负载：熵版 g=8 diff 2.768s，非零率 g=8 2.427s，非零率 g=32 2.360s——g=8/g=32 持平即开销与粒度解耦）。且熵与 RLE+zstd 的真实行为只是间接对应；非零率与其直接对应（RLE 逐字节压零游程）。**判定质量实测（test/input-2）**：非base压缩率 19.71%→19.72%（+0.01pp），PSNR 39.6854/39.6854/39.0606→39.6854/39.6854/39.0645（≤0.004dB），等价。**设计决策记录（截断偏置的三次迭代）**：向零截断的残差恒与 d 同号，恢复 diff 被系统性拉向 base（非零级 MSE ≈ Q²/3，沿有损链线性累积）。① 编码端就近取整可将其降至 ≈ Q²/12，但实测（test/input-2）压缩率 35.64% → 46.70%、PSNR 持平——差量场高度集中于 \|d\|<10，归零区间从 \|d\|<10 缩到 \|d\|<5 使零游程碎化、非零密度近乎翻倍，且分类器看到量化后直方图整体熵升 → kept 子图雪崩；PSNR 无收益是因为恢复误差由 kept DCT 重建与落盘重编码主导，量化残差被稀释。② 最终方案：**编码端保持截断（码流比特级不变），恢复端反量化时做重心重建**（`dequantize_diff_signed`，见 §4.1）——按截断残差区间质心 (Q-1)/2 加偏置，非零级 MSE 降至 ≈ (Q-1)²/12（约 90% 的就近取整收益），压缩率零代价，旧 cmp 文件同样受益。教训：本管线的压缩端对零密度（RLE）与子图分类双重敏感，任何改变量化边界分布的方案都必须过实测；MSE 理论收益需与误差主导项（JPEG 重编码）对比权衡 |
| B6 | 非零率阈值 | **动态阈值** `threshold = orig_jpg_size×8/total_pixels × SELECTIVE_THRESHOLD_FACTOR`（原图每像素位数）；判定 `非零率 × 8 > threshold → kept`——RLE 压零游程的差量流实际码率 ≈ 非零率×8 bpp（每个非零字节占 1B，零游程摊薄近零）。非零率×8 是 RLE 码率的**上界估计**（zstd 对集中分布的非零值仍有二次压缩），判定方向偏保守（略多 kept），只影响码率不影响正确性。原独立熵实现（`entropy_scan_plane` / `entropy_classify` / `entropy_classify_subgrids_merge`，diff_selective.c）已删除：三函数处理的子图集合与量化完全重合，融合后消除整遍 u8 diff 重读与 2MB 直方图中间内存（1080p 口径） |
| B7 | kept 清零（已并入 B5） | 原独立函数 `selective_zero_kept_regions` 已删除：原有 kept 子图从未被量化写入（入口 memset 保证为 0），判定新增 kept 的子图在融合函数内即时清零——原 B7 的两半皆冗余。效果不变：差量流只留"低零率、值得用像素差量表达"的区域，方便 RLE 压零；仅 Y |
| B8 | 收尾 | `selective_finalize_output`：设置 diff 结构（kept_bitmap/sg 网格/kept_count 等）+ 累计差量直方图统计（仅 Y）；cb/cr 差量字段清空 |
| B9 | 标志 | `flags = 0`（无 ADAPTIVE_DCT_SUB；bit0 历史上为 PIXEL_LAYOUT_OPTIMIZED，该功能已移除，不再使用） |

---

## 3. Compress 模块（`compress_adaptive.c`）

入口 `compress_adaptive_process` 按 `item->diff.flags` 分派。两者共同前置：`y_diff` 为空（新图/base）→ 跳过不压缩。cmp 头中的 `base_path` 在本阶段写入 base 的**原始 jpg 路径**（`match_filepath`，占位）——base 的最终存储形态要到 write 才确定，届时可能被改写为 cmp 路径（见 §7.5）。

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
| D1 | kept DCT 编码 | `selective_encode_kept_dct`：把 kept 子图的原始 DCT 块按 bitmap 挑出（色度段全 1 → **全部色度块进 kept_jpeg，即色度原样保存**），`jpeg_encode_dct_to_mem`（include_header=0）编码成 kept_jpeg |
| D2 | 游程编码 | 仅 Y：`rle_encode_zeros` **专门压零游程**（`0, len` 形式，len>255 分片，255 满片后补 0 终止标记防歧义）；色度差量流不存在，不再有 `rle_encode_all_planes` |
| D3 | zstd | Y 的 RLE 流 `ZSTD_compress`（`ZSTD_COMPRESS_LEVEL`） |
| D4 | CMP 布局 | header + y/cb/cr 压缩流（**cb/cr 段恒 0 长度**，槽位保留） + `kept_bitmap（u32 stored_len + u32 orig_len + zstd 载荷；stored==orig 时为 raw 回退，无收益不增大；色度段全 1 经 zstd 压缩后仅十余字节）` + kept_jpeg；**无 DCT 残差**（有损方法不需要） |
| D5 | 统计 | `finalize_compress` 累加各 section 大小到 exp_stats |

---

## 4. Restore 模块（背景速览）

### 4.0 base 加载（差量链递归，见 §7.5）

`restore_single` 按指针语义确定 base 来源，**无试探**（失败即报错）：

- `base_path` 指向 jpg → 从文件构建 base 产物（DCT + jpeg head，像素惰性反演）；
- 指向 cmp（base 已被压缩，write 阶段改写，见 §7.5）→ 先**递归恢复**该 cmp（深度上限 `MAX_RESTORE_DEPTH=64` 防引用环），base 以**内存产物**直传父层（`restore_product_t`：重建 DCT / 重建 Y 像素 / jpeg head 副本）——全程不经 "编码 jpg → 父层重解码" 往返：DCT_SUB 的 base 量化表取自产物 head，SQ/旋转的 base 像素取自产物像素或由产物 DCT 经 `jpeg_decode_pixels_from_dct_coeffs` 反演（与压缩端像素管道同源逐位一致）；仅 rset 命中被跳过时走文件回退通道（目录模式下该重建 jpg 必已落盘）；diff 端 state 驱动分派修复后，DCT_SUB 节点的 base 恒为无损链、产物必带 DCT，`product_derive_dct` 反演仅对旧版 cmp 文件兜底；
- **落盘策略**：目录模式每个 cmp 都是恢复目标，递归与顶层均落盘重建 jpg；单文件模式仅请求的根图落盘，链上中间图只产出内存产物。
- **run 内去重（已恢复集合）**：restore 维护本次运行的已恢复集合（内存哈希，rel_path 为键）——同一 cmp 无论被目录遍历命中还是被差量链递归恢复，至多完整恢复一次，后续命中直接复用输出目录中已重建的 jpg（链式去重 + 顶层去重共用同一集合）。恢复失败不入集合，同 run 内后续引用可重试。
- **输入形态**：`-r` 的输入可为目录（递归收集全部 .cmp，按 mtime **新→旧**排序处理）或**单个 .cmp 文件**（仅恢复该图，链上 base 照常递归重建；输入根取该文件所在目录，base_path 前缀剥离沿用同一逻辑，失配时回退为绝对路径）。排序依据：压缩端 write FIFO 保证 base 先于引用者落盘，故 mtime 新→旧 ≈ 链层深→浅，最深的差量链最先整链重建（纳秒级 `st_mtim` 区分同秒落盘节点，同刻按 rel 字典序兜底；mtime 为启发式——不保留时间戳的拷贝/解包会退化为字典序，仅影响处理顺序，配合去重集合不改变正确性与总工作量）。

### 4.1 方法分派

`restore_by_adaptive` 按同一 flag 选路：

- **DCT_SUB 恢复**：JPEG 解码 y_comp → delta_dct；对 base 系数做 `base_uni`（反量化→cur_Q 重量化，非重叠区填 0，即 diff 的逆）；`cur = delta + base_uni`；色度沿用 diff 阶段"保留原值"对应逻辑（尺寸/偏移不满足时 delta 即完整 cur）；最后 `encode_jpeg_from_dct`（用 cur 的 jpeg_head；仅落盘节点执行，重建 DCT 始终外传父层，base 量化表取自产物 head）。
- **SIGNED_QUANT 恢复**：zstd+RLE 解压（仅 Y）→ `dequantize_diff_signed` 反量化（`(int8_t)q × DELTA_QUANT_DIV` 后按截断残差区间质心 (Q-1)/2 **重心重建**，消除"恢复 diff 被拉向 base"的系统性偏置，码流不变、旧 cmp 兼容，见 §2 B5 设计决策记录）→ `apply_base_plus_diff_signed`：仅做 **Y** 的 base+diff 加法（色度加法已删除）→ 解码 kept_jpeg：Y 按 Y 位图填回 kept 子图，**色度位图全 1 → 整个色度平面从 cur 原生 DCT 填回（原样保存）** → 用 cur jpeg_head 编码。base Y 像素取自内存产物像素或由产物 DCT 反演，不再读 base jpg 文件。compass 旋转场景的 `compass_transform_base` 也只变换 Y（base_t 为 y_only 图像）。

---

## 5. 参数速查表

| 参数 | 默认值 | 作用 | 定义处 |
|------|--------|------|--------|
| `QUANT_DIV` | 2 | 特征像素量化 | Makefile |
| `FEATURE_WIN_SIZE` | 64 | 特征窗口边长 | Makefile |
| `SELECTIVE_SUBGRID_SIZE` | （已删除） | 原"子图"网格边长，判定粒度退化为 DCT 块后移除（见 §2 B3 历史演进） | — |
| `DELTA_QUANT_DIV` | 10 | signed 差量量化因子 | Makefile |
| `SELECTIVE_THRESHOLD_FACTOR` | 1 | 熵阈值缩放因子 | Makefile |
| `CMP_FLAG_ADAPTIVE_DCT_SUB` | 0x0002 | 标记 DCT_SUB 路径 | image_dedup.h |
| `OVERFLOW_THRESHOLD` | 127 | int8 溢出判定 | diff_common.h |
| `CHAIN_MAX_DEPTH` | 8 | 差量链最大层数 M（第 M 层不入特征索引，见 §7.7） | image_dedup.h |
| `FEATURE_BUCKET_MAX_LEN` | 64 | 特征索引单桶最大长度（满则拒收，见 §7.3.1） | config.mk |
| `MAX_RESTORE_DEPTH` | 64 | 恢复差量链递归深度上限（防引用环） | restore.c |
| `ITEM_TABLE_MAX_MEMORY` | 机器内存 70% − 5GiB | g_item_table 内存上限（build.sh 自动探测） | build.sh / image_dedup.h |
| `ITEM_TABLE_HIGH_WATERMARK_PCT` | 90 | 逐出触发水位（占内存上限百分比，见 §7.2） | config.mk |
| `ITEM_TABLE_LOW_WATERMARK_PCT` | 70 | 逐出目标水位（须低于高水位） | config.mk |

---

## 6. 为什么彻底废除色度差量（设计决策记录）

**决策**：像素差量模式（SIGNED_QUANT）完全不处理色度——差量流为空、色度子图恒 kept、解码管道不再解码色度像素（`image_t.y_only=1`）、恢复端色度一律从 cur 原生 DCT（kept_jpeg）原样填充。DCT_SUB 路径的色度保护逻辑（A5）不受影响。

**三层原因**：

1. **收益天花板低（结构性）**。4:2:0 下色度像素量是亮度的一半，且 JPEG 色度量化表步长是亮度的 2~4 倍、色度内容以低频为主，每个色度 8×8 块的 Huffman 码流典型仅 3~8 字节。色度码流通常只占原 JPEG 的 10%~20%——即使色度差量做到完美，整体压缩率的天花板也只有十几个百分点。

2. **差量场天然高熵（机制性）**。像素差量的可压缩性前提是低熵差量场，但色度的差量场被三种噪声污染：
   - *独立编码的量化抖动*：cur/base 各自经过 JPEG 量化，同一像素重建值相差 ±半个量化步长；色度步长大（Q90 下 4~16），抖动 ±2~8，是与内容无关的熵底；
   - *块网格错位*：像素路径服务的正是非 8 对齐裁剪，cur/base 的 DCT 块网格错开，两侧量化噪声空间不相关、无法抵消，差量场接近白噪声；
   - *色度 offset 取整错位*：`chr_offset = offset × chr_w / w` 的整数除法带来 0~1 色度像素（= 2 亮度像素）的系统性错位。
   结果：量化（/10）后色度差量常落在 2~3 个层级，子图熵 1~2 bit/symbol，而动态阈值（整图平均码率）远高于色度的真实码率（约 0.3 bpp）→ 色度子图几乎总被熵分类判为 kept，差量路径根本不出场。

3. **出场也赢不了（格式成本不对称）**。像素差量是"每像素恒定 1 字节"的粗格式（32×32 色度子图 = 1024 字节原始），而同区域的色度 DCT 码流只有几百字节——DCT 对低频内容的稀疏表达比逐像素差量便宜一个量级。亮度能赢是因为高频纹理区 DCT 码流贵而差量量化后仍可压；色度恰好是 DCT 优势最大、差量格式优势最小的内容。

**结论**：色度差量夹在中间没有生态位——块对齐场景有 DCT_SUB 的色度保护，非对齐场景整分量 kept。废除后系统更简单（解码省内存省 IDCT 时间、diff/compress/restore 三端删去全部色度差量分支），实测压缩率损失可忽略。

---

## 7. 管道级机制（影响方法行为的公共设施）

以下机制不属于 adaptive 方法本身，但直接影响它的运行行为与统计口径。

### 7.1 反压缩检查（write 阶段）

write 阶段在写 cmp 文件前比较 `diff.compressed_len` 与 `orig_jpg_size`：**cmp 不小于原图 → 放弃写 cmp**（视为原样保留）。统计上视同 base：计入 `base_images`（并通过 `fallback_images` 单独计数），不进非base压缩率。被放弃的图在 search 阶段早已加入特征索引与 `g_item_table`，仍可作为后续图片的 base。压缩状态视角：被放弃的图在 write 时状态权威化为 `ITEM_UNCOMPRESSED`（见 §7.4）。

### 7.2 base 的 reload 打回机制（search 阶段）

**场景边界（设计决策）**：匹配/压缩仅支持**单次运行**——特征索引不持久化，运行内 jpg 永不删除（删除是运行结束后外部行为），故 reload 的重读目标（输入 jpg）在运行内必然存在；跨运行匹配与"从 cmp 递归 reload"明确不做，增量需求以"运行前物化"应对。下述打回机制只需面对运行内的 LRU 逐出。

`g_item_table` 受 `ITEM_TABLE_MAX_MEMORY` 限制：占用超过高水位（`ITEM_TABLE_HIGH_WATERMARK_PCT`，默认 90%）即按 LRU 逐出到低水位（`ITEM_TABLE_LOW_WATERMARK_PCT`，默认 70%）。逐出拆成两段以削掉 search 的停顿尖峰——**锁内只做摘除**（判定 `ref_count==1` 与摘链/移表必须原子，否则并发 `hold` 会 use-after-free；每条都是 O(1) 指针操作，耗时只与条数相关），**大块内存的销毁移交后台回收线程在锁外完成**（`image/dct/jpeg_head` 的 free 才是逐出里真正的耗时项：大块 munmap + TLB shootdown；原实现一次在锁内逐出 50% 并 free 全部缓冲）。交接走无界 `GAsyncQueue`（push 不阻塞，生产端永不等回收线程，无死锁环）；触发与目标口径都只看表内占用，待回收字节仅作观测统计（若计入触发条件，回收线程稍有滞后就会持续触发并把缓存抽空，使刚 reload 回来的 base 在等到打回的 cur 之前又被逐出，形成 reload 活锁）。逐出只由 store 触发（release 落在 reload 窗口内，触发同样会引起上述活锁）。**特征索引与特征副本永不逐出**，被逐出的 base 仍可被匹配到。当 cur 匹配到的 base 已被逐出时，不再在 diff 阶段就地重读文件，而是**打回流水线头部重载**：

0. **reload 前预判（副本通道，零 IO 成本）**：打回前先用常驻特征副本（`item_feature_record_t`：特征字段/宽高/state，永不逐出）做一次判定——变换检测 votes 门控与纯 DCT 模式的无损条件所需的全部信息都在副本中，且 reload 后重查的正式判定信息源与此**相同**（特征与 state 经 `record_restore` 从副本恢复，宽高是同文件的确定性解码值），预判结果与重查判定恒一致。预判为"不可靠匹配"（votes<2，各模式同理）或"纯 DCT 模式下不可压缩"（无损条件不满足）时直接按未匹配入库：该 reload 必然白费（重查后同样否决），免去 base 的读取+解码与 cur 的整圈打回；预判通过才进入下述打回流程，重查后的完整判定（角色交换/state 分派）不变。时序安全：逐出仅取 `ref_count==1` 的 item（write 已完成的静止 item），其副本 state 在逐出后不再被 write 路径修改，预判读到的即权威值。宽高为 0（imdedup 无像素，对应 `image==NULL` 门控）时无从检测，维持打回路径。
1. 首个触发者：向 read 发 BASE 请求（base 路径），并把自己作为 CUR 请求打回；后续触发者（base 正在 reload）只打回自己。
2. read 优先消费 reload 请求：BASE 生成 `RELOAD_BASE` item 重读文件（走正常解码管道，跳过特征计算），CUR 为 `RELOAD_CUR` item 原样透传。
3. 打回的 cur 回到 search 重新查索引（防止 reload 期间有更相似的图加入索引）；base 未完成则再次打回，完成则正常入库——**打回的 cur 在 base 重查成功前不加入特征索引**。
4. base 到达 search：从常驻特征副本恢复特征字段、重新入 `g_item_table` 后终止流转。reload 失败（文件丢失/解码失败）的 base 进黑名单，命中黑名单的匹配视为未匹配，自动收敛。
5. 在途打回计数（`g_recur_inflight`）保证收尾同步：正常路径耗尽且所有 reload 收敛后，search 才通知 read 结束。

配套的 `held_base`（见 §2.0）把"使用中防逐出"的保护窗口从 diff 提前到 search 匹配成功时，避免 base 在 cur 流向 diff 的间隙被逐出。

### 7.3 变换检测预计算（search 阶段）

`search_transform_detect`（`search/search_transform.c`，原 `compass_detect_transform`，随 search 模块化重组迁入）在 search 匹配成功并持有 `held_base` 引用后执行，结果存入 `item->trans_rot/flip/ox/oy`，diff 阶段直接消费做路径分派。**枚举 D4 对称群全部 8 个变换（4 旋转 × {无, 水平翻转}）**：垂直翻转 = 顺时针 180° + 水平翻转（rot=2, flip=1），与水平翻转族等价，不单独枚举。

- **为什么提前**：差量链条规则（"DCT_SUB 只以无损为 base"）要求选 base 时即判定候选 base 的链性质，判定必须在 search 闭合，等 diff 就晚了。
- **可行性**：检测仅依赖双方特征字段与 base 宽高（不需要 DCT/像素数据），且特征只读——search/diff 两时刻输入相同，预计算与原判定逐条一致。宽高同时保存于常驻特征副本（`item_feature_record_t.width/height`），base 被逐出时 `search_transform_detect_record` 用副本在 reload 前预判（§7.2 步骤 0）——reload 恢复的特征来自同一副本、宽高是同文件的确定性解码值，信息源逐位相同，预判与重查判定结果恒一致。
- **votes < 2**（变换投票不足）：在 search 即按未匹配处理——清 `match_filepath`、状态记无损（原图保留）、正常入库。**base 引用必须在锁外释放**：`pipe_search_put_item` 内部会加 `g_db_mutex`，锁内调用即非递归锁自死锁（search 全程持锁）。
- **回归性质**：检测输入在两个时刻相同且只读，迁移前后 diff 路径分布应逐图一致（可用于回归比对）。

### 7.3.1 特征索引桶长上限（`FEATURE_BUCKET_MAX_LEN`）

**问题**：索引结构是"特征值 → 图片 filepath 列表"（桶），投票时对 `NUM_FEATURES` 个特征值各查一次桶并逐条计数，故单次投票代价 ∝ 桶长。而 aHash 只做"子窗口和 > 均值"的 64-bit 位图比较，**对亮度缩放不变**：平滑区、渐变、背景、水印这类内容在不同图片里只产生**少数几种通用位图**（而非 2^64 上均匀取值）。又因特征选择取的是 `k×hash+b` 的 **argmin**（`select_features_scalar`/AVX512 实现；§1.3 与 `feature_common.h` 注释写的是"最大值"，两者不一致），argmin 被这些低熵通用模式吸引 → **大量无关图片选中同一特征值**。实测 imagepulsev2 3000 张子集：最长桶 384 条（13%），平均每次投票要扫 158 个桶条目、生成 146 个候选（一次投票只查 16 个桶）。桶长随数据集规模线性增长 ⇒ 投票退化为 O(N) ⇒ search 持 `g_search_mutex` 的时间线性增长 ⇒ 同一把锁上的 diff（取/还 base）与 write（回退/层数修正）一起被拖慢；链条越深，被 publish 进索引的图越多（M=2 每组成员只有链头进索引，M=4 则深度 1/2/3 全进），桶越长、越慢。

**对策**：在写入侧封顶——同一特征值的桶达到 `FEATURE_BUCKET_MAX_LEN`（默认 64）后**不再向该桶添加图片**（先到先得，结果确定）。这类特征值已无区分度：它对桶内每张图只均匀贡献 1 票（噪声），继续堆积只增代价。封顶后单次投票代价上界 = `NUM_FEATURES × FEATURE_BUCKET_MAX_LEN`，与数据集规模解耦；代价是同值候选变少，极端情况下依赖该特征值凑够票数的匹配会消失（压缩率可能微降）。

**度量**：报告新增「特征投票规模」（投票次数、平均/峰值扫桶条目与候选数）。单次投票的条目上界 = `NUM_FEATURES × FEATURE_BUCKET_MAX_LEN`，故对比不同数据集/链条深度下这组数字是否恒定，即可核对"投票代价与数据集规模解耦"是否成立。

### 7.4 压缩状态二态（链纯度，宽松链策略）

```c
typedef enum {
    ITEM_LOSSLESS = 0,   /* 无损: 原图保留 或 无损差量 DCT_SUB (纯无损链) */
    ITEM_LOSSY    = 1,   /* 有损: SIGNED_QUANT/旋转翻转 或 base 链有损 */
} item_state_t;
```

原三态中的"未压缩"（原图保留）与"无损"（DCT_SUB 差量）合并为 `ITEM_LOSSLESS`——**state 即链纯度**；"是否 base 图（无差量）"由 `match_filepath` / `diff.compressed` 区分，不再占用 state。

- **预判（search）**：未匹配/黑名单/reload 前预判否决（§7.2 步骤 0）/变换检测 votes<2 → LOSSLESS（原图保留）；恒等变换且 DCT 对齐且 base 非有损链 → LOSSLESS（DCT_SUB）；否则降级 SIGNED_QUANT → LOSSY。**diff 阶段按预判 state 分派路径**（LOSSLESS → DCT_SUB，LOSSY → SIGNED_QUANT），state 与落盘 flags 严格一一对应。
- **权威化（write）**：反压缩放弃或无差量 → 强制 LOSSLESS。预判偏差方向单一（只会"更无损"：diff 内部失败、反压缩都退回原图），无损链纯度不被破坏——因此 search 预判可直接用于链判定，write 权威值仅用于统计。
- **与链纯度的对应**：宽松策略下 `state == ITEM_LOSSLESS ⟺ 该图处于纯无损链`（恢复可承诺字节级一致）。"DCT_SUB 只以无损为 base"已由 state 驱动的 diff 分派实现（判定即 `base->state != ITEM_LOSSY`；无损候选挂有损 base 不拒绝匹配，降级 SIGNED_QUANT 记 LOSSY）。"换次优无损 base"由 §7.9 的角色交换承担。
- **统计口径**：write 权威三桶——无差量原图 = `base_images`（与 fallback 统计不矛盾），另计 `lossless_images / lossy_images`（正常落盘时计数）。角色交换重注入项（§7.9）的统计做净额修正（`swapped_recompress` 标记），同一张图不重复计数。
- **reload 恢复**：`g_feat_records` 存 search 预判态，reload 重新入库时恢复——预判与实际的偏差只会是"更无损"，链判定不受影响。

### 7.5 base_path 形态记录与恢复端递归

**形态记录（write 阶段，`rewrite_base_path_to_cmp`）**：compress 序列化的 `base_path` 是 base 的原始 jpg 路径占位（`match_filepath`）；write 落盘前从其剥离 `g_pipeline_input_dir` 前缀得 base 的 rel_path，stat `output_dir/<rel>.cmp`：

- **存在** → base 已压缩（其 jpg 将来可能被删除）→ 将变长 `base_path` 字段改写为 base 的 cmp 路径（重组 buffer、更新 `base_path_len`，显式小端写，base_path 之后各段整体搬移）；
- **不存在** → base 保留 jpg（base 图 / 反压缩放弃 / write IO 失败）→ 保持 jpg 路径不动。

正确性依赖 **write 单线程 FIFO**：base 的落盘决定先于其引用者的检查（同队列 FIFO），stat 到的是既成事实——**无需回退表**。反压缩放弃与无差量两个分支天然被"文件不存在"覆盖。

**恢复端递归**（§4.0）：`base_path` 指什么读什么，失败即报错——**无试探**。实验中不删 jpg，试探路径永远无法被测试覆盖，因此设计上不引入；"jpg 不在则找 cmp"类约定式回退同理不采用。

**不变量**：运行结束时，每个已落盘 cmp 的 `base_path` 指向的文件必然存在（jpg 或 cmp）。将来工具化后"压缩成功 → 删除原图"的流程以此为安全前提（删除前校验 cmp 完整落盘），jpg 删除后恢复仍沿 cmp 链可达。

### 7.6 base 候选优选（并列最优 tie-break，search 阶段）

特征索引投票可能出现**多个候选票数并列最高**——此时选谁原本取决于哈希表迭代顺序（不确定）。现按以下优先级逐级比较选优（`search_candidate_better`，`search_index.c`）：

1. **链纯度**（最高优先级）：无损 > 有损——保证 DCT_SUB 无损链的可用性（后续图将沿 base 的链性质传递）；
2. **差量链层数**：层数小者优先——有损链的损失放大与恢复端递归代价都随层数增长，同状态候选间先保证链最短（§7.7）；
3. **质量**：亮度量化表总和越小越优——差量方向不对称（§7.9），高质量 base 的差量收益最大。总和越大说明量化越狠、质量越差。总和在 `pixel_decode` 阶段采集（`item->lum_quant_sum`，直接读 cinfo 中 Y 分量引用的量化表求和，无需再解析 jpeg_head）；
4. **尺寸**：Y 像素面积（width × height）越大越优先——大图做 base 对裁剪变体的覆盖冗余更大；不用文件字节数，它混入了压缩质量因素（与第 3 级重复）。

全部相等时保持先到先得（结果确定）。

比较信息的数据来源：候选仍在 `g_item_table` 中 → 取 item 实时值（state/层数已被 write 权威化）；候选已被 LRU 逐出 → 回退**常驻特征副本**（`item_feature_record_t` 已扩展 `chain_depth / lum_quant_sum / pixel_count / width / height / child_count` 字段，state 为 search 预判态，偏差方向只会"更无损"，层数偏差只会虚高，对排序均无实质影响；`width/height` 供 §7.2 步骤 0 的 reload 前预判做变换检测）。特征索引永不逐出，被逐出者仍可被匹配到，故副本通道是必需的。

**曾经考虑后否决的方案（现已在受控条件下实现）**：base/cur 角色交换（cur 质量更优时取代未压缩 base）——原否决理由是"未压缩 base 可能已被其他图引用（其 jpg 可能已被复制或将被引用者经 base_path 引用），交换会使既有引用关系失效"。该否决只在 base **已有子代**时成立；现以常驻副本的 `child_count` 门控（无任何子代引用才交换）加上其余安全门实现，见 §7.9。

### 7.7 差量链条层数（chain depth，上限 M）

**动机**：cur 引用 base，cur 又被后续的 cur 当作 base，形成长长的差量链条。链条的危害有二：恢复单张图片时须沿链递归，长链恢复代价高；有损链的损失层层传递、放大。为此给系统引入**差量链层数**并设上限 `CHAIN_MAX_DEPTH`（M）：

**层数定义与传播**

- 未压缩原图 = 第 1 层；以第 n 层图为 base 的图 = 第 n+1 层。
- 层数在 **search 阶段**即可判定：`item->chain_depth = base->chain_depth + 1`（与 §7.3 同款"判定必须在 search 闭合"）。base 在表中的 item 层数可能已被 write 权威化（见下），取到的是当前最新值；若 base 的 write 尚未发生，记录层数只会虚高（保守方向）。
- **上限规则**：位于第 M 层的图**不得加入特征索引**，因此也不必存入 `g_item_table`（不会被任何 cur 匹配/查表，省内存；item 由 write 末尾的 release 回收）——它不允许再被当作 base。由于索引成员的层数恒 < M，匹配产生的层数取值恒为 1..M，不存在超配。
- 未匹配 / votes<2 / 黑名单命中 → 未压缩 → 第 1 层。

**write 权威化与层数回退（`search_write_fallback_publish` / `search_write_fix_depth`）**

write 阶段放弃压缩（反压缩 / 无差量）的图实际是未压缩原图，层数权威化为 1：

- **原为第 M 层**（search 阶段未入索引/未入表）→ write 阶段以第 1 层身份**补入**特征索引 + 常驻特征副本 + `g_item_table`（ref_count=2，write 末尾 release 后归 1），重新获得 base 资格。它此前从未进过索引、不存在引用它的图，补入是干净的。
- **原层数 < M**（search 阶段已入库）→ 无需补入（已在索引），仅同步 item 与常驻副本的层数为 1，并把副本 state 权威化为无损（原图保留，供给 tie-break 与 reload 恢复）。
- **直系子代修正**：write 阶段所有成功落盘的图都检查 base 的 cmp 是否存在（`locate_base_cmp`，与 §7.5 形态改写共用同一 stat 判定）：不存在说明 base 回退为原图（第 1 层），自身真实层数必为 2，记录层数不为 2 则权威化修正为 2（"所有 write 阶段的图片都要检查其 base 是否是 cmp 文件"）。

**已知缺陷（接受）**：层数修正**不回溯传播**——以"层数错误的 cur"为 base 的孙代图层数无法纠正（无回引追踪）。由不变量"记录层数 ≥ 真实层数"（回退只改小层数、修正传播天然滞后）保证：M 始终是链长的硬上界，层数虚高只会让"低层数优选/入库判定"偏保守，损失的是部分压缩机会而非正确性——不会导致链超限或恢复错误。

**imdedup**：共用同一套层数记录与"第 M 层不入索引"前置（匹配到的 base 永远满足层数要求）；选 base 主逻辑保持"最多匹配"不变，并列 tie-break 仍走统一的 `search_candidate_better`（含低层数级）。另修一处既有回归：变换检测预计算（§7.3）读取 `base->image` 宽高，而 imdedup 不解码像素（`need_pixel_decode=0`，`base->image=NULL`）导致段错误——现对无像素数据的 base 跳过检测与 votes 门控（`trans_*` 保持 0，`diff_imdedup` 本就不消费），匹配逻辑回归纯粹的"最多匹配"。

### 7.8 压缩策略模式（CLI `-m auto|dct|pixel`）

差量压缩策略运行时可选（默认 `auto` 即现状动态选择）。全局 `g_compress_mode`（`image_dedup.h` 定义枚举，`pipeline.c` 定义变量，`main.c` 解析 CLI）三值：

| 模式 | 语义 | search 预判行为 |
|------|------|----------------|
| `auto`（默认） | 动态选择 | §7.4 现状：无损条件满足 → LOSSLESS（DCT_SUB）；否则 LOSSY（SIGNED_QUANT） |
| `dct` | 纯 DCT 模式 | 无损条件（恒等变换 + 8 对齐 + base 非有损链）**全部满足**才 LOSSLESS；否则**视为未匹配**——清 `match_filepath`、state=无损（原图保留）、层数=1、按 base 入库，直接不压缩（不降级像素差量） |
| `pixel` | 纯像素模式 | 匹配成功一律 LOSSY（SIGNED_QUANT），即使满足无损条件也不走 DCT_SUB |

**实现要点**：

- **切面唯一**：模式只作用于 `settle_matched_locked`（`pipe_search.c`）的 state 预判一处。diff/compress 按预判 state 与落盘 flags 分派的既有逻辑不变，state 与 flags 一一对应的不变量（§7.4）保持成立，**恢复端按 flags 分派，完全不感知此模式**——三种模式产出的 cmp 混在同一目录仍可正确恢复。
- **纯 DCT 的"不压缩"复用 votes<2 通道**：与变换检测不可靠的处理完全同构（清 match → diff 端经 `selective_init_check` 跳过 → compress 因 y_diff 为空跳过 → write 按 base 统计 + 层数权威化为 1），弃用的 held_base 引用同样经 `*dropped_base_out` 锁外释放。不压缩的图以第 1 层身份进特征索引，仍可作后续图的 base（且因无损链干净，反而让更多后续图满足 DCT_SUB 条件）。
- **纯像素不影响链机制**：预判恒 LOSSY 意味着以它为 base 的后续图在 auto 模式下也恒走 SQ（宽松链降级），语义自洽；diff 端 `detect_crop_offset` votes<2 的兜底（偏移不可靠则不压缩）保留——"无论如何只走像素差量"指压缩路径选择，不豁免可行性检查。
- **参数解析兼容**：`-m <mode>` 可出现在任意位置，旧调用 `prog -c <in> <out>` 不带 `-m` 即为动态选择。模式仅压缩运行（`-c`）生效，恢复（`-r`）忽略。

### 7.9 base/cur 角色交换（质量方向修复，search 阶段）

**动机**：差量方向不对称——高质量 cur 以低质量 base 做差量时，差量 ≈ cur 全部高频细节（大，接近反压缩临界）；低质量 cur 以高质量 base 做差量时，差量 ≈ 量化噪声（高度可压）。而 base 由"先到先得"产生：质量差的图先到即成为 base，后续高质量图被迫沿劣质方向做差量。§7.6 的候选优选 tie-break 只能在并列候选中选优，无法让已有 base 被取代。为此在 search 匹配成功时引入**角色交换**：cur 质量严格更优且 base 为未引用的原图时，cur 转为未压缩 base 入库，原 base **打回流水线头部（RELOAD_CUR）重归 search 重新投票匹配**——差量方向反转，收益落袋。

**为什么打回重匹配而非就地绑定 cur 为 base**：打回窗口期间可能有更高质量的图到来并入库（甚至与 cur 再发生交换），预绑定会锁定当时的次优 base——重归 search 后由完整的匹配+交换判定流程在当时的全局索引上重新决策，base 单调向最优收敛。且 RELOAD_CUR 打回是纯队列搬运（read 原样透传、decode/feature/select 按标记跳过，item 数据完整），零重算成本。

**触发门控**（`settle_matched_locked`，全部满足才交换）：

1. cur 质量严格更优（`lum_quant_sum` 更小）；
2. base `match_filepath` 空 = 从未被差量压缩（原图形态）；
3. base `chain_depth == 1`（排除 reload 回来的差量图——重读的 item `match` 恒空，靠层数区分）；
4. 副本 `child_count == 0`（无任何子代 base_path 引用，见下）；
5. base `ref_count == 2`（表 1 + 本 cur 的 held 1 = 第一次流转的 pipeline 引用已随首次 write 末尾释放）——保证 base 的首次 write 已完成、item 静止在表中（diff 数据已被 `diff_clear_all` 清空），打回是独占的第二次流转；否则同一对象会同时处于两个下游队列被两个阶段线程并发处理（数据竞争）；
6. 双方都有 image（变换检测需要宽高；imdedup 不解码像素，不交换）；
7. (原 base→cur) 方向的变换检测 votes 达标（前置预估；差量可行性最终由重归 search 后的完整匹配流程判定）；
8. 交换对须为恒等对齐（DCT_SUB）且非纯像素模式——方向不对称的收益只存在于 DCT_SUB：无损差量从"cur 全部高频细节"变为"量化噪声"；SQ 有损路径的像素差量 |cur−base| 方向近对称，且熵分类动态阈值正比于 cur 原图大小（§2 B6），高质量 cur 阈值更高差量反而更小，交换可能负收益。

**交换动作**：cur 清 match、state=LOSSLESS、第 1 层、正常入库（新 base）。原 base：从特征索引与常驻副本**移除**（打回途中不可被匹配——item 已移出 `g_item_table`，若仍留在索引中被其他 cur 匹配会误触发 reload 打回，与本打回冲突形成同一 item 双身；重归 search 入库时经 publish/store 干净重建，child_count 无信息丢失，门控 4 恒为 0）、从 `g_item_table` 精确移除（表引用释放）、`ref_count++`（打回流转的 pipeline 引用：remove 后 ref = held(1)，++ 后 = 2，重归 search 入库 store 正好 1→2 连续记账）、置 `swapped_recompress` 标记、`kick_rematch` 登记在途计数。state/层数/特征保持原图语义，全部决策延迟到重归 search。打回项经 `pipe_search_process` 出参交还阶段线程**锁外发送** `RELOAD_REQ_CUR`（与现有 reload 请求的锁外发送模式一致）——read 优先消费、原样透传、重归 search 时释放在途计数并重新投票。

**引用配平**：cur 弃用对原 base 的 held 引用（`dropped_base_out` 锁外释放，与 votes<2 同通道）；原 base 的第一次流转 pipeline 引用已随首次 write 释放（门控 5），打回流转新持一次（ref_count++），由重归 search 入库（store 接管为表引用）与最终 write 末尾释放配平。

**child_count（子代引用计数）**：记录于常驻特征副本（`item_feature_record_t`，永不逐出），settle 认定差量 base 时 +1 且**永不回退**——即使后续 write 反压缩放弃也保留（保守方向：该图的 base_path 引用关系已不可回改）。重入库（reload/打回重匹配后的重 publish）时继承旧值。打回重匹配方案下，新 base 的 child_count 不在交换时递增（打回项 settle 时才 +1）——因此打回窗口期内新 base 仍可被后续更高质量图再次交换，级联交换自然发生且 base 单调向最优演化；已落盘 cmp 的 base_path 引用恒不回改（落盘时 base 的形态是既成事实）。

**write 端统计净额修正**（`swapped_recompress` 标记）：打回项重匹配后成功落盘时，撤销首次 write 的 base 口径（`output_total` 减回原图大小、`base_images--`），按最终 cmp 形态重计（`nonbase_*`）；`orig_total / total_images` 已各计一次不再累加。重匹配后反压缩放弃或无差量（含再次未匹配回退为 base——最终形态仍是原图）则完全跳过统计（首次 base 口径已正确）。层数权威化与 base_path 形态记录（§7.5/§7.7）不受影响。

**收益实测**（test/input-2 的 `2007_000032.jpg` 对其 q85 降质重编码版）：交换前高质量图以差图为 base（DCT_SUB），非base 压缩率 67.95%；交换后差图以高质量图为 base，非base 压缩率 48.12%，且差量图恢复字节级一致（无损链承诺不变）。test/input-3（8 图）触发 1 次交换，3 个 -20 质量变体全部以高质量原图为 base，恢复字节级一致。触发次数计入 `exp_stats.swap_images`。
