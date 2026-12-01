/* SDBus 平台抽象（spec 03 port 契约的 P0 最小面）
 * P0 仅需：编译期断定 + 分配钩子。原子层随 P2 引入。 */
#ifndef SDBUS_PLAT_H
#define SDBUS_PLAT_H

#include <stddef.h>
#include <stdint.h>

/* 分配钩子（spec 03 对 O5 的最小切面；默认 malloc 族，
 * 静态段/共有内存替换位由 port 覆盖） */
void* sdbus_plat_alloc(size_t n, size_t align);
void  sdbus_plat_free(void* p);

/* 时间源（spec 03 O4；P1 commit_ts 用，P0 只暴露） */
uint64_t sdbus_plat_now_us(void);

#endif /* SDBUS_PLAT_H */
