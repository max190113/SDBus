/* SDBus — 原子操作窄接口（spec 03 O1 port 位）
 *
 * 操作集按 spec 02 §5.4 的内存序规律收窄：
 *   front 的 pin 读与发布、refcnt 增加与回收扫描用 seq_cst。
 *
 * 默认使用 C11 stdatomic；GNU99 使用 __atomic，内存序不变。 */
#ifndef SDBUS_ATOMIC_H
#define SDBUS_ATOMIC_H

#include <stdint.h>

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && \
    !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#define SDBUS_ATOMIC_TYPE(type, name) typedef _Atomic(type) name
#define SDBUS_ATOMIC_INIT   atomic_init
#define SDBUS_ATOMIC_LOAD   atomic_load_explicit
#define SDBUS_ATOMIC_STORE  atomic_store_explicit
#define SDBUS_ATOMIC_ADD    atomic_fetch_add_explicit
#define SDBUS_ATOMIC_SUB    atomic_fetch_sub_explicit
#define SDBUS_ATOMIC_ACQ    memory_order_acquire
#define SDBUS_ATOMIC_RLX    memory_order_relaxed
#define SDBUS_ATOMIC_REL    memory_order_release
#define SDBUS_ATOMIC_SC     memory_order_seq_cst
#elif defined(__ATOMIC_RELAXED)
#define SDBUS_ATOMIC_TYPE(type, name) \
    typedef type name __attribute__((__aligned__(sizeof(type))))
#define SDBUS_ATOMIC_INIT(a, v) (*(a) = (v))
#define SDBUS_ATOMIC_LOAD   __atomic_load_n
#define SDBUS_ATOMIC_STORE  __atomic_store_n
#define SDBUS_ATOMIC_ADD    __atomic_fetch_add
#define SDBUS_ATOMIC_SUB    __atomic_fetch_sub
#define SDBUS_ATOMIC_ACQ    __ATOMIC_ACQUIRE
#define SDBUS_ATOMIC_RLX    __ATOMIC_RELAXED
#define SDBUS_ATOMIC_REL    __ATOMIC_RELEASE
#define SDBUS_ATOMIC_SC     __ATOMIC_SEQ_CST
#else
#error "SDBus requires C11 atomics or GNU __atomic builtins (GCC 4.7+)"
#endif

SDBUS_ATOMIC_TYPE(uint32_t, sdbus_a_u32);
SDBUS_ATOMIC_TYPE(void*, sdbus_a_ptr);

static inline void sdbus_a_init32(sdbus_a_u32* a, uint32_t v)
{ SDBUS_ATOMIC_INIT(a, v); }

static inline uint32_t sdbus_a_load_acq32(sdbus_a_u32* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_ACQ); }

static inline uint32_t sdbus_a_load_rlx32(sdbus_a_u32* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_RLX); }

static inline uint32_t sdbus_a_fetch_add_rlx32(sdbus_a_u32* a, uint32_t v)
{ return SDBUS_ATOMIC_ADD(a, v, SDBUS_ATOMIC_RLX); }

/* Pin/reclamation use sequential consistency together with the front pointer
 * operations. This closes the store-buffering window between pin validation
 * and a writer selecting a retired buffer for reuse. */
static inline uint32_t sdbus_a_fetch_add_sc32(sdbus_a_u32* a, uint32_t v)
{ return SDBUS_ATOMIC_ADD(a, v, SDBUS_ATOMIC_SC); }

static inline uint32_t sdbus_a_load_sc32(sdbus_a_u32* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_SC); }

static inline uint32_t sdbus_a_fetch_sub_rel32(sdbus_a_u32* a, uint32_t v)
{ return SDBUS_ATOMIC_SUB(a, v, SDBUS_ATOMIC_REL); }

static inline void sdbus_a_store_rel32(sdbus_a_u32* a, uint32_t v)
{ SDBUS_ATOMIC_STORE(a, v, SDBUS_ATOMIC_REL); }

static inline void sdbus_a_store_rlx32(sdbus_a_u32* a, uint32_t v)
{ SDBUS_ATOMIC_STORE(a, v, SDBUS_ATOMIC_RLX); }

/* 写线程惰性拷贝读 relaxed（与 commit 串行，仅取数据源）。 */
static inline void* sdbus_a_load_rlx_ptr(sdbus_a_ptr* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_RLX); }

static inline void* sdbus_a_load_acq_ptr(sdbus_a_ptr* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_ACQ); }

static inline void* sdbus_a_load_sc_ptr(sdbus_a_ptr* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_SC); }

static inline void sdbus_a_store_sc_ptr(sdbus_a_ptr* a, void* v)
{ SDBUS_ATOMIC_STORE(a, v, SDBUS_ATOMIC_SC); }

static inline void sdbus_a_store_rlx_ptr(sdbus_a_ptr* a, void* v)
{ SDBUS_ATOMIC_STORE(a, v, SDBUS_ATOMIC_RLX); }

/* 观测计数（get_stats "任意线程"契约）：写者单线程累计 + 任意
 * 读线程，无同步语义 → 全 relaxed（§7.1）
 *
 * 64bit 原子的平台分叉：宿主走上述原子后端；Cortex-M 裸机（SDBUS_MCU_BARE，
 * toolchain-cortex-m3 注入）无 64bit 原子指令亦无 libatomic —— 单核
 * 契约（spec 03 O1）下以 PRIMASK 关中断包一层普通 u64 达成原子
 * （写者/读者同核，含 ISR 读；关中断窗口 2-4 条指令）。
 * 多核 MCU 误用 = 数据损坏，同 spec 03 §3 栅栏 */
#ifdef SDBUS_MCU_BARE

typedef uint64_t sdbus_a_u64;

static inline uint32_t sdbus_mcu_irq_save(void)
{
    uint32_t pm;
    __asm volatile ("mrs %0, primask" : "=r"(pm) :: "memory");
    __asm volatile ("cpsid i" ::: "memory");
    return pm;
}

static inline void sdbus_mcu_irq_restore(uint32_t pm)
{ __asm volatile ("msr primask, %0" :: "r"(pm) : "memory"); }

static inline uint64_t sdbus_a_load_rlx64(const sdbus_a_u64* a)
{
    uint32_t pm = sdbus_mcu_irq_save();
    uint64_t v = *a;
    sdbus_mcu_irq_restore(pm);
    return v;
}

static inline void sdbus_a_store_rlx64(sdbus_a_u64* a, uint64_t v)
{
    uint32_t pm = sdbus_mcu_irq_save();
    *a = v;
    sdbus_mcu_irq_restore(pm);
}

static inline uint64_t sdbus_a_fetch_add_rlx64(sdbus_a_u64* a, uint64_t v)
{
    uint32_t pm = sdbus_mcu_irq_save();
    uint64_t old = *a;
    *a = old + v;
    sdbus_mcu_irq_restore(pm);
    return old;
}

#else  /* !SDBUS_MCU_BARE */

SDBUS_ATOMIC_TYPE(uint64_t, sdbus_a_u64);

static inline uint64_t sdbus_a_load_rlx64(const sdbus_a_u64* a)
{ return SDBUS_ATOMIC_LOAD(a, SDBUS_ATOMIC_RLX); }

static inline void sdbus_a_store_rlx64(sdbus_a_u64* a, uint64_t v)
{ SDBUS_ATOMIC_STORE(a, v, SDBUS_ATOMIC_RLX); }

static inline uint64_t sdbus_a_fetch_add_rlx64(sdbus_a_u64* a, uint64_t v)
{ return SDBUS_ATOMIC_ADD(a, v, SDBUS_ATOMIC_RLX); }

#endif /* SDBUS_MCU_BARE */

#undef SDBUS_ATOMIC_TYPE
#undef SDBUS_ATOMIC_INIT
#undef SDBUS_ATOMIC_LOAD
#undef SDBUS_ATOMIC_STORE
#undef SDBUS_ATOMIC_ADD
#undef SDBUS_ATOMIC_SUB
#undef SDBUS_ATOMIC_ACQ
#undef SDBUS_ATOMIC_RLX
#undef SDBUS_ATOMIC_REL
#undef SDBUS_ATOMIC_SC

#endif /* SDBUS_ATOMIC_H */
