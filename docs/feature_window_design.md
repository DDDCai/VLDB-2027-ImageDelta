# Feature 窗口计算（`feature_window`）设计与优化全解析

> 设计哲学：**把"每窗口全量重算子窗口和"拆成三级整数滚动，让窗口位置逐像素滑动时，子窗口和、行和、窗口总和全部 O(1) 摊销复用；再把 Compass 自适应哈希从逐格统计降为比特矩阵 + 掩码/popcount，拼装用预计算扫描表 → SSSE3 pshufb（字节置换 + 位转置, 0 pext）；bits 生成用相位拆分布局把 gather 换成顺序 load。** 结果：子窗口和部分从 O(N·W²) 降到 O(N)，整体吞吐从 ~1 MB/s 提升到单线程 13 MB/s / 多线程 64 MB/s（1024×1024）。

---

## 0. 总体架构脑图

```mermaid
flowchart TD
    subgraph L0["第 0 层: 量化"]
        Q["Y 平面像素 ÷ QUANT_DIV → uint8 quant"]
    end

    subgraph L1["第 1 层: N 矩阵 (满密度 SUB×SUB 块和)"]
        N1["R' = 横向 SUB 像素和 (逐行横向滚动)"]
        N2["N = R' 纵向滚动 (N(x,y) = N(x,y-1) − R'(y-1) + R'(y+SUB−1))"]
        N1 --> N2
    end

    subgraph L1b["第 1.5 层: 相位拆分 Np (bits 专用)"]
        Np1["Np[p][y][k] = N[y][p + 8k], p=0..7 (总大小 ≈ N)"]
        Np2["窗口 8 列在 Np 中连续 16B, 顺序 load 替代 gather"]
        Np1 --> Np2
    end

    subgraph L2["第 2 层: R 矩阵 (一行 8 个相隔 SUB 的子窗口和)"]
        R1["种子列 X=r 直接算"]
        R2["横向滚动 (步长 SUB): R(X)=R(X−SUB)−N(X−SUB)+N(X+7·SUB)"]
        R1 --> R2
    end

    subgraph L3["第 3 层: M 矩阵 (窗口内 64 子窗口和总和)"]
        M1["种子行直接算"]
        M2["纵向滚动 (步长 SUB): M(Y)=M(Y−SUB)−R(Y−SUB)+R(Y+7·SUB)"]
        M1 --> M2
    end

    subgraph L4["第 4 层: bits 生成 + Compass (流水线 S2~S5)"]
        B1["S2 每窗口: n_i > avg(=M/64) → 64-bit 比特矩阵 (Np 顺序 load + 16-bit 比较)"]
        C1["S3 4 角 popcount: 4×4 块比特 1 数, 单次检查 k=4 (翻转对称)"]
        C2["S4 选起点+方向: 4 角最多者 + 起点相邻两角更多者 (零额外 popcount)"]
        C3["S5 拼装: 起点/方向 → 64-bit hash (SSSE3 pshufb 字节置换, 0 pext)"]
        B1 --> C1 --> C2 --> C3
    end

    subgraph L5["外部 select pipe (独立管道阶段)"]
        S["消费 feature 产出的 candidates<br/>8 组线性变换 y=k·x+b, 各取最小; hash=0 跳过"]
    end

    Q --> L1 --> L1b --> L2 --> L3 --> L4 --> L5
    L1 --> L2
```

---

## 1. 特征定义：Compass-aHash

窗口大小 `FEATURE_WIN_SIZE=64`（默认，Makefile 可配），划分为 **8×8 = 64 个子窗口**，每个子窗口 `SUB_WIN = 64/8 = 8` 像素。

对窗口位置 `(X,Y)`，令：
- `n_i`（i=0..63）= 窗口内 64 个子窗口的像素和
- `m = Σ n_i` = 窗口总像素和，全局均值 `avg = m / 64`

**比特矩阵**：`bits[r*8+c] = 1 ⟺ n_{r,c} > avg`（鲁棒阈值，对亮度波动不敏感）。

**Compass 自适应**（旋转/翻转不变的核心）：
1. **选起点**：从 4 个角落（左上/右上/左下/右下）各取 **k×k 方块**，选"比特 1 最多"（最亮）的角（原版选"最少"最暗角，现改为选最多）；**单次检查**：只在 `k = COMPASS_CHECK_K = 4`（实验固定，其他值差异过大、无调参价值）判定一次，4 次 popcount 算完，并列即放弃。**翻转（水平/垂直）下角块互相映射（TL↔TR、BL↔BR），满足翻转不变性**——早期"顺时针边"方案因镜像后顺时针变逆时针、不在任何角的边集合内而破坏不变性，已弃用；垂直翻转仍是系统需要处理的真实变换（D4 元素），但在变换检测侧以 (顺时针180°, 水平翻转) 规范化表示、不单独枚举（见 `adaptive_method.md` §7.3），hash 不变性对该表示依然成立；
2. **选方向**：**选起点的副产物**——比较起点相邻两角（水平相邻角 / 垂直相邻角，见 `s_dir_adj`）的 k×k 块"比特 1 数"，**更多者**（与选起点同为"最多"语义）作为第一行走向。**与起点同 k 单次判定**：就检查 `COMPASS_CHECK_K` 一次（值在选起点时已算好），并列即放弃。**方向判定零额外 popcount**。方向只区分水平/垂直，镜像下分类不变；角块在翻转下映射封闭、旋转下循环映射（水平↔垂直互换），与选起点同源同构，保持变换不变性；
3. **拼装**：从起点沿方向扫满第一行，再垂直向窗口内侧逐行推进，按扫描顺序拼出 64-bit hash。

**放弃语义**：起点或方向无法唯一确定（全程并列）时，该窗口 hash 置 0，不参与特征选择——"放弃不可靠窗口作为特征的机会"。该判定本身旋转/翻转对称，因此**变换不变性严格成立**（实测 0% 失败）。

---

## 2. 数据流总览

```
quant (量化) → N (子窗口和) → [Np (相位拆分, bits 专用)] → R (行子窗口和) → M (窗口总和)
    → bits (64-bit 比特矩阵) → [ones (S3: 4 角 popcount)] → 起点/方向 (S4) → 拼装 (S5) = candidates
    → [select pipe] → 8 组线性变换选特征
```

`N`、`R`、`M` 三个矩阵均为**整数滚动**构建，每像素/每窗口摊销 O(1)；`Np` 是 N 的**列模 8 相位拆分**（总大小 ≈ N），让 bits 阶段的 8 列变连续；`bits`/`ones`/`compass` 是每窗口常数级位运算。**图像级流水线路径**（见 §9）把整条计算拆成 **5 个阶段线程**重叠执行（S1~S5，输出候选集），线性变换选择已剥离为**独立外部 `select` pipe**（与 read/decode/feature/diff 等并列），单线程同步路径已移除。其中 S3/S4 由原"选起点+方向"单阶段拆分而来（实测 popcount:pick ≈ 32:68，见 §3.7/§6.1）。

---

## 3. 分层设计详解

### 3.1 第 0 层：量化（quant）

`quant[i] = y_data[i] / QUANT_DIV`（默认 `QUANT_DIV=2`）。只取 Y 平面，色度不参与。压缩动态范围，提高对噪声/小幅亮度波动的鲁棒性。

### 3.2 第 1 层：N 矩阵（满密度 SUB×SUB 块和）

`N(x,y) = Σ_{a,b<SUB} quant[x+a][y+b]`，**满密度**（每个像素位置一个值），`uint16` 存储（最大值 8×8×255 = 16320 < 65535）。

构建分两步（都靠滚动，不重复求和）：
- **R'（横向 SUB 像素和）**：`R'(x,y) = R'(x-1,y) − quant[x-1][y] + quant[x+SUB-1][y]`，每位置 2 次加法；
- **N（纵向滚动）**：`N(x,y) = N(x,y-1) − R'(x,y-1) + R'(x,y+SUB-1)`，每位置 2 次加法。

（R' 曾用环形缓冲流式实现，后改为完整矩阵先算后释放——层次更清晰，内存峰值 +4MB/1024²，可接受。）

### 3.3 第 1.5 层：相位拆分 Np（bits 专用，`build_N_phase`）

bits 阶段每窗口要取 8 行 × 8 列共 64 个 N 元素。原布局下同行的 8 列相隔 `SUB_WIN=8`（16 字节），只能 gather。**相位拆分**把列按 `mod 8` 分成 8 个相位矩阵：

```
Np[p][y][k] = N[y][p + SUB_WIN·k],   p=0..SUB_WIN-1 (相位基数 = SUB_WIN, 非 8), 总大小 ≈ N
```

于是窗口 `(X,Y)` 行 r 列 c 的 N 元素：

```
N[(Y+SUB_WIN·r)][X + SUB_WIN·c] = Np[X%SUB_WIN][Y+SUB_WIN·r][X/SUB_WIN + c]
```

**8 列在 Np 中连续（16 字节）**，bits 阶段用普通顺序 load 即可，彻底告别 gather。构建代价 O(rows_N × width_N) = O(N)，每图一次。

> **注意**：相位基数必须是 `SUB_WIN`（窗口列间隔），不能写死 8——否则 `FEATURE_WIN_SIZE≠64` 时 bits 阶段读错列且越界（AVX512 版行偏移 `8*r*phase_w` 同理需改为 `SUB_WIN*r*phase_w`），`FEATURE_WIN_SIZE=32` 时会段错误。`SUB_WIN` 为编译期常量，`%/` 会被优化为移位/乘法，无性能损失；`WIN_SIZE=64` 时与旧版逐位一致。任意 8 的倍数窗口（含 SUB 非 2 的幂，如 48）均正确。

### 3.4 第 2 层：R 矩阵（一行 8 个相隔 SUB 的子窗口和）

`R(X,Y) = Σ_{i=0..7} N(X+SUB·i, Y)`，`X` 为窗口列位置（步长 1），`Y` 为图像行。

- **种子列**（X = r, r ∈ [0,8)）：直接求和（8 次加法/元素）；
- **横向滚动**（步长 SUB，每个同余类一条链）：`R(X,Y) = R(X-SUB,Y) − N(X-SUB,Y) + N(X+7·SUB,Y)`，每元素 2 次加法。

**存储布局**：`R[X][Y]` 按 X 连续（列主序），`stride = rows_R`。特意与"按窗口列并行"的第 4 层匹配，保证同一列连续读、缓存友好。

### 3.5 第 3 层：M 矩阵（窗口内 64 子窗口和总和）

`M(X,Y) = Σ_{j=0..7} R(X, Y+SUB·j)`，`int32` 存储（最大值 64×16320 ≈ 104 万）。

- **种子行**：直接求和（8 次加法/列）；
- **纵向滚动**（步长 SUB，每同余类一条链）：`M(X,Y) = M(X,Y-SUB) − R(X,Y-SUB) + R(X,Y+7·SUB)`，每元素 2 次加法。

**解耦**：M 完整算成 `M[X*scan_h + Y]` 全矩阵（列主序，与 candidates 一致）后再进入 bits/compass——M 计算与后续操作彻底分离，profile 显示 M 仅占 ~2.5%。

### 3.6 第 4 层 a：bits 生成（window_bits，相位布局版）

每窗口 64 次 `n_i > avg` 比较，拼成 64-bit 比特矩阵。位布局 `(r*8+c)` 与扫描表一致。

**AVX512 优化（相位拆分布局）**：`window_bits_phase_avx512` 基于 §3.3 的 Np——
- 窗口 `(X,Y)` 相位 `p=X&7`、块偏移 `k0=X>>3`，基址 `Np + (p·rows_N + Y)·phase_w + k0`；
- **8 次 `_mm_loadu_si128`**（每行 16 字节 = 8 列连续）→ `_mm512_inserti32x4` 组装成 2 个 zmm（行 0-3 / 行 4-7）；
- **2 次 `_mm512_cmp_epu16_mask`**（16-bit 无符号 `> avg`，一次 32 个元素）→ 64 位 mask。

相对早期"4 次 32-bit gather + `and 0xFFFF` 清高位"版本，gather 全部换成顺序 load，**S2 阶段实测 5.88s → 1.38s（约 4.3 倍）**。运行时 `__builtin_cpu_supports("avx512bw")` 检测，不支持回退标量 `window_bits_phase_scalar`（同布局逐位一致）。

配套：`fp_s2_bits` 中 `bits` 与 `m_col_bits` 输出同为列主序 `X*scan_h+Y`，**直接写目标、去掉中转缓冲 + 每列 memcpy**。

### 3.7 第 4 层 b：Compass 组合（起点/方向/拼装）

- **选起点+方向拆为流水线 S3 + S4**（原合并函数 `compass_pick_start_dir_bits` 已删除）：**单次检查**——只在 `k = COMPASS_CHECK_K`（固定 4）判定一次。S3（`fp_s3_popcount`）用编译期常量掩码 `CORNER_MASK_LO/HI` 算 4 角 4×4 方块各 1 次 popcount（共 4 次，`-mpopcnt` 下为单条 `popcnt`，零内存访问），结果写 `ones` 表（每窗口 4 个 int32，列主序）；S4（`fp_s4_pick`）纯判定——起点选"最多"（找最大比较网络，branchless）、**选方向 = 起点相邻两角（`s_dir_adj[ci]`）的 k×k 块 popcount 比较，选"更多者"**，与起点同 k、值在 S3 已算好，零额外 popcount，只是"选起点的副产物"。起点 4 角或方向两角并列均直接放弃（hash=0），不做多尺度递增/递减。拆分动机与实测：S3 原是 feature 内部瓶颈（103220 真实图 74.7s），popcount:pick ≈ 32:68，拆成两阶段后 feature 内部 max 降到 58.9s（1.27x，输出逐位一致），新瓶颈为 S4/S5。原 `compass_pick_direction_bits`、行/列掩码表 `s_dir_mask_*`、`s_dir_dropbit_*`、`build_dir_masks`、外圈掩码 `s_corner_ring` 均已删除。**注意：判据由"边"改为"角块"且选"最多"，hash 与旧版逐位不同，需重跑实验对比压缩率**。
- **判定逻辑**：找最大用比较网络（cmov），唯一性用 `eq0+eq1+eq2+eq3==1`，角索引 → `(sr,sc)` 用位算术 `(best&2)/(best&1)`——**branchless**，拆分前 S3 实测 5.94s → 5.15s（约 13%）；该逻辑现全部落在 S4。
- **popcount 硬件化 + 常量掩码**：4 角 4×4 块的 4 次 popcount（`__builtin_popcountll(lo/hi & 0x0F0F0F0F/0xF0F0F0F0)`）在 `-mpopcnt` 下编译为单条 `popcnt` 指令（吞吐 1/时钟），替代默认的软件位计数（约 10~20 条移位/掩码指令）。k=4 固定后掩码为编译期常量，且 TL/TR 只落低 32 位、BL/BR 只落高 32 位，`lo/hi` 拆分后用 **32 位 `and` 立即数**（`and eax, imm32`），零内存访问（旧 `s_corner_mask` 表 + `build_corner_masks` 已删；拆分后该部分全部落在 S3）。
  **可行性**：`popcnt` 指令自 2008 年（Nehalem/SSE4.2）起是所有 x86-64 CPU 的标配，因此 `-mpopcnt` 可全局开启、**无需运行时检测**；它只改变 `__builtin_popcountll` 的指令选择，不改变结果语义（与软件实现逐位一致）。编译器确认：反汇编可见 4 条 `popcnt` 指令（4 角起点；方向判定复用起点已算好的值，零额外 popcount）。
- **拼装** `assemble_hash`：起点/方向 → 8 种扫描顺序之一。三代实现：
  - 基准：64 次查表 `pos[i]` + 移位；
  - **BMI2 pext**：每行预计算 64 位掩码，`_pext_u64` 一次提取该行 8 位（按位下标升序），反向行（起点在右/底侧，扫描位下标递减）查 `s_rev8` 反转字节。单测比查表快 **5.9 倍**。运行时 `__builtin_cpu_supports("bmi2")` 检测回退；
  - **SSSE3 pshufb（当前主路径，0 pext）**——核心洞察：8 种扫描下，**输出 hash 的每个字节恰好 = 输入 bits 的某个整行（字节），只做"行重排 + 可选字节内位反转"，从不跨字节取位**：
    - di=0（水平）：输出字节 = 某整行，直接取 bits 的字节；
    - di=1（垂直）：输出字节 = 某整列，先 `transpose8_swar` 把列变行（3 层 SWAR delta swap 完成 8×8 位转置：位 (r*8+c)→(c*8+r)，位移 7/14/28 + 掩码 0x00AA…/0x0000CCCC…/0xF0F0F0F0，选中位与被交换位用 `x^t^(t<<k)` 一次性双向交换）；
    - 统一实现：源 16 字节 = [bits 8 行原样 | 8 行反转版]，反转版由 `rev8_bytes` 3 层 delta swap（0x55/0x33/0x0F，只反字节内位、不跨字节）生成；一条 `_mm_shuffle_epi8` 同时完成"选行 + 反转"（索引 0-7 = 原行，8-15 = 反转行）；
    - 8 种组合的索引只有 **4 种模式**（A 行原样 / B 行反转 / C 行逆序 / D 行逆序+反转），预编译为 `s_pshuf_idx[4][2]`（`build_pshuf_idx`，高 8 字节填 0x80 让 pshufb 清零无输出）；
    - **0 次 pext、0 次内存查表、无分支、仅需 SSSE3（2006+ 全平台）**，规避 AMD 老 uarch 上 pext 为微码（慢数倍）的问题；拆分后为 S5，实测提速 ~30%。运行时 `__builtin_cpu_supports("ssse3")` 检测，回退 BMI2 pext → 查表。

所有掩码（角落、方向、扫描行）都在 `feature_window_init` 预计算一次。

### 3.8 第 5 层：特征选择（独立 `select` pipe）

`select_features_by_linear_transform`：对候选集做 8 组仿射变换 `y = k·x + b (mod 2^64)`，各取最小值作为 8 个特征，记录位置 `(x,y)`。**hash==0 的候选（被放弃的窗口）全部跳过**，绝不被选中；全部无效时特征置零、坐标 -1。

**流水线归属**：该步骤已从 feature 内部流水线**剥离为独立外部 `select` pipe 阶段**（在 `feature` 与 `search` 之间；早期线性变换还在内部时曾是逻辑 S5，现内部为 S1~S5 只产候选集）。feature 阶段只产出候选集 `item->candidates`（并标注 `cand_col_major`：window=1 列主序 / IMDEDUP=0 行主序），由 `pipe_select_process` 统一消费并完成线性变换。**IMDEDUP 也走此 pipe**——`feature_imdedup_process` 同样只产出候选集，消除各方法的重复实现。

---

## 4. 优化清单（渐进式）

| # | 优化 | 收益 |
|---|---|---|
| 1 | 三层滚动（N→R→M）替代每窗口全量重算 | 子窗口和从 O(N·W²) → O(N) |
| 2 | 比特矩阵 + 掩码/popcount 替代逐格比较 | 起点/方向统计从 ~550 次比较 → ~20 次位运算 |
| 3 | 扫描顺序表预计算（8 种组合） | 拼装从运行时几何计算 → 查表 |
| 4 | 并列放弃语义（hash=0） | 变换不变性失败率 5.08% → **0%**；真实数据匹配质量略升 |
| 5 | AVX512 `window_bits`（gather 版，早期） | bits 生成 ~9 倍提速 |
| 6 | **相位拆分布局 Np + 顺序 load + 16-bit 比较** | **bits 生成再提速，S2 实测 5.88s → 1.38s（~4.3 倍）**，gather 全消除 |
| 7 | **选起点用 k×k 角块**（翻转对称，外圈增量 popcount） | 满足翻转不变性；并列扩大语义 |
| 8 | **判定逻辑 branchless**（比较网络 + 位算术） | S3 实测 5.94s → 5.15s（~13%） |
| 9 | BMI2 pext 拼装 | 拼装 ~5.9 倍提速 |
| 10 | M 矩阵解耦 + OpenMP 只并行 bits/compass | 结构清晰，M 独立计时，并行范围聚焦瓶颈 |
| 11 | 运行时分派（AVX512/BMI2 检测） | 不支持时自动回退，可移植 |
| 12 | **图像级 6 阶段软件流水线 + 有界背压队列** | 单图多阶段重叠执行（见 §9） |
| 13 | **子阶段计时（exp_stats 各Pipe耗时子行）** | 每子阶段纯处理墙钟累计/瓶颈可视化（见 §9.3） |
| 14 | **选方向并入选起点**（判据由行/列"边"改为起点相邻"角块"，同 k 单次判定） | 方向零额外 popcount；流水线 6→5 阶段；`s_dir_mask_*`/`build_dir_masks` 删除（见 §3.7） |
| 15 | **单次检查 k=4 固定**（去掉多尺度递增/递减、`s_corner_ring` 外圈掩码与 k 范围调参；k=4 由实验固定） | 起点/方向各 4 次 popcount 一次算完；实测速度快很多、压缩率差别不大（见 §3.7） |
| 16 | **S3/S4 阶段内 OpenMP 并行 + 方向判定 branchless** | S3/S4 每窗口独立，`USE_OPENMP=1` 时各自并行（机器核多收益近线性，实测 input-5 0.074s→0.039s，结果逐位一致）；方向判定去分支（见 §3.7/§9.1） |
| 17 | **`-mpopcnt` 硬件 POPCNT 指令**（`__builtin_popcountll` → 单条 `popcnt`） | 起点/方向 4 次 popcount 从软件位计数（~10~20 条移位/掩码指令）→ **1 条指令/次**（吞吐 1/时钟）；2008+ x86-64 全支持，零兼容风险（见 §3.7/§7） |
| 18 | **S5 剥离为独立外部 `select` pipe**（线性变换统一） | feature 内部流水线 5→4 阶段（S1~S4 只产候选集）；window/IMDEDUP 的线性变换全部进 `select` pipe 统一处理（见 §3.8/§9.4） |
| 19 | **SSSE3 pshufb 拼装**（字节置换 + 位转置, 0 pext） | 拼装 S4 实测 ~30% 提速；0 pext / 0 内存查表 / 无分支；仅需 SSSE3 全平台, 规避 AMD 老 uarch 慢 pext（见 §3.7） |
| 20 | **4 角掩码固定为编译期常量 + 32 位立即数**（删 `s_corner_mask`/`build_corner_masks`，`lo/hi` 拆分） | S3 循环体 0 内存访问/0 栈读（反汇编: `and eax, imm32`）；k=4 固定后无调参价值（见 §3.7） |
| 21 | **S3 拆分为 S3(4 角 popcount) + S4(选起点+方向)**，原 S4 拼装顺延为 S5 | 实测 103220 真实图：feature 内部瓶颈 74.7s → 58.9s（1.27x）；popcount:pick ≈ 32:68；ones 表 16B/窗口，真实小图无内存惩罚；输出逐位一致（见 §3.7/§6.1/§9.1） |

---

## 5. 复杂度分析：Naive vs 当前

### 5.1 符号

- `N` = 图像像素数 ≈ `data_w × data_h`
- `W` = `FEATURE_WIN_SIZE`（=64），`SUB = W/8`（=8）
- 候选窗口数 ≈ `scan_w × scan_h ≈ N`（窗口全密度滑动）

### 5.2 Naive 方法（每窗口全量重算）

每个窗口要算 64 个子窗口和，每个子窗口 `SUB×SUB` 像素：

$$ C_{naive} = \underbrace{64}_{\text{子窗口数}} \times \underbrace{SUB^2}_{=\;W^2/64} = W^2 = 64^2 = 4096 \text{ 次加法/窗口} $$

总加法 ≈ **4096·N**。复杂度 **O(N·W²)**——窗口越大越慢（W 翻倍，成本 ×4）。

### 5.3 当前方法（三层滚动 + 常数级位运算）

| 阶段 | 摊销成本 | 说明 |
|---|---|---|
| N 矩阵 | ~4N 次加法 | R' 横向滚动（2N）+ N 纵向滚动（2N） |
| Np 相位拆分 | ~N 次复制 | O(rows_N × width_N)，每图一次 |
| R 矩阵 | ~2N 次加法 | 种子列摊销 + 横向滚动（2N） |
| M 矩阵 | ~2N 次加法 | 种子行摊销 + 纵向滚动（2N） |
| bits 生成 | 64N 次比较（标量）/ ~6N 指令（AVX512 相位版） | 8 次 16B load + 2 次 16-bit 比较/窗口 |
| compass | ~20N 指令 | 起点/方向 popcount + pshufb 拼装（0 pext） |
| **合计** | **~100N（标量）/ ~40N（SIMD）** | |

**关键洞察：三层滚动下，子窗口和部分（N/R/M）与 W 完全无关**——无论窗口多大，都只要 O(N) 次滚动。只有 bits（64 次比较，固定 8×8 网格）和 compass（固定位运算）是每窗口常数，且**不随 W 增长**。

### 5.4 对比

| 指标 | Naive | 当前 | 提升 |
|---|---|---|---|
| 子窗口和部分 | 4096N | ~8N | **~512 倍** |
| 整体（含 bits/compass） | ~4200N | ~100N（标量）/ ~40N（SIMD） | **~40~100 倍** |
| 渐近复杂度 | O(N·W²) | **O(N)**（常数不依赖 W） | 本质降阶 |
| 窗口放大 W→2W | ×4 | 不变（子窗口和）/ bits 不变 | 优势随 W 放大 |

---

## 6. 实测性能

### 6.1 图像级流水线路径（compass 方法，103220 张真实图，exp_stats 各Pipe耗时）

S3 拆分为 S3/S4 后（2026-08-25，`20260825_131459`）：

```
Pipe         耗时(秒)     占比    Item数
read              1.651      1.9%     103221
decode           83.687     98.5%     103220
feature          84.416     99.3%     103220   ← 阶段墙钟 (首 item 入队 → 末 item 出队)
  S1 矩阵构建     53.343     62.8%     103220   ← 子阶段为各阶段线程并行累计 CPU 时间
  S2 bits组合     58.005     68.3%     103220
  S3 4角popcount  33.160     39.0%     103220
  S4 选起点+方向  58.872     69.3%     103220
  S5 拼装hash     58.818     69.2%     103220
select           59.550     70.1%     103220   ← 独立 select pipe (消费 candidates 做线性变换)
search           20.833     24.5%     103220
diff             53.112     62.5%     103220
compress         22.349     26.3%     103220
write             1.429      1.7%     103220
```

拆分前基线（同条件 103220 图）：原 S3（选起点+方向）74.69s 是 feature 内部瓶颈，feature 墙钟 86.61s，总墙钟 89.19s。拆分后：**feature 内部 max = S4 58.87s / S5 58.82s（1.27x 提速），feature 墙钟 84.42s，总墙钟 87.04s**；输出逐位一致（base 49401 / 非base 53819 / 整体压缩率 59.15% 与基线完全相同）。

当前全局瓶颈：**decode 83.69s**（单次熵解码 + DCT 系数提取 + 手动 IDCT 重建 YCbCr，0.81ms/图）——feature 内部 max 58.9s 已被 decode 背压拖住，feature 不再是流水线限制。下一步计划：把 decode 拆成 **DCT 解码 / 像素解码两个 pipe**（系数中间传递、熵解码只做一次），拆完两半 ≈ 40~45s 均低于 58.9s，全局瓶颈将落到 select / feature-S4/S5 这一档（~59s）。

---

## 7. 编译开关（Makefile）

| 变量 | 默认 | 作用 |
|---|---|---|
| CFLAGS 优化级 | `-O3` | 全局优化等级（Makefile CFLAGS） |
| `-mpopcnt` | 开 | 全局 CFLAGS 附加；`__builtin_popcountll` 编译为单条 `popcnt` 指令（SSE4.2/POPCNT，2008+ CPU 标配，无需运行时检测） |
| `USE_OPENMP` | 1 | `-fopenmp`，第 4 层按窗口列并行 |
| `USE_SIMD` | 1 | `-DFEATURE_SIMD=1`，编译 AVX512 `window_bits`（相位版）+ SSSE3 pshufb 拼装 + BMI2 pext 回退（运行时检测 CPU，不支持逐级回退） |
| `FEATURE_WIN_SIZE` | 64 | 窗口边长（须为 8 的倍数） |
| `QUANT_DIV` | 2 | 量化除数 |

---

## 8. 已知限制

1. **S3 已拆分为 S3(4 角 popcount) + S4(选起点+方向)**，feature 内部瓶颈降到 S4/S5（103220 真实图各 ~58.9s），相比拆分前 S3 74.7s 提速 1.27x（输出逐位一致，见 §6.1）。**当前全局瓶颈是 decode**（83.7s：单次熵解码 + DCT 系数 + 手动 IDCT），feature 内部已不是流水线限制；计划拆 decode 为 DCT 解码 / 像素解码两 pipe。拆完 decode 后，下一瓶颈档是 select / feature-S4/S5（~59s，正比于候选集规模；像素级候选如 compass 59.6s/103220 图），后续可考虑候选预筛。
2. **并列放弃**：起点或方向全程并列的窗口被放弃（hash=0）。这是"可靠性优先"的设计取舍——放弃不可靠窗口后变换不变性 0% 失败，且真实数据匹配质量略升。
3. **AVX512/BMI2/SSSE3 依赖运行时检测**：`FEATURE_SIMD=1` 编译的二进制在无这些指令集的 CPU 上自动回退（pshufb → pext → 查表），但代码体积略增。SSSE3 自 2006 年（Core 2 起）是 x86-64 标配，检测几乎恒真，仅作防御。
4. **M 全矩阵内存**：`scan_w×scan_h×4` 字节（1024² 图约 3.7 MB），超大图（8K）约 264 MB；Np 额外 ≈ N（2 MB/1024²），可接受。
5. **bits/compass 仍是每窗口常数级**：无法像子窗口和那样摊销到 O(1) 以下，是大图上的下一优化点。
6. **指令集优化与可移植性审计**：全项目（image_dedup / pxdedup / recompress / iqa）存在移植性风险的指令集使用点如下，**仅两处需要运行时检测**：

   | 位置 | 指令集 | intrinsic / 指令 | 运行时检测 | 回退 | 风险 |
   |---|---|---|---|---|---|
   | `feature_window.c` `window_bits_phase_avx512` | AVX512F+BW | `_mm512_inserti32x4` / `_mm512_cmp_epu16_mask` | `__builtin_cpu_supports("avx512bw")` | 标量 `window_bits_phase_scalar` | 有（已隔离） |
   | `feature_common.c` `select_features_linear_avx512` | AVX512F+DQ | `_mm512_mullo_epi64` / `_mm512_cmplt_epu64_mask` / 掩码 blend argmin | `__builtin_cpu_supports("avx512f"+"avx512dq")` | 标量 `select_features_scalar`（1M 候选微基准 1.77×，瓶颈 SKX vpmullq 吞吐：依赖链 14 拍 vs 多链吞吐 2.6 拍/条） | 有（已隔离） |
   | `feature_window.c` `assemble_hash_pshufb` | SSSE3 | `_mm_shuffle_epi8` | `__builtin_cpu_supports("ssse3")` | BMI2 pext → 查表 | 无（2006+ 全平台, 仅防御） |
   | `feature_window.c` `assemble_hash_pext` | BMI2 | `_pext_u64` | `__builtin_cpu_supports("bmi2")` | 查表拼装 | 有（已隔离） |
   | `feature_window.c` L783-786 `__builtin_popcountll`（`-mpopcnt`→`popcnt`，S3） | POPCNT（SSE4.2） | `popcnt` 指令 | **无**（2008+ x86-64 标配，风险可忽略） | — | 极低 |
   | `feature_window.c` L486-493 `_mm_loadu_si128` | SSE2 | 顺序 16B load | — | — | 无（x86-64 基线） |
   | pxdedup / recompress / iqa | — | 无任何 intrinsic / CPU 检测 | — | — | 无 |

   **隔离机制**：AVX512/BMI2/SSSE3 三个函数均用 `__attribute__((target(...)))` **函数级**编译，因此无需全局 `-mavx512f/-mbmi2/-mssse3`，二进制主体为 x86-64 基线指令；分派集中在 `feature_window_init()`（`__builtin_cpu_supports`），不支持时自动回退、结果逐位一致、不会非法指令崩溃（SIGILL）。

---

## 9. 图像级 5 阶段软件流水线 + 独立 select pipe

### 9.1 结构

单张图的特征计算拆成 **5 个逻辑阶段**，每个阶段一个线程 + 一个**有界队列**（FIFO 保序，背压），不同图片在阶段间重叠流动，稳态吞吐 = 1/最慢阶段：

```
S1: R'→N→R→M 矩阵构建 (输出 N, Np, M)
S2: bits 组合
S3: 4 角 popcount (输出 ones 表; USE_OPENMP=1 时 OpenMP 并行)
S4: 选起点 + 选方向 (读 ones, 单次检查 k=4, 方向零额外计算; 用后释放 ones)
S5: 拼装 hash (SSSE3 pshufb, 0 pext; 输出 candidates)
    ↓ 转移给 pipe_item_t (fp_work_finish: candidates 挂 item, 释放其余中间数据)
select pipe: 线性变换选择 (消费 item->candidates, 统一处理 window/IMDEDUP)
```

S3/S4 由原"选起点+方向"单阶段拆分而来：原 S3 74.7s 是 feature 内部瓶颈，实测 popcount:pick ≈ 32:68，拆分后 feature 内部 max 降到 58.9s（1.27x，见 §6.1）。ones 表为每窗口 4 个 `int32`（16B/窗口，实际值域 0~16，后续大图可打包为 4B 省流量）；真实小图（~400px）下两趟拆分无内存惩罚。

队列上限 `FP_QUEUE_LIMIT = PIPE_QUEUE_LIMIT / 16`（=16）。**不直接复用主管道的 256**：`fp_work_t` 单元素携带 N/M/bits 等大块中间数据（每像素数字节，可达 MB 级），内存成本远高于 `pipe_item_t`，深度取 1/16 控制单条流水线在途内存；由主宏派生，只需维护 `image_dedup.h` 一个常量。

### 9.2 接入 pipeline

`feature` 阶段在 `pipeline_create` 注册自定义线程 `fp_feature_stage_thread`（`pipe_stage_t.thread_func`）：
- 从上游队列 pop item → 投递内部流水线（背压）；
- 结果就绪即收集（`fp_work_finish` 把 candidates 转移给 item）并 push **下游 `select` 队列**；
- 收到哨兵 → flush 剩余 → 传哨兵 → 停流水线。

### 9.4 独立 select pipe

线性变换选择从 feature 内部剥离为**与 read/decode/feature/diff 并列的外部 pipe 阶段**（`pipe_select_process`，注册在 `feature` 与 `search` 之间）：
- feature 阶段（window 或 IMDEDUP）只产出候选集 `item->candidates`，并标注 `cand_count/cand_scan_w/cand_scan_h/cand_col_major`；
- select pipe 统一调用 `select_features_by_linear_transform`，写回 `item->features/feat_x/feat_y` 后释放 candidates；
- 小图/失败时 feature 直接置零 features 且 candidates 为空，select pipe 跳过；
- 好处：所有需要线性变换的方法（window 系列 / IMDEDUP）共用同一实现，消除重复扫描。

### 9.3 子阶段计时

口径与代码对应（`exp_stats.c` `exp_stats_pipe_start/end`、`feature_window.c` `fp_stage_thread`）：

- **主 pipe 行（read/dct_decode/…）= 该阶段线程的纯处理墙钟累计**：逐 item 用单调墙钟包住 `stage->process(item)` 累加（`pipeline.c`），**不含**在队列里阻塞等待的时间。各主行是并行线程的各自累计，互不重叠、不可相加；占比分母统一为总耗时。
- **feature 主行不输出**：feature 阶段线程要存活到哨兵到来，其存活墙钟 ≈ 流水线总时长，无区分度（`exp_stats` 跳过全零行；实际计算量由 S1~S5 子阶段行呈现，`feat_count` 供 Item 列）。
- **子阶段行（S1~S5）= feature 内部各子阶段线程的纯处理墙钟累计**：逐 item `t0 → proc → t1` 累加（`g_get_monotonic_time`，非 CPU 时间——USE_OPENMP=0 时与 CPU 累计近似，开 OpenMP 后 S3/S4 并行使墙钟累计 < CPU 累计）；每子阶段唯一线程本地累计、退出时写一次自己的槽，无锁无竞争。5 个子阶段线程同一时刻各算各的图，**五行之和远大于 feature 一级对外占用，不可相加**；feature 一级吞吐 = 1 / max(S1..S5 每图时间)。
- **瓶颈判断**：各阶段处理 item 集合可能不同（reload 透传 item 不进内部流水线、不计入 S1~S5 的 Item 数），须把"每图纯处理时间"按各自 Item 数归一到同一图数口径后取 max，不能直接比"每 item 时间"或行耗时。
- **select 行 = 独立 pipe 墙钟**（单线程，逐 item 消费 candidates 做线性变换），正比于候选集规模。
- 输出到 exp_stats"各Pipe耗时"表，S1~S5 共 5 行（`EXP_SUBPIPE_COUNT=5`，`exp_stats_subpipe_record`），缩进打印在 feature 位置之后。§6.1 的示例输出为旧版口径（含 feature 主行、子行标注 CPU），仅作历史快照。
