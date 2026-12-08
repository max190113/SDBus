/* Shared by the library and every consumer. Custom headers may override defaults. */
#ifndef SDBUS_CFG_H
#define SDBUS_CFG_H

#ifdef SDBUS_CONFIG_HEADER
#include SDBUS_CONFIG_HEADER
#endif

#ifdef SDBUS_BUILD_STATIC_SCHEMA
#if defined(SDBUS_CFG_STATIC_SCHEMA) && \
    SDBUS_CFG_STATIC_SCHEMA != SDBUS_BUILD_STATIC_SCHEMA
#error "SDBUS_CFG_STATIC_SCHEMA differs from the library build"
#endif
#ifndef SDBUS_CFG_STATIC_SCHEMA
#define SDBUS_CFG_STATIC_SCHEMA SDBUS_BUILD_STATIC_SCHEMA
#endif
#endif

#ifndef SDBUS_CFG_STATIC_SCHEMA
#define SDBUS_CFG_STATIC_SCHEMA 0
#endif
#ifndef SDBUS_NAME_MAX
#define SDBUS_NAME_MAX 32
#endif
#ifndef SDBUS_MAX_DOMAINS
#define SDBUS_MAX_DOMAINS 64
#endif
#ifndef SDBUS_POOL_N
#define SDBUS_POOL_N 4
#endif
#ifndef SDBUS_MCU_CPU_HZ
#define SDBUS_MCU_CPU_HZ 25000000u
#endif
#ifndef SDBUS_MCU_ARENA
#define SDBUS_MCU_ARENA (512u * 1024u)
#endif

#if SDBUS_CFG_STATIC_SCHEMA != 0 && SDBUS_CFG_STATIC_SCHEMA != 1
#error "SDBUS_CFG_STATIC_SCHEMA must be 0 or 1"
#endif
#if SDBUS_NAME_MAX < 2 || SDBUS_MAX_DOMAINS < 1 || SDBUS_POOL_N < 3
#error "SDBus requires NAME_MAX >= 2, MAX_DOMAINS >= 1 and POOL_N >= 3"
#endif
#if SDBUS_MCU_CPU_HZ < 1000000u || SDBUS_MCU_CPU_HZ / 1000000u > 0x1000000u
#error "SDBUS_MCU_CPU_HZ is outside the SysTick range"
#endif
#if SDBUS_MCU_ARENA < 16 || SDBUS_MCU_ARENA > 0xffffffffu
#error "SDBUS_MCU_ARENA must fit the allocator's 32-bit block size"
#endif

#endif /* SDBUS_CFG_H */
