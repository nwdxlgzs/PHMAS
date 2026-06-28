# PHMAS API 接口使用指南

## 目录

1. [生命周期](#1-生命周期)
2. [核心内存操作](#2-核心内存操作)
3. [诊断与辅助](#3-诊断与辅助)
4. [完整示例](#4-完整示例)
5. [API 契约与约束](#5-api-契约与约束)
6. [错误码参考](#6-错误码参考)

---

## 1. 生命周期

### phmas_init — 初始化堆实例 (零外部依赖)

```c
int phmas_init(phmas_t* heap, void* pool_base, size_t pool_size,
               size_t page_size, const phmas_os_proxy_config_t* os_proxy);
```

**说明**: `phmas_t` 由调用者预分配（栈/静态区/堆均可）。内部控制块 `arena_t` 居于 `pool_base` 内，完全自举，零外部内存依赖。

**参数**:
| 参数 | 说明 |
|------|------|
| `heap` | 调用者预分配的 `phmas_t` 内存 |
| `pool_base` | 内存池基址，必须页对齐 |
| `pool_size` | 内存池总大小，至少 12 KB |
| `page_size` | 基础页大小（通常 4096），传 0 默认 4096 |
| `os_proxy` | 平台代理接口，传 NULL 使用内置默认 |

**返回值**: 成功 0，失败 -1。

**示例**:
```c
phmas_t heap;
uint8_t pool[64 * 1024 * 1024] __attribute__((aligned(4096)));
if (phmas_init(&heap, pool, sizeof(pool), 4096, NULL) != 0) {
    // 初始化失败
}
// ... 使用 ...
phmas_destroy(&heap);  // 仅清零元数据，不释放 heap 本身
```

### phmas_create — 创建堆实例（兼容包装）

```c
phmas_t* phmas_create(void* pool_base, size_t pool_size, size_t page_size,
                      const phmas_os_proxy_config_t* os_proxy);
```

**说明**: 内部调用 `calloc` + `phmas_init`，返回堆句柄。推荐使用 `phmas_init` 实现零外部依赖。

**返回值**: 成功返回句柄，失败返回 NULL。

### phmas_destroy — 销毁堆实例

```c
void phmas_destroy(phmas_t* heap);
```

**说明**:
- 若 heap 由 `phmas_init` 初始化: 仅清零元数据，不释放 heap 本身
- 若 heap 由 `phmas_create` 创建: 清零后 `free(heap)`
- 调用者仍需自行释放 `pool_base` 指向的底层内存

---

## 2. 核心内存操作

### phmas_malloc — 分配内存

```c
void* phmas_malloc(phmas_t* heap, size_t size);
```

**说明**: 分配 `size` 字节，返回 16 字节对齐地址。

**行为**:
- `size == 0` 返回 NULL
- `size` 超过 `SIZE_MAX - 15` 返回 NULL (OOM)
- 小对象 (< 2048 字节) 走 Slab 快速路径
- 大对象 (≥ 2048 字节) 走 Large chunk 路径

**示例**:
```c
void* buf = phmas_malloc(heap, 1024);
if (!buf) {
    int err = phmas_get_last_error(heap);
    fprintf(stderr, "malloc failed: %d\n", err);
}
memset(buf, 0, 1024);
```

### phmas_free — 释放内存

```c
void phmas_free(phmas_t* heap, void* ptr);
```

**说明**: 释放 `phmas_malloc` 返回的指针。

**约束**:
- `ptr == NULL` 时无操作
- **严禁**传入 `phmas_mmap` 返回的指针，行为未定义

### phmas_realloc — 调整内存块大小

```c
void* phmas_realloc(phmas_t* heap, void* ptr, size_t new_size);
```

**说明**: 调整 `phmas_malloc` 分配的内存块大小。

**行为**:
| 调用 | 等价 |
|------|------|
| `realloc(heap, NULL, sz)` | `malloc(heap, sz)` |
| `realloc(heap, ptr, 0)` | `free(heap, ptr)` 返回 NULL |
| `realloc(heap, mmap_ptr, sz)` | 返回 NULL（严禁） |

**示例**:
```c
void* buf = phmas_malloc(heap, 64);
// ... 使用 ...
buf = phmas_realloc(heap, buf, 256);  // 扩大到 256 字节
```

### phmas_mmap — 分配页对齐内存

```c
void* phmas_mmap(phmas_t* heap, void* addr, size_t length,
                 int prot, int flags, int fd, int64_t offset);
```

**说明**: 分配 `length` 字节的页对齐纯净内存。已分配页内零字节管理元数据。

**参数**:
| 参数 | 说明 |
|------|------|
| `addr` | NULL=自动分配；非NULL=固定地址（需页对齐、在池内mmap区域、目标范围空闲） |
| `length` | 请求字节数，向上取整到页 |
| `prot` | 保护标志：`PHMAS_PROT_NONE`, `PHMAS_PROT_READ`, `PHMAS_PROT_WRITE`, `PHMAS_PROT_RW` |
| `flags` | 预留（传 0） |
| `fd` / `offset` | 预留（本项目不支持文件映射，传 0） |

**返回值**: 页对齐地址，失败返回 NULL。

**约束**:
- 碰撞且渗透协议失败时返回 NULL
- 指定 `addr` 时若地址不可用返回 NULL

**示例**:
```c
// 自动分配 2MB 大页
void* huge = phmas_mmap(heap, NULL, 2 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);

// 固定地址分配
void* fixed = phmas_mmap(heap, target_addr, 4096, PHMAS_PROT_RW, 0, 0, 0);
```

### phmas_munmap — 释放 mmap 区域

```c
int phmas_munmap(phmas_t* heap, void* addr, size_t length);
```

**说明**: 释放 `phmas_mmap` 分配的区域。

**严格配对契约**:
系统不记录分配时的 `length`（追求已分配页 0 元数据）。调用者必须保证 `addr` 和 `length` 与 `mmap` 时完全一致。拆分释放将导致空闲链表断裂。

**返回值**: 成功 0，失败 -1。

### phmas_mremap — 调整 mmap 区域大小

```c
void* phmas_mremap(phmas_t* heap, void* old_addr, size_t old_len,
                   size_t new_len, int flags);
```

**说明**: 调整 `phmas_mmap` 分配的区域大小。

**flags**:
| 值 | 说明 |
|----|------|
| `0` | 仅原地扩展/收缩 |
| `PHMAS_MREMAP_MAYMOVE` | 允许分配新区域并拷贝数据 |

**返回值**: 成功返回地址（可能与 `old_addr` 相同），失败返回 NULL。

---

## 3. 诊断与辅助

### phmas_get_last_error — 获取最后一次错误

```c
int phmas_get_last_error(phmas_t* heap);
```

**返回值**: 错误码（见 [错误码参考](#6-错误码参考)）。

### phmas_usable_size — 获取实际可用空间

```c
size_t phmas_usable_size(phmas_t* heap, void* ptr);
```

**说明**: 返回 `ptr` 指向的内存块实际可用大小（近似值）。仅对 `malloc` 指针有效，mmap 指针返回 0。

### phmas_stats — 获取堆统计信息

```c
void phmas_stats(phmas_t* heap, phmas_stats_t* out);
```

```c
typedef struct {
    size_t pool_size;        // 池总大小
    size_t malloc_used;      // malloc 侧已占用 (近似)
    size_t mmap_used;        // mmap 侧已占用 (近似)
    size_t free_gap;         // 中间空闲区间
    uint32_t steal_failures; // 渗透失败计数
} phmas_stats_t;
```

### phmas_set_oom_callback — 设置 OOM 预警回调

```c
void phmas_set_oom_callback(phmas_t* heap,
    void (*callback)(phmas_t* heap, size_t remaining_gap, const char* reason));
```

**说明**: 当渗透协议连续失败达到阈值时触发回调。

---

## 4. 完整示例

```c
#include "phmas/phmas.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
  #include <windows.h>
  #define ALLOC_POOL(sz) VirtualAlloc(NULL, sz, MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE)
  #define FREE_POOL(p)   VirtualFree(p, 0, MEM_RELEASE)
#else
  #include <sys/mman.h>
  #define ALLOC_POOL(sz) mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
  #define FREE_POOL(p)   munmap(p, pool_size)
#endif

static size_t pool_size;  // 全局记录以便释放

static void oom_warn(phmas_t* h, size_t gap, const char* reason) {
    fprintf(stderr, "OOM warning: %s (gap=%zu bytes)\n", reason, gap);
}

int main() {
    pool_size = 128 * 1024 * 1024;  // 128 MB

    // 1. 分配内存池
    void* pool = ALLOC_POOL(pool_size);
    if (!pool) { fprintf(stderr, "pool alloc failed\n"); return 1; }

    // 2. 创建堆
    phmas_t* heap = phmas_create(pool, pool_size, 4096, NULL);
    phmas_set_oom_callback(heap, oom_warn);

    // 3. 小对象分配 (Slab 路径)
    void* a = phmas_malloc(heap, 16);
    void* b = phmas_malloc(heap, 64);
    void* c = phmas_malloc(heap, 1024);
    memset(a, 0xAB, 16); memset(b, 0xCD, 64); memset(c, 0xEF, 1024);

    // 4. realloc
    b = phmas_realloc(heap, b, 256);
    memset((char*)b + 64, 0xBB, 192);

    // 5. 大对象分配 (Large 路径)
    void* large = phmas_malloc(heap, 8192);
    memset(large, 0x55, 8192);

    // 6. mmap 分配 (页对齐, 零元数据)
    void* mm = phmas_mmap(heap, NULL, 2 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    memset(mm, 0xAA, 2 * 1024 * 1024);

    // 7. 释放
    phmas_free(heap, a);
    phmas_free(heap, b);
    phmas_free(heap, c);
    phmas_free(heap, large);
    phmas_munmap(heap, mm, 2 * 1024 * 1024);

    // 8. 统计
    phmas_stats_t stats;
    phmas_stats(heap, &stats);
    printf("malloc_used=%zu mmap_used=%zu free_gap=%zu\n",
           stats.malloc_used, stats.mmap_used, stats.free_gap);

    // 9. 销毁
    phmas_destroy(heap);
    FREE_POOL(pool);
    return 0;
}
```

---

## 5. API 契约与约束

| API | 关键约束 |
|-----|---------|
| `phmas_malloc` | 返回 16 字节对齐。`size==0` 返回 NULL |
| `phmas_free` | 仅接受 `malloc` 指针。传入 mmap 指针行为未定义 |
| `phmas_realloc` | 严禁传入 mmap 指针，否则返回 NULL |
| `phmas_mmap` | 返回页对齐地址。碰撞且渗透失败返回 NULL |
| `phmas_munmap` | **严格配对**：`addr`+`length` 必须与 `mmap` 时完全一致 |
| `phmas_mremap` | 不可原地扩展且未设 `MAYMOVE` 时返回 NULL |

---

## 6. 错误码参考

| 宏 | 值 | 说明 |
|----|-----|------|
| `PHMAS_ERROR_NONE` | 0 | 无错误 |
| `PHMAS_ERROR_OOM` | 1 | 内存耗尽 |
| `PHMAS_ERROR_INVALID_PARAM` | 2 | 非法参数 |
| `PHMAS_ERROR_POOL_UNINIT` | 3 | 池未初始化 |
| `PHMAS_ERROR_STEAL_DEADLOCK` | 4 | 渗透协议死锁 |
