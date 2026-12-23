#!/usr/bin/env python3
"""gen_binding — 点表 → const 布局表 + 动态注册 + 域消息体（spec 04 §6a）

点表单一事实源（数据）→ 生成器 → 三件产物：
  1. <name>_schema.c : const 布局表（sdbus_layout_t，freeze_static 直接装入）
  2. 动态便捷注册    : sdbus_schema_<name>_init()（等价手写 register_* 序列）
  3. <name>_schema.h : 消息体、诊断助手、schema 标识和接线期校验声明

布局算法与 src/core/builder.c:compute_layout 逐字段等价 —— 这不是注释性
承诺，是 T19 golden（tests/unit/test_p4.c）钉死的契约：同一份点表，动态
freeze 现算 与 freeze_static 装生成表，两者域布局逐字段必须相等。
生成器 bug 在构建期暴露，绝不推迟到 BMS 现场。

用法：
  python3 tools/gen_binding.py schema.json -o outdir [--name demo]
  输入 JSON 必收；.yaml 在装有 PyYAML 时亦收（按扩展名分流）。
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
CLANG_FORMAT_STYLE = TOOLS_DIR.parent / ".clang-format"

# ---- 类型系统（与 include/sdbus/sdbus.h sdbus_type_t 一致） ----
TYPE_SIZE = {"BOOL": 1, "U16": 2, "I16": 2,
             "U32": 4, "I32": 4, "F32": 4,
             "F64": 8, "BLOB8": 8}
CT_TYPE = {t: "SDBUS_T_" + t for t in TYPE_SIZE}
CT_TYPE_NAME = {"BOOL": "uint8_t", "U16": "uint16_t", "I16": "int16_t",
                "U32": "uint32_t", "I32": "int32_t", "F32": "float",
                "F64": "double", "BLOB8": "uint8_t"}


def fail(msg):
    sys.stderr.write("gen_binding: error: %s\n" % msg)
    sys.exit(1)


def ident(s):
    """名字 → C 标识符片段（非法字符折叠为 _；空则报错）"""
    out = []
    for ch in s:
        out.append(ch if ch == "_" or (ch.isascii() and ch.isalnum()) else "_")
    return "".join(out)


def c_string(s):
    return '"' + "".join(chr(b) if 32 <= b < 127 and b not in b'"\\?'
                         else "\\%03o" % b for b in s.encode("utf-8")) + '"'


def format_c_outputs(outputs):
    formatter = shutil.which("clang-format", path=os.path.dirname(sys.executable))
    if not formatter:
        formatter = shutil.which("clang-format")
    if not formatter:
        fail("缺少 clang-format；请运行 python3 -m pip install -r tools/requirements.txt")

    formatted = {}
    for filename, contents in outputs.items():
        try:
            result = subprocess.run(
                [formatter, f"--style=file:{CLANG_FORMAT_STYLE}",
                 f"--assume-filename={filename}", "--Werror"],
                input=contents, capture_output=True, encoding="utf-8", check=True)
        except subprocess.CalledProcessError as error:
            fail(f"clang-format ({filename}): {error.stderr.strip()}")
        except OSError as error:
            fail(f"clang-format ({filename}): {error}")
        formatted[filename] = result.stdout
    return formatted


# ---- 输入 ----

def load_schema(path):
    ext = os.path.splitext(path)[1].lower()
    try:
        with open(path, "r", encoding="utf-8") as f:
            if ext not in (".yaml", ".yml"):
                return json.load(f)
            try:
                import yaml
            except ModuleNotFoundError:
                fail("YAML 点表需要 PyYAML（pip install pyyaml），或改用 .json")
            try:
                return yaml.safe_load(f)
            except yaml.YAMLError as error:
                fail(f"{path}: {error}")
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        fail(f"{path}: {error}")


def valid_name(name, name_max):
    try:
        return "\x00" not in name and len(name.encode("utf-8")) < name_max
    except UnicodeEncodeError:
        return False


def validate(path, validator, name_max):
    sch = load_schema(path)
    error = next(validator.iter_errors(sch), None)
    if error is not None:
        fail(f"{path}:{error.json_path}: {error.message}")
    seen_dom = set()
    seen_symbols = set()
    for d in sch["domains"]:
        name = d["name"]
        if not valid_name(name, name_max):
            fail("域名非法或超长（<%d 字节）: %r" % (name_max, name))
        di = ident(name).upper()
        if di in seen_dom:
            fail("域名重复或生成标识符冲突: %r" % name)
        seen_dom.add(di)
        for p in d["points"]:
            pn = p["name"]
            if not valid_name(pn, name_max):
                fail("点名非法或超长: %r" % pn)
            pi = di + "_" + ident(pn).upper()
            if pi in seen_symbols:
                fail("点名重复或生成标识符冲突: %r.%r" % (name, pn))
            seen_symbols.add(pi)
    schema_version(sch)
    return sch


def schema_version(schema):
    version = schema.get("version", 0)
    if type(version) is not int or not 0 <= version <= 0xffffffff:
        fail("version 必须为非负 32 位整数")
    return version


def classify(old, new):
    if old.get("schema") != new.get("schema"):
        return "breaking"
    old_domains, new_domains = old["domains"], new["domains"]
    if len(new_domains) < len(old_domains):
        return "breaking"
    added = len(new_domains) > len(old_domains)
    for before, after in zip(old_domains, new_domains):
        old_points = [(p["name"], p["type"]) for p in before["points"]]
        new_points = [(p["name"], p["type"]) for p in after["points"]]
        if before["name"] != after["name"] or new_points[:len(old_points)] != old_points:
            return "breaking"
        added |= len(new_points) > len(old_points)
    return "additive" if added else "unchanged"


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
        out.append({"value_off": value_off, "value_size": vsz,
                    "ts_off": ts_off, "quality_off": quality_off})
    return out, off            # 域布局表 + data_size


# ---- 产出：先校验符号、准备布局数据，再交给模板 ----

def domain_context(name, d, lo, mode, declare):
    di = ident(d["name"]).lower()
    base = f"{name}_{di}"
    macro = base.upper()
    n, vsz = len(d["points"]), lo["value_size"]
    ts = lo["ts_off"] - lo["value_off"]
    quality = lo["quality_off"] - lo["value_off"]
    points = [{
        "name": p["name"],
        "field": f"p_{ident(p['name'])}",
        "type_enum": CT_TYPE[p["type"]],
        "c_type": CT_TYPE_NAME[p["type"]],
        "index_macro": declare(f"{macro}_{ident(p['name']).upper()}_IDX"),
    } for p in d["points"]]
    offsets = [(p["field"], off) for p, off in zip(points, point_offsets(d["points"]))]
    offsets += [("ts", ts), ("quality", quality)]
    assertions = []
    for field, off in offsets:
        tag = f"{base}_{field}"
        declare(f"{tag}_layout_check")       # GNU99 fallback is a typedef
        assertions.append((field, off, tag))
    size_tag = f"{base}_size"
    declare(f"{size_tag}_layout_check")
    codec = None
    if mode == "func":
        codec = {
            "bytes_macro": declare(f"{macro}_BLOB_BYTES"),
            "bytes": vsz + 5 * n,
            "pack": declare(f"{name}_pack_{di}"),
            "unpack": declare(f"{name}_unpack_{di}"),
            "spans": [(0, 0, vsz), (ts, vsz, 4 * n), (quality, vsz + 4 * n, n)],
        }
    return {
        "name": d["name"],
        "points": points,
        "layout": lo,
        "id_macro": declare(f"{macro}_DOMAIN_ID"),
        "message": declare(f"{base}_msg_t"),
        "value_bytes": declare(f"{macro}_VALUE_BYTES"),
        "ts_offset": ts,
        "quality_offset": quality,
        "padding": ts - vsz,
        "offsets": assertions,
        "size_tag": size_tag,
        "message_bytes": quality + n,
        "codec": codec,
        "read_req": declare(f"{name}_read_req_{di}"),
        "worst_quality": declare(f"{name}_worst_quality_{di}"),
        "check": declare(f"{name}_check_{di}"),
        "desc": declare(f"sdbd_{di}"),
        "types": declare(f"sdbt_{di}"),
        "point_descs": declare(f"sdbp_{di}"),
        "point_names": declare(f"sdbn_{di}"),
    }


def template_context(name, doms, schema_id, version, mode, overrides):
    names = set()

    def declare(symbol):
        if symbol in names:
            fail(f"生成符号冲突: {symbol}")
        names.add(symbol)
        return symbol

    pre = name.upper()
    for suffix in ("SCHEMA_ID", "SCHEMA_VERSION", "MSG_ALIGN", "ASSERT"):
        declare(f"{pre}_{suffix}")
    layout = declare(f"sdbus_schema_{name}")
    lay, data_size = compute_layout(doms)
    return {
        "stem": name,
        "prefix": pre,
        "guard": declare(f"SDBUS_SCHEMA_{pre}_H"),
        "schema_id": schema_id,
        "version": version,
        "layout": layout,
        "init": declare(layout + "_init"),
        "layout_domains": declare(f"sdbl_{name}"),
        "check_domain": declare("check_domain"),
        "data_size": data_size,
        "domains": [domain_context(name, d, lo, overrides.get(d["name"], mode), declare)
                    for d, lo in zip(doms, lay)],
    }


def main():
    ap = argparse.ArgumentParser(description="SDBus 点表 → 绑定生成器")
    ap.add_argument("schema", help="点表文件（.json 必收；.yaml 需 PyYAML）")
    ap.add_argument("-o", "--outdir", default=".", help="输出目录")
    ap.add_argument("--name", default=None, help="schema 名（默认取点表的 schema 字段）")
    ap.add_argument("--name-max", type=int, default=32,
                    help="SDBUS_NAME_MAX（含 NUL，默认 32）")
    ap.add_argument("--unpack", choices=("cast", "func"), default="cast",
                    help="func 额外生成无填充的主机序 pack/unpack")
    ap.add_argument("--unpack-domain", action="append", default=[], metavar="DOMAIN=MODE",
                    help="覆盖单个域的 unpack 模式（可重复）")
    ap.add_argument("--diff", metavar="NEW", help="比较当前点表与 NEW，不生成代码")
    a = ap.parse_args()

    if a.name_max < 2:
        fail("--name-max 必须 >= 2")
    try:
        from jinja2 import Environment, FileSystemLoader, StrictUndefined, TemplateError
        from jsonschema import Draft7Validator
    except ModuleNotFoundError as error:
        fail(f"缺少 Python 依赖 {error.name}；请运行 python3 -m pip install -r tools/requirements.txt")

    validator = Draft7Validator(load_schema(TOOLS_DIR / "point_table.schema.json"))
    sch = validate(a.schema, validator, a.name_max)
    if a.diff:
        new = validate(a.diff, validator, a.name_max)
        result = classify(sch, new)
        print(result)
        if result == "breaking" and schema_version(new) <= schema_version(sch):
            fail("breaking schema change requires a higher version")
        return
    name = a.name or sch.get("schema")
    if not name:
        fail("缺少 schema 名（--name 或点表 'schema' 字段）")
    if not isinstance(name, str) or not name.isascii() or not name.isidentifier():
        fail("schema 名必须是合法标识符: %r" % name)

    doms = sch["domains"]
    overrides = {}
    for option in a.unpack_domain:
        domain, _, mode = option.rpartition("=")
        if domain not in {d["name"] for d in doms} or mode not in ("cast", "func"):
            fail("--unpack-domain 必须为已知域=cast 或 已知域=func: %r" % option)
        overrides[domain] = mode
    name = name.lower()
    version = schema_version(sch)
    canonical = json.dumps(dict(sch, schema=name, version=version),
                           sort_keys=True, separators=(",", ":"), ensure_ascii=False)
    schema_id = hashlib.sha256(canonical.encode("utf-8")).hexdigest()

    context = template_context(name, doms, schema_id, version, a.unpack, overrides)
    env = Environment(loader=FileSystemLoader(TOOLS_DIR / "templates"),
                      undefined=StrictUndefined, trim_blocks=True,
                      lstrip_blocks=True, keep_trailing_newline=True, autoescape=False)
    env.filters["c_string"] = c_string
    try:
        header = env.get_template("schema.h.j2").render(context)
        source = env.get_template("schema.c.j2").render(context)
    except TemplateError as error:
        fail(f"C 模板渲染失败: {error}")
    base = name + "_schema"
    outputs = format_c_outputs({base + ".c": source, base + ".h": header})
    os.makedirs(a.outdir, exist_ok=True)
    for filename, contents in outputs.items():
        with open(os.path.join(a.outdir, filename), "w", encoding="utf-8") as f:
            f.write(contents)
    print("gen_binding: %s.c/.h（%d 域，data_size=%d）"
          % (os.path.join(a.outdir, base), len(doms), context["data_size"]))


if __name__ == "__main__":
    main()
