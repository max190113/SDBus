/* C11 stdatomic port（Linux x86-64 / ARM64；P2 起原子面在此实现） */
#include "sdbus_plat.h"
/* P0: 无需原子 — 预留编译单元，避免 CMake 生成式选源报缺失 */
