#!/usr/bin/env python3
"""gen_binding — 点表 → const 布局表 + 动态注册 + 特化访问器（spec 04 §6a）

点表单一事实源（数据）→ 生成器 → 三件产物：
  1. <name>_schema.c : const 布局表（sdbus_layout_t，freeze_static 直接装入）
  2. 动态便捷注册    : sdbus_schema_<name>_init()（等价手写 register_* 序列）
  3. 特化访问器      : static inline，编译期偏移零分支（spec 04 §6b 裁剪位的
                       固件收益来源之一）

布局算法与 src/core/builder.c:compute_layout 逐字段等价 —— 这不是注释性
承诺，是 T19 golden（tests/unit/test_p4.c）钉死的契约：同一份点表，动态
freeze 现算 与 freeze_static 装生成表，两者域布局逐字段必须相等。
生成器 bug 在构建期暴露，绝不推迟到 BMS 现场。

用法：
  python3 tools/gen_binding.py schema.json -o outdir [--name demo]
  输入 JSON 必收；.yaml 在装有 PyYAML 时亦收（按扩展名分流）。
"""
import argparse
import json
import os
import sys

# ---- 类型系统（与 include/sdbus/sdbus.h sdbus_type_t 一致） ----
TYPE_SIZE = {"BOOL": 1, "U16": 2, "I16": 2,
             "U32": 4, "I32": 4, "F32": 4,
             "F64": 8, "BLOB8": 8}
CT_TYPE = {t: "SDBUS_T_" + t for t in TYPE_SIZE}
CT_RET = {"BOOL": "uint8_t", "U16": "uint16_t", "I16": "int16_t",
          "U32": "uint32_t", "I32": "int32_t", "F32": "float",
          "F64": "double", "BLOB8": "uint64_t"}


def fail(msg):
    sys.stderr.write("gen_binding: error: %s\n" % msg)
    sys.exit(1)


def ident(s):
    """名字 → C 标识符片段（非法字符折叠为 _；空则报错）"""
    out = []
    for ch in s:
        out.append(ch if (ch.isalnum() or ch == "_") else "_")
    return "".join(out)


# ---- 输入 ----

def load_schema(path):
    ext = os.path.splitext(path)[1].lower()
    if ext in (".yaml", ".yml"):
        try:
            import yaml            # 延迟导入：JSON 路径零依赖
        except ImportError:
            fail("YAML 点表需要 PyYAML（pip install pyyaml），或改用 .json")
        with open(path, "r", encoding="utf-8") as f:
            return yaml.safe_load(f)
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def validate(sch, name_max):
    if not isinstance(sch, dict) or "domains" not in sch:
        fail("点表需为对象且含 'domains' 数组")
    if not sch["domains"]:
        fail("domains 为空")
    seen_dom = set()
    for d in sch["domains"]:
        name = d.get("name", "")
        if not name or len(name.encode("utf-8")) >= name_max:
            fail("域名非法或超长（<%d 字节）: %r" % (name_max, name))
        if name in seen_dom:
            fail("域名重复: %r" % name)
        seen_dom.add(name)
        pts = d.get("points")
        if not pts:
            fail("域 %r 无 points" % name)
        seen = set()
        for p in pts:
            pn = p.get("name", "")
            if not pn or len(pn.encode("utf-8")) >= name_max:
                fail("点名非法或超长: %r" % pn)
            if pn in seen:
                fail("域 %r 内点名重复: %r" % (name, pn))
            seen.add(pn)
            if p.get("type") not in TYPE_SIZE:
                fail("域 %r 点 %r 类型非法: %r（合法：%s）"
                     % (name, pn, p.get("type"), "/".join(TYPE_SIZE)))


# ---- 布局：compute_layout 的逐字段翻译（T19 golden 的生成端基准） ----

def point_offsets(points):
    """域内稠密偏移（与 freeze 静态选定一致：声明序即密度序）"""
    off = 0
    out = []
    for p in points:
        out.append(off)
        off += TYPE_SIZE[p["type"]]
    return out


def align_up(x, a):
    return (x + a - 1) // a * a


def point_offsets(points):
    """域内稠密偏移（与 freeze 静态选定一致：声明序即密度序）"""
    off = 0
    out = []
    for p in points:
        out.append(off)
        off += TYPE_SIZE[p["type"]]
    return out


def compute_layout(doms):
    """规则（必与 builder.c:compute_layout 一致）：
    每域值区按域内最大点尺寸对齐；ts[] 4 对齐旁挂；quality[] 紧随；
    域间尾部 8 对齐。"""
    off = 0
    out = []
    for d in doms:
        sizes = [TYPE_SIZE[p["type"]] for p in d["points"]]
        n = len(sizes)
        align = max(sizes)
        vsz = sum(sizes)
        off = align_up(off, align)
        value_off, value_size = off, vsz
        off += vsz
        off = align_up(off, 4)
        ts_off = off
        off += 4 * n
        quality_off = off
        off += n
        off = align_up(off, 8)
        out.append({"name": d["name"], "n": n,
                    "value_off": value_off, "value_size": vsz,
                    "ts_off": ts_off, "quality_off": quality_off})
    return out, off            # 域布局表 + data_size


# ---- 产出 ----

def emit_c(name_upper, doms, lay, data_size):
    L = []
    L.append("/* 自动生成（tools/gen_binding.py）— 勿手改。")
    L.append(" * 布局与 builder.c:compute_layout 逐字段等价（T19 golden 钉死）。 */")
    L.append('#include "%s_schema.h"' % name_upper.lower())
    L.append("")
    for d, lo in zip(doms, lay):
        di = ident(d["name"]).lower()
        L.append("static const sdbus_domain_desc_t sdbd_%s = { \"%s\" };"
                 % (di, d["name"]))
        L.append("static const sdbus_type_t sdbt_%s[] = {" % di)
        L.append("    " + ", ".join(CT_TYPE[p["type"]] for p in d["points"])
                 + " };")
        L.append("static const sdbus_point_desc_t sdbp_%s[] = {" % di)
        L.append("".join("    { \"%s\", %s },\n" % (p["name"], CT_TYPE[p["type"]])
                         for p in d["points"]).rstrip("\n"))
        L.append("};")
        L.append("static const char* const sdbn_%s[] = {" % di)
        L.append("    " + ", ".join('"%s"' % p["name"] for p in d["points"])
                 + " };")
        L.append("")
    L.append("static const sdbus_layout_dom_t sdbl_%s[] = {" % name_upper.lower())
    for d, lo in zip(doms, lay):
        di = ident(d["name"]).lower()
        L.append("    { \"%s\", %du, sdbt_%s, sdbn_%s, %du, %du, %du, %du },"
                 % (d["name"], lo["n"], di, di, lo["value_off"],
                    lo["value_size"], lo["ts_off"], lo["quality_off"]))
    L.append("};")
    L.append("")
    L.append("const sdbus_layout_t sdbus_schema_%s = {" % name_upper.lower())
    L.append("    %du, %du, sdbl_%s" % (len(doms), data_size, name_upper.lower()))
    L.append("};")
    L.append("")
    L.append("/* 动态模式便捷注册（Linux 运行期接入）；静态模式不用它 */")
    L.append("sdbus_status_t sdbus_schema_%s_init(sdbus_t* bus)" % name_upper.lower())
    L.append("{")
    L.append("    if (!bus) return SDBUS_E_INVAL;")
    L.append("    for (uint32_t i = 0; i < %du; i++) {" % len(doms))
    L.append("        static const struct { const sdbus_domain_desc_t* d;")
    L.append("            const sdbus_point_desc_t* p; uint32_t n; } k[] = {")
    for d in doms:
        di = ident(d["name"]).lower()
        L.append("            { &sdbd_%s, sdbp_%s, %du }," % (di, di, len(d["points"])))
    L.append("        };")
    L.append("        sdbus_domain_t dom = sdbus_register_domain(bus, k[i].d);")
    L.append("        if (!dom) return SDBUS_E_INVAL;")
    L.append("        sdbus_status_t rc = sdbus_register_points(bus, dom,"
             " k[i].p, k[i].n);")
    L.append("        if (rc) return rc;")
    L.append("    }")
    L.append("    return SDBUS_OK;")
    L.append("}")
    return "\n".join(L) + "\n"


def emit_h_full(name_upper, doms, lay, data_size):
    guard = "SDBUS_SCHEMA_%s_H" % name_upper.upper()
    pre = name_upper.upper()
    L = []
    L.append("/* 自动生成（tools/gen_binding.py）— 勿手改。")
    L.append(" * C++-clean：extern \"C\" 守卫、无 VLA（spec 04 §6a）。 */")
    L.append("#ifndef %s" % guard)
    L.append("#define %s" % guard)
    L.append("")
    L.append("#include <sdbus/sdbus.h>")
    L.append("#include <stddef.h>")
    L.append("#include <stdint.h>")
    L.append("#include <string.h>")
    L.append("")
    L.append("#ifdef __cplusplus")
    L.append('extern "C" {')
    L.append("#endif")
    L.append("")
    L.append("/* const 布局表：sdbus_freeze_static(bus, &sdbus_schema_%s) */"
             % name_upper.lower())
    L.append("extern const sdbus_layout_t sdbus_schema_%s;" % name_upper.lower())
    L.append("sdbus_status_t sdbus_schema_%s_init(sdbus_t* bus);"
             % name_upper.lower())
    L.append("")
    for i, d in enumerate(doms):
        L.append("#define %s_DOM_%s %du" % (pre, ident(d["name"]).upper(), i))
    L.append("")
    L.append("/* 特化访问器：输入 = 整域稠密值区（sdbus_read 的 value_buf），")
    L.append(" * 编译期偏移零分支；类型绑定函数名 —— 用错点即用错名，")
    L.append(" * 错型在编译期显形（-Wconversion 下连隐式收窄都会叫）。 */")
    for d, lo in zip(doms, lay):
        for p, poff in zip(d["points"], point_offsets(d["points"])):
            fn = "sdbusd_%s_%s" % (ident(d["name"]).lower(),
                                   ident(p["name"]).lower())
            L.append("static inline %s %s(const void* sdb_value)" %
                     (CT_RET[p["type"]], fn))
            L.append("{ %s v; memcpy(&v, (const uint8_t*)sdb_value"
                     " + %du, sizeof v); return v; }"
                     % (CT_RET[p["type"]], poff))
    L.append("")
    L.append("#ifdef __cplusplus")
    L.append("}")
    L.append("#endif")
    L.append("")
    L.append("#endif /* %s */" % guard)
    return "\n".join(L) + "\n"


def main():
    ap = argparse.ArgumentParser(description="SDBus 点表 → 绑定生成器")
    ap.add_argument("schema", help="点表文件（.json 必收；.yaml 需 PyYAML）")
    ap.add_argument("-o", "--outdir", default=".", help="输出目录")
    ap.add_argument("--name", default=None, help="schema 名（默认取点表的 schema 字段）")
    ap.add_argument("--name-max", type=int, default=32,
                    help="SDBUS_NAME_MAX（含 NUL，默认 32）")
    a = ap.parse_args()

    sch = load_schema(a.schema)
    if not isinstance(sch, dict):
        fail("点表顶层必须是对象")
    if a.name_max < 2:
        fail("--name-max 必须 >= 2")
    validate(sch, a.name_max)
    name = a.name or sch.get("schema")
    if not name:
        fail("缺少 schema 名（--name 或点表 'schema' 字段）")
    if not name.isidentifier():
        fail("schema 名必须是合法标识符: %r" % name)

    doms = sch["domains"]
    lay, data_size = compute_layout(doms)

    os.makedirs(a.outdir, exist_ok=True)
    base = os.path.join(a.outdir, name.lower() + "_schema")
    with open(base + ".c", "w", encoding="utf-8") as f:
        f.write(emit_c(name, doms, lay, data_size))
    with open(base + ".h", "w", encoding="utf-8") as f:
        f.write(emit_h_full(name, doms, lay, data_size))
    print("gen_binding: %s.c/.h（%d 域，data_size=%d）"
          % (base, len(doms), data_size))


if __name__ == "__main__":
    main()
