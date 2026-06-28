#ifndef PHMAS_TEST_COMMON_H
#define PHMAS_TEST_COMMON_H
/* ============================================================
 * PHMAS — 跨平台测试公共头文件
 *
 * 提供:
 *   - 统一的断言宏 (CHECK / PASS / FAIL)
 *   - 平台自适应内存池创建/销毁
 *   - 线程创建/等待封装
 * ============================================================ */

/* 特性宏必须在所有系统头文件之前 */
#if defined(__linux__)
  #define _GNU_SOURCE
#elif defined(__APPLE__) && defined(__MACH__)
  #define _DARWIN_C_SOURCE
#endif

#include "phmas/phmas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ============================================================
 * 平台判定
 * ============================================================ */
#if defined(_WIN32) || defined(_WIN64)
  #define PHMAS_TEST_WINDOWS 1
  #include <windows.h>
#elif defined(__linux__)
  #define PHMAS_TEST_LINUX 1
  #include <sys/mman.h>
  #ifndef MAP_ANONYMOUS
    #define MAP_ANONYMOUS MAP_ANON
  #endif
#elif defined(__APPLE__) && defined(__MACH__)
  #define PHMAS_TEST_MACOS 1
  #include <sys/mman.h>
  #ifndef MAP_ANONYMOUS
    #define MAP_ANONYMOUS MAP_ANON
  #endif
#else
  #define PHMAS_TEST_GENERIC 1
#endif

/* ============================================================
 * 测试断言宏
 * ============================================================ */
static int g_test_failures = 0;
static const char* g_test_name = "";

#define TEST(name) \
    do { g_test_name = name; printf("  %-45s ", name); fflush(stdout); } while(0)

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("FAIL: %s\n", msg); \
        g_test_failures++; \
        return; \
    } \
} while(0)

#define PASS() printf("PASS\n")

/* TESTS_MAIN: 调用一组测试函数的便捷入口。
   用法: TESTS_MAIN(test1(); test2(); test3();) */
#define TESTS_MAIN(...) \
    int main(void) { \
        printf("=== PHMAS Test Suite ===\n\n"); \
        g_test_failures = 0; \
        __VA_ARGS__ \
        printf("\n=== Results: %d failures ===\n", g_test_failures); \
        return g_test_failures ? 1 : 0; \
    }

/* ============================================================
 * 平台自适应内存池
 *
 * test_pool_t 捆绑池地址与堆句柄，支持:
 *   - Windows: VirtualAlloc (支持真实 MEM_RESET decommit)
 *   - Linux:   mmap (支持真实 MADV_DONTNEED decommit)
 *   - macOS:   mmap + MAP_ANON
 *   - Generic: malloc (decommit 为 no-op)
 * ============================================================ */
typedef struct {
    phmas_t* heap;
    void*    pool_base;
    size_t   pool_size;
} test_pool_t;

/* 前向声明 */
static inline void test_pool_destroy(test_pool_t* tp);

/* 创建池 (页大小 4096, 零 OS proxy → 使用内置默认) */
static inline int test_pool_create(test_pool_t* tp, size_t size_mb) {
    size_t sz = size_mb * 1024 * 1024;
    memset(tp, 0, sizeof(*tp));

#if defined(PHMAS_TEST_WINDOWS)
    tp->pool_base = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!tp->pool_base) return 0;
#elif defined(PHMAS_TEST_LINUX) || defined(PHMAS_TEST_MACOS)
    tp->pool_base = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tp->pool_base == MAP_FAILED) { tp->pool_base = NULL; return 0; }
#else
    /* Generic: 用 calloc 获取零初始化内存 */
    tp->pool_base = calloc(1, sz);
    if (!tp->pool_base) return 0;
#endif

    tp->pool_size = sz;
    tp->heap = phmas_create(tp->pool_base, sz, 4096, NULL);
    if (!tp->heap) {
        test_pool_destroy(tp);
        return 0;
    }
    return 1;
}

static inline void test_pool_destroy(test_pool_t* tp) {
    if (tp->heap) {
        phmas_destroy(tp->heap);
        tp->heap = NULL;
    }
    if (tp->pool_base) {
#if defined(PHMAS_TEST_WINDOWS)
        VirtualFree(tp->pool_base, 0, MEM_RELEASE);
#elif defined(PHMAS_TEST_LINUX) || defined(PHMAS_TEST_MACOS)
        munmap(tp->pool_base, tp->pool_size);
#else
        free(tp->pool_base);
#endif
        tp->pool_base = NULL;
    }
}

/* 铁律: 池必须来自平台原生分配 (VirtualAlloc / mmap)。
   malloc 来源的内存池严格禁止 —— 无法支持真实的物理页解绑。 */

/* ============================================================
 * 跨平台线程封装
 * ============================================================ */
#if defined(PHMAS_TEST_WINDOWS)
  #define THREAD_FUNC DWORD WINAPI
  #define THREAD_RET return 0
  typedef HANDLE test_thread_t;
  #define test_thread_create(th, fn, arg) \
      ((*(th) = CreateThread(NULL, 0, fn, arg, 0, NULL)) != NULL)
  #define test_thread_join(th) do { \
      WaitForSingleObject(th, INFINITE); CloseHandle(th); \
  } while(0)
#else
  #include <pthread.h>
  #define THREAD_FUNC void*
  #define THREAD_RET return NULL
  typedef pthread_t test_thread_t;
  #define test_thread_create(th, fn, arg) \
      (pthread_create(th, NULL, fn, arg) == 0)
  #define test_thread_join(th) pthread_join(th, NULL)
#endif

#endif /* PHMAS_TEST_COMMON_H */
