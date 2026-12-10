#!/usr/bin/env python3
"""Contract tests for cmake/sqlite_v3_schema.py and src/program/sqlite_v3_schema/sqlite_v3_schema.json."""

from __future__ import annotations

import ast
import copy
import importlib.util
import json
import re
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List, Tuple
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
GENERATOR_SCRIPT = ROOT / "cmake" / "sqlite_v3_schema.py"
SCHEMA_JSON = ROOT / "src" / "program" / "sqlite_v3_schema" / "sqlite_v3_schema.json"
RECORD_CONFIGURATION_JSON = ROOT / "src" / "program" / "record_schema" / "configuration.json"

EXPECTED_V3_TABLES: List[str] = [
    "codec_profile",
    "store_header",
    "owner",
    "lineage",
    "run",
    "run_segment",
    "lineage_segment",
    "relation_segment",
    "run_ref",
    "lineage_ref",
    "relation_ref",
    "effect_id_index",
    "capsule_index",
    "synthesis_head_index",
    "generation_index",
    "child_index",
    "gc_state",
    "segment_edge",
    "migration_state",
    "reencoded_stream",
    "shared_blob",
    "segment_blob_edge",
]

EXPECTED_V2_TABLES: List[str] = [
    "program_transition_run_heads_v2",
    "program_transition_event_log_v2",
    "program_transition_effect_log_v2",
    "program_transition_javascript_command_log_v2",
    "program_transition_context_log_v1",
    "program_transition_synthesis_log_v1",
    "program_transition_hook_outbox_log_v1",
    "program_run_lineage_heads_v1",
    "program_run_generations_v1",
    "program_run_generation_publications_v1",
    "program_run_lineage_history_v1",
    "program_run_lineage_runs_v1",
    "program_graph_migration_capsules_v1",
    "program_execution_leases_v1",
    "program_child_relation_heads_v1",
    "program_child_relations_v1",
    "program_child_relation_migration_v1",
]


def _load_generator() -> Any:
    if not GENERATOR_SCRIPT.is_file():
        raise FileNotFoundError(f"Missing generator script: {GENERATOR_SCRIPT}")
    spec = importlib.util.spec_from_file_location("sqlite_v3_schema", GENERATOR_SCRIPT)
    if spec is None or spec.loader is None:
        raise ImportError(f"Unable to load generator script: {GENERATOR_SCRIPT}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _load_schema_data() -> Dict[str, Any]:
    if not SCHEMA_JSON.is_file():
        raise FileNotFoundError(f"Missing schema JSON: {SCHEMA_JSON}")
    return json.loads(SCHEMA_JSON.read_text(encoding="utf-8"))


def _load_record_configuration() -> Dict[str, Any]:
    if not RECORD_CONFIGURATION_JSON.is_file():
        raise FileNotFoundError(f"Missing record configuration JSON: {RECORD_CONFIGURATION_JSON}")
    return json.loads(RECORD_CONFIGURATION_JSON.read_text(encoding="utf-8"))


def _extract_declared_sql_constants(header: str) -> List[Tuple[str, str]]:
    results: List[Tuple[str, str]] = []
    raw_pat = re.compile(
        r'inline constexpr std::string_view (k[A-Za-z0-9_]+)\s*=\s*R"ngsql\((.*?)\)ngsql";',
        re.DOTALL,
    )
    str_pat = re.compile(
        r'inline constexpr std::string_view (k[A-Za-z0-9_]+)\s*=\s*"((?:[^"\\]|\\.)*)";'
    )
    for match in raw_pat.finditer(header):
        results.append((match.group(1), match.group(2).strip()))
    for match in str_pat.finditer(header):
        name, raw = match.group(1), match.group(2)
        if not (name.endswith("Sql") or name.startswith("kConnectionPragma")):
            continue
        decoded = bytes(raw, "utf-8").decode("unicode_escape")
        results.append((name, decoded))
    return results


class SqliteV3SchemaTest(unittest.TestCase):
    def test_declared_tables_and_exclusions(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        mod.validate_schema(data)

        table_names = [t["name"] for t in data["tables"]]
        self.assertEqual(table_names, EXPECTED_V3_TABLES)
        for excluded in ("thread", "core_segment", "history_kinds"):
            self.assertNotIn(excluded, table_names)
            self.assertIn(excluded, data["excluded_tables"])
        self.assertEqual(data["legacy_v2_tables"], EXPECTED_V2_TABLES)
        self.assertEqual(data["writer_generation"], 1)
        self.assertEqual(data["writer_generation_function"], "neograph_writer_generation")
        self.assertEqual(data["older_binary_guard_trigger_prefix"], "neograph_guard_v2_")
        self.assertEqual(
            data["older_binary_guard_error_message"],
            "neograph: database requires a newer NeoGraph binary",
        )
        guarded = data["legacy_v2_guarded_tables"]
        self.assertEqual(len(guarded), 16)
        self.assertEqual(len(set(guarded)), 16)
        self.assertTrue(set(guarded).issubset(set(data["legacy_v2_tables"])))

        ordinal_tables = {t["name"]: t for t in data["tables"] if t["name"] in ("owner", "lineage", "run")}
        for name, tbl in ordinal_tables.items():
            self.assertFalse(tbl["without_rowid"], f"{name} must use rowid")
            self.assertTrue(tbl["strict"], f"{name} must be STRICT")
            ordinal_col = tbl["columns"][0]
            self.assertEqual(ordinal_col["name"], "ordinal")
            self.assertTrue(ordinal_col.get("primary_key", False))
            self.assertFalse(ordinal_col.get("autoincrement", False), f"{name} must not use AUTOINCREMENT")

    def test_validation_rejects_bad_schemas(self) -> None:
        mod = _load_generator()
        base = _load_schema_data()

        with_excluded = copy.deepcopy(base)
        with_excluded["tables"].append(copy.deepcopy(base["tables"][2]))
        with_excluded["tables"][-1]["name"] = "thread"
        with self.assertRaises(ValueError):
            mod.validate_schema(with_excluded)

        with_autoincrement = copy.deepcopy(base)
        with_autoincrement["tables"][2]["columns"][0]["autoincrement"] = True
        with self.assertRaises(ValueError):
            mod.validate_schema(with_autoincrement)

        with_bad_fk = copy.deepcopy(base)
        next(t for t in with_bad_fk["tables"] if t["name"] == "run_ref")["foreign_keys"][0]["ref_table"] = "nonexistent_table"
        with self.assertRaises(ValueError):
            mod.validate_schema(with_bad_fk)

        without_strict = copy.deepcopy(base)
        without_strict["tables"][0]["strict"] = False
        with self.assertRaises(ValueError):
            mod.validate_schema(without_strict)

    def test_generated_header_and_live_sqlite_execution(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        header_a = mod.render_header(data)
        header_b = mod.render_header(data)
        self.assertEqual(header_a, header_b)

        for name in EXPECTED_V3_TABLES:
            self.assertIn(f"CREATE TABLE IF NOT EXISTS {name} ", header_a)
        for name in EXPECTED_V2_TABLES:
            self.assertIn(f'"{name}"', header_a)

        ddl_list = mod.build_create_statements(data)
        fetch_sql = mod.build_fetch_segments_sql(data)

        conn = sqlite3.connect(":memory:")
        try:
            conn.execute("PRAGMA foreign_keys = ON;")
            fk_row = conn.execute("PRAGMA foreign_keys;").fetchone()
            self.assertEqual(fk_row, (1,))

            for stmt in ddl_list:
                conn.execute(stmt)
            self.assertEqual(conn.execute("PRAGMA foreign_key_check;").fetchall(), [])

            # FK enforcement must reject orphan run_ref insert.
            with self.assertRaises(sqlite3.IntegrityError):
                conn.execute(
                    "INSERT INTO run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES (1, 1, 1, 0, 'h1')"
                )

            # Single-row store_header constraint and write_format CHECK constraint.
            conn.execute(
                "INSERT INTO store_header(id, format_version, write_format, metadata_version) VALUES (1, 3, 2, 1)"
            )
            with self.assertRaises(sqlite3.IntegrityError):
                conn.execute(
                    "INSERT INTO store_header(id, format_version, write_format, metadata_version) VALUES (2, 3, 2, 1)"
                )
            with self.assertRaises(sqlite3.IntegrityError):
                conn.execute(
                    "UPDATE store_header SET write_format = 9 WHERE id = 1"
                )

            # Test generated batched kFetchSegmentsSql across all three segment tables.
            conn.execute("INSERT INTO owner(ordinal, owner_scope) VALUES (1, 'owner-a')")
            conn.execute("INSERT INTO lineage(ordinal, owner_ordinal, lineage_id) VALUES (30, 1, 'lin-1')")
            conn.execute("INSERT INTO run(ordinal, owner_ordinal, run_id, lineage_ordinal) VALUES (10, 1, 'run-1', 30)")
            conn.execute("INSERT INTO run(ordinal, owner_ordinal, run_id) VALUES (20, 1, 'child-1')")
            conn.execute(
                "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
                "VALUES (1, 10, 1, x'01', x'02', x'03')"
            )
            conn.execute(
                "INSERT INTO relation_segment(owner_ordinal, parent_run_ordinal, sequence, child_run_ordinal, header, body, peers) "
                "VALUES (1, 10, 2, 20, x'11', x'12', NULL)"
            )
            conn.execute(
                "INSERT INTO lineage_segment(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body, peers) "
                "VALUES (1, 30, 1, 1, x'21', x'22', x'23')"
            )

            encoded = "3:30:1;-1:-1:-1;2:10:2;1:10:1;3:30:1;"
            rows = conn.execute(fetch_sql, {"1": 1, "2": encoded}).fetchall()
            self.assertEqual(len(rows), 5)
            self.assertEqual(rows[0], (0, 3, 30, 1, b"\x21", b"\x22", b"\x23"))
            self.assertEqual(rows[1], (1, None, None, None, None, None, None))
            self.assertEqual(rows[2], (2, 2, 10, 2, b"\x11", b"\x12", None))
            self.assertEqual(rows[3], (3, 1, 10, 1, b"\x01", b"\x02", b"\x03"))
            self.assertEqual(rows[4], (4, 3, 30, 1, b"\x21", b"\x22", b"\x23"))
        finally:
            conn.close()

    def test_write_format_numbers_come_from_declared_data(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        cfg = _load_record_configuration()

        self.assertIn("write_formats", data)
        self.assertEqual(data["write_formats"], {"v2": 2, "v3": 3})

        wf_setting = next(s for s in cfg["settings"] if s["name"] == "write_format")
        self.assertEqual(wf_setting["default"], data["write_formats"]["v3"])
        self.assertEqual(wf_setting["allowed"], [data["write_formats"]["v2"], data["write_formats"]["v3"]])

        header = mod.render_header(data, record_configuration=cfg)
        self.assertIn("inline constexpr std::int64_t kV2WriteFormat = 2;", header)
        self.assertIn("inline constexpr std::int64_t kV3WriteFormat = 3;", header)

        # Ensure cmake/sqlite_v3_schema.py does not contain hardcoded integer literals for write formats.
        tree = ast.parse(GENERATOR_SCRIPT.read_text(encoding="utf-8"), filename=str(GENERATOR_SCRIPT))
        hardcoded_wf_literals = [
            node.lineno
            for node in ast.walk(tree)
            if isinstance(node, ast.Constant)
            and isinstance(node.value, int)
            and not isinstance(node.value, bool)
            and node.value in (2, 3)
        ]
        self.assertEqual(
            hardcoded_wf_literals,
            [],
            f"Unexpected integer literals 2/3 in {GENERATOR_SCRIPT} at lines {hardcoded_wf_literals}",
        )

        # Mutating declared write_formats and matching configuration must propagate cleanly.
        alt_data = copy.deepcopy(data)
        alt_cfg = copy.deepcopy(cfg)
        alt_data["write_formats"] = {"v2": 11, "v3": 19}
        sh_tbl = next(t for t in alt_data["tables"] if t["name"] == "store_header")
        wf_col = next(c for c in sh_tbl["columns"] if c["name"] == "write_format")
        wf_col["check"] = "write_format IN (11, 19)"
        for setting in alt_cfg["settings"]:
            if setting["name"] == "write_format":
                setting["default"] = 19
                setting["allowed"] = [11, 19]
        alt_header = mod.render_header(alt_data, record_configuration=alt_cfg)
        self.assertIn("inline constexpr std::int64_t kV2WriteFormat = 11;", alt_header)
        self.assertIn("inline constexpr std::int64_t kV3WriteFormat = 19;", alt_header)
        self.assertNotIn("kV2WriteFormat = 2;", alt_header)
        self.assertNotIn("kV3WriteFormat = 3;", alt_header)

        # Mismatches against record_configuration or store_header.write_format CHECK must fail validation.
        bad_cfg_allowed = copy.deepcopy(cfg)
        for setting in bad_cfg_allowed["settings"]:
            if setting["name"] == "write_format":
                setting["allowed"] = [2, 4]
        with self.assertRaises(ValueError):
            mod.validate_schema(data, record_configuration=bad_cfg_allowed)

        bad_cfg_default = copy.deepcopy(cfg)
        for setting in bad_cfg_default["settings"]:
            if setting["name"] == "write_format":
                setting["default"] = 2
        with self.assertRaises(ValueError):
            mod.validate_schema(data, record_configuration=bad_cfg_default)

        bad_check = copy.deepcopy(data)
        next(
            c
            for c in next(t for t in bad_check["tables"] if t["name"] == "store_header")["columns"]
            if c["name"] == "write_format"
        )["check"] = "write_format IN (1, 3)"
        with self.assertRaises(ValueError):
            mod.validate_schema(bad_check, record_configuration=cfg)

        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            out_h = tmp / "generated.h"
            bad_cfg_path = tmp / "bad_cfg.json"
            bad_cfg_path.write_text(json.dumps(bad_cfg_allowed), encoding="utf-8")
            bad_proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(GENERATOR_SCRIPT),
                    "generate",
                    "--schema",
                    str(SCHEMA_JSON),
                    "--record-configuration",
                    str(bad_cfg_path),
                    "--output",
                    str(out_h),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad_proc.returncode, 0)
            ok_proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(GENERATOR_SCRIPT),
                    "generate",
                    "--schema",
                    str(SCHEMA_JSON),
                    "--record-configuration",
                    str(RECORD_CONFIGURATION_JSON),
                    "--output",
                    str(out_h),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(ok_proc.returncode, 0, ok_proc.stderr)

    def test_generation_prepares_every_statement_against_declared_schema(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        cfg = _load_record_configuration()

        source_text = GENERATOR_SCRIPT.read_text(encoding="utf-8")
        self.assertNotIn('_ = _col("owner", 0)', source_text)

        executed_sql: List[str] = []
        real_connect = sqlite3.connect

        class SpyConnection(sqlite3.Connection):
            def execute(self, sql: str, parameters: Any = ()) -> sqlite3.Cursor:
                executed_sql.append(sql)
                return super().execute(sql, parameters)

        def tracked_connect(database: Any, *args: Any, **kwargs: Any) -> sqlite3.Connection:
            if database == ":memory:":
                kwargs.setdefault("factory", SpyConnection)
            return real_connect(database, *args, **kwargs)

        with mock.patch.object(mod.sqlite3, "connect", side_effect=tracked_connect):
            header = mod.render_header(data, record_configuration=cfg)

        self.assertTrue(executed_sql, "Expected render_header to validate DDL and SQL via sqlite3 :memory:")

        for ddl in mod.build_create_statements(data):
            self.assertIn(ddl, executed_sql)

        declared_sqls = _extract_declared_sql_constants(header)
        self.assertTrue(declared_sqls)
        explained_bodies = {
            sql[len("EXPLAIN\n"):].strip()
            for sql in executed_sql
            if sql.startswith("EXPLAIN\n")
        }
        for const_name, sql_text in declared_sqls:
            self.assertIn(
                sql_text.strip(),
                explained_bodies,
                f"Generated SQL constant {const_name} was not prepared via EXPLAIN during render_header",
            )

        # Removing a declared legacy head table must fail generation via SQLite prepare error.
        missing_head = copy.deepcopy(data)
        missing_head["legacy_v2_head_tables"] = [
            tbl for tbl in missing_head["legacy_v2_head_tables"]
            if tbl["name"] != "program_child_relation_heads_v1"
        ]
        with self.assertRaises(ValueError) as ctx:
            mod.render_header(missing_head, record_configuration=cfg)
        self.assertIsInstance(ctx.exception.__cause__, sqlite3.OperationalError)
        self.assertIn("program_child_relation_heads_v1", str(ctx.exception.__cause__))

    def test_statement_naming_missing_column_fails_generation(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        cfg = _load_record_configuration()

        # Direct preparation failure for a generated statement naming a missing column.
        with self.assertRaises(ValueError) as ctx_direct:
            mod.prepare_generated_statements(
                data,
                [("kMissingColumnSql", "SELECT nonexistent_column FROM owner WHERE ordinal = ?1;")],
            )
        self.assertIsInstance(ctx_direct.exception.__cause__, sqlite3.OperationalError)
        self.assertIn("nonexistent_column", str(ctx_direct.exception.__cause__))

        # End-to-end render_header failure when a generated statement names a missing column.
        real_builder = mod.build_generated_statements

        def injected_builder(schema_data: Dict[str, Any]) -> List[Tuple[str, str]]:
            stmts = list(real_builder(schema_data))
            stmts.append(("kBrokenColumnSql", "SELECT undeclared_col FROM run WHERE ordinal = ?1;"))
            return stmts

        with mock.patch.object(mod, "build_generated_statements", side_effect=injected_builder):
            with self.assertRaises(ValueError) as ctx_render:
                mod.render_header(data, record_configuration=cfg)
        self.assertIsInstance(ctx_render.exception.__cause__, sqlite3.OperationalError)
        self.assertIn("undeclared_col", str(ctx_render.exception.__cause__))

    def test_every_generated_statement_names_the_main_schema(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        cfg = _load_record_configuration()

        # A table of the same name in the connection's temporary schema must never be the one a statement reads or
        # writes: generation refuses a statement that leaves the schema of a table to name resolution.
        unqualified = [
            ("kUnqualifiedReadSql", "SELECT ordinal FROM owner WHERE ordinal = ?1;"),
            ("kUnqualifiedUpdateSql", "UPDATE owner SET owner_scope = ?1 WHERE ordinal = ?2;"),
            ("kUnqualifiedSubquerySql",
             "SELECT EXISTS(SELECT 1 FROM main.run_ref) OR EXISTS(SELECT 1 FROM lineage_ref);"),
            ("kUnqualifiedLegacyHeadSql",
             "SELECT 1 FROM program_transition_run_heads_v2 WHERE owner_scope = ?1 AND run_id = ?2;"),
            ("kUnqualifiedDeleteSharedBlobSql",
             "DELETE FROM shared_blob WHERE owner_ordinal = ?1 AND digest = ?2;"),
            ("kUnqualifiedDeleteSubquerySql",
             "DELETE FROM main.shared_blob WHERE owner_ordinal = ?1 AND digest = ?2 "
             "AND NOT EXISTS (SELECT 1 FROM segment_blob_edge e WHERE e.owner_ordinal = ?1 AND e.blob_digest = ?2);"),
        ]
        for const_name, sql in unqualified:
            with self.subTest(const_name=const_name):
                with self.assertRaises(ValueError) as ctx:
                    mod.prepare_generated_statements(data, [(const_name, sql)])
                self.assertIn(const_name, str(ctx.exception))
                self.assertIsNone(ctx.exception.__cause__)

        mod.prepare_generated_statements(
            data, [("kQualifiedReadSql", "SELECT ordinal FROM main.owner WHERE ordinal = ?1;")])
        # Every statement the generator emits passes the same check.
        rendered = mod.render_header(data, record_configuration=cfg)
        self.assertIn("inline constexpr std::int64_t kWriterGeneration = 1;", rendered)
        self.assertIn(
            'inline constexpr std::string_view kWriterGenerationFunctionName = "neograph_writer_generation";',
            rendered,
        )
        self.assertIn("kCreateOlderBinaryGuardTriggerStatements = {", rendered)

    def test_temp_shadow_check_isolates_fk_trigger_compilation(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        statements = mod.build_generated_statements(data)
        delete_sql = dict(statements)["kDeleteSharedBlobIfUnreferencedSql"]

        explained_opcodes: List[Tuple[bool, List[str]]] = []
        real_connect = sqlite3.connect

        class SpyCursor:
            def __init__(self, inner: sqlite3.Cursor, sql: str, fk_enabled: bool) -> None:
                self._inner = inner
                self._sql = sql
                self._fk_enabled = fk_enabled

            @property
            def description(self) -> Any:
                return self._inner.description

            def fetchall(self) -> List[Any]:
                rows = self._inner.fetchall()
                if self._sql.strip() == f"EXPLAIN\n{delete_sql}":
                    explained_opcodes.append((self._fk_enabled, [row[1] for row in rows]))
                return rows

        class SpyConnection(sqlite3.Connection):
            def execute(self, sql: str, parameters: Any = ()) -> Any:
                fk_enabled = super().execute("PRAGMA foreign_keys;").fetchone() == (1,)
                cur = super().execute(sql, parameters)
                if sql.startswith("EXPLAIN\n"):
                    return SpyCursor(cur, sql, fk_enabled)
                return cur

        def tracked_connect(database: Any, *args: Any, **kwargs: Any) -> sqlite3.Connection:
            if database == ":memory:":
                kwargs.setdefault("factory", SpyConnection)
            return real_connect(database, *args, **kwargs)

        with mock.patch.object(mod.sqlite3, "connect", side_effect=tracked_connect):
            mod.prepare_generated_statements(data, statements)

        self.assertEqual(len(explained_opcodes), 2)
        pass1_fk, pass1_ops = explained_opcodes[0]
        pass2_fk, pass2_ops = explained_opcodes[1]
        self.assertTrue(pass1_fk, "Pass 1 must prepare ON DELETE RESTRICT statements with foreign_keys=ON")
        self.assertIn("Program", pass1_ops, "Pass 1 must compile the ON DELETE RESTRICT FK trigger program")
        self.assertFalse(
            pass2_fk,
            "Pass 2 must disable foreign_keys before each EXPLAIN even when PRAGMA foreign_keys=ON precedes it",
        )
        self.assertNotIn("Program", pass2_ops, "Pass 2 must not compile internal FK triggers against TEMP shadows")

    def test_older_binary_guard_triggers_and_validation(self):
        import copy
        import importlib.util
        import json
        import sqlite3
        from pathlib import Path

        repo_root = Path(__file__).resolve().parents[1]
        schema_path = repo_root / "src" / "program" / "sqlite_v3_schema" / "sqlite_v3_schema.json"
        rec_cfg_path = repo_root / "schemas" / "record_configuration.json"
        gen_path = repo_root / "cmake" / "sqlite_v3_schema.py"
        spec = importlib.util.spec_from_file_location("sqlite_v3_schema_gen_slice_g", gen_path)
        self.assertIsNotNone(spec)
        mod = importlib.util.module_from_spec(spec)
        assert spec.loader is not None
        spec.loader.exec_module(mod)

        data = json.loads(schema_path.read_text(encoding="utf-8"))
        cfg = json.loads(rec_cfg_path.read_text(encoding="utf-8")) if rec_cfg_path.exists() else None

        stmts = mod.build_older_binary_guard_trigger_statements(data)
        self.assertEqual(len(stmts), len(data["legacy_v2_guarded_tables"]) * 3)
        self.assertEqual(len(stmts), 48)
        mod.verify_older_binary_guard_triggers(data)

        invalid_cases = [
            ("writer_generation", 0),
            ("writer_generation", True),
            ("writer_generation_function", "1bad_ident"),
            ("older_binary_guard_trigger_prefix", "bad-prefix"),
            ("older_binary_guard_error_message", "bad ' quote"),
            ("legacy_v2_guarded_tables", []),
            ("legacy_v2_guarded_tables", [data["legacy_v2_guarded_tables"][0]] * 2),
            ("legacy_v2_guarded_tables", [data["legacy_v2_guarded_tables"][0], "nonexistent_legacy_table"]),
        ]
        for key, bad_val in invalid_cases:
            bad = copy.deepcopy(data)
            bad[key] = bad_val
            with self.assertRaises(ValueError, msg=f"expected ValueError for {key}={bad_val!r}"):
                mod.validate_schema(bad, record_configuration=cfg)

        conn = sqlite3.connect(":memory:")
        try:
            for tbl in data["legacy_v2_guarded_tables"]:
                conn.execute(f"CREATE TABLE main.{tbl} (x INTEGER PRIMARY KEY);")
                conn.execute(f"INSERT INTO main.{tbl}(x) VALUES (1);")
            for stmt in stmts:
                conn.execute(stmt)

            for tbl in data["legacy_v2_guarded_tables"]:
                self.assertEqual(conn.execute(f"SELECT x FROM main.{tbl};").fetchall(), [(1,)])

            first_tbl = data["legacy_v2_guarded_tables"][0]
            with self.assertRaises(sqlite3.OperationalError):
                conn.execute(f"INSERT INTO main.{first_tbl}(x) VALUES (2);")
            with self.assertRaises(sqlite3.OperationalError):
                conn.execute(f"UPDATE main.{first_tbl} SET x = 2 WHERE x = 1;")
            with self.assertRaises(sqlite3.OperationalError):
                conn.execute(f"DELETE FROM main.{first_tbl} WHERE x = 1;")
            self.assertEqual(conn.execute(f"SELECT x FROM main.{first_tbl};").fetchall(), [(1,)])

            conn.create_function(data["writer_generation_function"], 0, lambda: 0)
            for sql in (
                f"INSERT INTO main.{first_tbl}(x) VALUES (2);",
                f"UPDATE main.{first_tbl} SET x = 2 WHERE x = 1;",
                f"DELETE FROM main.{first_tbl} WHERE x = 1;",
            ):
                with self.assertRaises(sqlite3.IntegrityError) as ctx:
                    conn.execute(sql)
                self.assertIn(data["older_binary_guard_error_message"], str(ctx.exception))

            conn.create_function(data["writer_generation_function"], 0, lambda: data["writer_generation"])
            for tbl in data["legacy_v2_guarded_tables"]:
                conn.execute(f"INSERT INTO main.{tbl}(x) VALUES (2);")
                conn.execute(f"UPDATE main.{tbl} SET x = 3 WHERE x = 2;")
                conn.execute(f"DELETE FROM main.{tbl} WHERE x = 3;")
                self.assertEqual(conn.execute(f"SELECT x FROM main.{tbl};").fetchall(), [(1,)])
        finally:
            conn.close()

    def test_prefixed_schema_generation_and_validation(self) -> None:
        mod = _load_generator()
        data = _load_schema_data()
        cfg = _load_record_configuration()

        prefix = "harness_v3_"
        self.assertEqual(mod.validate_table_prefix(""), "")
        self.assertEqual(mod.validate_table_prefix(prefix), prefix)
        self.assertEqual(mod.validate_table_prefix("_" + "x" * 63), "_" + "x" * 63)

        bad_prefixes = [
            "1starts_with_digit",
            "bad-hyphen",
            "bad.dot",
            "bad space",
            "semi;colon",
            "a" * 65,
            "sqlite_",
            "SQLITE_v3_",
            mod._PREFIX_TEMPLATE_TOKEN,
        ]
        for bad in bad_prefixes:
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    mod.validate_table_prefix(bad)

        # Prefixed DDL and DML prepare cleanly against temp-table shadowing without unprefixed table leakage.
        prefixed_ddl = mod.build_create_statements(data, prefix=prefix)
        self.assertEqual(len(prefixed_ddl), len(EXPECTED_V3_TABLES))
        for name, stmt in zip(EXPECTED_V3_TABLES, prefixed_ddl):
            self.assertIn(f"CREATE TABLE IF NOT EXISTS {prefix}{name} ", stmt)
        run_ref_ddl = next(s for s in prefixed_ddl if f"{prefix}run_ref " in s)
        self.assertIn(f"REFERENCES {prefix}run ", run_ref_ddl)

        prefixed_stmts = mod.build_generated_statements(data, prefix=prefix)
        mod.prepare_generated_statements(data, prefixed_stmts, prefix=prefix)

        # Unqualified or unprefixed statement against prefixed temp tables must be rejected.
        with self.assertRaises(ValueError):
            mod.prepare_generated_statements(
                data,
                [("kLeakedUnprefixedSql", "SELECT ordinal FROM main.owner WHERE ordinal = ?1;")],
                prefix=prefix,
            )

        # Header renders unchanged empty-prefix SQL alongside namespace templates.
        rendered = mod.render_header(data, record_configuration=cfg)
        self.assertIn("namespace templates {", rendered)
        self.assertIn('inline constexpr std::string_view kPrefixToken = "{{P}}";', rendered)
        self.assertIn('inline constexpr std::array<std::string_view, 22> kV3TableBaseNames = {', rendered)
        self.assertIn('inline constexpr std::array<std::string_view, 22> kCreateTableTemplates = {', rendered)
        self.assertIn('inline constexpr std::string_view kSegmentBlobEdgeBlobFkConstraintName = "segment_blob_edge_blob_fk";', rendered)
        self.assertIn("kCreateIndexStatements = {", rendered)
        self.assertIn("kCreateIndexTemplates = {", rendered)
        self.assertIn(f"CONSTRAINT {prefix}segment_blob_edge_blob_fk FOREIGN KEY (owner_ordinal, blob_digest) REFERENCES {prefix}shared_blob (owner_ordinal, digest) ON DELETE RESTRICT", "\n".join(prefixed_ddl))
        prefixed_indexes = mod.build_create_index_statements(data, prefix=prefix)
        self.assertEqual(
            prefixed_indexes,
            [f"CREATE INDEX IF NOT EXISTS {prefix}segment_blob_edge_blob_idx ON {prefix}segment_blob_edge (owner_ordinal, blob_digest);"],
        )

        # Validate rejection of invalid FK on_delete and invalid index metadata.
        bad_on_delete = copy.deepcopy(data)
        next(t for t in bad_on_delete["tables"] if t["name"] == "segment_blob_edge")["foreign_keys"][1]["on_delete"] = "CASCADE"
        with self.assertRaises(ValueError):
            mod.validate_schema(bad_on_delete, record_configuration=cfg)
        bad_idx_tbl = copy.deepcopy(data)
        bad_idx_tbl["indexes"][0]["table"] = "missing_table"
        with self.assertRaises(ValueError):
            mod.validate_schema(bad_idx_tbl, record_configuration=cfg)
        bad_idx_col = copy.deepcopy(data)
        bad_idx_col["indexes"][0]["columns"] = ["missing_column"]
        with self.assertRaises(ValueError):
            mod.validate_schema(bad_idx_col, record_configuration=cfg)
        self.assertIn("kSelectOwnerOrdinalByScopeSqlTemplate = ", rendered)
        self.assertIn("kFetchSegmentsSqlTemplate = ", rendered)

        # Expanding templates with empty prefix must match the default constants identically.
        tmpl_token = mod._PREFIX_TEMPLATE_TOKEN
        tmpl_stmts = dict(mod.build_generated_statements(data, prefix=tmpl_token, allow_template=True))
        default_stmts = dict(mod.build_generated_statements(data))
        for name, default_sql in default_stmts.items():
            if name in tmpl_stmts:
                self.assertEqual(tmpl_stmts[name].replace(tmpl_token, ""), default_sql)

        # Live SQLite FK and batched segment fetch check under prefix.
        conn = sqlite3.connect(":memory:")
        try:
            conn.execute("PRAGMA foreign_keys = ON;")
            for stmt in prefixed_ddl:
                conn.execute(stmt)
            self.assertEqual(conn.execute("PRAGMA foreign_key_check;").fetchall(), [])
            with self.assertRaises(sqlite3.IntegrityError):
                conn.execute(
                    f"INSERT INTO {prefix}run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES (1, 1, 1, 0, 'h1')"
                )
            conn.execute(f"INSERT INTO {prefix}owner(ordinal, owner_scope) VALUES (1, 'owner-p')")
            conn.execute(f"INSERT INTO {prefix}run(ordinal, owner_ordinal, run_id) VALUES (10, 1, 'run-p')")
            conn.execute(
                f"INSERT INTO {prefix}run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
                "VALUES (1, 10, 1, x'aa', x'bb', NULL)"
            )
            fetch_prefixed = mod.build_fetch_segments_sql(data, prefix=prefix)
            rows = conn.execute(fetch_prefixed, {"1": 1, "2": "1:10:1;"}).fetchall()
            self.assertEqual(rows, [(0, 1, 10, 1, b"\xaa", b"\xbb", None)])
        finally:
            conn.close()


if __name__ == "__main__":
    unittest.main()
