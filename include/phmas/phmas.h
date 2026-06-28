#ifndef PHMAS_H
#define PHMAS_H

#include <stddef.h>
#include <stdint.h>
#include "phmas_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================
 * PHMAS — 公有 API 头文件
 *
 * 使用者在自己的代码中仅需包含此文件。
 * phmas_t 为不透明句柄，内部结构参见 phmas_internal.h。
 * ============================================================ */

/* 不透明句柄 */
typedef struct phmas_heap phmas_t;

/* ----------------------------------------------------------
 * 平台代理结构 (用于注入 OS 接口)
 * 使用者按需填充。未使用的函数指针置 NULL。
 * ---------------------------------------------------------- */
typedef struct phmas_os_proxy_config {
    /* 标准 C */
    void*       (*_malloc)(size_t size);
    void*       (*_realloc)(void* ptr, size_t size);
    void        (*_free)(void* ptr);

    /* POSIX */
    void*       (*_mmap)(void* addr, size_t length, int prot, int flags,
                         int fd, int64_t offset);  /* M14: int64_t 兼容 LLP64 */
    void*       (*_mremap)(void* old_addr, size_t old_len, size_t new_len,
                           int flags);
    int         (*_munmap)(void* addr, size_t length);
    int         (*_madvise)(void* addr, size_t length, int advice);
    int         (*_mprotect)(void* addr, size_t len, int prot);

    /* Windows */
    void*       (*_VirtualAlloc)(void* lpAddr, size_t dwSize,
                                 uint32_t flAllocType, uint32_t flProtect);
    void*       (*_VirtualReAlloc)(void* lpAddr, size_t dwSize, uint32_t flType);
    int         (*_VirtualFree)(void* lpAddr, size_t dwSize, uint32_t dwFreeType);
    int         (*_VirtualProtect)(void* lpAddr, size_t dwSize,
                                   uint32_t flNewProtect, uint32_t* lpOldProtect);
    int         (*_VirtualLock)(void* lpAddr, size_t dwSize);
    int         (*_VirtualQuery)(const void* lpAddr, void* pInfo, size_t dwLen);
} phmas_os_proxy_config_t;

/* ----------------------------------------------------------
 * 生命周期
 * ---------------------------------------------------------- */

/**
 * phmas_init - 初始化堆实例 (L4: 零外部依赖)
 * @heap:       调用者预分配的 phmas_t 内存 (可在栈/静态区/堆)
 * @pool_base:  用户提供的内存池基址 (必须页对齐)
 * @pool_size:  内存池总大小 (字节)
 * @page_size:  基础页大小 (通常 4096); 若传 0 则默认 4096
 * @os_proxy:   平台代理接口; 若为 NULL 则使用内置默认实现
 * @return:     0=成功, -1=失败
 *
 * 设计铁律: phmas_t 由调用者分配，零外部内存依赖。
 * 内部控制块 arena_t 居于 pool_base 内，完全自举。
 *
 * 用法示例:
 *   phmas_t heap;  // 栈上分配
 *   phmas_init(&heap, pool, size, 4096, NULL);
 */
int phmas_init(phmas_t* heap, void* pool_base, size_t pool_size,
               size_t page_size, const phmas_os_proxy_config_t* os_proxy);

/**
 * phmas_create - 创建堆实例（兼容包装，内部调用 phmas_init + calloc）
 * @pool_base:  用户提供的内存池基址 (必须页对齐)
 * @pool_size:  内存池总大小 (字节)
 * @page_size:  基础页大小 (通常 4096); 若传 0 则默认 4096
 * @os_proxy:   平台代理接口; 若为 NULL 则使用内置默认实现
 * @return:     堆句柄 (calloc 分配)，失败返回 NULL
 *
 * 注意: 推荐使用 phmas_init() 实现零外部依赖。
 *       phmas_create 仅为兼容性保留，内部用 calloc 分配 phmas_t。
 */
phmas_t* phmas_create(void* pool_base, size_t pool_size, size_t page_size,
                      const phmas_os_proxy_config_t* os_proxy);

/**
 * phmas_destroy - 销毁堆实例
 * @heap: 堆句柄
 *
 * 若 heap 由 phmas_init 初始化: 仅清零元数据，不释放 heap 本身。
 * 若 heap 由 phmas_create 创建: 清零后 free(heap)。
 * 调用者仍需自行释放 pool_base 指向的底层内存。
 */
void phmas_destroy(phmas_t* heap);

/* ----------------------------------------------------------
 * 核心内存操作
 * ---------------------------------------------------------- */

/**
 * phmas_malloc - 分配 size 字节，返回 MAX_ALIGN(16B) 对齐地址
 * @heap: 堆句柄
 * @size: 请求字节数 (0 返回 NULL)
 */
void* phmas_malloc(phmas_t* heap, size_t size);

/**
 * phmas_free - 释放 phmas_malloc 返回的指针
 * @heap: 堆句柄
 * @ptr:  由 phmas_malloc 分配的指针 (NULL 则无操作)
 *
 * 警告: 传入 mmap 区指针行为未定义。
 */
void phmas_free(phmas_t* heap, void* ptr);

/**
 * phmas_calloc - 分配并清零 nmemb × size 字节 (F1)
 * @heap:   堆句柄
 * @nmemb:  元素个数
 * @size:   每个元素大小
 * @return: 16B 对齐零填充地址，溢出或 OOM 返回 NULL
 */
void* phmas_calloc(phmas_t* heap, size_t nmemb, size_t size);

/**
 * phmas_aligned_alloc - 分配对齐内存 (F2)
 * @heap:      堆句柄
 * @alignment: 对齐要求 (必须是 2 的幂且 ≥ 16)
 * @size:      请求字节数
 * @return:    按 alignment 对齐的地址，失败返回 NULL
 *
 * 用于 SIMD (64B) / cache line (128B) 等场景。
 * alignment < 16 时自动提升为 16。
 */
void* phmas_aligned_alloc(phmas_t* heap, size_t alignment, size_t size);

/**
 * phmas_realloc - 调整 phmas_malloc 分配的内存块大小
 * @heap:     堆句柄
 * @ptr:      原指针 (NULL 等同于 phmas_malloc)
 * @new_size: 新大小 (0 等同于 phmas_free)
 *
 * 严禁传入 mmap 指针，否则返回 NULL。
 */
void* phmas_realloc(phmas_t* heap, void* ptr, size_t new_size);

/**
 * phmas_mmap - 分配页对齐纯净内存
 * @heap:   堆句柄
 * @addr:   建议/固定地址 (NULL 则自动分配; 非 NULL 则尝试在指定地址分配，
 *           addr 必须在池内 mmap 区域且页对齐，类似 MAP_FIXED)
 * @length: 请求字节数 (向上取整到页)
 * @prot:   保护标志 (PHMAS_PROT_READ|PHMAS_PROT_WRITE 等)
 * @flags:  预留
 * @fd:     预留 (本项目不支持文件映射)
 * @offset: 预留
 *
 * 返回页对齐地址。已分配页内零字节管理元数据。
 * 碰撞且渗透失败返回 NULL。
 * 指定 addr 时若地址不可用(已分配/未对齐/越界)返回 NULL。
 */
void* phmas_mmap(phmas_t* heap, void* addr, size_t length, int prot, int flags,
                 int fd, int64_t offset);  /* M14: int64_t 兼容 LLP64 */

/**
 * phmas_munmap - 释放 phmas_mmap 分配的区域
 * @heap:   堆句柄
 * @addr:   mmap 返回的地址
 * @length: 必须与 mmap 时的 length 完全一致
 *
 * [严格配对契约] 调用者须保证 addr+length 与 mmap 时完全一致。
 * 拆分释放将导致空闲链表断裂。
 */
int phmas_munmap(phmas_t* heap, void* addr, size_t length);

/**
 * phmas_mremap - 调整 mmap 区域大小
 * @heap:     堆句柄
 * @old_addr: 原地址
 * @old_len:  原长度
 * @new_len:  新长度
 * @flags:    PHMAS_MREMAP_MAYMOVE 等
 *
 * 无法原地扩展且未设 MAYMOVE 时返回 NULL。
 */
void* phmas_mremap(phmas_t* heap, void* old_addr, size_t old_len,
                   size_t new_len, int flags);

/* ----------------------------------------------------------
 * 辅助 / 诊断
 * ---------------------------------------------------------- */

/**
 * phmas_set_oom_callback - 设置 OOM 预警回调
 */
void phmas_set_oom_callback(phmas_t* heap,
    void (*callback)(phmas_t* heap, size_t remaining_gap, const char* reason));

/**
 * phmas_usable_size - 返回实际可用空间 (近似值)
 *   仅对 malloc 指针有效
 */
size_t phmas_usable_size(phmas_t* heap, void* ptr);

/**
 * phmas_stats - 获取堆统计信息
 */
typedef struct {
    size_t pool_size;
    size_t malloc_used;     /* malloc 侧已占用 (近似) */
    size_t mmap_used;       /* mmap 侧已占用 (近似) */
    size_t free_gap;        /* 中间空闲区间 */
    uint32_t steal_failures;
} phmas_stats_t;

void phmas_stats(phmas_t* heap, phmas_stats_t* out);

/**
 * phmas_get_last_error - 获取最后一次错误码 (L6 修复)
 * @heap: 堆句柄
 * @return: 错误码 (0=无错误, 1=OOM, 2=非法参数, 3=池未初始化, 4=边界死锁)
 */
int phmas_get_last_error(phmas_t* heap);

#ifdef __cplusplus
}
#endif

#endif /* PHMAS_H */
