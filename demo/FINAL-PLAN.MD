# 多平台多线程图灵完备虚拟机与解耦式 Mark-Sweep GC 系统 — 最终设计书

> **版本**: v2.0 (经多维度架构辩论修正)
> **评审维度**: 系统架构、GC/内存管理、并发/跨平台、VM/语言设计
> **基准文档**: BASE-PLAN.MD
> **底层内存管理**: PHMAS (Private Heap Memory Allocation System)

---

## 0. 架构辩论总结与关键决策

四位评审专家从架构、GC/内存、并发/跨平台、VM/语言四个维度对 BASE-PLAN.MD 进行了对抗性评审，发现 **15 项关键问题**（含 2 项 Critical、7 项 High、6 项 Medium）。以下是辩论会聚的核心修正：

### 0.1 最关键决策：线程模型

**BASE-PLAN 的绿线程 + OS 阻塞原语模型存在架构级死锁风险。** 当绿线程在 PAL 原语（`mutex_lock`、`read_line`）中阻塞时，整个 OS 线程被卡住，GC 的 STW 将永远等不到该绿线程到达 SafePoint。四位评审中有三位将此列为 #1 问题。

**决议**: 采用三级演进策略：
- **MVP (Phase 1-5)**: **直接使用 OS 线程**，每个 VM 线程绑定一个 OS 线程。STW 通过 OS 线程的 SafePoint 握手自然实现。PAL 原语直接映射到 OS 原语，无阻抗失配。
- **Phase 6+ (可选)**: 引入 **M:N 混合调度**——N 个绿线程运行在 M 个 OS 线程上。阻塞 PAL 调用仅阻塞所在 OS 线程，调度器将可运行的绿线程迁移到其他 OS 线程。STW 协议在 OS 线程级别操作。
- **永不采用**: 纯用户态绿线程 + OS 级阻塞原语的混合模型（已被证明存在不可解决的设计冲突）。

### 0.2 其他关键决策

| 决策项 | BASE-PLAN | FINAL-PLAN | 理由 |
|:---|:---|:---|:---|
| ext_heap API | 单一 `alloc(size)` | 完整 vtable: `alloc`, `aligned_alloc`, `free`, `mmap`, `munmap`, `usable_size` | PHMAS 提供两类完全不同的分配家族 |
| GC 对象追踪 | 侵入式单链表 | 小对象页级 bitmap + 大对象独立表 | 缓存友好、O(live) 而非 O(all) 扫描 |
| GC_Header | `is_marked` 与 `mark_word[0]` 冗余 | 统一的 `size_and_flags`（低 4 bits 为标志位） | 消除数据冗余与一致性问题 |
| 大对象分配 | 全部走 `malloc` | ≥ 64KB 对象走 `phmas_mmap`（零元数据、页对齐） | 充分利用 PHMAS 双向增长架构 |
| STW 握手 | 简单标志位 + cond_wait | Two-phase generation counter barrier | 消除 TOCTOU 竞态 |
| 触发策略 | 仅分配失败时触发 | 双条件：分配失败 OR 堆占用率 > 75% | 避免不可预测的 GC 暂停 |
| 语言类型 | 7 种简单类型 | + `function` 类型、闭包语义 | 自洽（`thread_create` 需要函数类型） |
| 字节码 | 未定义 | 完整 ISA 规范（50+ 操作码） | 编译器和 GC 元数据生成都需要 |

---

## 1. 项目概述与架构哲学

### 1.1 核心设计目标

构建一个支持多平台（Windows/WSL/macOS）、多线程（OS 线程，可演进至 M:N 绿线程）、具备 SafePoint 机制的图灵完备虚拟机，搭载高度解耦的 Mark-Sweep GC，底层内存完全由 PHMAS 管理。

1. **多平台 PAL 隔离**：平台抽象层统一处理 Win32 与 POSIX (WSL/macOS) 的线程、同步与系统接口差异。**优先保证 Win+WSL 验证，macOS 代码级对齐。**
2. **PHMAS 深度集成**：GC 引擎通过 vtable 接口对接 PHMAS，**同时使用 `malloc` 族和 `mmap` 族**，充分利用双向增长、零元数据页、物理页解绑等特性。
3. **GC/VM 插件式协作**：GC 通过类型描述符表和根扫描回调与 VM 交互。VM 不直接操作 GC 内部结构（`GC_Header` 对 VM 透明）。

### 1.2 系统分层架构

```text
[ 宿主进程 (Host Process) ]
   │
   ├── VM Instance A ──────────┐
   │   (Compiler, OS Threads)  │──(注册类型描述符 & 根扫描器)──┐
   │                           │                              │
   ├── GC Instance A ◄─────────┘ (Mark-Sweep, STW 协议)       │
   │       │
   │       ▼ (vtable: alloc / mmap / munmap / free / usable_size)
   │   [ PHMAS Heap Instance ]
   │       │
   │       ▼ (系统调用: mmap / VirtualAlloc / MADV_DONTNEED)
   │   [ 操作系统内核 ]
   │
   └── [ 平台抽象层 PAL (Win32 / POSIX) ] ◄──(线程/锁/原子/系统时间)
```

---

## 2. 平台抽象层 (PAL) 设计

PAL 的核心职责是统一 Windows (Win32) 与 WSL/macOS (POSIX) 的线程与同步原语。**注意**: 这与 PHMAS 项目已有的内存 PAL（`platform.h`/`platform_windows.c`/`platform_posix.c`）是独立的子系统，建议放在 `pal/` 子目录中。

### 2.1 核心接口定义

```c
// --- PAL 线程 ---
typedef struct pal_thread_t pal_thread_t;
typedef void (*pal_thread_entry_t)(void* arg);

pal_thread_t* pal_thread_create(pal_thread_entry_t entry, void* arg, size_t stack_size);
void pal_thread_join(pal_thread_t* thread);
void pal_thread_detach(pal_thread_t* thread);
void pal_thread_yield(void);
pal_thread_t* pal_thread_self(void);

// --- PAL 互斥锁（非递归、不可重入） ---
typedef struct pal_mutex_t pal_mutex_t;
pal_mutex_t* pal_mutex_create(void);
void pal_mutex_lock(pal_mutex_t* mutex);
int  pal_mutex_trylock(pal_mutex_t* mutex);  // 0=成功, 非0=已锁定
void pal_mutex_unlock(pal_mutex_t* mutex);
void pal_mutex_destroy(pal_mutex_t* mutex);

// --- PAL 条件变量（用于 SafePoint STW 握手） ---
typedef struct pal_cond_t pal_cond_t;
pal_cond_t* pal_cond_create(void);
void pal_cond_wait(pal_cond_t* cond, pal_mutex_t* mutex);
void pal_cond_signal(pal_cond_t* cond);
void pal_cond_broadcast(pal_cond_t* cond);
void pal_cond_destroy(pal_cond_t* cond);

// --- PAL 原子操作 ---
typedef struct { volatile uint32_t value; } pal_atomic32_t;
uint32_t pal_atomic_load(pal_atomic32_t* a);
void     pal_atomic_store(pal_atomic32_t* a, uint32_t val);
uint32_t pal_atomic_fetch_add(pal_atomic32_t* a, uint32_t val);
uint32_t pal_atomic_fetch_sub(pal_atomic32_t* a, uint32_t val);
int      pal_atomic_cas(pal_atomic32_t* a, uint32_t expected, uint32_t desired);

// --- 系统接口 ---
uint64_t pal_time_ms(void);  // 单调递增毫秒时间戳
uint64_t pal_time_us(void);  // 单调递增微秒时间戳
void     pal_sleep_ms(uint32_t ms);
```

### 2.2 多平台实现策略

| 原语 | Windows | Linux (WSL) | macOS |
|:---|:---|:---|:---|
| **线程** | `CreateThread` | `pthread_create` | `pthread_create` |
| **互斥锁** | `SRWLOCK` (非递归) | `pthread_mutex_t` (PTHREAD_MUTEX_NORMAL) | `pthread_mutex_t` |
| **条件变量** | `CONDITION_VARIABLE` | `pthread_cond_t` | `pthread_cond_t` |
| **原子操作** | `Interlocked*` intrinsics | `__atomic_*` builtins (GCC/Clang) | `__atomic_*` builtins |
| **单调时间** | `QueryPerformanceCounter` | `clock_gettime(CLOCK_MONOTONIC_RAW)` | `mach_absolute_time` |

### 2.3 关键平台注意事项

#### 2.3.1 Windows SRWLOCK 约束
- `pal_mutex_t` 绑定为 `SRWLOCK`（Windows Vista+）。**不可重入**，所有代码路径必须确保不会在持有锁时重新获取同一锁。
- Debug 构建应在 `pal_mutex_t` 中存储持有者线程 ID，在 `pal_mutex_lock` 时断言当前线程非持有者。
- Windows `SleepConditionVariableSRW` **仅** 接受 `SRWLOCK` 或 `CRITICAL_SECTION`。PAL 的 mutex 实现必须内嵌此类型，不得抽象为任意锁实现。

#### 2.3.2 虚假唤醒 (Spurious Wakeup)
`pthread_cond_wait` 在**所有** POSIX 平台（非仅 WSL）上都可能虚假唤醒。**每个** `pal_cond_wait` 调用必须包裹在 `while` 循环中重新检查条件：

```c
// 正确写法（SafePoint 挂起处理器中）
pal_mutex_lock(&stw_mutex);
while (atomic_load(&safepoint_request) == current_gen) {
    pal_cond_wait(&stw_cond, &stw_mutex);
}
pal_mutex_unlock(&stw_mutex);
```

Windows `SleepConditionVariableSRW` 理论上无虚假唤醒，但 kernel APC 可能在极端情况下触发。统一使用 while 循环守卫，平台无关。

#### 2.3.3 macOS 条件变量时钟限制
macOS **不支持** `pthread_condattr_setclock(CLOCK_MONOTONIC)`。本设计不使用 `pthread_cond_timedwait`——所有条件等待均为无超时版本。如需超时，由上层逻辑（如轮询 + `pal_sleep_ms`）处理。

#### 2.3.4 信号安全
POSIX 信号可在任何时刻到达。**信号处理函数中禁止**调用 VM/GC 的任何函数（包括内存分配）。如运行时需要定时器或信号驱动 I/O 通知，使用 `pthread_sigmask` 将信号路由到专用信号处理线程，该线程将工作排队至 VM 调度器。

---

## 3. 内存管理：PHMAS 深度集成

### 3.1 GC 分配器 VTable 接口

GC 不直接调用 `phmas_*` API，而是通过可置换的 vtable 接口——便于单元测试时替换为 mock 分配器，也便于未来切换后端。

```c
typedef struct GC_Allocator {
    void*  (*alloc)         (void* ctx, size_t size);
    void*  (*alloc_aligned) (void* ctx, size_t alignment, size_t size);
    void   (*free)          (void* ctx, void* ptr);
    void*  (*mmap)          (void* ctx, void* hint, size_t len, int prot, int flags, int fd, int64_t offset);
    int    (*munmap)        (void* ctx, void* addr, size_t len);
    void*  (*mremap)        (void* ctx, void* old_addr, size_t old_len, size_t new_len, int flags);
    size_t (*usable_size)   (void* ctx, void* ptr);
    void   (*get_stats)     (void* ctx, void* stats_out);
    void*  ctx;  // 指向 phmas_t* 或 mock 上下文
} GC_Allocator;
```

### 3.2 三层分配策略

| 层级 | 对象大小 | PHMAS 后端 | 特点 |
|:---|:---|:---|:---|
| **Small** | ≤ 2KB (LARGE_THRESHOLD) | `phmas_malloc` (Slab 快速路径) | 密集打包、per-page bitmap 追踪 |
| **Medium** | 2KB ~ 64KB | `phmas_malloc` (Large chunk 路径) | 独立 chunk、bin 分类 |
| **Huge** | ≥ 64KB (HUGE_THRESHOLD) | `phmas_mmap` | **零元数据页**、页对齐、DMA 友好、`mremap` 可扩容 |

**设计原理**: Small 对象（绝大多数 VM 对象）走 Slab 快速路径，GC 通过页级 bitmap 扫描而非指针追踪。Huge 对象（大数组、大 Map、线程栈、字节码/常量池）走 mmap——物理页真正解绑、严格 (addr, len) 配对契约。

### 3.3 OOM 预警与 GC 联动

PHMAS 提供 `phmas_set_oom_callback()`。GC 初始化时注册此回调：

```c
static void gc_oom_warning(void* ctx) {
    GC_Instance* gc = (GC_Instance*)ctx;
    pal_atomic_store(&gc->oom_flagged, 1);
    // 下一次 SafePoint 检查时将触发 GC
}

// 在 gc_init() 中:
phmas_set_oom_callback(gc->phmas_heap, gc_oom_warning, gc);
```

GC 的 `gc_alloc` 在分配失败时的处理流程：
1. 检查 `oom_flagged`——如果 PHMAS 已预警，立即触发 STW GC。
2. GC 后重试分配。
3. 如果仍然失败且堆占用率 > 90%，尝试 `phmas_grow()` 扩展内存池。
4. 仍失败则返回 NULL（VM 层 panic）。

**关键**: GC 内部工作内存（Mark Stack、Grey Queue）必须在初始化时预分配，避免 OOM 期间触发递归 GC。

### 3.4 内存投毒（可选）

`gc_sweep` 在释放前对对象数据区填充 `0xDE`。

**注意事项**:
- 仅在 Debug 构建启用。
- 填充前必须检查 `usable_size`，确保不超过 chunk 边界。
- 对 mmap 对象，`memset` 后再 `munmap`——不可越过页边界填充。
- PHMAS 在释放时已做物理页解绑（`MADV_DONTNEED` / `MEM_DECOMMIT`），投毒是冗余保护，仅用于 GC 层面的 use-after-free 检测。

---

## 4. GC 引擎设计

### 4.1 GC Header（最终版）

```c
// GC_Header 必须为 16 字节对齐（PHMAS malloc 返回 16 字节对齐指针）
// 用户对象指针 = (char*)header + 16，同样 16 字节对齐
typedef struct GC_Header {
    uint64_t size_and_flags;  // [63:4] 对象大小 (16B 粒度, 最大 ~256GB)
                              // [3:0]  标志位:
                              //   bit 0: GC_MARKED
                              //   bit 1: GC_PINNED (暂未使用)
                              //   bit 2: GC_HAS_FINALIZER
                              //   bit 3: GC_IS_MMAP (通过 mmap 分配，释放用 munmap)
    uint32_t type_id;         // 类型 ID，映射到 GC_TypeDescriptor
    uint32_t mmap_length;     // 仅 GC_IS_MMAP 时有效：原始 mmap 长度（页数）
                              // 非 mmap 对象此字段为 0
} GC_Header;

_Static_assert(sizeof(GC_Header) == 16, "GC_Header must be 16 bytes");
```

**关键修正**:
- 消除了 BASE-PLAN 中 `is_marked` 与 `mark_word[0]` 的冗余。
- 添加 `GC_IS_MMAP` 标志——Sweep 阶段据此调用 `phmas_free` 或 `phmas_munmap`。
- 添加 `mmap_length`——满足 PHMAS 的 mmap/munmap 严格 (addr, len) 配对契约。
- `GC_HAS_FINALIZER` 标志支持析构器机制。

### 4.2 对象追踪：页级 Bitmap + 大对象表

**替代 BASE-PLAN 的侵入式单链表**——其存在四个致命缺陷：O(n) 扫描（含已死对象）、缓存不友好、并发插入需锁、无空间组织。

```c
#define GC_PAGE_SIZE       4096    // 与 PHMAS slab 页大小一致
#define GC_OBJS_PER_PAGE   (GC_PAGE_SIZE / 16)  // 最小对象 16B

typedef struct GC_PageMeta {
    uint64_t alloc_bitmap[GC_OBJS_PER_PAGE / 64];  // 位图：1=已分配
    uint64_t mark_bitmap[GC_OBJS_PER_PAGE / 64];   // 位图：1=已标记
    uint32_t obj_size;          // 本页统一对象大小（Slab 页）或 0（混合大小页）
    struct GC_PageMeta* next;   // 全局页链表
    uint8_t* page_start;        // 页起始地址
} GC_PageMeta;

typedef struct GC_LargeObj {
    GC_Header header;
    struct GC_LargeObj* next;   // 仅大对象使用链表（数量少）
} GC_LargeObj;

typedef struct GC_Instance {
    GC_Allocator allocator;         // 可置换后端
    GC_PageMeta* page_list;         // 所有 Slab 页元数据链表
    GC_LargeObj* large_list;        // 大对象链表（短）
    uint32_t total_pages;
    uint32_t total_large_objs;

    // STW 协议
    pal_atomic32_t safepoint_request;   // 当前 GC 代数 (0 = 无请求)
    pal_atomic32_t threads_in_wait;     // 已到达 SafePoint 的线程数
    pal_mutex_t*   stw_mutex;
    pal_cond_t*    stw_cond;
    uint32_t       total_threads;

    // GC 工作内存（初始化时预分配，避免 OOM 嵌套）
    void** mark_stack;
    uint32_t mark_stack_capacity;
    uint32_t mark_stack_top;

    // 终结器
    GC_Header* finalizer_queue;     // 待终结对象链表

    // 统计
    GC_Stats stats;

    // 弱引用（Phase 2 后可实现）
    // ...

    // OOM 预警
    pal_atomic32_t oom_flagged;
} GC_Instance;
```

**扫描流程**:

**Mark 阶段**:
1. 遍历 `page_list`：对每页，扫描 `alloc_bitmap` 中每个已分配的 slot，检查 `mark_bitmap`。仅标记位为 1 的对象存活。
2. 遍历 `large_list`：对每个大对象，检查 `header.size_and_flags` 的 `GC_MARKED` 位。
3. **Mark Stack 溢出处理**: 使用显式 mark stack（非递归），溢出时回退到指针反转（Schorr-Waite 或 Deutsch-Schorr-Waite）遍历。

**Sweep 阶段**:
1. 遍历 `page_list`：对已分配但未标记的 slot 调用 `phmas_free`，清除 `alloc_bitmap`，可选 poison（Debug）。
2. 遍历 `large_list`：对未标记的大对象调用 `phmas_munmap`（mmap 对象）或 `phmas_free`。
3. 所有存活对象清除标记位（为下一轮 GC 准备）。

### 4.3 GC/VM 接口：类型描述符注册

**替代 BASE-PLAN 的 `GC_ObjTracer` 回调**——该回调要求 VM 了解 `GC_Header` 内部结构，是假解耦。

```c
// 类型描述符：GC 根据此表泛型遍历对象内部指针
typedef struct GC_TypeDescriptor {
    uint32_t type_id;
    const char* type_name;
    uint16_t pointer_offset_count;
    uint16_t pointer_offsets[];  // 可变长度：对象内指针字段的字节偏移数组
} GC_TypeDescriptor;

// VM 在初始化时注册类型描述符
void gc_register_type(GC_Instance* gc, const GC_TypeDescriptor* desc);

// GC 标记对象时（泛型实现，不依赖 VM）:
static void gc_mark_object(GC_Instance* gc, void* obj_ptr, uint32_t type_id) {
    if (!obj_ptr) return;

    GC_Header* header = (GC_Header*)((char*)obj_ptr - sizeof(GC_Header));
    if (header->size_and_flags & GC_MARKED) return;  // 已标记
    header->size_and_flags |= GC_MARKED;

    // 压入 mark stack
    if (gc->mark_stack_top >= gc->mark_stack_capacity) {
        gc_mark_stack_overflow(gc, obj_ptr);
        return;
    }
    gc->mark_stack[gc->mark_stack_top++] = obj_ptr;
}

static void gc_trace_object(GC_Instance* gc, void* obj_ptr, uint32_t type_id) {
    GC_TypeDescriptor* desc = gc->type_table[type_id];
    if (!desc || desc->pointer_offset_count == 0) return;

    for (uint16_t i = 0; i < desc->pointer_offset_count; i++) {
        uint16_t offset = desc->pointer_offsets[i];
        void** slot = (void**)((char*)obj_ptr + offset);
        if (*slot) {
            GC_Header* target_header = (GC_Header*)((char*)(*slot) - sizeof(GC_Header));
            gc_mark_object(gc, *slot, target_header->type_id);
        }
    }
}
```

### 4.4 根扫描

```c
// GC 根扫描器（VM 注册）
typedef void (*GC_RootScanner)(GC_Instance* gc, void* vm_context);

// VM 注册：
// gc_register_root_scanner(gc, vm_scan_roots, vm_instance);

// VM 实现 vm_scan_roots:
//   1. 遍历所有 VM_Thread，对每个线程:
//      a. 获取保存的 sp/fp（SafePoint 时保存）
//      b. 遍历栈上所有的 Value，标记 GC 指针
//   2. 遍历 VM_Instance->globals（全局变量表）
//   3. 遍历 natives 表（标记常驻函数对象）
```

### 4.5 GC 触发策略

| 触发条件 | 阈值 | 行为 |
|:---|:---|:---|
| **分配失败** | `alloc()` 返回 NULL | 立即触发 STW Full GC |
| **堆占用率** | > 75% (可配置) | 在下一个 SafePoint 触发 GC（后台主动式） |
| **OOM 预警** | PHMAS OOM callback | 标记 `oom_flagged`，下一个 SafePoint 触发 GC |
| **显式请求** | `gc_force()` 内置函数 | 立即触发 STW Full GC |
| **字节分配量** | 自上次 GC 以来分配 > N 字节 | 下一个 SafePoint 触发 GC（自适应） |

### 4.6 弱引用与终结器

**终结器**:
- 对象标志位 `GC_HAS_FINALIZER` 表示该对象有终结器。
- Sweep 阶段：未标记 + 有终结器 → 移入 `finalizer_queue`（不死），清除 `GC_HAS_FINALIZER`，下一轮 GC 才真正回收。
- GC 完成 STW 后，在 mutator 上下文中执行终结器队列。

**弱引用** (Phase 6+):
- `make_weak(obj)` → 创建弱引用对象，不阻止目标对象被回收。
- Sweep 阶段：遍历弱引用表，将指向已死对象的引用原子置 NULL。

### 4.7 写屏障与分代 GC（Phase 6+ 架构预留）

当前 MVP 为纯 STW Mark-Sweep。架构已为增量式分代 GC 预留扩展点：

- **Card Table**: 1 byte / 512 bytes heap，放在 GC_Instance 中。指针写入时设置 dirty card。
- **Nursery**: 利用 PHMAS 的 `phmas_mmap` 在 `mmap_bottom` 端分配连续 bump-pointer nursery。
  - Minor GC: 仅扫描 nursery + roots + dirty cards。
  - 存活对象晋升到 `phmas_malloc` 管理的旧代。
  - PHMAS 双向增长的弹性碰撞区间天然适合 nursery 弹性伸缩。
- **`mark_obj` 回调已兼容并发标记**：添加 `mark_obj_grey` 变体支持增量标记队列。

---

## 5. SafePoint 与 STW 协议（最终版）

### 5.1 Two-Phase Generation Counter Barrier

**替代 BASE-PLAN 的简单标志位方案**——其存在 TOCTOU 竞态窗口。

```c
// --- 全局状态 ---
// GC_Instance 中:
//   safepoint_request: 当前 GC 代数 (0 = 无 STW, N = 第 N 轮 GC)
//   threads_in_wait:   已到达的线程数

// --- 每线程状态 (VM_Thread 中) ---
//   safepoint_generation: 本线程已响应的 GC 代数

// ===== Mutator 在 SafePoint 检查 =====
void safepoint_check(VM_Thread* thread) {
    uint32_t req = pal_atomic_load(&thread->vm->gc->safepoint_request);

    // 本线程已在此轮 GC 中挂起过，跳过
    if (req == 0 || pal_atomic_load(&thread->safepoint_generation) == req) {
        return;
    }

    // 记录本线程正在响应此轮 GC
    pal_atomic_store(&thread->safepoint_generation, req);

    // 保存寄存器状态（ip, sp, fp）到 thread->saved_*
    vm_thread_save_state(thread);

    // 原子递减倒计数——最后一个到达的线程唤醒 GC
    if (pal_atomic_fetch_sub(&thread->vm->gc->threads_in_wait, 1) == 1) {
        pal_mutex_lock(&thread->vm->gc->stw_mutex);
        pal_cond_signal(&thread->vm->gc->stw_cond);
        pal_mutex_unlock(&thread->vm->gc->stw_mutex);
    }

    // 挂起等待 GC 完成
    pal_mutex_lock(&thread->vm->gc->stw_mutex);
    while (pal_atomic_load(&thread->vm->gc->safepoint_request) == req) {
        pal_cond_wait(&thread->vm->gc->stw_cond, &thread->vm->gc->stw_mutex);
    }
    pal_mutex_unlock(&thread->vm->gc->stw_mutex);

    // 恢复寄存器状态
    vm_thread_restore_state(thread);
}

// ===== GC 线程触发 STW =====
void gc_trigger_stw(GC_Instance* gc) {
    // 1. 分配新的 GC 代数
    uint32_t gen = pal_atomic_fetch_add(&gc->gc_generation_counter, 1) + 1;

    // 2. 设置请求
    pal_atomic_store(&gc->safepoint_request, gen);

    // 3. 初始化倒计数（不包括 GC 线程自身）
    pal_atomic_store(&gc->threads_in_wait, gc->total_threads);

    // 4. 等待所有 mutator 线程到达
    pal_mutex_lock(&gc->stw_mutex);
    while (pal_atomic_load(&gc->threads_in_wait) > 0) {
        pal_cond_wait(&gc->stw_cond, &gc->stw_mutex);
    }
    pal_mutex_unlock(&gc->stw_mutex);

    // 5. 执行 Mark-Sweep
    gc_mark_phase(gc);
    gc_sweep_phase(gc);

    // 6. 清除请求（解除所有 mutator 的 while 循环条件）
    pal_atomic_store(&gc->safepoint_request, 0);

    // 7. 唤醒所有 mutator
    pal_cond_broadcast(&gc->stw_cond);
}
```

**关键属性**:
- **消除 TOCTOU**: 每个 mutator 携带 generation counter——GC 完成后到达的线程看到 `safepoint_request == 0`，直接跳过。
- **Last-thread-signals**: 最后一个到达的线程唤醒 GC，避免轮询。
- **原子操作最小化**: mutator 快速路径只需两次 atomic load（`safepoint_request` 和 `safepoint_generation`）。
- **线程动态管理**: 线程创建时递增 `total_threads`，销毁时递减并在 `threads_in_wait` 中补偿。

### 5.2 SafePoint 插入策略

| 插入点 | 类型 | 说明 |
|:---|:---|:---|
| **循环回边** | 强制 | 每个 `while` / `for` 循环体开始处 |
| **函数入口** | 强制 | 每个函数调用序言（prologue） |
| **分配前** | 强制 | `gc_alloc` 调用前（在 GC 内检查而非字节码中） |
| **长基本块** | 编译器注入 | 每 N 条指令插入一个 `SAFEPOINT` 操作码（N=200 可配） |

### 5.3 线程在阻塞原语中的处理

**MVP 策略**: 线程在以下场景**不**被视为需要到达 SafePoint：
- 线程在 `pal_mutex_lock` 中阻塞 → 其栈状态稳定，GC 可直接扫描。阻塞线程不计入 `total_threads`。
- 线程在 `pal_thread_join` 中阻塞 → 同上。
- 线程在 I/O (`read_line`) 中阻塞 → 使用**独立 I/O 线程**，VM 线程提交请求后 yield 让出 CPU。实际 I/O 线程不计入 VM `total_threads`。

**协议**: 线程进入阻塞态前调用 `gc_thread_enter_blocking(gc)`（递减 `total_threads`），退出阻塞态后调用 `gc_thread_leave_blocking(gc)`（递增 `total_threads`，并检查是否有进行中的 STW 需要立即挂起）。

---

## 6. 虚拟机执行引擎

### 6.1 实例结构

```c
typedef struct VM_Instance {
    GC_Instance* gc;                   // 绑定的 GC 实例
    phmas_t*     heap;                 // PHMAS 堆实例
    GC_Allocator allocator;            // GC 后端 vtable

    VM_Thread*   threads[MAX_THREADS]; // OS 线程数组
    uint32_t     thread_count;
    pal_mutex_t* thread_registry_lock;

    Value*       globals;              // 全局变量（GC 管理的 Map）
    pal_mutex_t* global_lock;

    GC_TypeDescriptor* type_descriptors[256]; // 类型描述符注册表
    NativeFunc   natives[256];         // 内置函数表
    const char** native_names;

    // 源码位置映射表（用于错误回溯）
    SourceMap*   source_map;

    // 配置
    VM_Config    config;

    // 统计
    VM_Stats     stats;
} VM_Instance;

typedef struct VM_Config {
    size_t heap_size;          // PHMAS 内存池大小 (默认 64MB)
    size_t thread_stack_size;  // 每线程栈大小 (默认 128KB)
    size_t nursery_size;       // Nursery 大小 (Phase 6+, 默认 0=禁用)
    float  gc_threshold;       // GC 触发阈值 (默认 0.75)
    uint32_t safepoint_interval; // 长基本块 SafePoint 间隔 (默认 200)
    bool   enable_jit;         // Phase 6+ (默认 false)
} VM_Config;
```

### 6.2 线程模型（MVP：OS 线程）

```c
typedef enum { THREAD_RUNNING, THREAD_WAITING, THREAD_SAFEPOINT, THREAD_BLOCKED, THREAD_TERMINATED } VM_ThreadState;

typedef struct VM_Thread {
    uint32_t id;
    pal_thread_t* os_thread;       // 底层 OS 线程

    // 字节码执行状态 (SafePoint 时保存)
    uint8_t* ip;                   // 指令指针
    Value*   sp;                   // 栈顶指针
    CallFrame* fp;                 // 当前帧指针
    Value*   stack;                // 操作数栈底部
    uint32_t stack_size;

    // STW 协议
    pal_atomic32_t safepoint_generation;
    volatile VM_ThreadState state;

    VM_Instance* vm;
    struct VM_Thread* next;        // 线程注册表链表
} VM_Thread;
```

### 6.3 值表示：Tagged Union

```c
typedef enum {
    VAL_NIL, VAL_BOOL, VAL_INT, VAL_FLOAT,
    VAL_STRING, VAL_ARRAY, VAL_MAP, VAL_FUNC, VAL_NATIVE,
    VAL_MUTEX, VAL_THREAD, VAL_WEAKREF
} ValueType;

typedef struct {
    ValueType type;
    union {
        int64_t   as_int;
        double    as_float;
        bool      as_bool;
        void*     as_obj;     // 指向 GC 管理的对象 (String/Array/Map/Func/Mutex/Thread/WeakRef)
    };
    // GC 根扫描：type ∈ {VAL_STRING, VAL_ARRAY, VAL_MAP, VAL_FUNC, VAL_MUTEX, VAL_THREAD, VAL_WEAKREF}
    //             且 as_obj != NULL 时，标记 as_obj 指向的 GC 对象
} Value;
```

**类型描述符注册表**（VM 初始化时构建）:

| type_id | 类型 | Pointer Offsets | 终结器 |
|:---|:---|:---|:---|
| 0 | `nil`    | — | — |
| 1 | `bool`   | — | — |
| 2 | `int`    | — | — |
| 3 | `float`  | — | — |
| 4 | `string` | — (无内部指针) | — |
| 5 | `array`  | offset of `elements` ptr | — |
| 6 | `map`    | offsets of `keys` ptr, `vals` ptr | — |
| 7 | `func`   | offset of `name` (string ptr) | — |
| 8 | `native` | — (函数指针非 GC 管理) | — |
| 9 | `mutex`  | — | `pal_mutex_destroy` |
| 10 | `thread` | offset of `vm_thread` ptr | `pal_thread_detach` |

---

## 7. 语言规范

### 7.1 类型系统（动态类型 + 严格运行时检查）

| 类型 | 字面量 | 说明 |
|:---|:---|:---|
| `nil` | `nil` | 空值、未初始化变量默认值 |
| `bool` | `true`, `false` | 布尔值 |
| `int` | `42`, `0xFF`, `0b1010` | 64 位有符号整数，支持十进制/十六进制/二进制 |
| `float` | `3.14`, `1e-5` | IEEE 754 64 位双精度浮点 |
| `string` | `"hello\n"` | 不可变、长度前缀、UTF-8 编码（非空终止） |
| `array` | `[1, 2, 3]` | 可增长的动态数组 |
| `map` | `{"key": val}` | 可增长的哈希表，键支持 int/float/string/bool |
| `function` | `fn(x) { ... }` | 一等公民，支持闭包 |
| `mutex` | (由 `mutex_create()` 创建) | 互斥锁对象 |
| `thread` | (由 `thread_create()` 创建) | 线程句柄 |

**类型强制转换规则**:
- `int + float` → `float + float` → `float`
- `string + any` → `string + str(any)` → `string`
- `int / int` → `float`（避免整数除法的精度损失）
- `int / 0` → panic (DivisionByZero)
- `nil + any` → panic (NullReference)
- `array[idx]` where idx > len → panic (IndexOutOfBounds)
- 比较运算 (`<`, `>`, `<=`, `>=`) 仅在数值类型间有效，否则 panic

### 7.2 运算系统

| 类别 | 操作符 | 说明 |
|:---|:---|:---|
| **算术** | `+`, `-`, `*`, `/`, `%`, `**` | `**` 为幂运算 |
| **位运算** | `&`, `|`, `^`, `~`, `<<`, `>>`, `>>>` | `>>>` 为逻辑右移 (无符号) |
| **比较** | `==`, `!=`, `<`, `>`, `<=`, `>=` | 引用类型 (`==`) 比较对象标识 |
| **逻辑** | `&&`, `||`, `!` | `&&`/`||` 短路求值 |
| **赋值** | `=`, `+=`, `-=`, `*=`, `/=` 等 | 复合赋值运算符 |

### 7.3 语句与控制流

```c
// 变量声明与赋值
var x = 42;
x = x + 1;

// 条件
if (x > 0) { ... } else if (x < 0) { ... } else { ... }

// 循环
while (cond) { ... break; continue; }
for (var i = 0; i < 10; i = i + 1) { ... }

// 函数
def add(a, b) { return a + b; }
var f = fn(x) { return x * 2; };  // 匿名函数 / 闭包

// 模块
import "lib.math";

// 错误处理
try { risky(); } catch (e) { print(e); }
throw "error message";
```

### 7.4 内置函数表

| 类别 | 函数 | 签名 | 说明 |
|:---|:---|:---|:---|
| **I/O** | `print` | `print(...args)` | 标准输出（空格分隔，自动换行） |
| | `println` | `println(...args)` | `print` + 换行 |
| | `read_line` | `read_line()` → `string` | 阻塞读取标准输入一行（不含换行符） |
| **转换** | `str` | `str(x)` → `string` | 任意类型转字符串 |
| | `int` | `int(x)` → `int` | 字符串/浮点转整数 |
| | `float` | `float(x)` → `float` | 字符串/整数转浮点 |
| | `typeof` | `typeof(x)` → `string` | 返回类型名称字符串 |
| **数组/Map** | `len` | `len(x)` → `int` | 返回 array/string/map 长度 |
| | `push` | `push(arr, val)` | 追加数组元素 |
| | `pop` | `pop(arr)` → `val` | 弹出末尾元素 |
| | `map_keys` | `map_keys(m)` → `array` | 返回 map 的所有键 |
| **并发** | `thread_create` | `thread_create(fn, args)` → `thread` | 创建新线程执行 fn(args) |
| | `thread_join` | `thread_join(t)` → `val` | 等待线程结束并获取返回值 |
| | `mutex_create` | `mutex_create()` → `mutex` | 创建互斥锁 |
| | `mutex_lock` | `mutex_lock(m)` | 加锁（阻塞时当前 OS 线程 yield） |
| | `mutex_unlock` | `mutex_unlock(m)` | 解锁 |
| | `mutex_trylock` | `mutex_trylock(m)` → `bool` | 尝试加锁 |
| **系统** | `time_ms` | `time_ms()` → `int` | 单调毫秒时间戳 |
| | `gc_force` | `gc_force()` | 显式触发 Full GC |
| | `gc_stats` | `gc_stats()` → `map` | 返回 GC 统计信息 |
| | `sleep` | `sleep(ms)` | 线程休眠指定毫秒 |
| **错误** | `throw` | `throw(msg)` | 抛出运行时异常 |
| | `panic` | `panic(msg)` | 立即终止当前线程 |

### 7.5 函数与闭包

- 函数为一等公民：可赋值给变量、作为参数传递、作为返回值。
- **闭包捕获上值 (upvalue)**: 内部函数引用外部函数的局部变量时，该变量被"提升"到堆上，GC 管理其生命周期。
- 上值捕获规则：**按引用捕获**（即闭包内外看到同一变量），GC 追踪闭包的上值数组。

### 7.6 字符串规范

- **编码**: UTF-8，存储时带显式长度字段（非 C 风格空终止）。
- **不可变**: 所有字符串操作返回新字符串，原字符串不变。
- **字面量转义**: `\n`, `\t`, `\\`, `\"`, `\xNN`（任意字节）。
- **GC 表示**: `GC_Header` + `uint32_t len` + `char data[]`（灵活数组成员），单一分配。无内部指针，GC 扫描时跳过。

### 7.7 数组与 Map 内存布局

```c
// 数组 (GC 管理)
typedef struct ObjArray {
    GC_Header header;       // type_id = TYPE_ARRAY
    uint32_t  length;
    uint32_t  capacity;
    Value*    elements;     // 指向 GC 管理的元素缓冲区（单独分配）
} ObjArray;
// GC_TypeDescriptor for TYPE_ARRAY:
//   pointer_offsets = [offsetof(ObjArray, elements)]

// Map (GC 管理, 开放定址哈希表)
typedef struct ObjMap {
    GC_Header header;       // type_id = TYPE_MAP
    uint32_t  count;
    uint32_t  capacity;
    Value*    keys;         // 键缓冲区
    Value*    values;       // 值缓冲区
    uint8_t*  tombstones;   // 墓碑标记位图
} ObjMap;
// GC_TypeDescriptor for TYPE_MAP:
//   pointer_offsets = [offsetof(ObjMap, keys), offsetof(ObjMap, values)]
```

---

## 8. 字节码指令集与编译流水线

### 8.1 执行模型

- **栈式虚拟机**，每条指令编码为 32 位（1 字节 opcode + 3 字节操作数，或 4 字节专用编码）。
- **寄存器**: ip（指令指针）、sp（栈顶指针）、fp（帧指针）。
- **调用帧**: `CallFrame { func, ip, sp_base, locals_base }`——函数调用时压入帧栈。
- **分派方式**: `switch(opcode)` token-threaded dispatch（可移植，后续可选 upgrade 为 computed-goto）。

### 8.2 操作码表

| 类别 | Opcode | 编码 | 操作数 | 语义 |
|:---|:---|:---|:---|:---|
| **常量** | `PUSH_CONST` | 0x01 | `uint24 idx` | 压入常量池 idx |
| | `PUSH_NIL` | 0x02 | — | 压入 nil |
| | `PUSH_TRUE` | 0x03 | — | 压入 true |
| | `PUSH_FALSE` | 0x04 | — | 压入 false |
| | `PUSH_INT` | 0x05 | `int24 val` | 压入小整数 |
| **栈操作** | `POP` | 0x10 | — | 弹出栈顶 |
| | `DUP` | 0x11 | — | 复制栈顶 |
| | `SWAP` | 0x12 | — | 交换栈顶两项 |
| **局部变量** | `LOAD_LOCAL` | 0x20 | `uint24 idx` | 压入 frame locals[idx] |
| | `STORE_LOCAL` | 0x21 | `uint24 idx` | 弹出并存入 locals[idx] |
| **全局变量** | `LOAD_GLOBAL` | 0x22 | `uint24 idx` | 压入 globals[idx] |
| | `STORE_GLOBAL` | 0x23 | `uint24 idx` | 弹出并存入 globals[idx] |
| **算术** | `ADD` | 0x30 | — | b + a |
| | `SUB` | 0x31 | — | b - a |
| | `MUL` | 0x32 | — | b * a |
| | `DIV` | 0x33 | — | b / a |
| | `MOD` | 0x34 | — | b % a |
| | `POW` | 0x35 | — | b ** a |
| | `NEG` | 0x36 | — | -a |
| **位运算** | `BIT_AND` | 0x40 | — | b & a |
| | `BIT_OR` | 0x41 | — | b \| a |
| | `BIT_XOR` | 0x42 | — | b ^ a |
| | `BIT_NOT` | 0x43 | — | ~a |
| | `SHL` | 0x44 | — | b << a |
| | `SHR` | 0x45 | — | b >> a (算术) |
| | `USHR` | 0x46 | — | b >>> a (逻辑) |
| **比较** | `EQ` | 0x50 | — | b == a |
| | `NEQ` | 0x51 | — | b != a |
| | `LT` | 0x52 | — | b < a |
| | `LE` | 0x53 | — | b <= a |
| | `GT` | 0x54 | — | b > a |
| | `GE` | 0x55 | — | b >= a |
| **跳转** | `JMP` | 0x60 | `int24 offset` | 无条件跳转 |
| | `JMP_IF_FALSE` | 0x61 | `int24 offset` | 弹出，若 false 则跳转 |
| | `JMP_IF_TRUE` | 0x62 | `int24 offset` | 弹出，若 true 则跳转 |
| **调用** | `CALL` | 0x70 | `uint24 nargs` | 调用栈顶函数，传递 nargs 个参数 |
| | `RET` | 0x71 | — | 返回当前帧 |
| **对象** | `NEW_ARRAY` | 0x80 | `uint24 init_cap` | 创建数组 |
| | `NEW_MAP` | 0x81 | `uint24 init_cap` | 创建 Map |
| | `INDEX_GET` | 0x82 | — | obj[key] |
| | `INDEX_SET` | 0x83 | — | obj[key] = val |
| **闭包** | `CLOSURE` | 0x90 | `uint24 func_idx` | 创建闭包，捕获上值 |
| | `LOAD_UPVALUE` | 0x91 | `uint24 idx` | 压入上值 idx |
| | `STORE_UPVALUE` | 0x92 | `uint24 idx` | 存入上值 idx |
| **内置** | `CALL_NATIVE` | 0xA0 | `uint24 idx` | 调用 natives[idx] |
| **GC** | `SAFEPOINT` | 0xF0 | — | GC SafePoint 检查点 |
| **调试** | `LINE` | 0xFE | `uint24 line` | 源码行号标注（仅 Debug） |
| **终止** | `HALT` | 0xFF | — | 停止执行 |

### 8.3 编译流水线

```
Source Code (UTF-8)
    │
    ▼
[ Lexer ] ──→ Token Stream
    │             tokens: IDENT, INT, FLOAT, STRING, keywords, operators
    │
    ▼
[ Parser ] ──→ Bytecode + ConstantPool + SourceMap
    │             (单遍递归下降 + Pratt 表达式解析)
    │
    ▼
[ Compiler ] ──→ 字节码块 (包含: 操作码序列、常量池、函数原型表、行号映射)
    │
    ▼
[ VM Execute ] ──→ Dispatch Loop 执行字节码
```

**编译器关键实现细节**:
- **单遍编译**: Parser = Compiler。解析时直接 emit 字节码，无独立 AST。
- **前向跳转回填**: `JMP`/`JMP_IF_FALSE` 等前向跳转先 emit 占位符，到达目标后回填偏移量。使用链表追踪待回填指令。
- **SafePoint 注入**: 编译时在循环回边、函数入口处自动 emit `SAFEPOINT` 指令；长基本块（>200 条指令无分支）中每 200 条插入一个 `SAFEPOINT`。
- **上值分析**: 闭包编译时遍历引用链，区分"直接捕获外层局部"和"捕获上层闭包的上值"两种情况。

### 8.4 调用帧与上值

```c
typedef struct CallFrame {
    uint8_t* ip;              // 返回地址
    Value*   sp_base;         // 帧栈底
    Value*   locals;          // 局部变量起始
    uint32_t local_count;
    ObjFunc* function;        // 所属函数
    struct CallFrame* prev;   // 调用者帧
} CallFrame;

// 上值（闭包捕获的外部变量）
typedef struct ObjUpvalue {
    GC_Header header;         // type_id = TYPE_UPVALUE
    Value*    location;       // 指向栈上的变量（open）或 closed_value（closed）
    Value     closed_value;   // 当变量离开栈后的存储位置
    struct ObjUpvalue* next;  // 上值链表
} ObjUpvalue;
```

---

## 9. GC 统计与可观测性

```c
typedef struct GC_Stats {
    // 容量
    size_t heap_size;            // 总堆大小
    size_t bytes_allocated;      // 当前已分配总字节
    size_t bytes_live;           // 上次 GC 后存活字节
    size_t bytes_freed;          // 上次 GC 释放字节
    uint32_t object_count;       // 当前对象数
    uint32_t page_count;         // Slab 页数
    uint32_t large_object_count; // 大对象数

    // 时间
    uint64_t last_gc_time_us;    // 上次 GC 耗时 (微秒)
    uint64_t total_gc_time_us;   // 累计 GC 耗时
    uint64_t max_pause_us;       // 最大单次暂停

    // 触发
    uint32_t gc_count;           // 总 GC 次数
    uint32_t alloc_failure_gc;   // 分配失败触发的 GC 次数
    uint32_t threshold_gc;       // 阈值触发的 GC 次数
    uint32_t explicit_gc;        // gc_force() 触发的 GC 次数

    // 效果
    double   survival_ratio;     // bytes_live / bytes_allocated (上次 GC 后)
    size_t   fragmentation_bytes;// PHMAS free_gap - largest_free
} GC_Stats;
```

VM 内置函数 `gc_stats()` 返回包含以上字段的 Map，供语言层调试和监控。

---

## 10. 实施计划

### Phase 1: PAL 基础 + PHMAS 集成（预计 2 周）

**目标**: 跨平台线程/同步原语 + 完整 GC Allocator vtable

| 任务 | 交付物 |
|:---|:---|
| PAL 线程 API（create/join/detach/yield） | `pal/` 目录，Win32 + POSIX 实现 |
| PAL 互斥锁（非递归 SRWLOCK/pthread_mutex） | 通过单元测试 |
| PAL 条件变量 + while-loop 守卫 | 虚假唤醒测试 |
| PAL 原子操作（CAS/fetch_add/fetch_sub） | 并发计数器测试 |
| PAL 单调时间（QPC/clock_gettime/mach_absolute_time） | 精度验证 |
| GC_Allocator vtable + PHMAS 对接 | alloc/free/mmap/munmap 通路测试 |
| OOM 回调注册 + GC 预警联动 | OOM 模拟测试 |

### Phase 2: GC 引擎核心（预计 2 周）

**目标**: 独立可工作的 Mark-Sweep GC 模块

| 任务 | 交付物 |
|:---|:---|
| GC_Header / GC_PageMeta / GC_LargeObj 结构 | 单元测试 |
| 页级 alloc/mark bitmap 管理 | 位图操作测试 |
| 三层分配（Small/Medium/Huge）路由 | 分配正确性测试 |
| Mark 阶段（Mark Stack + 溢出处理） | 深对象图测试 |
| Sweep 阶段（malloc 回收 + mmap munmap） | 泄漏检测（ASAN） |
| 类型描述符注册 + 泛型遍历 | 多类型对象图测试 |
| GC 统计收集 | 统计一致性测试 |

### Phase 3: VM 基础 + 编译器（预计 3 周）

**目标**: 单线程可运行的脚本语言

| 任务 | 交付物 |
|:---|:---|
| Lexer（Token 流） | 全部 token 类型识别 |
| EBNF 语法 + 递归下降 Parser | 语法正确性测试 |
| 字节码 emit（全部操作码） | 操作码覆盖率 |
| 常量池 + 源码映射表 | 正确性验证 |
| 栈式 Dispatch Loop | 单线程测试通过 |
| 值表示 + 类型系统 | 类型强制转换测试 |
| 内置函数（I/O、转换、len、push/pop） | 功能测试 |
| 函数/闭包编译 + 上值分析 | 闭包正确性测试 |
| import 语句 | 多文件编译测试 |
| 运行时错误 + panic + 回溯 | 错误路径测试 |

### Phase 4: 多线程 + SafePoint + GC 集成（预计 2 周）

**目标**: 多线程 VM 与 STW GC 完整集成

| 任务 | 交付物 |
|:---|:---|
| OS 线程模型（thread_create/join） | 多线程创建测试 |
| SafePoint 注入（编译器自动） | SafePoint 覆盖验证 |
| Two-Phase Generation Counter STW 协议 | TOCTOU 消除测试 |
| 阻塞态线程协议（enter/leave_blocking） | 死锁测试 |
| GC 根扫描（线程栈 + 全局变量 + 上值） | 根覆盖验证 |
| mutex_create/lock/unlock/trylock | 并发互斥测试 |
| 统计: gc_stats() 内置函数 | 输出验证 |

### Phase 5: 多平台验证与验收测试（预计 1 周）

**目标**: Win+WSL 全功能验证

| 测试场景 | 验证目标 |
|:---|:---|
| **并发 Base64 压测 (10 线程)** | 多线程正确性 + GC 不饿死线程 |
| **GC 突变压力** (10 万对象循环分配/丢弃/强制 GC) | 无 double-free、无 use-after-free |
| **GC 循环检测** (自引用 Map) | Mark-Sweep 可直接收集循环 |
| **数组/Map 内部指针** (1000 元素后置 null) | GC_ObjTracer 递归遍历 |
| **SafePoint 注入验证** (10000 条纯算术指令) | 超长基本块 SafePoint 不阻塞 STW |
| **Mutex 死锁场景** (A 锁 m1→m2, B 锁 m2→m1) | 系统不永久挂起 |
| **OOM 处理** (限制分配次数) | GC 响应 + panic 无 crash |
| **边缘类型错误** (nil+1, "str"*3, 越界索引) | panic 消息 + 回溯正确 |
| **闭包 GC** (创建 1000 闭包后置 null) | 上值被正确回收 |

### Phase 6 (可选/未来): 增强特性

| 特性 | 优先级 | 说明 |
|:---|:---|:---|
| **M:N 混合调度** | 中 | N 个用户态线程运行在 M 个 OS 线程上 |
| **写屏障 + Card Table** | 高 | 支持增量/并发标记的基础设施 |
| **Nursery + Bump-pointer 分配** | 高 | 利用 PHMAS mmap，10-100x 分配吞吐提升 |
| **终结器队列** | 中 | GC 回收 OS 资源句柄（文件、socket） |
| **弱引用** | 低 | 缓存、规范化表支持 |
| **增量标记** | 中 | 降低最大 STW 暂停时间 |
| **Old Gen Compaction** | 低 | 消除长期碎片，利用 PHMAS mremap |
| **JIT 编译** | 低 | 热点字节码 → 本地代码 |
| **调试器协议** | 中 | 源码级断点、单步执行、变量检查 |

---

## 11. 目录结构

```
PHMAS/demo/
├── BASE-PLAN.MD           # 原始设计书
├── FINAL-PLAN.MD          # 本文件（辩论修正后的最终设计书）
├── pal/                   # 平台抽象层
│   ├── pal.h              # PAL 公共接口
│   ├── pal_win32.c        # Windows 实现
│   ├── pal_posix.c        # Linux/macOS 实现
│   └── pal_test.c         # PAL 单元测试
├── gc/                    # GC 引擎
│   ├── gc.h               # GC 公共接口
│   ├── gc_internal.h      # GC 内部结构
│   ├── gc.c               # 生命周期 + STW 协议
│   ├── gc_alloc.c         # 分配器 vtable + 三层路由
│   ├── gc_mark.c          # Mark 阶段
│   ├── gc_sweep.c         # Sweep 阶段
│   ├── gc_stats.c         # 统计收集
│   └── gc_test.c          # GC 单元测试
├── vm/                    # 虚拟机
│   ├── vm.h               # VM 公共接口
│   ├── vm.c               # 生命周期
│   ├── value.h            # Value 类型定义
│   ├── lexer.c            # 词法分析
│   ├── parser.c           # 语法分析 + 编译 emit
│   ├── compiler.h         # 编译器内部接口
│   ├── opcodes.h          # 操作码定义
│   ├── dispatch.c         # Dispatch Loop
│   ├── thread.c           # VM 线程管理
│   ├── natives.c          # 内置函数实现
│   ├── objects.c          # 对象布局 (String/Array/Map/Func/Upvalue)
│   └── error.c            # 错误/panic/回溯
├── tests/                 # 集成与验收测试
│   ├── test_runner.c      # 测试框架
│   ├── pal_tests.c        # PAL 集成测试
│   ├── gc_tests.c         # GC 集成测试
│   ├── vm_tests.c         # VM 基础测试
│   ├── concurrent_tests.c # 并发测试
│   ├── stress_tests.c     # GC 突变/压力测试
│   ├── acceptance_tests.c # Phase 5 验收测试
│   └── scripts/           # 测试用脚本文件
│       ├── base64.mas
│       ├── gc_cycle.mas
│       ├── closure.mas
│       └── ...
└── Makefile               # 构建系统
```

---

## 12. 关键风险与缓解措施

| 风险 | 影响 | 可能性 | 缓解措施 |
|:---|:---|:---|:---|
| PHMAS mmap strict-pairing 契约遗漏 | GC 泄漏物理页 | 中 | 每个 mmap 对象在 GC_Header 中存储原始长度；Sweep 时断言 (addr, len) 匹配 |
| Mark Stack 溢出（深层嵌套对象图） | GC 失败 / 栈溢出 | 中 | 预分配大 mark stack（1MB）；溢出回退到 pointer-reversal 算法 |
| macOS 无测试环境，代码级对齐不足 | macOS 编译/运行失败 | 高 | Phase 5 前获取 macOS 设备或 CI；至少确保编译通过 |
| Windows SRWLOCK 非递归导致死锁 | 多线程 VM 死锁 | 中 | Debug 断言的持有者检查；代码审查禁止重入路径 |
| 闭包上值分析的边界情况 | 编译器崩溃/泄漏 | 中 | 建立上值分析单元测试矩阵（嵌套闭包、共享上值、递归闭包） |

---

## 附录 A: 与 BASE-PLAN 的主要变更清单

| 章节 | BASE-PLAN | FINAL-PLAN | 变更原因 |
|:---|:---|:---|:---|
| 线程模型 | 纯绿线程 + OS 阻塞原语 | OS 线程 MVP，M:N 可选 | 避免架构死锁 |
| GC 对象追踪 | 侵入式单链表 | 页级 bitmap + 大对象表 | 缓存友好，O(live) 扫描 |
| GC_Header | `is_marked` 重复 | 统一 `size_and_flags` | 消除冗余 |
| ext_heap API | `alloc(size)` / `free(ptr)` | 完整 vtable (6 个方法) | 支持 malloc/mmap 双族 |
| 大对象 | 一律 malloc | ≥64KB 走 mmap | 利用 PHMAS 零元数据页 |
| STW 协议 | 标志位 + cond_wait | Generation Counter Barrier | 消除 TOCTOU |
| GC 触发 | 仅分配失败 | 双条件 + OOM 预警 | 主动 GC，降低暂停不可预测性 |
| GC/VM 接口 | 回调 (GC_ObjTracer) | 类型描述符注册表 | 真正解耦 |
| Mark Stack | 未提及 | 显式 Mark Stack + 溢出回退 | 防止递归爆栈 |
| 语言类型 | 缺 function 类型 | + function、闭包、上值 | 自洽性 |
| 字节码 | 完全未定义 | 完整 ISA (50+ opcodes) | 可实施性 |
| 终结器 | 无 | 终结器队列 + 两轮回收 | 资源安全性 |
| 字符串 | "Raw Bytes" | UTF-8 长度前缀+不可变 | 正确性与互操作性 |
| GC 统计 | 无 | 完整 GC_Stats | 可观测性 |
| 验收测试 | 1 个 (Base64) | 8 个场景 (GC 突变/循环/闭包/...) | 覆盖关键风险 |
| 实施计划 | 5 Phase，Phase 2 含无测试的 STW | 6 Phase，STW 移到有线程后 | 集成测试可行性 |
