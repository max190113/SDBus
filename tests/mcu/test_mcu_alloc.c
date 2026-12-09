#include "sdbus_internal.h"
#include <stdio.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", #cond, __LINE__); return 1; } \
} while (0)

int main(void)
{
    const size_t sizes[] = { 1, 7, 8, 9, 15, 16, 25 };
    void* blocks[sizeof sizes / sizeof sizes[0]];
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        blocks[i] = sdbus_plat_alloc(sizes[i], 8);
        CHECK(blocks[i] != NULL && (uintptr_t)blocks[i] % 8 == 0);
        memset(blocks[i], (int)i, sizes[i]);
    }
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        const uint8_t* bytes = blocks[i];
        for (size_t j = 0; j < sizes[i]; j++) CHECK(bytes[j] == i);
    }
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        sdbus_plat_free(blocks[i]);
    for (size_t i = sizeof sizes / sizeof sizes[0]; i != 0; i--) {
        void* p = sdbus_plat_alloc(sizes[i - 1], 8);
        CHECK(p == blocks[i - 1] && (uintptr_t)p % 8 == 0);
        memset(p, 0xA5, sizes[i - 1]);
    }
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        sdbus_plat_free(blocks[i]);

    CHECK(sdbus_plat_alloc(SIZE_MAX, 8) == NULL);
    CHECK(sdbus_plat_alloc(SDBUS_MCU_ARENA, 8) == NULL);
    CHECK(sdbus_plat_alloc(8, 16) == NULL);
    sdbuf_t* buf = sdbus_plat_alloc(sizeof *buf + 16, 8);
    CHECK(buf != NULL && (uintptr_t)buf->data % 8 == 0);
    /* 元数据基址 8 对齐：META_OFF 对 data_size=1 补到 8，dseq 助手
     * 亦验证 memcpy 路径可用（严格别名迁移后不出现裸 uint64_t*） */
    sdbuf_dseq_set(buf, 1, 0, UINT64_C(0x123456789abcdef0));
    CHECK(sdbuf_dseq_get(buf, 1, 0) == UINT64_C(0x123456789abcdef0));
    sdbus_plat_free(buf);
    puts("MCU allocation tests: all passed");
    return 0;
}
