# PHMAS 架构设计书

**版本**: v1.0 &emsp; **日期**: 2026-06-27 &emsp; **状态**: 发布就绪

---

## 目录

1. [设计理念](#1-设计理念)
2. [宏观架构](#2-宏观架构)
3. [内存布局](#3-内存布局)
4. [内部控制块](#4-内部控制块)
5. [Slab 分配器](#5-slab-分配器)
6. [Large 对象分配器](#6-large-对象分配器)
7. [Mmap 子系统](#7-mmap-子系统)
8. [渗透协议](#8-渗透协议)
9. [并发模型](#9-并发模型)
10. [平台抽象层](#10-平台抽象层)
11. [空间效率](#11-空间效率)
12. [扩展 API](#12-扩展-api)
13. [测试覆盖](#13-测试覆盖)

---

## 1. 设计理念

### 1.1 核心思想

PHMAS 不是通用 malloc 的替代品。它解决一个特定问题：**在用户提供的固定虚拟地址段上，实现完整的多实例堆管理，并能真正释放物理页**。

传统 malloc 从 OS 按需索取内存，碎片归还困难。PHMAS 反转了模型——用户预先承诺一块虚拟地址空间，PHMAS 在其上精耕细作。这带来三个关键能力：

1. **物理页真解绑**：释放内存时通过 `MADV_DONTNEED` / `VirtualFree(MEM_DECOMMIT)` 收回物理页，虚拟地址保留。空闲内存不消耗物理资源。
2. **多实例隔离**：单进程内可运行多个完全独立的堆，各自拥有独立的锁、水位线、空闲链表。互不干扰，零全局状态。
3. **mmap 绝对纯净**：页对齐分配的内存区域零字节管理开销。每一字节都属于用户，DMA 控制器、硬件模拟器可以直接操作。

### 1.2 铁律

| 铁律 | 含义 |
|:-----|:-----|
| **自举闭环** | 所有管理结构居于用户提供的内存池 `M` 内。PHMAS 不调用 `malloc` 为自己分配内存 |
| **mmap 零元数据** | 已分配的页对齐区域不含任何 header/footer/bitmap。用户拥有每一字节 |
| **指针分类 O(1)** | 通过一次地址比较 (`ptr < mmap_bottom`) 区分 malloc 侧与 mmap 侧 |
| **API 护城河** | `realloc` 只接受 `malloc` 指针；mmap 缩放必须通过 `mremap`。混用直接拒绝 |
| **黄金不变式** | 任意时刻 `malloc_top ≤ mmap_bottom`。两区之间的弹性空间是碰撞协商的缓冲 |

### 1.3 与系统 malloc 的对比

| 维度 | 系统 malloc | PHMAS |
|:-----|:-----|:-----|
| 内存来源 | OS 按需分配 | 用户预分配固定池 |
| 物理页回收 | 依赖 `trim` / `madvise`，不保证 | `free`/`munmap` 立即 decommit |
| 元数据开销 | 每块 ~16-32 字节 | 已分配 mmap 页 0 字节 |
| 多实例 | 全局状态，难以隔离 | 天然多实例，独立锁 |
| 适用场景 | 通用 | 嵌入式、DMA、实时系统、用户态驱动 |

---

## 2. 宏观架构

### 2.1 双向增长模型

```
 低地址                                          高地址
  │                                               │
  ├─ arena_t (页0)                                │
  ├─ Slab 位图 (页1..N)                            │
  ├─ Malloc Arena ─────────▲                      │
  │  (Slab 小对象 + Large 大对象)                   │
  │                         │                      │
  │         碰撞空闲区 ←────┤                      │
  │                         │                      │
  ├─ Mmap Arena ───────────▼                      │
  │  (页对齐分配, 零元数据)                          │
  │                                               │
  └─ 池尾 ─────────────────────────────────────────┘
```

- **Malloc Arena**：从低地址向高地址增长。`malloc_top` 是已占用的最高地址，单调递增。
- **Mmap Arena**：从高地址向低地址增长。`mmap_bottom` 是已占用的最低地址，分配时递减，释放/渗透时提升。
- **碰撞空闲区**：`malloc_top` 与 `mmap_bottom` 之间的弹性空间。当两者相遇时触发渗透协议。

这种设计天然避免了传统分配器中"堆向高地址增长、mmap 向低地址增长"导致的中间碎片问题——两者的空闲空间是共享的同一块区域。

### 2.2 子系统协作

```
用户请求
  │
  ├─ size < 2KB ──→ Slab 分配器 ──→ 返回 16B 对齐地址
  │                   │
  │                   ├─ 无空闲槽 → CAS 推 malloc_top
  │                   ├─ 碰撞 → 释放锁 → 渗透协议
  │                   └─ 全空页 → 回收链表 → decommit
  │
  ├─ size ≥ 2KB ──→ Large 分配器 ──→ 返回 16B 对齐地址
  │                   │
  │                   ├─ 查 large_bins → 命中切割
  │                   ├─ 未命中 → CAS 推 malloc_top
  │                   ├─ 碰撞 → 渗透协议
  │                   └─ 释放时合并相邻空闲块
  │
  └─ mmap 请求 ──→ Mmap 子系统 ──→ 返回页对齐地址 (零元数据)
                      │
                      ├─ TLSF 分级桶 O(1) 查找
                      ├─ 防御性切割 (保护渗透气阀)
                      ├─ CAS 推低 mmap_bottom
                      ├─ 碰撞 → 渗透协议
                      └─ 释放时物理合并 + decommit
```

---

## 3. 内存布局

### 3.1 物理布局

```
偏移 0           │  arena_t (~3.5 KB)              │ 元数据区
                 │  magic / P / L / 水位线 / 锁     │ (永不被 decommit)
偏移 P           │  Slab 页位图                     │
                 │  (total_data_pages bits)         │
偏移 meta_pages*P│─────────────────────────────────│
                 │  Slab 页 0 (class 0, 16B slots) │ 数据区
                 │  Slab 页 1 (class 1, 32B slots) │ (malloc 侧)
                 │  ...                             │
                 │  Large chunk (4KB)               │
                 │  Slab 页 k (class 5)             │
                 │  Large chunk (8KB)               │
                 │  ...                             │
                 │          ↑ malloc_top            │
                 │          │ 弹性区间               │
                 │          ↓ mmap_bottom           │
                 │  Mmap free block (16 pages)      │ (mmap 侧)
                 │  Mmap allocated (4 pages)        │
                 │  Mmap free block (8 pages)       │
池尾             │─────────────────────────────────│
```

关键点：
- **Slab 和 Large 交织**：都从 `malloc_top` 分配，地址空间中交替排列。K3 防护（位图 + 哨兵）确保合并时不会跨越 Slab-Large 边界。
- **已分配 mmap 页零读取**：不存在任何 header/footer。释放时通过调用者提供的 `addr`+`length` 重建空闲节点（严格配对契约）。
- **位图常驻**：位于元数据区，永不被 decommit。`phmas_chunk_is_in_slab_page` 通过位图查询替代内存读取。

### 3.2 页号体系

数据区页号从 1 开始（1-based），`0` 保留为 `PHMAS_PG_NULL`。

```
元数据页:  0, 1, ..., meta_pages-1   (不可寻址为数据页)
数据页:    1, 2, ..., total_data_pages  (1-based)
```

`phmas_addr_to_pg` 和 `phmas_pg_to_addr` 自动处理偏移换算。这种设计使得页号 0 始终安全地表示"空"，避免了旧实现中首个数据页与 `PG_NULL` 冲突的缺陷。

---

## 4. 内部控制块

### 4.1 arena_t — 实例全局状态

置于 `pool_base`（第 0 页），包含整个堆实例的全部全局状态。大小约 3.5 KB，由编译期断言保证容纳于 4KB 页内。

```c
typedef struct {
    /* === 基础元数据 === */
    uint64_t magic;               // PHMAS_MAGIC
    size_t   P;                   // 基础页大小 (默认 4096)
    size_t   L;                   // 内存池总长度
    size_t   hugepage_threshold;  // 大页触发阈值 (2MB)
    size_t   hugepage_P;          // 大页粒度 (2MB)
    uint32_t meta_pages;          // 元数据页数 (arena+位图)
    uint32_t total_data_pages;    // 数据区总页数
    uint8_t* slab_bitmap;         // Slab 页位图指针

    /* === 原子水位线 === */
    atomic uintptr_t malloc_top;   // Malloc 占用最高地址 (单调递增)
    atomic uintptr_t mmap_bottom;  // Mmap 占用最低地址 (递减/渗透提升)

    /* === 渗透协议 === */
    atomic bool     steal_in_progress;  // 防抖标志
    atomic uint32_t steal_failures;     // 失败计数

    /* === 平台与错误 === */
    const phmas_platform_ops_t* platform_ops;  // 每实例独立
    atomic int last_error;

    /* === 锁 (ticket lock, 每把 8 字节) === */
    phmas_lock_t slab_locks[64];   // 每 Slab 类一把
    phmas_lock_t malloc_lock;      // 保护 Large bins + top 扩展
    phmas_lock_t mmap_lock;        // 保护 Mmap 空闲链表 + 合并

    /* === Slab 状态 === */
    uint32_t slab_partial[64];     // 每类非满页链表头
    uint32_t slab_free_pages[64];  // 每类全空回收链表头 (LIFO)
    phmas_slab_class_t slab_classes[64];

    /* === Large 状态 === */
    uint32_t large_bins[32];       // 分离适配 bins
    uint32_t mmap_free_head;       // 地址升序链表头
    uint32_t mmap_free_tail;       // 地址升序链表尾
    uint32_t mmap_size_bins[287];  // TLSF 混合分级桶
} arena_t;
```

### 4.2 Slab 页位图

每个数据页对应 1 bit。位于 arena 页之后（元数据区），永不被 decommit。

**为什么需要位图**：Slab 页和 Large chunk 在地址空间中交织排列。当释放 Large chunk 触发相邻合并时，需要判断邻居是不是 Slab 页——如果是，绝对不能合并。旧方案读取邻居页的 magic 字段，但 decommit 后的页在 Windows `MEM_DECOMMIT` 下不可访问，导致 AV。位图方案完全消除此风险。

```
位图布局:
  byte[0] bit[0] → 数据页 1
  byte[0] bit[1] → 数据页 2
  ...
  byte[N/8] bit[N%8] → 数据页 N
```

位图在 Slab 页首次分配时置位，永不复位（Slab 页始终是 Slab 页）。

### 4.3 Ticket Lock

```c
typedef struct {
    atomic uint32_t ticket;   // 取号器 (单调递增)
    atomic uint32_t serving;  // 当前服务号
} phmas_lock_t;
```

**为什么选择 Ticket Lock**：
- 公平性：FIFO 语义，防止饥饿
- 小巧：仅 8 字节，64 把 Slab 锁仅占 512 字节
- 自旋优化：等待时调用 `PHMAS_CPU_YIELD()`（x86 `pause` / ARM `yield`），减少流水线浪费
- 无需 OS 介入：纯用户态，适合高频短临界区

获取流程：
```
1. my_ticket = atomic_fetch_add(&ticket, 1)   // 取号
2. while (atomic_load(&serving) != my_ticket)  // 等待叫号
       PHMAS_CPU_YIELD()
3. atomic_thread_fence(acquire)                 // 获取屏障
```

释放流程：
```
1. atomic_thread_fence(release)                // 释放屏障
2. atomic_fetch_add(&serving, 1)               // 叫下一号
```

---

## 5. Slab 分配器

### 5.1 设计目标

接管所有 < 2 KB 的分配请求。核心诉求：**极低碎片、极快分配**。

### 5.2 类表设计

系统预定义 48 个 Slab 类，覆盖 16B 到 2048B：

```
class  0: slot=16B   num_slots=252  (4096B page)
class  1: slot=32B   num_slots=126
class  2: slot=48B   num_slots=84
...
class 47: slot=2048B num_slots=1
```

每类独立锁、独立 partial 链表、独立回收链表。不同尺寸的分配完全并行，零竞争。

### 5.3 Slab 页结构

```
┌──────────────────────────────────────────────┐
│ phmas_slab_header_t (32B)                    │
│  magic │ next/prev_slab │ class_id │ ...     │
├──────────────────────────────────────────────┤
│ Bitmap (每槽 1 bit, 16B 对齐)                │
│  [0xFF...] = 槽占用                          │
├──────────────────────────────────────────────┤
│ Slot 0  │ Slot 1  │ ... │ Slot N-1          │
│ (16B)   │ (16B)   │     │ (16B)             │
├──────────────────────────────────────────────┤
│                    ...                │哨兵  │
│                             PHMAS_SLAB_END_  │
│                             MAGIC (8B)       │
└──────────────────────────────────────────────┘
```

页尾 8 字节写入 `PHMAS_SLAB_END_MAGIC` 哨兵。当 Large coalesce 的回读路径误入 Slab 页时，哨兵值会被 `phmas_prev_chunk` 检测并拒绝。

### 5.4 分配流程

```
phmas_malloc(heap, size)
  │
  ├─ size < 2048 → phmas_slab_alloc
  │     │
  │     ├─ 1. 查 slab_classes 表 → class_id
  │     ├─ 2. 获取 slab_locks[class_id]
  │     ├─ 3. 遍历 slab_partial[class_id]
  │     │      ├─ 位图查找空闲槽 (tzcnt / BitScanForward)
  │     │      ├─ 设置位图位
  │     │      ├─ num_free--  (若变 0 → 从 partial 摘除)
  │     │      └─ 返回槽地址
  │     │
  │     ├─ 4. 无空闲 → 分配新页
  │     │      ├─ 优先从 slab_free_pages 取回收页
  │     │      │     ├─ commit (恢复物理页)
  │     │      │     ├─ 读 next_slab 摘链
  │     │      │     └─ memset + 重建头部 + 写入哨兵
  │     │      │
  │     │      └─ 回收链空 → CAS 递增 malloc_top
  │     │            ├─ 位图标记该页为 Slab
  │     │            └─ 构建头部 + 哨兵
  │     │
  │     ├─ 5. 碰撞 (new_top > mmap_bottom)
  │     │      ├─ CAS 回退 malloc_top (C1 修复)
  │     │      ├─ 释放锁 → 渗透协议 → 重试
  │     │
  │     └─ 6. 释放锁 → 返回地址
```

### 5.5 释放流程

```
phmas_free(heap, ptr)
  │
  ├─ 指针分类: slab vs large vs mmap
  │     ├─ ptr ≥ mmap_bottom → mmap 指针, 拒绝
  │     ├─ phmas_ptr_is_slab: magic + class_id + 槽号 + 位图验证
  │     └─ 否则 → Large 路径
  │
  └─ Slab 释放:
        ├─ 获取 slab_locks[class_id]
        ├─ 二次验证 magic (防并发 decommit)
        ├─ 清除位图位
        ├─ num_free++
        │
        ├─ 全空 (num_free == num_slots):
        │     ├─ 从 partial 链表摘除
        │     ├─ 加入 slab_free_pages (LIFO push)
        │     ├─ magic = 0 (防 alloc_page 竞争)
        │     ├─ decommit 物理页
        │     └─ 释放锁
        │
        └─ 从满变非满 (old_free == 0):
              ├─ 验证不在链表中 (next/prev 均为 PG_NULL)
              └─ 加入 partial 链表头
```

### 5.6 回收机制

全空 Slab 页不归还 OS（`malloc_top` 单调递增不可逆），而是进入 per-class 的 LIFO 回收链表。下次分配优先从这里取页，避免无限推高 `malloc_top`。

长期运行下，Slab 页数收敛到历史峰值，空洞通过渗透协议转给 Mmap 侧。

---

## 6. Large 对象分配器

### 6.1 设计目标

接管 ≥ 2 KB 的分配请求。核心诉求：**灵活尺寸、高效合并、与 Slab 安全共存**。

### 6.2 Chunk 结构

```
┌──────────────────────────────────────────────┐
│ phmas_chunk_header_t (16B)                   │
│  size_and_flags (8B)│ _pad_to_16 (8B)        │
│  高60位=size(16B对齐)│ 低4位=INUSE│PREV_INUSE  │
├──────────────────────────────────────────────┤
│ 用户数据区                                    │
│ ...                                          │
├──────────────────────────────────────────────┤
│ [仅空闲块] size 副本 (8B) ← 用于 O(1) 前向合并 │
└──────────────────────────────────────────────┘
```

**为什么 chunk header 是 16 字节**：8 字节的 `size_and_flags` + 8 字节的 `_pad_to_16`。如果 header 仅 8 字节，则 `chunk + 8` 返回的用户指针为 `8n+8` 对齐，不满足 16 字节对齐契约。补齐 16 字节后，用户指针始终为 `16n` 对齐。

**为什么空闲块需要尾部 size 副本**：释放 chunk B 时，需要知道前驱 chunk A 是否空闲以便合并。B 的 header 中有 `PREV_INUSE` 标志告诉 B "A 是否在使用中"，但如果 A 空闲，B 需要知道 A 的大小才能定位 A 的 header。A 在其尾部写入了自己的 size，B 从 `B - 8` 处读取即可。

### 6.3 分离适配 Bins

32 个 bin，按 size 指数分级：

```
bin 0:  2048 ~ 4095
bin 1:  4096 ~ 8191
bin 2:  8192 ~ 16383
...
bin 31: ≥ 2GB
```

每个 bin 内是双向链表（通过空闲 chunk 的数据区前 8 字节存储 next/prev 偏移）。First-Fit 查找，最多遍历 1024 步（防损坏链表死循环）。

### 6.4 分配流程

```
phmas_large_alloc(heap, size)
  │
  ├─ 1. 获取 malloc_lock
  ├─ 2. 查 large_bins (First-Fit)
  │     ├─ 命中:
  │     │     ├─ bin_remove
  │     │     ├─ 剩余 ≥ 阈值 → 切割
  │     │     │     ├─ 高位给用户 (uc), 低位保留空闲 (ch)
  │     │     │     ├─ chunk_write_tail(ch)
  │     │     │     └─ bin_insert(ch)
  │     │     └─ 更新后继 PREV_INUSE
  │     │
  │     └─ 未命中 → phmas_top_extend:
  │           ├─ CAS 递增 malloc_top
  │           ├─ post-CAS 不变式验证
  │           ├─ 不变式打破 → 持双锁修复 (内联 steal)
  │           ├─ 修复失败 → CAS 回退 (C2)
  │           └─ phmas_top_prev_is_free 探测前驱
  │
  └─ 3. 释放 malloc_lock → 返回
```

### 6.5 合并流程

释放 chunk 时，尝试与物理相邻的前驱/后继合并：

```
phmas_large_coalesce(arena, ch)
  │
  ├─ 后继合并:
  │     ├─ next = ch + csz
  │     ├─ next < malloc_top (在数据区内)
  │     ├─ phmas_chunk_is_in_slab_page(next) → 位图查询, 零读
  │     ├─ phmas_chunk_is_valid(next)   → ensure_accessible + 读size
  │     ├─ !phmas_chunk_inuse(next)     → 空闲
  │     ├─ bin_remove(next)
  │     ├─ 吸收: csz += size(next)
  │     ├─ 标记 next 为 INUSE (防并发)
  │     ├─ 更新 n2 = next->next 的 PREV_INUSE
  │     └─ n2 ensure_accessible 后再写
  │
  ├─ 前驱合并:
  │     ├─ PREV_INUSE(ch) == 0 → 前驱空闲
  │     ├─ prev = phmas_prev_chunk(ch)
  │     │     ├─ ch-8 跨页 → ensure_accessible 后读 tail_size
  │     │     ├─ 哨兵检测 (SLAB_END_MAGIC)
  │     │     ├─ offset_in_pool 验证 (H2 修复)
  │     │     └─ phmas_chunk_is_in_slab_page(prev)
  │     ├─ bin_remove(prev)
  │     └─ 吸收 + 保留原始 PREV_INUSE
  │
  └─ chunk_write_tail(ch) → bin_insert(ch)
```

### 6.6 K3 防护：Slab-Large 边界安全

Slab 页和 Large chunk 都从 `malloc_top` 分配，地址空间中交叠排列。当 Large chunk 紧邻 Slab 页时，prev_chunk 的回读机制可能误将 Slab 页尾的 8 字节数据当作 "前驱 chunk 的 tail size"，导致计算出假的 prev 指针，合并操作覆盖 Slab 元数据。

四层防护：

| 层 | 机制 | 位置 |
|:---|:-----|:-----|
| 位图查询 | `phmas_chunk_is_in_slab_page` 通过 arena 位图判断，零读目标页 | phmas_internal.h |
| 合法性验证 | `phmas_chunk_is_valid`: ensure_accessible + size 范围检查 | large.c |
| 页尾哨兵 | `PHMAS_SLAB_END_MAGIC` (0x42414C535F444E45) 在 Slab 页末 8 字节 | slab.c |
| prev_chunk 防御 | offset_in_pool + 哨兵 + bitmap + ensure_accessible | phmas_internal.h |

### 6.7 Bin 操作安全

`bin_remove` 重构为无 early return 结构：无论邻居指针是否损坏，始终更新 bin head + 清零被摘除 chunk 的指针，防止悬垂引用。`bin_insert` 验证旧 head 偏移在池内再解引用。

`find_fit` 每步验证 chunk 地址+size 合法性，最大步数限制防止损坏链表死循环。

---

## 7. Mmap 子系统

### 7.1 设计目标

提供页对齐、零元数据的纯内存分配。核心诉求：**O(1) 查找、零浪费、物理页真解绑**。

### 7.2 空闲块管理

双层索引结构：

```
地址升序双向链表 (mmap_free_head ↔ ... ↔ mmap_free_tail)
  ├─ 用于相邻物理合并 (O(1) 前后驱查找)
  └─ 按地址排序 → 合并时直接检查前驱/后继是否物理连续

TLSF 混合分级桶 (mmap_size_bins[287])
  ├─ 桶 1..255:     精确匹配 1..255 页
  └─ 桶 256..286:   指数分级 ≥ 256 页 (每级翻倍)
  → O(1) First-Fit 查找
```

### 7.3 空闲节点

```c
typedef struct {
    uint32_t npages;    // 连续空闲页数
    uint32_t prev_pg;   // 地址升序前驱
    uint32_t next_pg;   // 地址升序后继
    uint32_t bin_next;  // TLSF 桶内单链
} phmas_mmap_free_node_t;  // 16 字节, 自嵌于空闲块首页
```

**存在时机**：仅当页块空闲时占据首页首 16 字节。分配后用户可任意覆盖（0 元数据铁律）。

### 7.4 防御性切割

当命中大于请求的空闲块时，切割策略取决于请求规模：

```
小块请求 (< hugepage_threshold):
  ┌─────────────────────────────────┐
  │  用户 (低地址)  │  保留空闲 (高地址) │
  │  短生命周期       │  紧贴 mmap_bottom │
  └─────────────────────────────────┘
  → 释放后能迅速与边界融合，提升 mmap_bottom

大块请求 (≥ hugepage_threshold):
  ┌─────────────────────────────────┐
  │  保留空闲 (低地址)  │  用户 (高地址)  │
  │  贴 mmap_bottom     │  "钉子户"      │
  └─────────────────────────────────┘
  → 长生命周期的大块远离 mmap_bottom，防止堵死渗透气阀
```

### 7.5 分配流程

```
phmas_mmap_impl(heap, addr, length, prot)
  │
  ├─ 固定地址 (addr != NULL, MAP_FIXED):
  │     ├─ 校验: 页对齐 + 池内 + mmap 侧
  │     ├─ 遍历地址链表找包含请求范围的空闲块
  │     ├─ 命中 → 切割 (左右剩余块均需 commit 后写节点)
  │     ├─ 在弹性区间 → CAS 推低 mmap_bottom
  │     │     └─ H1 修复: CAS 成功后构造尾部空隙节点
  │     └─ 失败 → NULL
  │
  ├─ 自动分配 (addr == NULL):
  │     ├─ TLSF First-Fit 查找
  │     ├─ 精确命中 → 整块分配
  │     ├─ 大请求 → 防御性切割 (高位)
  │     ├─ 小请求 → 防御性切割 (低位)
  │     │     └─ 剩余块首页 commit (C3)
  │     │
  │     └─ 无空闲 → CAS 递减 mmap_bottom
  │           ├─ 回绕守卫 (H4)
  │           ├─ 碰撞 → 释放锁 → 渗透协议
  │           └─ post-CAS 不变式验证
  │
  └─ commit + protect → 返回
```

### 7.6 释放与合并

```
phmas_munmap_impl(heap, addr, length)
  │
  ├─ 1. 获取 mmap_lock
  ├─ 2. 确保首页 committed (防 decommit 后写节点 AV)
  ├─ 3. 构建 mmap_free_node_t → 插入地址链表 + TLSF 桶
  ├─ 4. phmas_mmap_coalesce (迭代, 防递归栈溢出):
  │     ├─ while(1):
  │     │     ├─ 后继合并 (物理连续) → continue
  │     │     └─ 前驱合并 → cur_pg = prev → continue
  │     └─ 无法继续 → break
  ├─ 5. 水位线提升: head 紧贴 mmap_bottom → 提升 + 重置 steal_failures
  ├─ 6. 页 0-1 保留 committed, 页 2+ decommit, decommit 在锁内完成, 消除竞态窗口
  └─ 7. 释放 mmap_lock
```

### 7.7 大页感知

请求 ≥ 2 MB 时，自动切换为 2 MB 粒度。水位线推低和实际提交按大页计算，但 TLSF 搜索和切割仍使用常规页数（alloc_npages），确保与常规页空闲块兼容。

### 7.8 严格配对契约

```
phmas_mmap(heap, NULL, 8192, ...)   → addr=0x...
phmas_munmap(heap, addr, 8192)      → ✓
phmas_munmap(heap, addr, 4096)      → ✗ 空闲链表断裂
phmas_munmap(heap, addr+4096, 4096) → ✗ 元数据覆盖
```

由于已分配页零元数据，系统不记录原始 `length`。调用者必须保证 `munmap` 参数与 `mmap` 完全一致。这是"0 元数据"铁律的代价——用 API 契约换空间效率。

---

## 8. 渗透协议

### 8.1 触发条件

当 Malloc Arena 向上增长或 Mmap Arena 向下增长导致 `malloc_top + request > mmap_bottom` 时，弹性空间耗尽。此时不能简单返回 OOM——Mmap 侧可能有紧贴 `mmap_bottom` 的空闲块，可以"偷"给 Malloc 侧。

### 8.2 协议流程

```
phmas_steal_try(heap, needed_bytes)
  │
  ├─ 1. CAS 抢占 steal_in_progress (防抖)
  │     ├─ 抢占成功 → 继续
  │     └─ 抢占失败 → spin (PHMAS_CPU_YIELD)
  │           ├─ 超时 → 检测兄弟线程是否已完成 (mmap_bottom 提升?)
  │           │     ├─ 已提升 → return 1 (碰撞已解除)
  │           │     └─ 未提升 → return 0 (边界死锁)
  │
  ├─ 2. 严格按序获取: malloc_lock → mmap_lock
  │
  ├─ 3. 检查 head 是否紧贴 mmap_bottom:
  │     ├─ 畅通 (head_addr == mmap_bottom):
  │     │     ├─ 精确窃取 (MIN(needed, avail))
  │     │     ├─ 切割时保留剩余块
  │     │     │     ├─ commit 剩余块首页
  │     │     │     └─ commit 失败 → 退化为整块窃取
  │     │     ├─ 提升 mmap_bottom
  │     │     └─ 重置 steal_failures
  │     │
  │     └─ 死锁 (head 不紧贴边界, 被"钉子户"堵死):
  │           ├─ steal_failures++
  │           ├─ 达阈值 → 设 STEAL_DEADLOCK 错误码
  │           └─ 触发 OOM 回调 (如果已注册)
  │
  ├─ 4. 先清 steal_in_progress, 再释放锁 (M4 修复: 消除误判窗口)
  └─ 5. 返回 stolen ? 1 : 0
```

### 8.3 设计要点

**为什么需要防抖**：如果两个线程同时检测到碰撞并尝试渗透，它们会竞争同一个空闲块。`steal_in_progress` 确保只有第一个线程进入双锁协商区，其他线程自旋等待结果。

**为什么先清标志再释放锁**：如果先释放锁再清标志，另一个线程在窗口期内看到 `steal_in_progress == true`，spins 到上限返回 0，误报 OOM。

**为什么精确满足 needed_bytes (MIN 而非 MAX)**：旧代码用 MAX 每次窃取整个 head 块，导致部分窃取路径死代码化。MIN 精确满足需求，避免过度窃取。

---

## 9. 并发模型

### 9.1 锁层级

```
层级 1: slab_locks[class_id]     (64 把, 每 Slab 类独立)
层级 2: malloc_lock              (1 把, Large bins + top 扩展)
层级 3: mmap_lock                (1 把, Mmap 链表 + 合并)
```

**死锁预防**：需要同时持有多把锁时，严格按 1→2→3 顺序获取。释放按逆序。

### 9.2 无锁操作

| 变量 | 操作 | 保护 |
|:-----|:-----|:-----|
| `malloc_top` | CAS 递增 | post-CAS 不变式验证 + CAS 回退 |
| `mmap_bottom` | CAS 递减/提升 | 回绕守卫 + post-CAS 验证 |
| `steal_in_progress` | CAS 抢占 | 自旋 + 兄弟线程完成检测 |
| `slab_header_t->num_free` | atomic_fetch_add/sub | 锁内操作, atomic 仅用于计数 |
| `arena->steal_failures` | atomic_fetch_add/load | 无竞争 (仅在 steal 内修改) |

### 9.3 并发场景

**同 Slab 类并发**：多个线程分配相同大小的对象 → 竞争同一把 `slab_locks[i]`。由于每类独立锁 + 类表精细分级（48 类），实际碰撞率极低。

**Slab 与 Large 并发**：Slab 持 `slab_locks[i]`，Large 持 `malloc_lock`。两者不直接冲突。但当 Slab 需要新页时（CAS `malloc_top`），可能与 Large 的 top 扩展竞争。CAS 机制 + post-CAS 回退确保无泄漏。

**Malloc 与 Mmap 并发**：各自持有独立锁。仅在渗透协议中同时持双锁（严格顺序获取），且通过 `steal_in_progress` 单线程化。

### 9.4 回收链表并发

全空 Slab 页的回收链表操作（LIFO push/pop）全程在 `slab_locks[class_id]` 内完成（C1 修复）。`magic` 清零必须在锁内——否则 alloc 线程从回收链表取走页面后，free 线程的 `magic=0` 写入会覆盖 alloc 的初始化。

Decommit 也在锁内完成（M4 修复）——消除了 decommit 与 `slab_alloc_page` 的 memset+初始化之间的竞态窗口。

---

## 10. 平台抽象层

### 10.1 操作集

```c
typedef struct {
    void* (*alloc)(size_t size);          // 池分配 (OS 原生)
    void  (*dealloc)(void* ptr, size_t);  // 池释放
    int   (*commit)(void* addr, size_t);  // 确保物理页存在
    int   (*decommit)(void* addr, size_t);// 释放物理页, 保留虚拟地址
    int   (*protect)(void* addr, size_t, int prot);  // 内存保护
    int   (*dont_need)(void* addr, size_t);          // 页回收提示
} phmas_platform_ops_t;
```

### 10.2 平台实现

| 操作 | Linux | macOS | Windows |
|:-----|:-----|:-----|:-----|
| **池分配** | `mmap(MAP_ANONYMOUS)` | 同 Linux | `VirtualAlloc(MEM_RESERVE\|MEM_COMMIT)` |
| **池释放** | `munmap` | `munmap` | `VirtualFree(MEM_RELEASE)` |
| **commit** | no-op (mmap 已提交) | no-op | `VirtualAlloc(MEM_COMMIT)` |
| **decommit** | `MADV_DONTNEED` | `MADV_DONTNEED` (11+) / `MADV_FREE` (运行时探测) | `VirtualFree(MEM_DECOMMIT)` |
| **protect** | `mprotect` | `mprotect` | `VirtualProtect` |
| **yield** | `pause` | `yield` | `_mm_pause` / `__yield` |

### 10.3 Windows MEM_DECOMMIT 安全保障

Windows `VirtualFree(MEM_DECOMMIT)` 使页不可访问——任何读取触发 AV。PHMAS 通过三层保护确保安全：

1. **Slab 页位图**：`phmas_chunk_is_in_slab_page` 通过 arena 位图判断（零读目标页）
2. **Large chunk 保护**：`phmas_chunk_ensure_accessible` 在读 `size_and_flags` 前 commit 目标页。覆盖 coalesce (next/n2)、alloc (nx)、free (next)、realloc (n2/nx/nn) 全部读取点
3. **Mmap node 保护**：`phmas_mmap_node` 在访问空闲节点前 commit 首页。覆盖 bin insert/remove、find_fit、addr_list、coalesce、steal 全部操作

Decommitted 页面重新 commit 后为零填充，`phmas_chunk_size(ch)` 返回 0，合法性验证自然拒绝，操作安全跳过。Slab 回收页在 `slab_alloc_page` 中先 commit 再 memset+重建头部，数据完整性不受影响。

### 10.4 macOS 运行时探测

`MADV_DONTNEED` 在 macOS 11+ 内核中可用，但老 SDK 编译的二进制可能运行在新系统上，反之亦然。`posix_decommit` 首次调用时探测：若 `madvise(MADV_DONTNEED)` 返回 `EINVAL`，永久回退 `MADV_FREE`。结果缓存于 `static volatile int`。

---

## 11. 空间效率

| 项目 | 开销 | 说明 |
|:-----|:-----|:-----|
| mmap 已分配页 | **0 字节** | 零元数据铁律 |
| mmap 空闲页 | 16 字节 | 自嵌节点（仅首页） |
| Large 已分配块 | 16 字节 | header (含 8B 对齐填充)，无 footer |
| Large 空闲块 | 24 字节 | header + tail size 副本 |
| Slab 每槽 | 1 bit | 位图 |
| Slab 每页固定 | 32 字节 | header + 哨兵 |
| 全局固定 | ~3.5 KB + L/P/8 字节 | arena_t + Slab 页位图 |
| 内部指针 | 32 位 | 页号偏移（支持 ≤ 16TB / 4KB 页） |

**无 PageMap**：不维护全局页状态数组。这是与传统分配器的关键区别——省去了 O(N) 内存开销。

---

## 12. 扩展 API

### phmas_calloc

```c
void* phmas_calloc(phmas_t* heap, size_t nmemb, size_t size);
```

等价于 `malloc(nmemb * size)` + `memset(0)`。含乘法溢出检查。

### phmas_aligned_alloc

```c
void* phmas_aligned_alloc(phmas_t* heap, size_t alignment, size_t size);
```

支持 16B ~ 4KB 对齐。≥ 4KB 对齐走 `phmas_mmap`（天然页对齐）。常规路径过度分配 + 手动对齐 + MAGIC 标记（`0x474E494C415F4448`），`phmas_free` 通过检测 MAGIC 恢复原始指针，对用户完全透明。

### mmap 地址控制

```c
#define PHMAS_MAP_HINT   0  // 默认: 优先尝试 addr, 不可用回退自动分配
#define PHMAS_MAP_FIXED  1  // addr 必须精确匹配, 不可用返回 NULL
```

---

## 13. 测试覆盖

| 套件 | 数量 | 覆盖范围 |
|:-----|:-----|:-----|
| basic | 10 | 生命周期 / malloc/free/realloc / large / mmap/munmap / mremap / 双向分配 / API 护城河 / stats / usable_size |
| enhanced | 12 | 物理页解绑 / 防御性切割 / 碰撞渗透 / 边缘情况 / mremap 综合 / 固定地址 / destroy 活动分配 / phmas_init 零依赖 / calloc / aligned_alloc / mmap hint / 非标准 page_size |
| concurrent | 7 | 同 size 并发 / 混合 size 并发 / mmap 并发 / 双向碰撞压力 / 并发 realloc / 跨线程释放 / 数据完整性 |
| oom | 3 | OOM 回调 / steal_failures 复位 / 错误码 |
| hugepage | 3 | 大页分配 / 防御性切割跨大页边界 / 混合粒度 |
| bench | 3 | 小对象吞吐 / 大对象吞吐 / 混合负载 |
| k3_stress | 4 | Slab-Large 交叠 / 回收页邻接 / coalesce 边界 / 并发混合 |

**总计**: 44 项测试，目标 Windows + WSL 双平台 PASS，暂时没有真实独立的 Linux 和 MacOS 环境所以无法验证。
