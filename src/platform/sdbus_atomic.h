/* SDBus — 原子操作窄接口（spec 03 O1 port 位）
 *
 * 跨线程共享仅 3 个字：front(refcnt/epoch 在 buffer 内、front 在实例)。
 * 操作集按 spec 02 §5.4 的内存序规律收窄：
 *   指针读 acquire / epoch 读 acquire / refcnt 加 relaxed 减 release /
 *   发布点 release。
 *
 * 默认实现 = C11 stdatomic（任何 C11 平台可用且正确）。
 * 单核 MCU 降级（SDBUS_PLAT 单核形态）= volatile + 编译器屏障，
 * 属 O1 后置优化，占位不实现（多核误用 = 数据损坏，见 spec 03 §3）。 */
#ifndef SDBUS_ATOMIC_H
#define SDBUS_ATOMIC_H

#include <stdint.h>
#include <stdatomic.h>

typedef _Atomic uint32_t sdbus_a_u32;
typedef _Atomic(void*)  sdbus_a_ptr;   /* void* 语义，调用处显式转 */

static inline uint32_t sdbus_a_load_acq32(sdbus_a_u32* a)
{ return atomic_load_explicit(a, memory_order_acquire); }

static inline uint32_t sdbus_a_load_rlx32(sdbus_a_u32* a)
{ return atomic_load_explicit(a, memory_order_relaxed); }

static inline uint32_t sdbus_a_fetch_add_rlx32(sdbus_a_u32* a, uint32_t v)
{ return atomic_fetch_add_explicit(a, v, memory_order_relaxed); }

static inline uint32_t sdbus_a_fetch_sub_rel32(sdbus_a_u32* a, uint32_t v)
{ return atomic_fetch_sub_explicit(a, v, memory_order_release); }

static inline void sdbus_a_store_rel32(sdbus_a_u32* a, uint32_t v)
{ atomic_store_explicit(a, v, memory_order_release); }

static inline void sdbus_a_store_rlx32(sdbus_a_u32* a, uint32_t v)
{ atomic_store_explicit(a, v, memory_order_relaxed); }

/* 指针：front 读 acquire（pin 双校验）/ 发布 release（commit）/
 * 写线程惰性拷贝读 relaxed（与 commit 串行，仅取数据源） */
static inline void* sdbus_a_load_rlx_ptr(sdbus_a_ptr* a)
{ return atomic_load_explicit(a, memory_order_relaxed); }

static inline void* sdbus_a_load_acq_ptr(sdbus_a_ptr* a)
{ return atomic_load_explicit(a, memory_order_acquire); }

static inline void sdbus_a_store_rel_ptr(sdbus_a_ptr* a, void* v)
{ atomic_store_explicit(a, v, memory_order_release); }

static inline void sdbus_a_store_rlx_ptr(sdbus_a_ptr* a, void* v)
{ atomic_store_explicit(a, v, memory_order_relaxed); }

#endif /* SDBUS_ATOMIC_H */
