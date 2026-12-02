#include "plat_mcu_clock.h"
#include <inttypes.h>
#include <stdio.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #expr); \
        return 1; \
    } \
} while (0)

int main(void)
{
    sdbus_mcu_clock_ms_t clock = { .low = 41, .high = 7 };
    sdbus_mcu_clock_tick(&clock);
    CHECK(clock.low == 42 && clock.high == 7);

    clock.low = UINT32_MAX;
    clock.high = 7;
    sdbus_mcu_clock_tick(&clock);
    CHECK(clock.low == 0 && clock.high == 8);

    CHECK(sdbus_mcu_clock_to_us(0, 10, 500, 1000, 1) == 10499);
    CHECK(sdbus_mcu_clock_to_us(0, 10, 900, 1000, 1) == 11099);
    CHECK(sdbus_mcu_clock_to_us(0, 10, 900, 1000, 0) == 10099);

    uint64_t rollover = ((uint64_t)8 << 32) * 1000u;
    CHECK(sdbus_mcu_clock_to_us(7, UINT32_MAX, 999, 1000, 1) == rollover);

    puts("MCU SysTick clock arithmetic: PASS");
    return 0;
}
