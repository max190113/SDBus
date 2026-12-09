/* SDBus Core — 构建期：注册、布局计算、freeze（spec 02 §5.1/§9 前半）
 * P0 freeze = 布局 + 名字表；池与 seq=0 初始版本发布随 P1 加入
 * （freeze 尾部留有明确挂点）。 */
#include "sdbus_internal.h"
#include <string.h>

/* ---- 工具 ---- */
size_t sdbus_type_size(sdbus_type_t t)
{
    switch (t) {
    case SDBUS_T_BOOL:
        return 1;
    case SDBUS_T_U16: case SDBUS_T_I16:
        return 2;
    case SDBUS_T_U32: case SDBUS_T_I32: case SDBUS_T_F32:
        return 4;
    case SDBUS_T_F64: case SDBUS_T_BLOB8:
        return 8;
    default:
        return 0;   /* 非法类型 */
    }
}

uint64_t sdbus_fnv1a64(const char* s, size_t len)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

/* 合法性校验 handle：bus 活、域表在界内、magic 对（T8） */
sdbus_status_t sdbus_domain_check(sdbus_t* bus, sdbus_domain_t dom,
                                 uint32_t need_state)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (need_state && sdbus_a_load_acq32(&bus->state) != (uint32_t)need_state)
        return (need_state == SDBUS_S_RUN) ? SDBUS_E_NOTRUN
                                           : SDBUS_E_NOTBUILD;
    if (!dom || dom < bus->domains ||
        dom >= bus->domains + SDBUS_MAX_DOMAINS ||
        dom->magic != SDBUS_DOMAIN_MAGIC)
        return SDBUS_E_INVAL;
    return SDBUS_OK;
}

/* ---- BUILD 期注册（动态模式） ---- */
sdbus_domain_t sdbus_register_domain(sdbus_t* bus,
                                     const sdbus_domain_desc_t* desc)
{
#if SDBUS_CFG_STATIC_SCHEMA
    (void)bus; (void)desc;
    return NULL;                        /* ENOTSUP 语义，spec 02 §13-3 */
#else
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return NULL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_BUILD) return NULL;
    if (!desc || !desc->name) return NULL;

    size_t len = strlen(desc->name);
    if (len == 0 || len >= SDBUS_NAME_MAX) return NULL;

    if (bus->n_domains >= SDBUS_MAX_DOMAINS) return NULL;   /* 配额满 */

    sdbus_domain_t d = &bus->domains[bus->n_domains];
    memset(d, 0, sizeof *d);
    d->magic = SDBUS_DOMAIN_MAGIC;
    memcpy(d->name, desc->name, len + 1);
    d->id = (uint32_t)bus->n_domains;

    sdbus_domain_t out = &bus->domains[bus->n_domains];
    bus->n_domains++;
    return out;
#endif
}

sdbus_status_t sdbus_register_points(sdbus_t* bus, sdbus_domain_t dom,
                                     const sdbus_point_desc_t* pts, size_t n)
{
#if SDBUS_CFG_STATIC_SCHEMA
    (void)bus; (void)dom; (void)pts; (void)n;
    return SDBUS_E_NOTSUP;
#else
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_BUILD);
    if (rc) return rc;
    if (dom->n_points) return SDBUS_E_INVAL;      /* 重复注册 */
    if (!pts || n == 0) return SDBUS_E_INVAL;
    /* 尺寸安全（追加审计 P1）：n_points 是 u32，且三处 size_t 乘法
     * （types/pn/点名 blob）不得回绕——否则小分配 + 越界写。
     * 先校验再分配，失败零副作用 */
    if (n > UINT32_MAX ||
        n > SIZE_MAX / sizeof(sdbus_type_t) ||
        n > SIZE_MAX / sizeof(const char*)) return SDBUS_E_INVAL;

    /* 只追加一次：类型表即冻结底稿，freeze 期从 desc[] 整体拷贝定稿 */
    sdbus_type_t* types = (sdbus_type_t*)sdbus_plat_alloc(n * sizeof *types, 0);
    if (!types) return SDBUS_E_INVAL;

    for (size_t i = 0; i < n; i++) {
        if (!pts[i].name || !pts[i].name[0] ||
            strlen(pts[i].name) >= SDBUS_NAME_MAX ||
            pts[i].type >= SDBUS_T_COUNT ||
            sdbus_type_size(pts[i].type) == 0) {
            sdbus_plat_free(types);
            return SDBUS_E_INVAL;
        }
        types[i] = pts[i].type;
    }

    /* 点名打包（P3 决策：保留点名供 gen_binding/可观测；运行期不加点级
     * lookup，寻址仍走 index）：一整块 blob + 指针表，每点 strlen+1 字节，
     * 不用定长数组浪费 MCU 内存 */
    size_t total = 0;
    for (size_t i = 0; i < n; i++) {
        size_t l = strlen(pts[i].name) + 1;   /* name 已校验 < NAME_MAX */
        if (l > SIZE_MAX - total) {           /* 累加回绕防护 */
            sdbus_plat_free(types);
            return SDBUS_E_INVAL;
        }
        total += l;
    }
    char* blob = (char*)sdbus_plat_alloc(total, 0);
    const char** pn =
        (const char**)sdbus_plat_alloc(n * sizeof *pn, 0);
    if (!blob || !pn) {
        sdbus_plat_free(types);
        sdbus_plat_free(blob);
        sdbus_plat_free(pn);
        return SDBUS_E_INVAL;
    }
    size_t noff = 0;
    for (size_t i = 0; i < n; i++) {
        size_t l = strlen(pts[i].name) + 1;
        memcpy(blob + noff, pts[i].name, l);
        pn[i] = blob + noff;
        noff += l;
    }

    dom->types      = types;
    dom->names_blob = blob;
    dom->pnames     = pn;
    dom->n_points   = (uint32_t)n;
    return SDBUS_OK;
#endif
}

/* ---- freeze：布局计算（结果即 T19 golden 的运行期基准） ---- */
static sdbus_status_t compute_layout(sdbus_t* bus)
{
    /* 稠密值区 + 旁挂 ts[]/quality[] 平行数组，域间顺序拼接；
     * 对齐规则：每域值区按该域最大点对齐（点类型一致时退化为类型对齐），
     * 掺杂类型域按 max(size) 对齐 — 与 spec 02 §3.1「一次性成型」一致；
     * ts/quality 旁挂数组紧随其后 4/1 对齐。 */
    size_t off = 0;
    for (size_t i = 0; i < bus->n_domains; i++) {
        sdbus_domain_t d = &bus->domains[i];
        if (!d->n_points || !d->types) return SDBUS_E_INVAL; /* 空域 */

        size_t align = 1, vsz = 0;
        for (uint32_t p = 0; p < d->n_points; p++) {
            size_t sz = sdbus_type_size(d->types[p]);
            if (sz > align) align = sz;
            vsz += sz;
        }
        off      = (off + align - 1) / align * align;
        d->region.value_off  = off;
        d->region.value_size = vsz;
        off     += vsz;
        off      = (off + 3) / 4 * 4;                 /* ts[] 4 对齐 */
        d->region.ts_off      = off; off += (size_t)d->n_points * 4;
        d->region.quality_off = off; off += (size_t)d->n_points * 1;
        off      = (off + 7) / 8 * 8;                 /* 域间 8 对齐 */
    }
    bus->data_size = off;
    return SDBUS_OK;
}

/* 控制面在飞查询归零：lookup 等“任意线程”契约 API 与 freeze 的
 * nametab 重建互斥（§7a 控制面版；超时 E_BUSY 同 pool drain 语义：
 * 调用方违契约长持时重试，而非静默破坏） */
static sdbus_status_t q_drain(sdbus_t* bus)
{
    const uint64_t deadline_ms = 10;
    uint64_t t0 = sdbus_plat_now_us() / 1000u;

    for (;;) {
        if (!sdbus_a_load_acq32(&bus->q_refs)) return SDBUS_OK;
        if (sdbus_plat_now_us() / 1000u - t0 > deadline_ms)
            return SDBUS_E_BUSY;
    }
}

sdbus_status_t sdbus_freeze(sdbus_t* bus)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) == SDBUS_S_RUN)  return SDBUS_E_NOTBUILD;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_BUILD) return SDBUS_E_INVAL;
    if (bus->n_domains == 0) return SDBUS_E_INVAL;
    if (bus->static_layout) return SDBUS_E_INVAL;/* 静态装配过：只可 freeze_static 重装 */

    sdbus_status_t rc;
    /* 预校验空域（不修改任何字段），再等在飞 lookup 与 snapshot 归零 ——
     * 避免 E_BUSY 时已改写 domains/data_size/nametab 导致旧快照越界读 */
    for (size_t i = 0; i < bus->n_domains; i++)
        if (!bus->domains[i].n_points || !bus->domains[i].types)
            return SDBUS_E_INVAL;
    if ((rc = q_drain(bus))) return rc;
    if (bus->pool && (rc = sdbus_pool_drain(bus))) return rc;

    if ((rc = compute_layout(bus))) return rc;
    if ((rc = sdbus_nametab_build(bus))) return rc;

    /* 池：§7a 不释放，复用（布局变化才重建；上方已 drain，此时全部
     * refcnt==0 且 state==BUILD，不会有新 pin 进来） */
    if (bus->pool) rc = sdbus_pool_reset(bus);
    else           rc = sdbus_pool_init(bus);
    if (rc) return rc;

    /* 建池/布局完成。RUN 发布 release：与读者 acquire 读建可见性链 ——
     * 看到 RUN 即能安全读 domains 布局与已发布 front（内含池发布）。
     * pub_gen 为共享原子：poll 读者越过入口 state 检查后可能并发读
     * （deactivate→freeze 窗口，见 sdbus_internal.h） */
    sdbus_a_fetch_add_rlx32(&bus->pub_gen, 1);
    sdbus_a_store_rel32(&bus->state, SDBUS_S_RUN);
    return SDBUS_OK;
}

/* ---- 静态 schema 装配（spec 02 §13-3；gen_binding 布局表的运行期入口）
 * 与动态 freeze 的差异：无 compute_layout / 无点名打包 / types 与
 * pnames 零拷指向外部 const。校验口径 = 安全底线（按序、不重叠、不越
 * data_size、点尺寸和 == value_size）；与动态结果的逐字段等价性不是
 * 运行期契约——那是 T19 golden 的职责（生成器 bug 在构建期暴露，
 * 而不是推迟到 BMS 现场）。 */
sdbus_status_t sdbus_freeze_static(sdbus_t* bus, const sdbus_layout_t* lay)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) == SDBUS_S_RUN)  return SDBUS_E_NOTBUILD;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_BUILD) return SDBUS_E_INVAL;
    if (bus->n_domains && !bus->static_layout) return SDBUS_E_INVAL;
                                              /* 动态注册过：静态/动态不混用 */
    if (!lay || !lay->doms || lay->n_domains == 0 ||
        lay->n_domains > SDBUS_MAX_DOMAINS) return SDBUS_E_INVAL;

    /* 区间按序排列 → 相邻不交即全域不交，免 O(n²) 两两检测；
     * prev_end = 前域 [value_off, quality_off+n_points) 尾部 */
    size_t prev_end = 0;
    for (uint32_t i = 0; i < lay->n_domains; i++) {
        const sdbus_layout_dom_t* L = &lay->doms[i];
        if (!L->name || !L->name[0] ||
            strlen(L->name) >= SDBUS_NAME_MAX) return SDBUS_E_INVAL;
        if (!L->types || !L->n_points) return SDBUS_E_INVAL;

        /* 点尺寸和 == value_size：布局自洽硬约束（与 validate 同口径） */
        size_t vsz = 0;
        for (uint32_t p = 0; p < L->n_points; p++) {
            size_t sz = sdbus_type_size(L->types[p]);
            if (sz == 0 || sz > SIZE_MAX - vsz) return SDBUS_E_INVAL;
            vsz += sz;
        }
        if (vsz != L->value_size) return SDBUS_E_INVAL;

        /* 三段自序 + 越界 + 溢出（追加审计 P0-1：原写法
         * `ts_off < value_off + value_size` 的加法可回绕，外部手写
         * 布局表用 SIZE_MAX 附近偏移即可绕过校验 → 越界读写。
         * 统一改减法形式：先证上界不溢出，再比较，全程无加法回绕） */
        size_t np = L->n_points;
        if (np > SIZE_MAX / 4u) return SDBUS_E_INVAL;
        size_t ts_bytes = np * 4u;
        if (L->value_off < prev_end ||
            L->value_size > SIZE_MAX - L->value_off ||
            L->ts_off < L->value_off + L->value_size ||
            ts_bytes > SIZE_MAX - L->ts_off ||
            L->quality_off < L->ts_off + ts_bytes ||
            np > SIZE_MAX - L->quality_off)
            return SDBUS_E_INVAL;
        size_t end = L->quality_off + np;
        if (end > lay->data_size) return SDBUS_E_INVAL;
        prev_end = end;
    }
    /* 重名预检（最多 64 域，冷路径零分配）：避免装配后才在 nametab_build
     * 发现重名并产生半构建副作用 */
    for (uint32_t i = 0; i < lay->n_domains; i++)
        for (uint32_t j = i + 1; j < lay->n_domains; j++)
            if (strcmp(lay->doms[i].name, lay->doms[j].name) == 0)
                return SDBUS_E_INVAL;

    /* 在飞 lookup 与 snapshot 归零前不碰 domains/布局（E_BUSY 零副作用） */
    sdbus_status_t rc;
    if ((rc = q_drain(bus))) return rc;
    if (bus->pool && (rc = sdbus_pool_drain(bus))) return rc;

    size_t old_n = bus->n_domains;
    size_t old_ds = bus->data_size;
    uint8_t old_static = bus->static_layout;

    /* 旧域句柄失效（追加审计 P0-2）：静态 re-freeze 可减少域数，
     * 旧 &domains[k]（k ≥ 新 n_domains）若保留 magic 会被
     * sdbus_domain_check 误判有效，按旧 region 越界写新池。
     * 装配前先作废全部旧句柄，再逐域重建 */
    for (uint32_t i = 0; i < bus->n_domains; i++)
        bus->domains[i].magic = 0;

    /* 装配：域对象内容指向外部 const（除 name 内嵌拷贝），零构建期分配 */
    for (uint32_t i = 0; i < lay->n_domains; i++) {
        const sdbus_layout_dom_t* L = &lay->doms[i];
        sdbus_domain_t d = &bus->domains[i];
        memset(d, 0, sizeof *d);
        d->magic = SDBUS_DOMAIN_MAGIC;
        memcpy(d->name, L->name, strlen(L->name) + 1);
        d->id       = i;
        d->n_points = L->n_points;
        d->types    = L->types;   /* 所有权在外部，destroy 按 static_layout 跳过 */
        d->pnames   = L->pnames;  /* 同上；names_blob 保持 NULL */
        d->region.value_off   = L->value_off;
        d->region.value_size  = L->value_size;
        d->region.ts_off      = L->ts_off;
        d->region.quality_off = L->quality_off;
    }

    bus->n_domains     = lay->n_domains;
    bus->data_size     = lay->data_size;
    bus->static_layout = 1;

    /* 名字表照建（一次性小开销；极致裁剪归 MCU 阶段 gc-sections 话题）。
     * 池与 RUN 发布与动态 freeze 完全同路——读路径一致才有 T19 可比性。 */
    if ((rc = sdbus_nametab_build(bus))) goto rollback;
    if (bus->pool) rc = sdbus_pool_reset(bus);
    else           rc = sdbus_pool_init(bus);
    if (rc) goto rollback;

    sdbus_a_fetch_add_rlx32(&bus->pub_gen, 1);
    sdbus_a_store_rel32(&bus->state, SDBUS_S_RUN);
    return SDBUS_OK;

rollback:
    /* 首次 freeze_static 遭遇 OOM 时彻底清回未装配态（不把 static_layout=1
     * 锁死在半构建 bus 上）；不用栈上大数组备份 domains 以免撑爆 MCU 栈 */
    if (old_n == 0) {
        for (uint32_t i = 0; i < lay->n_domains; i++)
            bus->domains[i].magic = 0;
        bus->n_domains     = 0;
        bus->data_size     = 0;
        bus->static_layout = old_static;
    } else {
        bus->data_size     = old_ds;
        bus->static_layout = old_static;
    }
    return rc;
}
