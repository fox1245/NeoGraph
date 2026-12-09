#!/usr/bin/env python3
"""Unit tests for pure helper logic in scripts/check_older_binary_compatibility.py."""

from __future__ import annotations

import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_older_binary_compatibility as compat  # noqa: E402


class OlderBinaryCompatHelpersTest(unittest.TestCase):
    """Covers credential redaction, guard error checks, trigger inventory checks, and matrix summary gates."""

    def test_redact_conninfo_masks_uri_and_key_value_passwords(self) -> None:
        uri = "postgresql://ngtest:super_secret_pw@127.0.0.1:55432/neograph_test?sslmode=disable"
        red_uri = compat.redact_conninfo(f"connect failed for {uri}")
        self.assertNotIn("super_secret_pw", red_uri)
        self.assertIn("postgresql://ngtest:[REDACTED]@127.0.0.1:55432/neograph_test", red_uri)

        kv = "host=127.0.0.1 port=5432 user=ngtest password='my secret pw' dbname=neograph_test"
        red_kv = compat.redact_conninfo(kv)
        self.assertNotIn("my secret pw", red_kv)
        self.assertIn("password=[REDACTED]", red_kv)

        empty_user_uri = "postgresql://:empty_user_secret@127.0.0.1:5432/neograph_test"
        red_empty = compat.redact_conninfo(empty_user_uri)
        self.assertNotIn("empty_user_secret", red_empty)
        self.assertIn("postgresql://:[REDACTED]@127.0.0.1:5432/neograph_test", red_empty)

        escaped_kv = "host=127.0.0.1 password='my \\'secret\\' \\\\pw' dbname=neograph_test"
        self.assertEqual(
            compat.redact_conninfo(escaped_kv),
            "host=127.0.0.1 password=[REDACTED] dbname=neograph_test",
        )
        self.assertEqual(
            compat.redact_conninfo("password='trail\\\\' dbname=neograph_test"),
            "password=[REDACTED] dbname=neograph_test",
        )
        self.assertEqual(
            compat.redact_conninfo("password='x password=y z' dbname=neograph_test"),
            "password=[REDACTED] dbname=neograph_test",
        )
        self.assertEqual(
            compat.redact_conninfo("password=plain_secret dbname=neograph_test"),
            "password=[REDACTED] dbname=neograph_test",
        )
        self.assertEqual(compat.redact_conninfo("password="), "password=")

        import time

        unterminated = "password='" + r"\&" * 5000 + " dbname=neograph_test"
        t0 = time.monotonic()
        red_unterm = compat.redact_conninfo(unterminated)
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 1.0)
        self.assertEqual(red_unterm, "password=[REDACTED] dbname=neograph_test")

    def test_rewrite_postgres_dbname_handles_uri_and_keyword_formats(self) -> None:
        uri = "postgresql://ngtest:pw@127.0.0.1:55432/neograph_test?sslmode=disable"
        self.assertEqual(
            compat.rewrite_postgres_dbname(uri, "ng_compat_v0160_a1"),
            "postgresql://ngtest:pw@127.0.0.1:55432/ng_compat_v0160_a1?sslmode=disable",
        )
        kv = "host=127.0.0.1 dbname=neograph_test user=ngtest"
        self.assertEqual(
            compat.rewrite_postgres_dbname(kv, "ng_compat_v0160_a1"),
            "host=127.0.0.1 dbname=ng_compat_v0160_a1 user=ngtest",
        )
        with self.assertRaises(ValueError):
            compat.rewrite_postgres_dbname(uri, "bad; DROP DATABASE postgres;")

    def test_validate_guard_error_accepts_known_messages_and_rejects_unrelated_failures(self) -> None:
        compat.validate_guard_error("sqlite", "sqlite step failed: neograph: database requires a newer NeoGraph binary")
        compat.validate_guard_error("sqlite", "no such function: neograph_writer_generation")
        compat.validate_guard_error("postgres", "ERROR:  neograph: database requires a newer NeoGraph binary")

        for backend, bad_msg in (
            ("sqlite", "database is locked"),
            ("postgres", "connection to server at 127.0.0.1 refused"),
            ("postgres", "syntax error at or near SELECT"),
        ):
            with self.subTest(backend=backend, msg=bad_msg):
                with self.assertRaises(RuntimeError):
                    compat.validate_guard_error(backend, bad_msg)

    def test_verify_trigger_inventory_catches_missing_or_disabled_triggers(self) -> None:
        exp = compat.load_schema_expectations(REPO_ROOT)
        self.assertEqual(len(exp.sqlite_tables), 16)
        self.assertEqual(len(exp.postgres_tables), 16)

        sqlite_full = [
            (f"{exp.sqlite_prefix}{tbl}_{op}", tbl)
            for tbl in exp.sqlite_tables
            for op in ("ins", "upd", "del")
        ]
        matched_sq = compat.verify_trigger_inventory("sqlite", sqlite_full, exp)
        self.assertEqual(len(matched_sq), 48)

        with self.assertRaisesRegex(RuntimeError, "Missing SQLite"):
            compat.verify_trigger_inventory("sqlite", sqlite_full[:-1], exp)

        self.assertEqual(len(exp.postgres_stream_guard_tables), 4)

        pg_full = [
            {"table": tbl, "name": exp.postgres_write_trigger, "enabled": "O"}
            for tbl in exp.postgres_tables
        ] + [
            {"table": tbl, "name": exp.postgres_stream_trigger, "enabled": "O"}
            for tbl in exp.postgres_stream_guard_tables
        ]
        matched_pg = compat.verify_trigger_inventory("postgres", pg_full, exp)
        self.assertEqual(len(matched_pg), 20)

        pg_disabled = [dict(row) for row in pg_full]
        pg_disabled[0]["enabled"] = "D"
        with self.assertRaisesRegex(RuntimeError, "Missing or disabled PostgreSQL"):
            compat.verify_trigger_inventory("postgres", pg_disabled, exp)

        with self.assertRaisesRegex(RuntimeError, "Missing or disabled PostgreSQL"):
            compat.verify_trigger_inventory("postgres", pg_full[:-1], exp)

    def test_parse_probe_json_and_matrix_summary_fail_closed(self) -> None:
        ok = compat.parse_probe_json('{"ok": true, "result": "Published"}\n', "", 0)
        self.assertEqual(ok["result"], "Published")

        err = compat.parse_probe_json('{"ok": false, "error": "neograph: database requires a newer NeoGraph binary"}', "", 2, allow_error_json=True)
        self.assertFalse(err["ok"])

        with self.assertRaises(RuntimeError):
            compat.parse_probe_json('{"ok": true}', "", 1)

        passing_cases = {
            key: {"passed": True}
            for key in (
                "a_fresh_v3_refuses_old",
                "b_mixed_v2_v3_refuses_old",
                "d_reencode_resumable_idempotent",
                "e_triggers_survive_open",
                "f_graph_only_positive",
            )
        }
        passing_cases["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": False},
            "mixed_v3_new_run_read_by_old": {"found": False},
            "mixed_upgraded_v2_run_read_by_old": {"found": True, "stale_read": True},
        }
        compat.evaluate_matrix_summary({"sqlite": {"v0.16.0": passing_cases}, "postgres": {}}, require_postgres=False)
        with self.assertRaisesRegex(RuntimeError, "require-postgres"):
            compat.evaluate_matrix_summary({"sqlite": {"v0.16.0": passing_cases}, "postgres": {}}, require_postgres=True)

        bad_cases = dict(passing_cases)
        bad_cases["e_triggers_survive_open"] = {"passed": False}
        with self.assertRaisesRegex(RuntimeError, "Matrix failure"):
            compat.evaluate_matrix_summary({"sqlite": {"v0.16.0": bad_cases}, "postgres": {}}, require_postgres=False)

    def test_stratified_pre_0_13_upgrade_floor_evaluation(self) -> None:
        self.assertFalse(compat.tag_supports_legacy_v2_upgrade("v0.12.0"))
        self.assertFalse(compat.tag_supports_legacy_v2_upgrade("v0.12.1"))
        self.assertTrue(compat.tag_supports_legacy_v2_upgrade("v0.13.0"))
        self.assertTrue(compat.tag_supports_legacy_v2_upgrade("v0.16.0"))
        self.assertFalse(compat.tag_supports_postgres("v0.12.0"))
        self.assertFalse(compat.tag_supports_postgres("v0.12.1"))
        self.assertTrue(compat.tag_supports_postgres("v0.13.0"))
        self.assertTrue(compat.tag_supports_postgres("v0.13.0-rc.1"))
        self.assertTrue(compat.tag_supports_postgres("v0.16.0"))

        for bad_tag in ("v0.13", "main", "", "1.2"):
            with self.subTest(bad_tag=bad_tag):
                with self.assertRaises(ValueError):
                    compat.tag_supports_postgres(bad_tag)

        pre013_cases = {
            key: {"passed": True}
            for key in (
                "a_fresh_v3_refuses_old",
                "e_triggers_survive_open",
                "f_graph_only_positive",
                "pre_0_13_upgrade_refused",
            )
        }
        pre013_cases["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": False},
            "mixed_upgrade_supported": False,
        }
        full_cases = {
            key: {"passed": True}
            for key in (
                "a_fresh_v3_refuses_old",
                "b_mixed_v2_v3_refuses_old",
                "d_reencode_resumable_idempotent",
                "e_triggers_survive_open",
                "f_graph_only_positive",
            )
        }
        full_cases["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": False},
            "mixed_v3_new_run_read_by_old": {"found": False},
            "mixed_upgraded_v2_run_read_by_old": {"found": True, "stale_read": True},
        }

        compat.evaluate_matrix_summary(
            {
                "tags": ["v0.12.0", "v0.16.0"],
                "sqlite": {"v0.12.0": pre013_cases, "v0.16.0": full_cases},
                "postgres": {"v0.16.0": full_cases},
            },
            require_postgres=True,
        )

        with self.assertRaisesRegex(RuntimeError, "Missing SQLite matrix result"):
            compat.evaluate_matrix_summary(
                {"tags": ["v0.12.0", "v0.16.0"], "sqlite": {"v0.16.0": full_cases}, "postgres": {}},
                require_postgres=False,
            )

        with self.assertRaisesRegex(RuntimeError, "Missing PostgreSQL matrix result"):
            compat.evaluate_matrix_summary(
                {
                    "tags": ["v0.12.0", "v0.13.0", "v0.16.0"],
                    "sqlite": {"v0.12.0": pre013_cases, "v0.13.0": full_cases, "v0.16.0": full_cases},
                    "postgres": {"v0.16.0": full_cases},
                },
                require_postgres=True,
            )

        bad_mixed_c = dict(full_cases)
        bad_mixed_c["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": False},
            "mixed_v3_new_run_read_by_old": {"found": True},
            "mixed_upgraded_v2_run_read_by_old": {"found": True, "stale_read": True},
        }
        with self.assertRaisesRegex(RuntimeError, "Invalid mixed v3 read observation"):
            compat.evaluate_matrix_summary({"sqlite": {"v0.16.0": bad_mixed_c}, "postgres": {}}, require_postgres=False)

        bad_stale_c = dict(full_cases)
        bad_stale_c["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": False},
            "mixed_v3_new_run_read_by_old": {"found": False},
            "mixed_upgraded_v2_run_read_by_old": {"found": True, "stale_read": False},
        }
        with self.assertRaisesRegex(RuntimeError, "Invalid mixed v2 stale read"):
            compat.evaluate_matrix_summary({"sqlite": {"v0.16.0": bad_stale_c}, "postgres": {}}, require_postgres=False)

        with self.assertRaisesRegex(RuntimeError, "at least one SQLite tag"):
            compat.evaluate_matrix_summary({"sqlite": {"v0.12.0": pre013_cases}, "postgres": {}}, require_postgres=False)

        missing_pre_check = dict(pre013_cases)
        del missing_pre_check["pre_0_13_upgrade_refused"]
        with self.assertRaisesRegex(RuntimeError, "pre_0_13_upgrade_refused"):
            compat.evaluate_matrix_summary(
                {"sqlite": {"v0.12.0": missing_pre_check, "v0.16.0": full_cases}, "postgres": {}},
                require_postgres=False,
            )

        with self.assertRaisesRegex(RuntimeError, "PostgreSQL matrix run unexpectedly"):
            compat.evaluate_matrix_summary(
                {
                    "sqlite": {"v0.12.0": pre013_cases, "v0.16.0": full_cases},
                    "postgres": {"v0.12.0": pre013_cases, "v0.16.0": full_cases},
                },
                require_postgres=True,
            )

    def test_reuse_builds_invalidates_on_flags_source_warm_deps_and_probe_content(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            fake_probe = tmp_path / "older_binary_probe.cpp"
            fake_probe.write_text("// probe v1\n", encoding="utf-8")
            src_wt = tmp_path / "wt"
            src_wt2 = tmp_path / "wt2"
            src_wt.mkdir()
            src_wt2.mkdir()
            (src_wt / "CMakeLists.txt").write_text("# src\n", encoding="utf-8")
            (src_wt2 / "CMakeLists.txt").write_text("# src\n", encoding="utf-8")
            (src_wt / ".neograph_compat_tag_stamp.json").write_text(
                json.dumps({"tag": "v0.13.0", "commit": "abc123"}),
                encoding="utf-8",
            )
            probe_dir = tmp_path / "probe-tag"
            head_probe_dir = tmp_path / "probe-head"
            warm_a = tmp_path / "warm-a"
            warm_b = tmp_path / "warm-b"
            warm_a.mkdir()
            warm_b.mkdir()

            calls: list[list[str]] = []

            def fake_run(cmd: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                calls.append(cmd)
                if "-S" in cmd and "-B" in cmd:
                    bdir = pathlib.Path(cmd[cmd.index("-B") + 1])
                    bdir.mkdir(parents=True, exist_ok=True)
                    (bdir / "CMakeCache.txt").write_text("# cache\n", encoding="utf-8")
                elif len(cmd) >= 3 and cmd[1] == "--build":
                    bdir = pathlib.Path(cmd[2])
                    obj_dir = bdir / "CMakeFiles" / "older_binary_probe.dir"
                    obj_dir.mkdir(parents=True, exist_ok=True)
                    exe_name = "older_binary_probe.exe" if os.name == "nt" else "older_binary_probe"
                    (bdir / exe_name).write_text("bin\n", encoding="utf-8")
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            with mock.patch.object(compat, "PROBE_SOURCE", fake_probe), mock.patch.object(
                compat.subprocess, "run", side_effect=fake_run
            ):
                # 1. Cold build (not is_new, has_postgres=False) -> configure + build
                compat.build_probe_binary(
                    label="v0.13.0",
                    source_dir=src_wt,
                    probe_dir=probe_dir,
                    is_new=False,
                    has_postgres=False,
                    jobs=2,
                    warm_deps=None,
                    reuse_builds=True,
                )
                self.assertEqual(len(calls), 2)

                # 2. Exact reuse -> zero subprocess calls
                calls.clear()
                compat.build_probe_binary(
                    label="v0.13.0",
                    source_dir=src_wt,
                    probe_dir=probe_dir,
                    is_new=False,
                    has_postgres=False,
                    jobs=2,
                    warm_deps=None,
                    reuse_builds=True,
                )
                self.assertEqual(calls, [])

                # 3. Edit PROBE_SOURCE content AND force an OLDER mtime than exe -> rebuilds without reconfigure
                exe_path = probe_dir / "build" / ("older_binary_probe.exe" if os.name == "nt" else "older_binary_probe")
                exe_mtime = exe_path.stat().st_mtime
                fake_probe.write_text("// probe v2 changed\n", encoding="utf-8")
                os.utime(fake_probe, (exe_mtime - 100.0, exe_mtime - 100.0))
                calls.clear()
                compat.build_probe_binary(
                    label="v0.13.0",
                    source_dir=src_wt,
                    probe_dir=probe_dir,
                    is_new=False,
                    has_postgres=False,
                    jobs=2,
                    warm_deps=None,
                    reuse_builds=True,
                )
                self.assertEqual(len(calls), 1)
                self.assertEqual(calls[0][:2], ["cmake", "--build"])

                # 4. Toggle has_postgres=True -> clean reconfigure + build
                calls.clear()
                compat.build_probe_binary(
                    label="v0.13.0",
                    source_dir=src_wt,
                    probe_dir=probe_dir,
                    is_new=False,
                    has_postgres=True,
                    jobs=2,
                    warm_deps=None,
                    reuse_builds=True,
                )
                self.assertEqual(len(calls), 2)
                self.assertIn("-DNEOGRAPH_BUILD_POSTGRES=ON", calls[0])

                # 5. Switch source_dir from /wt to /wt2 (prefix trap check) -> clean reconfigure
                calls.clear()
                compat.build_probe_binary(
                    label="v0.13.0",
                    source_dir=src_wt2,
                    probe_dir=probe_dir,
                    is_new=False,
                    has_postgres=True,
                    jobs=2,
                    warm_deps=None,
                    reuse_builds=True,
                )
                self.assertEqual(len(calls), 2)
                self.assertIn(f"{src_wt2.resolve().as_posix()}", (probe_dir / "CMakeLists.txt").read_text(encoding="utf-8"))

                # 6. Switch warm_deps on is_new=True -> clean reconfigure
                compat.build_probe_binary(
                    label="HEAD",
                    source_dir=src_wt,
                    probe_dir=head_probe_dir,
                    is_new=True,
                    has_postgres=True,
                    jobs=2,
                    warm_deps=warm_a,
                    reuse_builds=True,
                )
                calls.clear()
                compat.build_probe_binary(
                    label="HEAD",
                    source_dir=src_wt,
                    probe_dir=head_probe_dir,
                    is_new=True,
                    has_postgres=True,
                    jobs=2,
                    warm_deps=warm_b,
                    reuse_builds=True,
                )
                self.assertEqual(len(calls), 2)
                self.assertIn(f"-DFETCHCONTENT_BASE_DIR={warm_b.resolve()}", calls[0])

            # 7. Tag extraction stamp checks
            with mock.patch.object(compat, "_resolve_tag_commit", return_value="abc123"):
                self.assertTrue(compat._is_tag_source_reusable(tmp_path, "v0.13.0", src_wt))
                self.assertFalse(compat._is_tag_source_reusable(tmp_path, "v0.13.0", src_wt2))
            with mock.patch.object(compat, "_resolve_tag_commit", return_value="def456"):
                self.assertFalse(compat._is_tag_source_reusable(tmp_path, "v0.13.0", src_wt))

    def test_format_temp_db_name_and_exit_exception_preservation(self) -> None:
        long_db = compat._format_temp_db_name("v0_16_0_very_long_custom_release_tag_reencode", "abcd1234")
        self.assertRegex(long_db, compat._TEMP_DB_RE)
        self.assertTrue(long_db.endswith("_abcd1234"))

        dummy_probe = compat.ProbeBinary(label="HEAD", binary_path=pathlib.Path("/bin/true"), has_postgres=True)

        def fail_create_or_drop(_probe: compat.ProbeBinary, args: list[str], **_: object) -> dict[str, object]:
            if args[0] == "pg-create-db":
                return {"ok": True}
            raise RuntimeError("drop failed for postgresql://ngtest:topsecret@127.0.0.1:5432/postgres")

        stderr_buf = io.StringIO()
        ctx = compat._PostgresTempDbCtx(
            "postgresql://ngtest:topsecret@127.0.0.1:5432/postgres",
            dummy_probe,
            "v0_16_0_very_long_custom_release_tag_reencode",
        )
        with mock.patch.object(compat, "_invoke_probe", side_effect=fail_create_or_drop), mock.patch.object(
            compat.sys, "stderr", stderr_buf
        ):
            with self.assertRaisesRegex(ValueError, "primary test failure"):
                with ctx:
                    raise ValueError("primary test failure")

        self.assertNotIn("topsecret", stderr_buf.getvalue())
        self.assertIn("[REDACTED]", stderr_buf.getvalue())


if __name__ == "__main__":
    unittest.main()
