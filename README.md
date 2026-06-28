# PHMAS — 私有堆内存分配系统

PHMAS (Private Heap Memory Allocation System) 是一套在用户态固定内存池上运行的**高性能内存分配器**。支持单进程内多实例隔离、零外部内存依赖、物理页真解绑。

> ⚠️项目是早期的一个堆内存分配计划，现已停止维护。

## ⚠️使用Claude Code参与开发

- 使用DeepSeekV4Pro(max)消耗`684,905,592`token
- 使用DeepSeekV4Flash(max)消耗`7,601,868`token
---

## 目录

1. [设计哲学](#1-设计哲学)
2. [核心能力](#2-核心能力)
3. [宏观架构](#3-宏观架构)
4. [子系统详解](#4-子系统详解)
5. [并发模型](#5-并发模型)
6. [平台抽象层](#6-平台抽象层)
7. [空间效率](#7-空间效率)
8. [API 全览](#8-api-全览)
9. [测试覆盖](#9-测试覆盖)
10. [快速开始](#10-快速开始)
11. [构建与平台支持](#11-构建与平台支持)

---

## 1. 设计哲学

### 1.1 核心思想

PHMAS 不是通用 `malloc` 的替代品。它解决一个特定问题：**在用户提供的固定虚拟地址段上，实现完整的多实例堆管理，并能真正释放物理页**。

传统 malloc 从 OS 按需索取内存，碎片归还困难。PHMAS 反转了模型——用户预先承诺一块虚拟地址空间，PHMAS 在其上精耕细作。这带来三个关键能力：

1. **物理页真解绑**：释放时通过 `MADV_DONTNEED` / `VirtualFree(MEM_DECOMMIT)` 收回物理页，虚拟地址保留。空闲内存不消耗物理资源。
2. **多实例隔离**：单进程内可运行多个完全独立的堆，各自拥有独立的锁、水位线、空闲链表。互不干扰，零全局状态。
3. **mmap 绝对纯净**：页对齐分配的内存区域零字节管理开销。每一字节都属于用户，DMA 控制器、硬件模拟器可以直接操作。

### 1.2 铁律

| 铁律 | 含义 |
|:-----|:-----|
| **自举闭环** | 所有管理结构居于用户提供的内存池 `M` 内。PHMAS 不调用 `malloc` 为自己分配内存 |
| **mmap 零元数据** | 已分配的页对齐区域不含任何 header/footer/bitmap。用户拥有每一字节 |
| **指针分类 O(1)** | 通过一次地址比较（`ptr < mmap_bottom`）区分 malloc 侧与 mmap 侧 |
| **API 护城河** | `free`/`realloc` 只接受 `malloc` 指针；mmap 缩放必须通过 `mremap`。混用直接拒绝 |
| **黄金不变式** | 任意时刻 `malloc_top ≤ mmap_bottom`。两区之间的弹性空间是碰撞协商的缓冲 |

### 1.3 与系统 malloc 的对比

| 维度 | 系统 malloc | PHMAS |
|:-----|:-----|:-----|
| 内存来源 | OS 按需分配 | 用户预分配固定池 |
| 物理页回收 | 依赖 trim/madvise，不保证 | free/munmap 立即 decommit |
| 已分配 mmap 页元数据 | ~16-32 字节/块 | **0 字节** |
| 多实例 | 全局状态，难以隔离 | 天然多实例，独立锁 |
| 适用场景 | 通用 | 嵌入式、DMA、实时系统、用户态驱动 |

---

## 2. 核心能力

### 2.1 三合一分配体系

```
用户请求
  │
  ├─ size < 2KB ──→ Slab 分配器 ──→ 16B 对齐地址
  │                   │               (每类独立锁, 位图 O(1) 查找)
  │                   └─ 全空页 → LIFO 回收 → decommit
  │
  ├─ size ≥ 2KB ──→ Large 分配器 ──→ 16B 对齐地址
  │                   │               (32 bin 分离适配, 相邻合并)
  │                   └─ 空闲块 → bin 链表管理
  │
  └─ mmap 请求 ──→ Mmap 子系统 ──→ 页对齐地址 (零元数据)
                      │               (TLSF 287 桶 O(1), 防御性切割)
                      └─ 释放时物理合并 + decommit
```

### 2.2 渗透协议 — 弹性碰撞协商

当 malloc 区向上增长和 mmap 区向下增长导致两者相遇时，不是简单地返回 OOM。渗透协议尝试从 mmap 侧"偷"紧贴边界的空闲块转给 malloc 侧使用：

- **CAS 防抖**：同一时刻只有一个线程进入协商区
- **精确窃取**：只取所需（`MIN(needed, avail)`），不浪费 mmap 空闲块
- **死锁检测**：连续失败达阈值触发 OOM 回调
- **水位线提升**：munmap 合并后若边界畅通则自动提升 `mmap_bottom`

### 2.3 物理页真解绑

释放内存不仅仅是标记为空闲——PHMAS 通过 OS 接口真正收回物理页：

| 平台 | 机制 | 语义 |
|:-----|:-----|:-----|
| Linux | `MADV_DONTNEED` | 立即释放物理页，后续访问零填充 |
| macOS | `MADV_DONTNEED` (11+) / `MADV_FREE`（回退） | 运行时自动探测内核能力 |
| Windows | `VirtualFree(MEM_DECOMMIT)` | 物理页即刻归还 OS |

**安全基础**：decommit 后的页面在 Windows 下不可访问（触发 AV），在 Linux 下零填充。PHMAS 通过三层保护确保解绑安全：

1. **Slab 页位图**：判断页面类型时零读目标页（查位图即可）
2. **Chunk 保护**：`phmas_chunk_ensure_accessible` 在读 chunk header 前先 commit
3. **Mmap 节点保护**：访问空闲节点前先 commit 首页

### 2.4 K3 防护 — Slab-Large 边界安全

Slab 页和 Large chunk 都从 `malloc_top` 分配，地址空间中交叠排列。当 Large chunk 紧邻 Slab 页时，prev_chunk 的回读机制可能误将 Slab 页尾数据当作前驱 chunk 的 tail size，导致合并操作覆盖 Slab 元数据。

四层防护：

| 层 | 机制 | 说明 |
|:---|:-----|:-----|
| 位图查询 | `phmas_chunk_is_in_slab_page` 通过 arena 位图判断 | 零读目标页，永不被 decommit |
| 合法性验证 | `phmas_chunk_is_valid` 先 ensure_accessible 再读 size | size 越界或为 0 直接拒绝 |
| 页尾哨兵 | `PHMAS_SLAB_END_MAGIC` (8 字节) 在每 Slab 页末尾 | prev_chunk 回读时检测到哨兵→拒绝合并 |
| 多级验证 | offset_in_pool + 哨兵 + bitmap + ensure_accessible | 层层设防，单层绕过不影响整体 |

### 2.5 回收机制 — 全空 Slab 页不泄漏

全空 Slab 页不归还 OS（`malloc_top` 单调递增不可逆），而是进入 per-class 的 **LIFO 回收链表**。下次同 class 分配优先从这里取页，避免无限推高 `malloc_top`。长期运行下 Slab 页数收敛到历史峰值。

回收操作全程在 `slab_locks[class_id]` 内完成：`magic` 清零和 decommit 均在锁内，消除与 `slab_alloc_page` 的竞态窗口。

### 2.6 大页感知

当 mmap 请求 ≥ 2 MB 时，自动切换为 2 MB 粒度。水位线推低和实际提交按大页计算，但 TLSF 搜索和切割仍使用常规页数，确保与常规页空闲块兼容。

---

## 3. 宏观架构

### 3.1 双向增长模型

```
 低地址                                          高地址
  │                                               │
  ├─ arena_t (页0) — 全局控制块 (~3.5KB)            │
  ├─ Slab 位图 (页1..N) — 每数据页 1 bit            │ ← 元数据区 (永不被 decommit)
  ├─ Malloc Arena ─────────▲                      │
  │  (Slab 小对象 + Large 大对象交织)               │
  │                         │                      │
  │         碰撞空闲区 ←────┤                      │ ← 弹性空间
  │                         │                      │
  ├─ Mmap Arena ───────────▼                      │
  │  (页对齐分配, 零元数据)                         │
  │                                               │
  └─ 池尾 ─────────────────────────────────────────┘
```

- **Malloc Arena**：从低地址向高地址增长。`malloc_top` 单调递增（CAS）。
- **Mmap Arena**：从高地址向低地址增长。`mmap_bottom` 分配时递减，释放/渗透时提升。
- **弹性区间**：`malloc_top` 与 `mmap_bottom` 之间的共享空闲区。碰撞时触发渗透协议。

### 3.2 内存布局细节

```
偏移 0           │  arena_t (~3.5 KB)              │
                 │  magic / P / L / 水位线 / 锁     │
偏移 P           │  Slab 页位图                     │
                 │  (total_data_pages bits)         │
偏移 meta_pages*P│─────────────────────────────────│
                 │  Slab 页 0 (class 0, 16B slots) │
                 │  Slab 页 1 (class 1, 32B slots) │
                 │  Large chunk (4KB)               │
                 │  Slab 页 k (class 5)             │
                 │  Large chunk (8KB)               │
                 │  ...                             │
                 │          ↑ malloc_top            │
                 │          │ 弹性区间               │
                 │          ↓ mmap_bottom           │
                 │  Mmap free block (16 pages)      │
                 │  Mmap allocated (4 pages)        │
                 │  Mmap free block (8 pages)       │
池尾             │─────────────────────────────────│
```

### 3.3 页号体系

数据区页号从 1 开始，`0` 保留为 `PHMAS_PG_NULL`（空）。`phmas_addr_to_pg` 和 `phmas_pg_to_addr` 自动处理元数据区偏移：

```
元数据页:  0, 1, ..., meta_pages-1   (不可寻址为数据页)
数据页:    1, 2, ..., total_data_pages
```

### 3.4 内部控制块 arena_t

置于 `pool_base` 第 0 页（~3.5 KB），包含全部全局状态：

| 类别 | 字段 | 说明 |
|:-----|:-----|:-----|
| 基础 | `magic`, `P`, `L` | 魔数、页大小、池总长 |
| 大页 | `hugepage_threshold`, `hugepage_P` | 2MB 触发阈值 |
| 水位线 | `malloc_top`, `mmap_bottom` (atomic) | CAS 操作，无锁推进 |
| 渗透 | `steal_in_progress` (CAS 防抖), `steal_failures` | 碰撞协商 |
| 锁 | `slab_locks[64]`, `malloc_lock`, `mmap_lock` | Ticket Lock, FIFO 语义 |
| Slab | `slab_partial[64]`, `slab_free_pages[64]`, `slab_classes[64]` | 每类独立 |
| Large | `large_bins[32]` | 分离适配 |
| Mmap | `mmap_free_head/tail`, `mmap_size_bins[287]` | 地址升序 + TLSF |

### 3.5 Ticket Lock

自旋锁，FIFO 语义防止饥饿，仅 8 字节/把，64 把 Slab 锁仅 512 字节。纯用户态，适合高频短临界区。

```
获取: ticket = atomic_fetch_add(&ticket, 1)
      while (atomic_load(&serving) != ticket) CPU_YIELD()
      atomic_thread_fence(acquire)

释放: atomic_thread_fence(release)
      atomic_fetch_add(&serving, 1)
```

---

## 4. 子系统详解

### 4.1 Slab 分配器 — 小对象（< 2 KB）

**48 个预定义类**，覆盖 16B 到 2048B，槽大小均为 16 的倍数：

| class | slot | slots/page |
|:------|:-----|:-----------|
| 0 | 16B | 252 |
| 1 | 32B | 126 |
| 2 | 48B | 84 |
| ... | ... | ... |
| 47 | 2048B | 1 |

**Slab 页结构**：

```
┌──────────────────────────────────────────────┐
│ phmas_slab_header_t (32B)                    │
│  magic(4B) | next/prev_slab | class_id | ... │
├──────────────────────────────────────────────┤
│ Bitmap (每槽 1 bit, 16B 对齐)                │
│  [0xFF...] = 槽已占用                        │
├──────────────────────────────────────────────┤
│ Slot 0  │ Slot 1  │ ... │ Slot N-1          │
├──────────────────────────────────────────────┤
│ PHMAS_SLAB_END_MAGIC (8B 哨兵)              │
└──────────────────────────────────────────────┘
```

**分配流程**：查找对应 class → 获取 `slab_locks[class_id]` → 遍历 partial 链表（最多 32 页快扫） → 位图找空闲位（`__builtin_ctz` / `_BitScanForward`）→ 设位 → `num_free--` → 若变满则从 partial 摘除 → 释放锁 → 返回槽地址。

**释放流程**：`phmas_ptr_is_slab` 多级验证（magic + class_id + 槽号 + 位图位）→ 获取锁 → 二次验证 magic → 清位图 → `num_free++`。全空页走回收链表 + decommit；从满变非满则重新加入 partial 链表头。

### 4.2 Large 分配器 — 大对象（≥ 2 KB）

**Chunk 结构**：

```
┌──────────────────────────────────────────────┐
│ phmas_chunk_header_t (16B)                   │
│  size_and_flags (8B)│ _pad_to_16 (8B)        │
│  高60位=size(16B对齐)│低4位=INUSE│PREV_INUSE   │
├──────────────────────────────────────────────┤
│ 用户数据区                                    │
├──────────────────────────────────────────────┤
│ [仅空闲块] size 副本 (8B) — 用于 O(1) 前向合并  │
└──────────────────────────────────────────────┘
```

32 个分离适配 bin，按 size 指数分级（bin 0: 2KB~4KB, bin 1: 4KB~8KB, ... bin 31: ≥2GB）。First-Fit 查找，最多遍历 1024 步防死循环。

**分配**：查 bin → 命中则切割（低位保留空闲/高位给用户）→ 更新后继 PREV_INUSE → 返回。未命中走 `phmas_top_extend`（CAS 推进 `malloc_top`），post-CAS 不变式验证（若打破则持双锁修复）。

**释放**：标记空闲 → 合并相邻空闲块（前驱+后继）→ `chunk_write_tail` → `bin_insert`。合并时通过 K3 四层防护确保不跨越 Slab-Large 边界。

**前驱探测**：`phmas_top_prev_is_free` 先 commit 目标页再读 tail size，防御 decommit 后的访问违规。

### 4.3 Mmap 子系统 — 页对齐纯内存

**双层索引**：

```
地址升序双向链表 (mmap_free_head ↔ ... ↔ mmap_free_tail)
  ├─ O(1) 前后驱查找
  └─ 按地址排序 → 物理合并直接检查邻居是否连续

TLSF 混合分级桶 (mmap_size_bins[287])
  ├─ 桶 1..255: 精确匹配 1..255 页
  └─ 桶 256..286: 指数分级 ≥ 256 页
  → O(1) First-Fit 查找
```

**空闲节点**（16 字节，自嵌于空闲块首页，分配后立即可被覆盖）：

```c
typedef struct {
    uint32_t npages;    // 连续空闲页数
    uint32_t prev_pg;   // 地址升序前驱
    uint32_t next_pg;   // 地址升序后继
    uint32_t bin_next;  // TLSF 桶内单链
} phmas_mmap_free_node_t;
```

**防御性切割**：小块请求低地址分给用户（释放后易与边界融合提升水位线），大块请求高地址分给用户（长生命周期远离边界，防止堵死渗透气阀）。

**释放后合并**：迭代版 `phmas_mmap_coalesce`（消除递归栈溢出风险），合并后检查水位线提升（若 head 紧贴 `mmap_bottom` 则提升并重置 steal 失败计数），首页保留 committed（含空闲节点元数据），第 3 页起 decommit。

**严格配对契约**：由于已分配页零元数据，系统不记录原始 `length`。调用者必须保证 `munmap` 的 `addr+length` 与 `mmap` 完全一致——这是"0 元数据"铁律的代价。

### 4.4 渗透协议 — steal.c

当 `malloc_top` 与 `mmap_bottom` 碰撞时触发：

1. **CAS 抢占防抖**：`steal_in_progress` 确保单线程协商
2. **自旋检测**：竞争失败时检测兄弟线程是否已完成 steal（`mmap_bottom` 已提升 → 碰撞已解除）
3. **严格锁序**：`malloc_lock → mmap_lock`
4. **窃取**：若 head 紧贴 `mmap_bottom`，摘除并提升水位线。切割时 commit 剩余块首页（失败退化为整块窃取）
5. **死锁**：head 被"钉子户"堵死 → 递增 `steal_failures` → 达阈值触发 OOM 回调
6. **先清标志再释放锁**：消除误判窗口

### 4.5 指针分类 — O(1) 零开销

```c
// mmap 侧? 一次地址比较
phmas_ptr_is_mmap(heap, ptr) → ptr >= mmap_bottom

// Slab vs Large? 多级验证 (仅 free/realloc 路径)
phmas_ptr_is_slab(arena, ptr, ...)
  ├─ 1. magic == PHMAS_SLAB_MAGIC?
  ├─ 2. class_id < num_slab_classes?
  ├─ 3. 槽号在范围内 + 对齐正确?
  └─ 4. 位图位 == 1 (确实已分配)?
```

### 4.6 aligned_alloc — 透明对齐分配

支持 16B ~ 4KB 对齐。常规路径过度分配 + 手动对齐 + MAGIC 标记（`0x474E494C415F4448`），`phmas_free` 通过检测 MAGIC 恢复原始 chunk 指针，对用户完全透明。≥ 4KB 对齐自动走 `phmas_mmap`（天然页对齐）。

---

## 5. 并发模型

### 5.1 锁层级与死锁预防

```
层级 1: slab_locks[class_id]     (64 把, 每 Slab 类独立, Ticket Lock)
层级 2: malloc_lock              (1 把, Large bins + top 扩展)
层级 3: mmap_lock                (1 把, Mmap 链表 + 合并)
```

需要同时持有多把锁时，**严格按 1→2→3 顺序获取，释放按逆序**。

### 5.2 无锁操作

| 变量 | 操作 | 保护机制 |
|:-----|:-----|:-----|
| `malloc_top` | CAS 递增 | post-CAS 不变式验证 + CAS 回退 |
| `mmap_bottom` | CAS 递减/提升 | 回绕守卫 + post-CAS 验证 |
| `steal_in_progress` | CAS 抢占 | 自旋 + 兄弟线程完成检测 |
| `num_free` (slab) | atomic_fetch_add/sub | 锁内操作, atomic 仅用于计数 |
| `steal_failures` | atomic_fetch_add | 仅 steal 路径修改 |

### 5.3 竞争场景

- **同 Slab 类**：多线程相同 size 分配 → 竞争同一把 `slab_locks[i]`。48 类精细分级 + 快扫上限（32 页），实际碰撞率极低
- **Slab vs Large**：各自持有独立锁（slab_locks vs malloc_lock）。仅当 Slab 需新页时竞争 `malloc_top` — CAS 解决
- **Malloc vs Mmap**：各自独立锁，仅渗透协议持双锁（`steal_in_progress` 单线程化）
- **Slab 回收并发**：LIFO push/pop + magic 清零 + decommit 全程在 `slab_locks[class_id]` 内，消除竞态窗口

### 5.4 Slab 元数据完整性

所有 slab 页的 magic/next_slab/prev_slab 修改均在 `slab_locks[class_id]` 保护下进行。损坏检测（M3）是防御性编程：

- **第一遍历路径**：验证邻居地址通过后才执行 unlink
- **retry 路径**（steal 后重试）：同上，先验证再修改
- **极端情况**（邻居地址无法验证）：清空链表头（宁可泄漏也不扩散损坏到无辜页面）

---

## 6. 平台抽象层

### 6.1 操作集

```c
typedef struct {
    void* (*alloc)(size_t size);          // OS 原生池分配
    void  (*dealloc)(void* ptr, size_t);  // OS 原生池释放
    int   (*commit)(void* addr, size_t);  // 确保物理页存在
    int   (*decommit)(void* addr, size_t);// 释放物理页, 保留虚拟地址
    int   (*protect)(void* addr, size_t, int prot);
    int   (*dont_need)(void* addr, size_t);
} phmas_platform_ops_t;
```

每实例独立绑定（`arena->platform_ops`），零全局状态，天然支持异构平台混合部署。

### 6.2 平台实现对比

| 操作 | Linux | macOS | Windows | Generic |
|:-----|:-----|:-----|:-----|:-----|
| **池分配** | `mmap(MAP_ANONYMOUS)` | 同 Linux | `VirtualAlloc` | `malloc` |
| **池释放** | `munmap` | `munmap` | `VirtualFree(RELEASE)` | `free` |
| **commit** | no-op（mmap 已提交） | no-op | `VirtualAlloc(COMMIT)` | 返回 -1 |
| **decommit** | `MADV_DONTNEED` | `MADV_DONTNEED`(11+)/`MADV_FREE`(回退) | `VirtualFree(DECOMMIT)` | 返回 -1 |
| **protect** | `mprotect` | `mprotect` | `VirtualProtect` | 返回 -1 |
| **yield** | `pause` | `yield` | `_mm_pause`/`__yield` | no-op |

### 6.3 macOS 运行时探测

`MADV_DONTNEED` 在 macOS 11+ 内核中可用，但老 SDK 编译的二进制可能运行在新系统上。`posix_decommit` 首次调用时探测，`EINVAL` 后永久回退 `MADV_FREE`。使用 `__sync_lock_test_and_set` 确保探测结果在所有线程可见。

### 6.4 Windows MEM_DECOMMIT 安全保障

`VirtualFree(MEM_DECOMMIT)` 使页面完全不可访问。PHMAS 的三层保护确保安全：

1. **Slab 页位图** — `phmas_chunk_is_in_slab_page` 位图查询，零读目标页
2. **Chunk 保护** — `phmas_chunk_ensure_accessible` 覆盖全部 chunk header 读取点（coalesce 的 next/n2, alloc 的 nx, free 的 next, realloc 的 n2/nx/nn）
3. **Mmap 节点保护** — 访问空闲节点前先 commit 首页（bin 操作、find_fit、addr_list、coalesce、steal 全覆盖）

Decommitted 页面重新 commit 后为零填充，`phmas_chunk_size(ch) == 0`，合法性验证自然拒绝。

---

## 7. 空间效率

| 项目 | 开销 | 说明 |
|:-----|:-----|:-----|
| mmap 已分配页 | **0 字节** | 零元数据铁律 |
| mmap 空闲页 | 16 字节 | 自嵌节点（仅首页） |
| Large 已分配块 | 16 字节 | header（含 8B 对齐填充） |
| Large 空闲块 | 24 字节 | header + tail size 副本 |
| Slab 每槽 | 1 bit | 位图 |
| Slab 每页 | 32 + 8 字节 | header + 哨兵 |
| 全局固定 | ~3.5 KB + L/P/8 字节 | arena_t + Slab 页位图 |
| 内部指针 | 32 位页号 | 支持 ≤ 16TB 池（4KB 页） |

**无 PageMap**：不维护全局页状态数组，与传统分配器有根本区别——省去 O(N) 内存开销。

---

## 8. API 全览

### 8.1 生命周期

| API | 说明 | 外部依赖 |
|:----|:-----|:-----|
| `phmas_init(heap, pool, size, page_size, os_proxy)` | 零外部依赖初始化，`phmas_t` 由调用者预分配 | **零** |
| `phmas_create(pool, size, page_size, os_proxy)` | 兼容包装（内部 `calloc` + `phmas_init`） | calloc |
| `phmas_destroy(heap)` | 销毁：清零元数据 + 物理解绑。`phmas_init` 的不释放 heap 本身；`phmas_create` 的 `free(heap)` | 无 |

### 8.2 malloc 系列

| API | 签名 | 说明 |
|:----|:-----|:-----|
| `phmas_malloc` | `void* (phmas_t*, size_t)` | 分配 size 字节，返回 16 字节对齐。size=0→NULL |
| `phmas_free` | `void (phmas_t*, void*)` | 释放 malloc 指针。**严禁传入 mmap 指针** |
| `phmas_calloc` | `void* (phmas_t*, size_t nmemb, size_t)` | `malloc(nmemb*size)` + `memset(0)`，含溢出检查 |
| `phmas_realloc` | `void* (phmas_t*, void*, size_t)` | 调整大小。`realloc(NULL,sz)=malloc`, `realloc(ptr,0)=free`。**严禁 mmap 指针** |
| `phmas_aligned_alloc` | `void* (phmas_t*, size_t alignment, size_t)` | 支持 16B~4KB 对齐。≥4KB 走 mmap |

### 8.3 mmap 系列

| API | 签名 | 说明 |
|:----|:-----|:-----|
| `phmas_mmap` | `void* (phmas_t*, void* addr, size_t length, int prot, int flags, int fd, int64_t offset)` | 页对齐纯内存，已分配页零元数据。`addr=NULL` 自动分配。`PHMAS_MAP_FIXED` 固定地址 |
| `phmas_munmap` | `int (phmas_t*, void* addr, size_t length)` | **严格配对**：addr+length 必须与 mmap 完全一致 |
| `phmas_mremap` | `void* (phmas_t*, void*, size_t old_len, size_t new_len, int flags)` | 调整 mmap 区域。`PHMAS_MREMAP_MAYMOVE` 允许迁移 |

### 8.4 诊断

| API | 说明 |
|:----|:-----|
| `phmas_get_last_error(heap)` | 最后一次错误码：`NONE`/`OOM`/`INVALID_PARAM`/`POOL_UNINIT`/`STEAL_DEADLOCK` |
| `phmas_usable_size(heap, ptr)` | 实际可用空间（仅 malloc 指针，mmap 返回 0） |
| `phmas_stats(heap, &stats)` | 堆统计：pool_size / malloc_used / mmap_used / free_gap / steal_failures |
| `phmas_set_oom_callback(heap, cb)` | 渗透死锁时触发：`cb(heap, remaining_gap, reason)` |

### 8.5 API 契约要点

- `phmas_mmap` 与 `phmas_munmap` 必须严格配对（addr+length 一致），否则空闲链表断裂
- `phmas_free` / `phmas_realloc` 只接受 `malloc` 指针，传入 mmap 指针被拒绝
- `phmas_init` 的 `pool_base` 必须页对齐，`pool_size` 至少 ~12 KB

---

## 9. 测试覆盖

| 套件 | 测试数 | 覆盖范围 |
|:-----|:-----|:-----|
| **basic** | 10 | 生命周期 / malloc/free/realloc / large / mmap/munmap / mremap / 双向分配 / API 护城河 / stats / usable_size |
| **enhanced** | 12 | 物理页解绑 / 防御性切割 / 碰撞渗透 / 边缘情况 / mremap 综合 / 固定地址 / destroy 活动分配 / phmas_init 零依赖 / calloc / aligned_alloc / mmap hint / 非标准 page_size |
| **concurrent** | 7 | 同 size 并发 / 混合 size 并发 / mmap 并发 / 双向碰撞压力 / 并发 realloc / 跨线程释放 / 数据完整性 |
| **oom** | 3 | OOM 回调 / steal_failures 复位 / 错误码 |
| **hugepage** | 3 | 大页分配 / 防御性切割跨大页边界 / 混合粒度 |
| **bench** | 3 | 小对象吞吐 / 大对象吞吐 / 混合负载 |
| **k3_stress** | 4 | Slab-Large 交叠 / 回收页邻接 / coalesce 边界 / 并发混合 |

**全部 49 项测试，Windows + MinGW GCC 14.2 验证通过，0 失败。**

> 注：Linux (WSL) 和 macOS 编译通过但无独立硬件环境验证。Generic 平台功能受限（decommit 不支持）。

---

## 10. 快速开始

### 构建

```bash
make          # 构建静态库 libphmas.a
make test-all # 构建并运行全部测试
```

### 最小示例

```c
#include "phmas/phmas.h"

int main() {
    // 1. 准备内存池 (必须 OS 原生分配, 页对齐)
    size_t pool_size = 64 * 1024 * 1024;  // 64 MB
    void* pool = mmap(NULL, pool_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    // 2. 创建堆 (零外部依赖)
    phmas_t heap;
    phmas_init(&heap, pool, pool_size, 4096, NULL);

    // 3. 小对象分配
    void* a = phmas_malloc(&heap, 128);
    void* b = phmas_calloc(&heap, 1, 256);
    a = phmas_realloc(&heap, a, 512);

    // 4. mmap 分配 (页对齐, 零元数据)
    void* big = phmas_mmap(&heap, NULL, 2*1024*1024, PHMAS_PROT_RW, 0, 0, 0);

    // 5. 释放
    phmas_free(&heap, a);
    phmas_free(&heap, b);
    phmas_munmap(&heap, big, 2*1024*1024);

    // 6. 销毁 (不调用 free(heap), phmas_init 的 heap 在栈上)
    phmas_destroy(&heap);
    munmap(pool, pool_size);
    return 0;
}
```

---

## 11. 构建与平台支持

### 目录结构

```
PHMAS/
├── include/phmas/
│   ├── phmas.h              # 公有 API
│   ├── phmas_config.h       # 编译期常量
│   ├── phmas_internal.h     # 内部数据结构 (arena_t 等)
│   ├── phmas_atomic.h       # 跨平台原子操作封装
│   └── phmas_sanitizer.h    # Valgrind/ASAN 集成
├── demo/
│   ├── ……                   # 示例代码，实现的一个不严谨的PDS语言。
├── src/
│   ├── phmas.c              # 生命周期 + 公有 API
│   ├── slab.c               # Slab 分配器
│   ├── large.c              # Large 对象分配器
│   ├── mmap.c               # Mmap 子系统
│   ├── steal.c              # 渗透协议
│   ├── platform.h           # 平台抽象接口
│   ├── internals.h          # 跨文件声明 + 平台操作宏
│   ├── platform_posix.c     # Linux / macOS 实现
│   ├── platform_windows.c   # Windows 实现
│   └── platform_generic.c   # 通用回退 (decommit 不可用)
├── tests/
│   ├── common/test_common.h # 测试框架
│   ├── basic/               # 10 项基础测试
│   ├── enhanced/            # 12 项增强测试
│   ├── concurrent/          # 7 项并发测试
│   ├── oom/                 # 3 项 OOM 测试
│   ├── hugepage/            # 3 项大页测试
│   ├── bench/               # 3 项性能基准
│   └── stress/              # 4 项 K3 压力测试
├── README.md                # 本文档
├── API-GUIDE.md             # 完整接口使用指南
├── FINAL-PHMAS.MD           # 架构设计书
├── WORK-PHMAS.MD            # 开发记录
└── Makefile
```

### 平台支持矩阵

| 平台 | 编译器 | 物理页解绑 | 验证状态 |
|:-----|:-----|:-----|:-----|
| **Windows** | MinGW GCC / MSVC / Clang | `VirtualFree(MEM_DECOMMIT)` ✅ | 原生环境验证通过 |
| **Linux** | GCC / Clang | `MADV_DONTNEED` ✅ | WSL 验证通过 |
| **macOS** | GCC / Clang | `MADV_DONTNEED` (11+) / `MADV_FREE` ✅ | 无设备未验证 |
| **Generic** | 任意 C11 编译器 | ❌ 不支持 | 功能受限 |

### 编译选项

```bash
# 标准构建
make CFLAGS="-std=c11 -Wall -Wextra -O2 -g"

# 自定义页大小
make CFLAGS="-DPHMAS_PAGE_SIZE=8192"

# Debug + ASAN (需要 libasan)
make asan

# Valgrind 验证 (需要 valgrind)
make valgrind
```
