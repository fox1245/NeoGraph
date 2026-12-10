#!/usr/bin/env python3
"""Unit tests for wasm/size_gate.py and wasm/size_budgets.json."""

from __future__ import annotations

import importlib.util
import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SIZE_GATE_PATH = REPO_ROOT / "wasm" / "size_gate.py"
BUDGETS_PATH = REPO_ROOT / "wasm" / "size_budgets.json"

_SPEC = importlib.util.spec_from_file_location("wasm_size_gate", SIZE_GATE_PATH)
assert _SPEC and _SPEC.loader
size_gate = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(size_gate)


def _u32_leb(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def _wasm_name(text: str) -> bytes:
    raw = text.encode("utf-8")
    return _u32_leb(len(raw)) + raw


def _section(sec_id: int, payload: bytes) -> bytes:
    return bytes([sec_id]) + _u32_leb(len(payload)) + payload


def _build_wasm(
    *,
    imports: list[tuple[str, str, bytes]] | None = None,
    exports: list[tuple[str, int]] | None = None,
    func_names: list[str] | None = None,
    data_segments: list[tuple[int, bytes, bytes]] | None = None,
) -> bytes:
    parts = [b"\x00asm\x01\x00\x00\x00"]
    if imports:
        payload = bytearray(_u32_leb(len(imports)))
        for mod, field, desc in imports:
            payload += _wasm_name(mod) + _wasm_name(field) + desc
        parts.append(_section(2, bytes(payload)))
    if exports:
        payload = bytearray(_u32_leb(len(exports)))
        for name, idx in exports:
            payload += _wasm_name(name) + b"\x00" + _u32_leb(idx)
        parts.append(_section(7, bytes(payload)))
    if data_segments:
        payload = bytearray(_u32_leb(len(data_segments)))
        for mode, init_expr, raw in data_segments:
            payload += _u32_leb(mode)
            if mode == 2:
                payload += _u32_leb(0)
            if mode in (0, 2):
                payload += init_expr
            payload += _u32_leb(len(raw)) + raw
        parts.append(_section(11, bytes(payload)))
    if func_names:
        sub1 = bytearray(_u32_leb(len(func_names)))
        for idx, name in enumerate(func_names):
            sub1 += _u32_leb(idx) + _wasm_name(name)
        custom = _wasm_name("name") + b"\x01" + _u32_leb(len(sub1)) + bytes(sub1)
        parts.append(_section(0, custom))
    return b"".join(parts)


class WasmSizeGateTest(unittest.TestCase):
    def _run_cli(self, argv: list[str]) -> tuple[int, str, str]:
        out = io.StringIO()
        err = io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = size_gate.main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_clean_wasm_passes_target_and_forbid_symbol(self) -> None:
        wasm_bytes = _build_wasm(
            imports=[("env", "emscripten_notify_memory_growth", b"\x02\x00\x01")],
            exports=[("ng_smoke_run", 0)],
            func_names=["ng_smoke_run"],
            data_segments=[(0, b"\x41\x00\x0b", b"graph core ready\x00")],
        )
        with tempfile.TemporaryDirectory() as tmp:
            wasm_path = Path(tmp) / "smoke.wasm"
            js_path = Path(tmp) / "smoke.js"
            wasm_path.write_bytes(wasm_bytes)
            js_path.write_text("console.log('smoke ready');\n", encoding="utf-8")

            code, out, err = self._run_cli([
                "--wasm", str(wasm_path),
                "--js", str(js_path),
                "--budgets", str(BUDGETS_PATH),
                "--target", "smoke",
                "--forbid-symbol", "ZSTD_",
            ])
            self.assertEqual(code, 0, msg=err)
            self.assertEqual(err, "")
            self.assertIn("Forbidden symbols checked:", out)
            self.assertIn("(0 matches)", out)

    def test_catches_import_export_name_data_and_js_violations(self) -> None:
        # Active data segment uses i32.const 0x0B to verify LEB128 0x0B bytes do not confuse end opcode skipping.
        cases = [
            ("import", _build_wasm(
                imports=[("env", "memory", b"\x02\x00\x01"), ("env", "ZSTD_decompress", b"\x00\x00")],
            ), None, "ZSTD_decompress", "import:env.ZSTD_decompress"),
            ("export", _build_wasm(
                exports=[("ng_sqlite_create", 1)],
            ), None, "ng_sqlite_create", "export:ng_sqlite_create"),
            ("name", _build_wasm(
                func_names=["helper", "sqlite3_open_v2"],
            ), None, "sqlite3_", "name:sqlite3_open_v2"),
            ("data_mode0_leb_0b", _build_wasm(
                data_segments=[(0, b"\x41\x8b\x00\x0b", b"CREATE TABLE program_transition_runs_v3")],
            ), None, "program_transition_runs_v3", "data[0]"),
            ("data_mode1_passive", _build_wasm(
                data_segments=[(1, b"", b"streamed profile requires a dictionary")],
            ), None, "streamed profile requires a dictionary", "data[0]"),
            ("js_loader", _build_wasm(
                exports=[("main", 0)],
            ), "Module['NODEFS'] = true;", "NODEFS", "js"),
        ]
        for label, wasm_bytes, js_text, sym, expected_where in cases:
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                wasm_path = Path(tmp) / "test.wasm"
                wasm_path.write_bytes(wasm_bytes)
                argv = ["--wasm", str(wasm_path), "--forbid-symbol", sym]
                if js_text is not None:
                    js_path = Path(tmp) / "test.mjs"
                    js_path.write_text(js_text, encoding="utf-8")
                    argv.extend(["--js", str(js_path)])
                code, out, err = self._run_cli(argv)
                self.assertEqual(code, 1, msg=f"expected failure for {label}; stdout={out}")
                self.assertIn(sym, err)
                self.assertIn(expected_where, err)

    def test_invalid_wasm_header_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.wasm"
            bad.write_bytes(b"not a wasm binary")
            code, out, err = self._run_cli([
                "--wasm", str(bad),
                "--forbid-symbol", "ng_sqlite_create",
            ])
            self.assertEqual(code, 1)
            self.assertNotIn("(0 matches)", out)
            self.assertIn("ERROR", out)
            self.assertIn("not a valid WebAssembly binary", err)

    def test_budgets_manifest_integrity(self) -> None:
        manifest = json.loads(BUDGETS_PATH.read_text(encoding="utf-8"))
        targets = manifest["targets"]
        self.assertEqual(targets["smoke"]["max_wasm_bytes"], 6300000)
        self.assertEqual(targets["smoke"]["max_gzip_bytes"], 1950000)
        self.assertEqual(targets["module_slim"]["max_wasm_bytes"], 21500000)
        self.assertEqual(targets["module_slim"]["max_gzip_bytes"], 6300000)
        self.assertIn("ng_sqlite_create", targets["module_slim"]["forbidden_symbols"])
        self.assertIn("initialize_sqlite_v3_schema", targets["module_slim"]["forbidden_symbols"])
        self.assertIn("initialize_sqlite_v3_schema", targets["smoke"]["forbidden_symbols"])
        self.assertNotIn("forbidden_symbols", targets["module"])


if __name__ == "__main__":
    unittest.main()
