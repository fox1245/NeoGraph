#!/usr/bin/env python3
"""Fail when a WebAssembly build is larger than its budget or links forbidden symbols, and report the sizes.

The report is a Markdown table on stdout; it is also appended to $GITHUB_STEP_SUMMARY when that is set, so a
workflow shows it in the job summary. Sizes are bytes: the .wasm as built, the .wasm gzipped at level 9, and
optionally the generated .js loader (reported, and checked when forbidden symbols are configured). Without a
budget a size is reported only; forbidden-symbol checks still gate when configured or passed via --forbid-symbol.
"""

from __future__ import annotations

import argparse
import gzip
import json
import os
import sys
from pathlib import Path
from typing import Any

WASM_MAGIC_AND_VERSION = b"\x00asm\x01\x00\x00\x00"


def kib(size: int) -> str:
    return f"{size / 1024:,.0f} KiB"


def _read_u32_leb(data: bytes | memoryview, offset: int) -> tuple[int, int]:
    result = 0
    shift = 0
    pos = offset
    length = len(data)
    while True:
        if pos >= length:
            raise ValueError(f"truncated u32 LEB128 at offset {offset}")
        byte = data[pos]
        pos += 1
        result |= (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            if shift == 28 and (byte & 0xF0) != 0:
                raise ValueError(f"overflow in u32 LEB128 at offset {offset}")
            return result, pos
        shift += 7
        if shift >= 35:
            raise ValueError(f"overlong u32 LEB128 at offset {offset}")


def _skip_sleb(data: bytes | memoryview, offset: int, max_bits: int = 64) -> int:
    pos = offset
    shift = 0
    length = len(data)
    while True:
        if pos >= length:
            raise ValueError(f"truncated signed LEB128 at offset {offset}")
        byte = data[pos]
        pos += 1
        shift += 7
        if (byte & 0x80) == 0:
            return pos
        if shift >= max_bits:
            raise ValueError(f"overlong signed LEB128 at offset {offset}")


def _read_name(data: bytes | memoryview, offset: int) -> tuple[str, int]:
    byte_len, pos = _read_u32_leb(data, offset)
    end = pos + byte_len
    if end > len(data):
        raise ValueError(f"truncated UTF-8 name at offset {offset}")
    return bytes(data[pos:end]).decode("utf-8", errors="replace"), end


def _skip_limits(data: bytes | memoryview, offset: int) -> int:
    if offset >= len(data):
        raise ValueError(f"truncated limits at offset {offset}")
    flags = data[offset]
    pos = offset + 1
    _, pos = _read_u32_leb(data, pos)
    if flags & 0x01:
        _, pos = _read_u32_leb(data, pos)
    return pos


def _skip_init_expr(data: bytes | memoryview, offset: int) -> tuple[int, bool]:
    pos = offset
    length = len(data)
    while pos < length:
        op = data[pos]
        pos += 1
        if op == 0x0B:  # end
            return pos, True
        if op == 0x41:  # i32.const
            pos = _skip_sleb(data, pos, 32)
        elif op == 0x42:  # i64.const
            pos = _skip_sleb(data, pos, 64)
        elif op == 0x43:  # f32.const
            pos += 4
        elif op == 0x44:  # f64.const
            pos += 8
        elif op in (0x23, 0xD2):  # global.get / ref.func
            _, pos = _read_u32_leb(data, pos)
        elif op == 0xD0:  # ref.null
            pos = _skip_sleb(data, pos, 33)
        elif op in (0x6A, 0x6B, 0x6C, 0x7C, 0x7D, 0x7E):  # extended-const i32/i64 add/sub/mul
            continue
        elif op == 0xFD and pos < length and data[pos] == 0x0C:  # v128.const
            pos += 17
        else:
            return offset, False
    raise ValueError(f"unterminated init_expr starting at offset {offset}")


def _parse_name_section(payload: bytes | memoryview) -> list[str]:
    names: list[str] = []
    pos = 0
    length = len(payload)
    while pos < length:
        sub_id = payload[pos]
        pos += 1
        sub_len, pos = _read_u32_leb(payload, pos)
        sub_end = pos + sub_len
        if sub_end > length:
            raise ValueError("truncated 'name' custom subsection")
        sub = payload[pos:sub_end]
        pos = sub_end
        spos = 0
        if sub_id == 0:
            mod_name, spos = _read_name(sub, 0)
            names.append(mod_name)
        elif sub_id in (1, 4, 5, 6, 7, 8, 9, 11):
            count, spos = _read_u32_leb(sub, 0)
            for _ in range(count):
                _, spos = _read_u32_leb(sub, spos)
                entry_name, spos = _read_name(sub, spos)
                names.append(entry_name)
        elif sub_id in (2, 3, 10):
            count, spos = _read_u32_leb(sub, 0)
            for _ in range(count):
                _, spos = _read_u32_leb(sub, spos)
                inner_count, spos = _read_u32_leb(sub, spos)
                for _ in range(inner_count):
                    _, spos = _read_u32_leb(sub, spos)
                    entry_name, spos = _read_name(sub, spos)
                    names.append(entry_name)
        else:
            continue
        if spos != len(sub):
            raise ValueError(f"trailing bytes in 'name' custom subsection {sub_id}")
    return names


def _parse_import_section(payload: bytes | memoryview) -> list[str]:
    imports: list[str] = []
    count, pos = _read_u32_leb(payload, 0)
    for _ in range(count):
        mod_name, pos = _read_name(payload, pos)
        field_name, pos = _read_name(payload, pos)
        if pos >= len(payload):
            raise ValueError("truncated import descriptor")
        kind = payload[pos]
        pos += 1
        if kind == 0:  # func
            _, pos = _read_u32_leb(payload, pos)
        elif kind == 1:  # table
            if pos >= len(payload):
                raise ValueError("truncated table import")
            pos = _skip_limits(payload, pos + 1)
        elif kind == 2:  # mem
            pos = _skip_limits(payload, pos)
        elif kind == 3:  # global
            pos += 2
            if pos > len(payload):
                raise ValueError("truncated global import")
        elif kind == 4:  # tag
            if pos >= len(payload):
                raise ValueError("truncated tag import")
            _, pos = _read_u32_leb(payload, pos + 1)
        else:
            raise ValueError(f"unsupported WASM import kind {kind}")
        imports.append(f"{mod_name}.{field_name}")
    if pos != len(payload):
        raise ValueError("trailing bytes in WASM import section")
    return imports


def _parse_export_section(payload: bytes | memoryview) -> list[str]:
    exports: list[str] = []
    count, pos = _read_u32_leb(payload, 0)
    for _ in range(count):
        exp_name, pos = _read_name(payload, pos)
        if pos >= len(payload):
            raise ValueError("truncated export descriptor")
        pos += 1  # kind
        _, pos = _read_u32_leb(payload, pos)
        exports.append(exp_name)
    if pos != len(payload):
        raise ValueError("trailing bytes in WASM export section")
    return exports


def _parse_data_section(payload: bytes | memoryview) -> list[bytes]:
    segments: list[bytes] = []
    count, pos = _read_u32_leb(payload, 0)
    for _ in range(count):
        mode, pos = _read_u32_leb(payload, pos)
        if mode == 0:  # active memidx 0
            pos, ok = _skip_init_expr(payload, pos)
            if not ok:
                return [bytes(payload)]
        elif mode == 1:  # passive
            pass
        elif mode == 2:  # active explicit memidx
            _, pos = _read_u32_leb(payload, pos)
            pos, ok = _skip_init_expr(payload, pos)
            if not ok:
                return [bytes(payload)]
        else:
            return [bytes(payload)]
        seg_len, pos = _read_u32_leb(payload, pos)
        seg_end = pos + seg_len
        if seg_end > len(payload):
            raise ValueError("truncated WASM data segment")
        segments.append(bytes(payload[pos:seg_end]))
        pos = seg_end
    if pos != len(payload):
        raise ValueError("trailing bytes in WASM data section")
    return segments


def extract_wasm_surfaces(data: bytes) -> dict[str, Any]:
    if len(data) < len(WASM_MAGIC_AND_VERSION) or data[:8] != WASM_MAGIC_AND_VERSION:
        raise ValueError("input is not a valid WebAssembly binary (missing magic/version header)")
    view = memoryview(data)
    pos = len(WASM_MAGIC_AND_VERSION)
    imports: list[str] = []
    exports: list[str] = []
    names: list[str] = []
    data_segments: list[bytes] = []

    while pos < len(view):
        sec_id = view[pos]
        pos += 1
        sec_len, pos = _read_u32_leb(view, pos)
        sec_end = pos + sec_len
        if sec_end > len(view):
            raise ValueError(f"truncated WASM section id={sec_id} at offset {pos}")
        payload = view[pos:sec_end]
        pos = sec_end
        if sec_id == 0:
            custom_name, cpos = _read_name(payload, 0)
            if custom_name == "name":
                names.extend(_parse_name_section(payload[cpos:]))
        elif sec_id == 2:
            imports.extend(_parse_import_section(payload))
        elif sec_id == 7:
            exports.extend(_parse_export_section(payload))
        elif sec_id == 11:
            data_segments.extend(_parse_data_section(payload))

    return {
        "imports": imports,
        "exports": exports,
        "names": names,
        "data_segments": data_segments,
    }


def find_forbidden_symbol_matches(
    wasm_data: bytes, forbidden: list[str], js_text: str | None = None
) -> list[tuple[str, str]]:
    if not forbidden:
        return []
    for sym in forbidden:
        if not sym:
            raise ValueError("forbidden symbol must not be empty")

    surfaces = extract_wasm_surfaces(wasm_data)
    matches: list[tuple[str, str]] = []
    for sym in forbidden:
        sym_bytes = sym.encode("utf-8")
        for imp in surfaces["imports"]:
            if sym in imp:
                matches.append((sym, f"import:{imp}"))
                break
        for exp in surfaces["exports"]:
            if sym in exp:
                matches.append((sym, f"export:{exp}"))
                break
        for name in surfaces["names"]:
            if sym in name:
                matches.append((sym, f"name:{name}"))
                break
        for idx, seg in enumerate(surfaces["data_segments"]):
            if sym_bytes in seg:
                matches.append((sym, f"data[{idx}]"))
                break
        if js_text is not None and sym in js_text:
            matches.append((sym, "js"))
    return matches


def resolve_target_config(args: argparse.Namespace) -> tuple[int | None, int | None, list[str]]:
    max_wasm = args.max_wasm
    max_gzip = args.max_gzip
    forbidden: list[str] = []
    if args.target:
        budgets_path: Path = args.budgets
        manifest = json.loads(budgets_path.read_text(encoding="utf-8"))
        headroom = float(manifest.get("headroom_ratio", 1.09))
        targets = manifest.get("targets", {})
        if args.target not in targets:
            raise ValueError(f"unknown target '{args.target}' in {budgets_path}")
        entry = targets[args.target]
        if max_wasm is None:
            max_wasm = entry.get("max_wasm_bytes")
            if max_wasm is None and entry.get("measured_wasm_bytes") is not None:
                max_wasm = int(entry["measured_wasm_bytes"] * headroom)
        if max_gzip is None:
            max_gzip = entry.get("max_gzip_bytes")
            if max_gzip is None and entry.get("measured_gzip_bytes") is not None:
                max_gzip = int(entry["measured_gzip_bytes"] * headroom)
        for item in entry.get("forbidden_symbols", []):
            if item not in forbidden:
                forbidden.append(item)

    for item in args.forbid_symbol:
        if item not in forbidden:
            forbidden.append(item)
    return max_wasm, max_gzip, forbidden


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--wasm", type=Path, required=True, help="the built .wasm file")
    parser.add_argument("--js", type=Path, help="the generated .js loader (reported and scanned for forbidden symbols)")
    parser.add_argument(
        "--budgets",
        type=Path,
        default=Path(__file__).with_name("size_budgets.json"),
        help="JSON file holding the size budgets",
    )
    parser.add_argument("--target", help="target entry name in the budgets JSON file (smoke, module, module_slim)")
    parser.add_argument("--max-wasm", type=int, help="budget for the .wasm in bytes")
    parser.add_argument("--max-gzip", type=int, help="budget for the gzipped .wasm in bytes")
    parser.add_argument(
        "--forbid-symbol",
        action="append",
        default=[],
        metavar="SYMBOL",
        help="fail if SYMBOL appears in WASM imports, exports, name section, data segments, or JS loader",
    )
    parser.add_argument("--label", default="WebAssembly build", help="heading of the report")
    args = parser.parse_args(argv)

    max_wasm, max_gzip, forbidden = resolve_target_config(args)

    data = args.wasm.read_bytes()
    wasm_size = len(data)
    gzip_size = len(gzip.compress(data, compresslevel=9, mtime=0))
    js_text = args.js.read_text(encoding="utf-8", errors="replace") if args.js else None

    rows = [
        (args.wasm.name, wasm_size, max_wasm),
        (f"{args.wasm.name} (gzip -9)", gzip_size, max_gzip),
    ]
    lines = [f"### {args.label}", "", "| File | Size | Budget | Used |", "|---|---:|---:|---:|"]
    failures: list[str] = []
    for name, size, budget in rows:
        if budget is None:
            lines.append(f"| {name} | {size:,} B ({kib(size)}) | not gated | |")
            if args.target:
                failures.append(f"size gate: {name} has no budget configured for target '{args.target}' (measured {size:,} B)")
            continue
        lines.append(f"| {name} | {size:,} B ({kib(size)}) | {budget:,} B ({kib(budget)}) | "
                     f"{100 * size / budget:.1f}% |")
        if size > budget:
            failures.append(f"size gate: {name} is {size:,} B, over its budget of {budget:,} B")
    if args.js:
        js_size = args.js.stat().st_size
        lines.append(f"| {args.js.name} | {js_size:,} B ({kib(js_size)}) | not gated | |")

    if forbidden:
        lines.append("")
        try:
            hits = find_forbidden_symbol_matches(data, forbidden, js_text=js_text)
        except ValueError as err:
            lines.append(f"Forbidden symbols checked: ERROR ({err})")
            failures.append(f"symbol gate: {err}")
        else:
            if hits:
                lines.append(f"Forbidden symbols checked: {len(forbidden)} ({len(hits)} violation(s))")
                for sym, where in hits:
                    failures.append(f"symbol gate: forbidden symbol '{sym}' found in {where}")
            else:
                lines.append(f"Forbidden symbols checked: {len(forbidden)} (0 matches)")

    report = "\n".join(lines) + "\n"
    print(report)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as handle:
            handle.write(report + "\n")

    for message in failures:
        print(message, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
