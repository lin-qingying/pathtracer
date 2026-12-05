#!/usr/bin/env python3
"""Generate C++ and Java fixed-layout bindings from bridge/frame.idl.

Usage:
    python tools/gen_structs.py            # generate files
    python tools/gen_structs.py --check    # CI: fail if generated files are stale

No third-party dependencies. Deterministic output.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
IDL = ROOT / "bridge" / "frame.idl"
CPP_OUT = ROOT / "native" / "include" / "frame_generated.h"
JAVA_OUT = (
    ROOT
    / "mod/src/main/java/com/minecraftpathtracer/bridge/FrameLayout.java"
)

SCALARS = {
    "u8": (1, "uint8_t"),
    "i8": (1, "int8_t"),
    "u16": (2, "uint16_t"),
    "i16": (2, "int16_t"),
    "u32": (4, "uint32_t"),
    "i32": (4, "int32_t"),
    "u64": (8, "uint64_t"),
    "i64": (8, "int64_t"),
    "f32": (4, "float"),
    "f64": (8, "double"),
}

JAVA_GET = {
    "u8": "get",
    "i8": "get",
    "u16": "getShort",
    "i16": "getShort",
    "u32": "getInt",
    "i32": "getInt",
    "u64": "getLong",
    "i64": "getLong",
    "f32": "getFloat",
    "f64": "getDouble",
}
JAVA_PUT = {
    "u8": "put",
    "i8": "put",
    "u16": "putShort",
    "i16": "putShort",
    "u32": "putInt",
    "i32": "putInt",
    "u64": "putLong",
    "i64": "putLong",
    "f32": "putFloat",
    "f64": "putDouble",
}
JAVA_TYPE = {
    "u8": "byte",
    "i8": "byte",
    "u16": "short",
    "i16": "short",
    "u32": "int",
    "i32": "int",
    "u64": "long",
    "i64": "long",
    "f32": "float",
    "f64": "double",
}


class ParseError(Exception):
    pass


def parse(text: str):
    version = None
    magic = None
    structs: list[tuple[str, list[tuple]]] = []
    cur_name = None
    cur_fields = []

    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("version"):
            version = int(line.split()[1], 0)
            continue
        if line.startswith("magic"):
            magic = int(line.split()[1], 0)
            continue
        m = re.fullmatch(r"struct\s+(\w+)\s*\{", line)
        if m:
            if cur_name is not None:
                raise ParseError(f"line {lineno}: nested struct")
            cur_name = m.group(1)
            cur_fields = []
            continue
        if line == "}":
            if cur_name is None:
                raise ParseError(f"line {lineno}: unmatched }}")
            structs.append((cur_name, cur_fields))
            cur_name = None
            continue
        m = re.fullmatch(r"(\w+)\s+(\w+)\s*(\[\s*(\d+)\s*\])?\s*;", line)
        if not m:
            raise ParseError(f"line {lineno}: cannot parse '{line}'")
        typ, name, _, count = m.groups()
        cur_fields.append((typ, name, int(count) if count else 1))

    if version is None or magic is None or not structs:
        raise ParseError("missing version, magic, or structs")
    return version, magic, structs


def compute_layout(structs):
    sizes = {}
    aligns = {}
    fields = {}  # name -> [(type, name, count, offset, size, align)]

    for sname, flist in structs:
        off = 0
        salign = 1
        laid = []
        for typ, fname, count in flist:
            if typ in SCALARS:
                esize, ealign = SCALARS[typ][0], SCALARS[typ][0]
                ctype = SCALARS[typ][1]
            elif typ in sizes:
                esize, ealign = sizes[typ], aligns[typ]
                ctype = typ
            else:
                raise ParseError(f"unknown type '{typ}' in {sname}")
            off = (off + ealign - 1) // ealign * ealign
            size = esize * count
            laid.append((typ, fname, count, off, size, ealign, ctype))
            off += size
            salign = max(salign, ealign)
        size = (off + salign - 1) // salign * salign
        sizes[sname] = size
        aligns[sname] = salign
        fields[sname] = laid
    return sizes, aligns, fields


def gen_cpp(version, magic, structs, sizes, aligns, fields) -> str:
    out = [
        "// GENERATED FILE - DO NOT EDIT. Regenerate: python tools/gen_structs.py",
        f"// Source: bridge/frame.idl (version {version})",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace mcptracer {",
        "",
        f"inline constexpr uint32_t FRAME_MAGIC = 0x{magic:08X}u;",
        f"inline constexpr uint32_t FRAME_VERSION = {version}u;",
        "",
    ]
    for sname, _ in structs:
        out.append(f"struct {sname} {{")
        for typ, fname, count, off, size, align, ctype in fields[sname]:
            if count == 1:
                out.append(f"  {ctype} {fname};")
            else:
                out.append(f"  {ctype} {fname}[{count}];")
        out.append("};")
        out.append(
            f"static_assert(sizeof({sname}) == {sizes[sname]}, "
            f'"{sname} size mismatch");'
        )
        out.append(
            f"static_assert(alignof({sname}) == {aligns[sname]}, "
            f'"{sname} align mismatch");'
        )
        for typ, fname, count, off, size, align, ctype in fields[sname]:
            out.append(
                f"static_assert(offsetof({sname}, {fname}) == {off}, "
                f'"{sname}.{fname} offset mismatch");'
            )
        out.append("")
    out.append("}  // namespace mcptracer")
    return "\n".join(out) + "\n"


def gen_java(version, magic, structs, sizes, aligns, fields) -> str:
    out = [
        "// GENERATED FILE - DO NOT EDIT. Regenerate: python tools/gen_structs.py",
        f"// Source: bridge/frame.idl (version {version})",
        "package com.minecraftpathtracer.bridge;",
        "",
        "import java.nio.ByteBuffer;",
        "import java.nio.ByteOrder;",
        "",
        "public final class FrameLayout {",
        f"  public static final int MAGIC = 0x{magic:08X};",
        f"  public static final int VERSION = {version};",
        "  public static final ByteOrder ORDER = ByteOrder.LITTLE_ENDIAN;",
        "",
        "  private FrameLayout() {}",
        "",
    ]
    for sname, _ in structs:
        out.append(f"  public static final class {sname} {{")
        out.append(f"    public static final int SIZE = {sizes[sname]};")
        for typ, fname, count, off, size, align, ctype in fields[sname]:
            out.append(f"    public static final int {fname.upper()} = {off};")
            if count > 1:
                out.append(
                    f"    public static final int {fname.upper()}_STRIDE = {size // count};"
                )
                out.append(f"    public static final int {fname.upper()}_COUNT = {count};")
        out.append("    private " + sname + "() {}")
        out.append("  }")
        out.append("")

    out.extend(
        [
            "  // Little-endian scalar access. Offsets come from the nested classes above.",
        ]
    )
    for key in SCALARS:
        jt = JAVA_TYPE[key]
        out.append(
            f"  public static {jt} get{key.upper()}(ByteBuffer b, int off) {{ "
            f"return b.order(ORDER).{JAVA_GET[key]}(off); }}"
        )
        out.append(
            f"  public static void put{key.upper()}(ByteBuffer b, int off, {jt} v) {{ "
            f"b.order(ORDER).{JAVA_PUT[key]}(off, v); }}"
        )
    out.extend(
        [
            "",
            "  public static boolean validateHeader(ByteBuffer b, int base) {",
            "    return getU32(b, base + FrameHeader.MAGIC) == MAGIC",
            "        && getU32(b, base + FrameHeader.VERSION) == VERSION;",
            "  }",
            "}",
        ]
    )
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="verify generated files are current")
    args = ap.parse_args()

    text = IDL.read_text(encoding="utf-8")
    version, magic, structs = parse(text)
    sizes, aligns, fields = compute_layout(structs)
    cpp = gen_cpp(version, magic, structs, sizes, aligns, fields)
    java = gen_java(version, magic, structs, sizes, aligns, fields)

    targets = [(CPP_OUT, cpp), (JAVA_OUT, java)]
    if args.check:
        for path, content in targets:
            if not path.exists() or path.read_text(encoding="utf-8") != content:
                print(f"STALE: {path.relative_to(ROOT)}", file=sys.stderr)
                print("Run: python tools/gen_structs.py", file=sys.stderr)
                return 1
        print("OK: generated bindings are current")
        return 0

    for path, content in targets:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        print(f"WROTE: {path.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except ParseError as e:
        print(f"IDL error: {e}", file=sys.stderr)
        sys.exit(2)
