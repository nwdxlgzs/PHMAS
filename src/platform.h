#ifndef PHMAS_PLATFORM_H
#define PHMAS_PLATFORM_H

#include "phmas_config.h"
#include <stddef.h>
#include <stdint.h>

/* ============================================================
 * PHMAS — 平台抽象层
 *
 * 封装 OS 特定的内存操作，使核心分配器代码平台无关。
 * ============================================================ */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 平台判定 ---- */
#if defined(_WIN32) || defined(_WIN64)
  #define PHMAS_PLATFORM_WINDOWS 1
#elif defined(__linux__)
  #define PHMAS_PLATFORM_LINUX 1
#elif defined(__APPLE__) && defined(__MACH__)
  #define PHMAS_PLATFORM_MACOS 1
#else
  #define PHMAS_PLATFORM_GENERIC 1
#endif

/* ---- 平台操作集 ---- */
typedef struct {
    /* 内存分配/释放 (用于池创建) */
    void* (*alloc)(size_t size);
    void  (*dealloc)(void* ptr, size_t size);

    /* 物理页提交/解绑 */
    int   (*commit)(void* addr, size_t size);     /* 确保物理页存在 */
    int   (*decommit)(void* addr, size_t size);   /* 释放物理页，保留虚拟地址 */
    int   (*protect)(void* addr, size_t size, int prot);

    /* 提示 */
    int   (*dont_need)(void* addr, size_t size);  /* MADV_DONTNEED 等效 */
} phmas_platform_ops_t;

/**
 * phmas_platform_detect - 获取当前平台操作集
 *
 * 返回静态操作集指针，按需绑定 OS 特定实现。
 * 各平台 .c 文件提供实现。
 */
const phmas_platform_ops_t* phmas_platform_detect(void);

#ifdef __cplusplus
}
#endif

#endif /* PHMAS_PLATFORM_H */
