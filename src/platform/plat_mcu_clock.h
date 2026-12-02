#ifndef SDBUS_PLAT_MCU_CLOCK_H
#define SDBUS_PLAT_MCU_CLOCK_H

#include <stdint.h>

typedef struct {
    volatile uint32_t low;
    volatile uint32_t high;
} sdbus_mcu_clock_ms_t;

static inline void sdbus_mcu_clock_tick(sdbus_mcu_clock_ms_t* clock)
{
    uint32_t low = clock->low + 1u;
    clock->low = low;
    if (low == 0) clock->high++;
}

static inline uint64_t sdbus_mcu_clock_to_us(uint32_t high, uint32_t low,
                                            uint32_t cvr, uint32_t ticks_per_ms,
                                            int pending)
{
    if (pending && cvr > ticks_per_ms / 2u) {
        low++;
        if (low == 0) high++;
    }

    uint64_t ms = ((uint64_t)high << 32) | low;
    uint32_t elapsed = ticks_per_ms - 1u - cvr;
    return ms * 1000u + (uint64_t)elapsed * 1000u / ticks_per_ms;
}

#endif
