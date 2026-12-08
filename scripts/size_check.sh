#!/usr/bin/env bash
# SDBus 静态/动态配置代码体积对比（spec 02 §13-3 gc-sections 验证）
#
# 两个最小 demo（同为"写入 cellpack 三点并读回"），不同构建形态：
#   dyn   ：register_domain/register_points + freeze（运行期现算布局）
#   static：freeze_static + 生成访问器（gen_binding 预计算表）
# 均以 -Os -ffunction-sections -fdata-sections -Wl,--gc-sections 裁剪，
# 对比 text 段与关键布局/注册符号的存活情况。
# 预期：static 版 compute_layout/register_* 主体被链接器 GC，text 更小。
set -euo pipefail
cd "$(dirname "$0")/.."

OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
CC=${CC:-gcc}
GEN=$OUT/schema
python3 tools/gen_binding.py tests/unit/schema_demo.json -o "$GEN"

# ---- 动态版：register + freeze ----
cat > "$OUT/main_dyn.c" <<'EOF'
#include <sdbus/sdbus.h>
#include <stdio.h>
int main(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    sdbus_domain_desc_t dd = { .name = "cellpack" };
    sdbus_point_desc_t pd[] = { { .name = "cell_volt", .type = SDBUS_T_U16 },
                                { .name = "cell_temp", .type = SDBUS_T_I16 },
                                { .name = "soc",       .type = SDBUS_T_U16 } };
    sdbus_domain_t d = sdbus_register_domain(b, &dd);
    if (!b || !d || sdbus_register_points(b, d, pd, 3) ||
        sdbus_freeze(b)) {
        fputs("dynamic schema setup failed\n", stderr);
        sdbus_destroy(b);
        return 1;
    }
    sdbus_destroy(b);
    return 0;
}
EOF

# ---- 静态版：freeze_static + 生成访问器 ----
cat > "$OUT/main_static.c" <<'EOF'
#include <sdbus/sdbus.h>
#include "demo_schema.h"
#include <stdio.h>
int main(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!b || sdbus_freeze_static(b, &sdbus_schema_demo)) {
        fputs("static schema setup failed\n", stderr);
        sdbus_destroy(b);
        return 1;
    }
    sdbus_destroy(b);
    return 0;
}
EOF

COMMON="-std=gnu99 -Os -ffunction-sections -fdata-sections -Iinclude \
        -I$GEN -Isrc/core -Isrc/platform"

SRC="src/core/instance.c src/core/builder.c src/core/nametab.c \
     src/core/datalink.c src/core/reader.c src/core/observe.c \
     src/core/subscribe.c src/platform/plat_default.c"

$CC $COMMON -o "$OUT/dyn"    "$OUT/main_dyn.c"    $SRC -DSDBUS_CFG_STATIC_SCHEMA=0 -Wl,--gc-sections
$CC $COMMON -o "$OUT/static" "$OUT/main_static.c" $SRC "$GEN/demo_schema.c" \
     -DSDBUS_CFG_STATIC_SCHEMA=1 -Wl,--gc-sections

"$OUT/dyn"
"$OUT/static"

echo "=== text 段体积（size 命令） ==="
size "$OUT/dyn" "$OUT/static"

echo
echo "=== 关键符号存活（布局/注册代码是否被 GC） ==="
for sym in sdbus_register_domain sdbus_freeze; do
    printf '%-24s dyn=%s static=%s\n' "$sym" \
        "$(nm "$OUT/dyn"    | grep -c " $sym\$" || true)" \
        "$(nm "$OUT/static" | grep -c " $sym\$" || true)"
    if ! nm "$OUT/dyn" | grep -q " $sym\$"; then
        echo "ERROR: dynamic build lost $sym" >&2
        exit 1
    fi
    if nm "$OUT/static" | grep -q " $sym\$"; then
        echo "ERROR: static build retained $sym" >&2
        exit 1
    fi
done

echo
echo "=== text 段对比 ==="
DT=$(size "$OUT/dyn"    | awk 'NR==2 {print $1}')
ST=$(size "$OUT/static" | awk 'NR==2 {print $1}')
DD=$(size "$OUT/dyn"    | awk 'NR==2 {print $2}')
SD=$(size "$OUT/static" | awk 'NR==2 {print $2}')
echo "dyn: text=$DT data=$DD   static: text=$ST data=$SD (差 $((ST - DT)) / $((SD - DD)))"

cat <<'NOTE'
解读（勿被小 demo 迷惑）：
- 符号列 dyn=1/static=0 = register 族与 freeze(含 compute_layout) 被链接器
  GC 成功 —— 死代码消除目标达成。
- 静态路径省去动态注册和布局计算，但保留安全校验、名字表和缓冲池分配；
  schema 表可放只读存储，freeze_static 并非零分配或 O(1)。
NOTE
