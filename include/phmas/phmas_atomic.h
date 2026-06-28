/* ============================================================
 * PHMAS — 跨平台原子操作封装 (K2)
 *
 * GCC/Clang: 使用 __atomic_* 内建函数 (显式 memory order)
 * MSVC: 使用 Interlocked* API
 * 其他: 回退到 C11 stdatomic
 *
 * 目的: 消除 MinGW C11 _Atomic 实现质量的疑虑。
 * ============================================================ */
#ifndef PHMAS_ATOMIC_H
#define PHMAS_ATOMIC_H

#include "phmas_config.h"

#if defined(__GNUC__) || defined(__clang__)
  /* GCC/Clang __atomic 内建函数 (GCC 4.7+, 极其成熟) */

  #define phmas_atomic_load(p) \
      __atomic_load_n((p), __ATOMIC_SEQ_CST)
  #define phmas_atomic_store(p, v) \
      __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
  #define phmas_atomic_fetch_add(p, v) \
      __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
  #define phmas_atomic_fetch_sub(p, v) \
      __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
  #define phmas_atomic_fetch_and(p, v) \
      __atomic_fetch_and((p), (v), __ATOMIC_SEQ_CST)
  #define phmas_atomic_cas_weak(p, exp, des) \
      __atomic_compare_exchange_n((p), (exp), (des), 1, \
          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
  #define phmas_atomic_cas_strong(p, exp, des) \
      __atomic_compare_exchange_n((p), (exp), (des), 0, \
          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
  #define phmas_atomic_init(p, v) \
      __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
  #define phmas_atomic_thread_fence(o) \
      __atomic_thread_fence(__ATOMIC_SEQ_CST)

  /* 类型: 去掉 _Atomic 限定符，由 __atomic_* 保证原子性 */
  #define PHMAS_ATOMIC(t)  t

#elif defined(_MSC_VER)
  /* MSVC Interlocked API
   * C5 修复: 使用 sizeof 分发 32/64 位操作。
   * 原代码全部 Interlocked*64 → 对 uint32_t/uint16_t/bool 字段
   * 读写相邻 4 字节 → ticket lock 损坏、steal_failures 损坏等。
   *
   * 辅助宏: 根据指针所指类型大小选择 32 或 64 位 Interlocked 变体。
   * 不支持 8/16 位类型 (phmas 不使用 8/16 位原子)。
   */
  #include <windows.h>
  #include <intrin.h>

  /* ---- 内部辅助: 按 sizeof 分发 ---- */
  #define _PHMAS_MSVC_IL_LOAD(p) \
      ((sizeof(*(p)) == 8) ? (__typeof__(*(p)))_InterlockedOr64((volatile LONG64*)(p), 0) \
                           : (__typeof__(*(p)))_InterlockedOr((volatile LONG*)(p), 0))
  #define _PHMAS_MSVC_IL_STORE(p, v) do { \
      if (sizeof(*(p)) == 8) _InterlockedExchange64((volatile LONG64*)(p), (LONG64)(v)); \
      else _InterlockedExchange((volatile LONG*)(p), (LONG)(v)); \
  } while(0)
  #define _PHMAS_MSVC_IL_FETCH_ADD(p, v) \
      ((sizeof(*(p)) == 8) ? (__typeof__(*(p)))_InterlockedExchangeAdd64((volatile LONG64*)(p), (LONG64)(v)) \
                           : (__typeof__(*(p)))_InterlockedExchangeAdd((volatile LONG*)(p), (LONG)(v)))
  #define _PHMAS_MSVC_IL_CAS(p, exp, des) \
      ((sizeof(*(p)) == 8) \
          ? (_InterlockedCompareExchange64((volatile LONG64*)(p), (LONG64)(des), (LONG64)(*(exp))) == (LONG64)(*(exp)) \
                ? 1 : (*(exp) = (__typeof__(*(exp)))_InterlockedCompareExchange64((volatile LONG64*)(p), 0, 0), 0)) \
          : (_InterlockedCompareExchange((volatile LONG*)(p), (LONG)(des), (LONG)(*(exp))) == (LONG)(*(exp)) \
                ? 1 : (*(exp) = (__typeof__(*(exp)))_InterlockedCompareExchange((volatile LONG*)(p), 0, 0), 0)))

  #define phmas_atomic_load(p)       _PHMAS_MSVC_IL_LOAD(p)
  #define phmas_atomic_store(p, v)   _PHMAS_MSVC_IL_STORE(p, v)
  #define phmas_atomic_fetch_add(p, v) _PHMAS_MSVC_IL_FETCH_ADD(p, v)
  #define phmas_atomic_fetch_sub(p, v) _PHMAS_MSVC_IL_FETCH_ADD(p, -(v))
  /* L1 修复: 添加 MSVC fetch_and (按 sizeof 分发 32/64-bit InterlockedAnd) */
  #define _PHMAS_MSVC_IL_FETCH_AND(p, v) \
      ((sizeof(*(p)) == 8) ? (__typeof__(*(p)))_InterlockedAnd64((volatile LONG64*)(p), (LONG64)(v)) \
                           : (__typeof__(*(p)))_InterlockedAnd((volatile LONG*)(p), (LONG)(v)))
  #define phmas_atomic_fetch_and(p, v) _PHMAS_MSVC_IL_FETCH_AND(p, v)
  #define phmas_atomic_cas_weak(p, exp, des)  _PHMAS_MSVC_IL_CAS(p, exp, des)
  #define phmas_atomic_cas_strong(p, exp, des) _PHMAS_MSVC_IL_CAS(p, exp, des)
  #define phmas_atomic_thread_fence(o)  MemoryBarrier()
  #define phmas_atomic_init(p, v)    (*(p) = (v))
  #define PHMAS_ATOMIC(t)  t

#else
  /* C5 修复: 回退到 C11 stdatomic。
     使用 atomic_*_explicit 避免与下方便捷宏重名 (防止无限递归)。
     PHMAS_ATOMIC(t) = _Atomic t (保持 C11 原生 _Atomic 限定符)。 */
  #include <stdatomic.h>
  #define phmas_atomic_load(p) \
      atomic_load_explicit(p, memory_order_seq_cst)
  #define phmas_atomic_store(p, v) \
      atomic_store_explicit(p, v, memory_order_seq_cst)
  #define phmas_atomic_fetch_add(p, v) \
      atomic_fetch_add_explicit(p, v, memory_order_seq_cst)
  #define phmas_atomic_fetch_sub(p, v) \
      atomic_fetch_sub_explicit(p, v, memory_order_seq_cst)
  #define phmas_atomic_fetch_and(p, v) \
      atomic_fetch_and_explicit(p, v, memory_order_seq_cst)
  #define phmas_atomic_cas_weak(p, exp, des) \
      atomic_compare_exchange_weak_explicit(p, exp, des, \
          memory_order_seq_cst, memory_order_seq_cst)
  #define phmas_atomic_cas_strong(p, exp, des) \
      atomic_compare_exchange_strong_explicit(p, exp, des, \
          memory_order_seq_cst, memory_order_seq_cst)
  #define phmas_atomic_init(p, v)    atomic_init(p, v)
  #define phmas_atomic_thread_fence(o) \
      atomic_thread_fence(o)
  #define PHMAS_ATOMIC(t)  _Atomic t
#endif

/* ---- 便捷宏 (取代 stdatomic.h 的 atomic_*) ----
   C5 修复: 仅 GCC/MSVC 路径需要覆盖 (它们消除了 _Atomic 限定符)。
   C11 回退路径保留原生 _Atomic → atomic_* 由 <stdatomic.h> 提供。 */
#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)
  #undef atomic_load
  #undef atomic_store
  #undef atomic_fetch_add
  #undef atomic_fetch_sub
  #undef atomic_fetch_and
  #undef atomic_compare_exchange_weak
  #undef atomic_compare_exchange_strong
  #undef atomic_init
  #undef atomic_thread_fence

  #define atomic_load(p)                      phmas_atomic_load(p)
  #define atomic_store(p, v)                  phmas_atomic_store(p, v)
  #define atomic_fetch_add(p, v)              phmas_atomic_fetch_add(p, v)
  #define atomic_fetch_sub(p, v)              phmas_atomic_fetch_sub(p, v)
  #define atomic_fetch_and(p, v)              phmas_atomic_fetch_and(p, v)
  #define atomic_compare_exchange_weak(p, e, d)  phmas_atomic_cas_weak(p, e, d)
  #define atomic_compare_exchange_strong(p, e, d) phmas_atomic_cas_strong(p, e, d)
  #define atomic_init(p, v)                   phmas_atomic_init(p, v)
  /* M16 修复: atomic_thread_fence 保留 order 参数，不再静默丢弃 */
  #define atomic_thread_fence(o)              phmas_atomic_thread_fence(o)
#endif
/* _Atomic 是 C11 关键字不可 redefine，GCC/MSVC 路径已通过 PHMAS_ATOMIC(t)=t 消除 */

#endif /* PHMAS_ATOMIC_H */
