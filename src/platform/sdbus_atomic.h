/* SDBus — 原子操作窄接口（spec 03 O1 port 位）
 *
 * 跨线程共享仅 3 个字：front(refcnt/epoch 在 buffer 内、front 在实例)。
 * 操作集按 spec 02 §5.4 的内存序规律收窄：
 *   指针读 acquire / epoch 读 acquire / refcnt 加 relaxed 减 release /
 *   发布点 release。
 *
 * 两种实现（编译期二选一，spec 03 §1 不做运行时探测）：
 *   默认            = C11 stdatomic（任何 C11 平台可用且正确）；
 *   SDBUS_PORT_SINGLE_CORE = 单核降级（spec 03 O1 / §5）：
 *     load/store = volatile 访问 + 编译器屏障（单核对自身访存天然
 *     程序序，唯一需要挡住的是编译器重排）；
 *     RMW（refcnt 加减）= 临界区内读改写 —— 线程态读者与 ISR 读者
 *     可能同时 pin，裸 ++ 会丢更新。临界区默认 Cortex-M PRIMASK，
 *     其他单核目标由 port 定义 SDBUS_PLAT_CRIT_ENTER/EXIT。
 *   ⚠️ 多核上启用单核形态 = 数据损坏。该宏是使用方的显式声明，
 *   不自动探测（spec 03 §5）。 */
#ifndef SDBUS_ATOMIC_H
#define SDBUS_ATOMIC_H

#include <stdint.h>

#if defined(SDBUS_PORT_SINGLE_CORE) && SDBUS_PORT_SINGLE_CORE

typedef volatile uint32_t sdbus_a_u32;
typedef void* volatile    sdbus_a_ptr;

#define SDBUS_A_CBAR() __asm__ __volatile__("" ::: "memory")

#if !defined(SDBUS_PLAT_CRIT_ENTER)
#  if defined(__ARM_ARCH_PROFILE) && __ARM_ARCH_PROFILE == 'M'
     /* 保存并关中断；嵌套安全（恢复原 PRIMASK 而非无条件开中断） */
#    define SDBUS_PLAT_CRIT_ENTER(s) \
         __asm__ __volatile__("mrs %0, primask\n\tcpsid i" \
                              : "=r"(s) :: "memory")
#    define SDBUS_PLAT_CRIT_EXIT(s) \
         __asm__ __volatile__("msr primask, %0" :: "r"(s) : "memory")
#  elif defined(__unix__)
     /* 宿主等价构建：单线程用例无抢占源，屏障即足够 */
#    define SDBUS_PLAT_CRIT_ENTER(s) do { (s) = 0; SDBUS_A_CBAR(); } while (0)
#    define SDBUS_PLAT_CRIT_EXIT(s)  do { (void)(s); SDBUS_A_CBAR(); } while (0)
#  else
#    error "SDBUS_PORT_SINGLE_CORE: define SDBUS_PLAT_CRIT_ENTER/EXIT for this target"
#  endif
#endif

static inline void sdbus_a_init32(sdbus_a_u32* a, uint32_t v) { *a = v; }

static inline uint32_t sdbus_a_load_acq32(sdbus_a_u32* a)
{ uint32_t v = *a; SDBUS_A_CBAR(); return v; }

static inline uint32_t sdbus_a_load_rlx32(sdbus_a_u32* a) { return *a; }

static inline uint32_t sdbus_a_fetch_add_rlx32(sdbus_a_u32* a, uint32_t v)
{
    uint32_t s, old;
    SDBUS_PLAT_CRIT_ENTER(s);
    old = *a; *a = old + v;
    SDBUS_PLAT_CRIT_EXIT(s);
    return old;
}

static inline uint32_t sdbus_a_fetch_sub_rel32(sdbus_a_u32* a, uint32_t v)
{
    uint32_t s, old;
    SDBUS_PLAT_CRIT_ENTER(s);
    old = *a; *a = old - v;
    SDBUS_PLAT_CRIT_EXIT(s);
    return old;
}

static inline void sdbus_a_store_rel32(sdbus_a_u32* a, uint32_t v)
{ SDBUS_A_CBAR(); *a = v; }

static inline void sdbus_a_store_rlx32(sdbus_a_u32* a, uint32_t v) { *a = v; }

static inline void* sdbus_a_load_rlx_ptr(sdbus_a_ptr* a) { return *a; }

static inline void* sdbus_a_load_acq_ptr(sdbus_a_ptr* a)
{ void* v = *a; SDBUS_A_CBAR(); return v; }

static inline void sdbus_a_store_rel_ptr(sdbus_a_ptr* a, void* v)
{ SDBUS_A_CBAR(); *a = v; }

static inline void sdbus_a_store_rlx_ptr(sdbus_a_ptr* a, void* v) { *a = v; }

#else /* ---- 默认：C11 stdatomic ---- */

#include <stdatomic.h>

typedef _Atomic uint32_t sdbus_a_u32;
typedef _Atomic(void*)  sdbus_a_ptr;   /* void* 语义，调用处显式转 */

static inline void sdbus_a_init32(sdbus_a_u32* a, uint32_t v)
{ atomic_init(a, v); }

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

#endif /* SDBUS_PORT_SINGLE_CORE */

#endif /* SDBUS_ATOMIC_H */
