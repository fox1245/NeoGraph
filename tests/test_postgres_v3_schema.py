#!/usr/bin/env python3
"""Contract tests for cmake/postgres_v3_schema.py and src/program/postgres_v3_schema/postgres_v3_schema.json."""

from __future__ import annotations

import ast
import copy
import importlib.util
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
GENERATOR_SCRIPT = ROOT / "cmake" / "postgres_v3_schema.py"
SCHEMA_JSON = ROOT / "src" / "program" / "postgres_v3_schema" / "postgres_v3_schema.json"
CONFIG_JSON = ROOT / "src" / "program" / "record_schema" / "configuration.json"


def _load_generator():
    spec = importlib.util.spec_from_file_location("postgres_v3_schema_mod", GENERATOR_SCRIPT)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Could not load {GENERATOR_SCRIPT}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


GEN = _load_generator()


class PostgresV3SchemaGeneratorTests(unittest.TestCase):
    def setUp(self) -> None:
        self.base = json.loads(SCHEMA_JSON.read_text(encoding="utf-8"))
        self.cfg = json.loads(CONFIG_JSON.read_text(encoding="utf-8"))

    def test_no_regex_import(self) -> None:
        tree = ast.parse(GENERATOR_SCRIPT.read_text(encoding="utf-8"), filename=str(GENERATOR_SCRIPT))
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    self.assertNotEqual(alias.name.split(".")[0], "re")
            elif isinstance(node, ast.ImportFrom) and node.module is not None:
                self.assertNotEqual(node.module.split(".")[0], "re")

    def test_valid_schema_renders(self) -> None:
        rendered = GEN.render_header(copy.deepcopy(self.base), record_configuration=copy.deepcopy(self.cfg))
        self.assertIn("kUniqueViolationSqlState", rendered)
        self.assertIn("kForeignKeyViolationSqlState", rendered)
        self.assertIn("kSerializationFailureSqlState", rendered)
        self.assertIn("kDeadlockDetectedSqlState", rendered)
        self.assertIn('kDeadlockDetectedSqlState = "40P01"', rendered)
        self.assertIn("kWriterGeneration", rendered)
        self.assertIn("kWriterGenerationSetting", rendered)
        self.assertIn("kV2WriteGuardFunctionName", rendered)
        self.assertIn("kV2WriteGuardTriggerName", rendered)
        self.assertIn("kV2V3StreamGuardFunctionName", rendered)
        self.assertIn("kV2V3StreamGuardTriggerName", rendered)
        self.assertIn("kV2WriteGuardLockKey", rendered)
        self.assertIn("kV2WriteTargetsV3ConstraintName", rendered)
        self.assertIn("kInstallLegacyV2WriteGuardSql", rendered)
        self.assertIn("kInstallV2V3StreamGuardSql", rendered)
        self.assertIn("kLegacyV2GuardedTables", rendered)
        self.assertIn("kSelectRunFirstSequenceSql", rendered)
        self.assertIn("kSelectLineageFirstSequenceSql", rendered)
        self.assertIn("kSelectRelationFirstSequenceSql", rendered)
        self.assertIn("kLockV2RunHeadSql", rendered)
        self.assertIn("kLockV2LineageHeadSql", rendered)
        self.assertIn("kLockV2RelationHeadSql", rendered)
        self.assertIn("kShareLockV2RunHeadSql", rendered)
        self.assertIn("kShareLockV2RelationHeadSql", rendered)
        self.assertIn("kLockOwnerSharedTransactionSql", rendered)
        self.assertIn("kSelectRunOrdinalByScopeAndIdSql", rendered)
        self.assertIn("kSelectLineageOrdinalByScopeAndIdSql", rendered)
        self.assertIn("kSelectRunLineageIdByScopeSql", rendered)
        self.assertIn("kLockLineageRefUpdateSql", rendered)
        self.assertIn("kLockLineageRefShareSql", rendered)
        self.assertIn("kLockRunRefUpdateSql", rendered)
        self.assertIn("kLockRunRefShareSql", rendered)
        self.assertIn("kLockRelationRefUpdateSql", rendered)
        self.assertIn("kLockRelationRefShareSql", rendered)
        self.assertIn("kSelectSessionActivitySql", rendered)
        self.assertIn("pg_advisory_xact_lock_shared(hashtextextended($1::text, 0))", rendered)
        self.assertIn("AND from_v2 = $9::int8", rendered)
        self.assertIn("AND from_v2 = $5::int8", rendered)
        self.assertIn("NEW IS NOT DISTINCT FROM OLD", rendered)
        self.assertGreaterEqual(rendered.count("NEW IS NOT DISTINCT FROM OLD"), 2)
        self.assertIn("p.prosrc LIKE '%NEW IS NOT DISTINCT FROM OLD%'", rendered)
        self.assertIn("kExpectRelationRefAbsentGuardedSql", rendered)
        self.assertIn("kInsertGcStateIfAbsentSql", rendered)
        self.assertIn("kInsertOwnerWithGcStateSql", rendered)
        self.assertIn("kInsertSegmentEdgeSql", rendered)
        self.assertIn("kSelectGcStateSql", rendered)
        self.assertIn("kSelectGcStateForUpdateSql", rendered)
        self.assertIn("kSetGcEdgesCheckedSql", rendered)
        self.assertIn("kBumpGcEpochSql", rendered)
        self.assertIn("kSelectSegmentEdgesByOwnerSql", rendered)
        self.assertIn("kDeleteOutgoingSegmentEdgesBySrcSql", rendered)
        self.assertIn("kSelectOwnerRunSegmentsSql", rendered)
        self.assertIn("kSelectOwnerLineageSegmentsSql", rendered)
        self.assertIn("kSelectOwnerRelationSegmentsSql", rendered)
        self.assertIn("kSelectOwnerRunRefsSql", rendered)
        self.assertIn("kSelectOwnerLineageRefsSql", rendered)
        self.assertIn("kSelectOwnerRelationRefsSql", rendered)
        self.assertIn("kSelectOwnerGenerationIndexesSql", rendered)
        self.assertIn("kSelectOwnerEffectIndexesSql", rendered)
        self.assertIn("kSelectOwnerCapsuleIndexesSql", rendered)
        self.assertIn("kSelectOwnerSynthesisIndexesSql", rendered)
        self.assertIn("kSelectOwnerChildIndexesSql", rendered)
        self.assertIn("kSelectOwnerHasFromV2Sql", rendered)
        self.assertIn("kDeleteOwnerRunEffectIndexesSql", rendered)
        self.assertIn("kDeleteOwnerRunCapsuleIndexesSql", rendered)
        self.assertIn("kDeleteOwnerRunSynthesisIndexesSql", rendered)
        self.assertIn("kDeleteRunRefSql", rendered)
        self.assertIn("kDeleteOwnerLineageGenerationsSql", rendered)
        self.assertIn("kDeleteLineageRefSql", rendered)
        self.assertIn("kDeleteOwnerParentChildIndexesSql", rendered)
        self.assertIn("kDeleteRelationRefSql", rendered)
        self.assertIn("kDeleteRunSegmentGuardedSql", rendered)
        self.assertIn("kDeleteLineageSegmentGuardedSql", rendered)
        self.assertIn("kDeleteRelationSegmentGuardedSql", rendered)
        self.assertIn("kSelectMigrationStateSql", rendered)
        self.assertIn("kUpsertMigrationStateSql", rendered)
        self.assertIn("kSelectHasAnyReencodedStreamSql", rendered)
        self.assertIn("kSelectReencodedStreamSql", rendered)
        self.assertIn("kInsertReencodedStreamSql", rendered)
        self.assertIn("kDeleteReencodedStreamSql", rendered)
        self.assertIn("kSelectV2HeadTablesPresenceSql", rendered)
        self.assertIn("kSelectAnyV2RunHeadSql", rendered)
        self.assertIn("kSelectAnyV2LineageHeadSql", rendered)
        self.assertIn("kSelectAnyV2RelationHeadSql", rendered)
        self.assertIn("COALESCE(rr.from_v2 = 1, false)", rendered)
        self.assertIn("kSelectSharedBlobSql", rendered)
        self.assertIn("kSelectSharedBlobsBatchSql", rendered)
        self.assertIn("kUpsertSharedBlobSql", rendered)
        self.assertIn("kUpsertSharedBlobsBatchSql", rendered)
        self.assertIn("kInsertSegmentBlobEdgeSql", rendered)
        self.assertIn("kInsertSegmentBlobEdgesBatchSql", rendered)
        self.assertIn("kSelectHasSegmentBlobEdgeSql", rendered)
        self.assertIn("kDeleteSegmentBlobEdgesBySrcSql", rendered)
        self.assertIn("kSelectUnreferencedSharedBlobDigestsSql", rendered)
        self.assertIn("kDeleteSharedBlobIfUnreferencedSql", rendered)
        self.assertIn("kSavepointGcBlobDeleteSql", rendered)
        self.assertIn("kRollbackToSavepointGcBlobDeleteSql", rendered)
        self.assertIn("kReleaseSavepointGcBlobDeleteSql", rendered)
        self.assertIn("kCreateIndexStatements", rendered)
        self.assertIn("neograph_program_v3_segment_blob_edge_blob_fk", rendered)
        self.assertIn("neograph_program_v3_segment_blob_edge_blob_idx", rendered)
        self.assertIn("ON DELETE RESTRICT", rendered)

    def test_reserved_sql_words_are_refused_as_identifiers_and_listed_as_data(self) -> None:
        reserved_doc = json.loads(
            (ROOT / "src" / "program" / "postgres_v3_schema" / "postgres_reserved_words.json").read_text(
                encoding="utf-8"
            )
        )
        self.assertEqual(GEN.RESERVED_WORDS, {word.lower() for word in reserved_doc["reserved"]})

        def with_extra_column(name: str):
            doc = copy.deepcopy(self.base)
            doc["tables"][0]["columns"].append({"name": name, "type": "BIGINT"})
            return doc

        # A word that is not reserved is accepted; each reserved one is refused before any SQL is emitted.
        GEN.validate_schema(with_extra_column("note_count"), record_configuration=copy.deepcopy(self.cfg))
        for word in ("order", "user", "check", "table", "select", "primary", "references", "authorization"):
            with self.subTest(word=word):
                with self.assertRaises(ValueError) as caught:
                    GEN.validate_schema(with_extra_column(word), record_configuration=copy.deepcopy(self.cfg))
                self.assertIn("reserved", str(caught.exception))
        # Every identifier the declaration itself uses is outside the list.
        for tbl in self.base["tables"]:
            self.assertNotIn(tbl["name"], GEN.RESERVED_WORDS)
            for col in tbl["columns"]:
                self.assertNotIn(col["name"], GEN.RESERVED_WORDS)

    def test_invalid_identifiers_refused(self) -> None:
        def expect_bad(mutator, label: str) -> None:
            doc = copy.deepcopy(self.base)
            mutator(doc)
            with self.subTest(case=label):
                with self.assertRaises(ValueError):
                    GEN.validate_schema(doc, record_configuration=copy.deepcopy(self.cfg))

        expect_bad(lambda d: d.__setitem__("table_prefix", "neograph_program_v3; "), "table_prefix_semicolon")
        expect_bad(lambda d: d.__setitem__("table_prefix", "NeographUpper_"), "table_prefix_uppercase")
        expect_bad(lambda d: d.__setitem__("table_prefix", "a" * 60), "prefixed_table_over_63_bytes")
        expect_bad(lambda d: d.__setitem__("legacy_table_prefix", "neograph-bad_"), "legacy_prefix_hyphen")
        expect_bad(lambda d: d.__setitem__("cas_guard_table", "bad table"), "cas_guard_table_space")
        expect_bad(lambda d: d.__setitem__("cas_guard_constraint", 'bad"constraint'), "cas_guard_constraint_quote")
        expect_bad(lambda d: d.__setitem__("schema_lock_key", "bad lock; key"), "schema_lock_key_invalid")
        expect_bad(
            lambda d: d.__setitem__("legacy_relation_migration_lock_key", "bad lock; key"),
            "legacy_relation_migration_lock_key_invalid",
        )
        expect_bad(lambda d: d.pop("legacy_relation_migration_lock_key"), "legacy_relation_migration_lock_key_missing")
        expect_bad(lambda d: d.__setitem__("excluded_tables", ["bad;drop"]), "excluded_table_invalid")
        expect_bad(lambda d: d["legacy_v2_tables"].__setitem__(0, "neograph_bad;drop"), "legacy_v2_table_invalid")
        expect_bad(lambda d: d["legacy_v2_indexes"].__setitem__(0, "neograph_bad;drop"), "legacy_v2_index_invalid")
        expect_bad(lambda d: d.__setitem__("writer_generation", 0), "writer_generation_zero")
        expect_bad(lambda d: d.__setitem__("writer_generation", True), "writer_generation_bool")
        expect_bad(lambda d: d.__setitem__("writer_generation_setting", "no_dot"), "writer_generation_setting_nodot")
        expect_bad(
            lambda d: d.__setitem__("writer_generation_setting", "neograph.bad;setting"),
            "writer_generation_setting_semicolon",
        )
        expect_bad(
            lambda d: d.__setitem__("v2_write_guard_trigger", "neograph_guard_99_later"),
            "writer_guard_trigger_order",
        )
        expect_bad(
            lambda d: d.__setitem__("older_binary_guard_error_message", "bad'quote"),
            "older_binary_guard_error_quote",
        )
        expect_bad(
            lambda d: d["legacy_v2_guarded_tables"].append("neograph_unknown_legacy_table"),
            "legacy_v2_guarded_unknown",
        )
        expect_bad(
            lambda d: d["legacy_v2_guarded_tables"].pop(0),
            "legacy_v2_guarded_missing_stream_table",
        )
        expect_bad(lambda d: d["tables"][0].__setitem__("name", "codec_profile);--"), "table_name_sql_injection")
        expect_bad(
            lambda d: d["tables"][0]["columns"][0].__setitem__("name", "profile id"),
            "column_name_space",
        )
        expect_bad(
            lambda d: d["indexes"][0].__setitem__("name", "bad;idx"),
            "index_name_invalid",
        )
        expect_bad(
            lambda d: d["indexes"][0].__setitem__("name", "a" * 50),
            "index_name_over_63_bytes",
        )
        expect_bad(
            lambda d: d["indexes"][0].__setitem__("columns", ["no_such_col"]),
            "index_unknown_column",
        )
        expect_bad(
            lambda d: d["tables"][-1]["foreign_keys"][1].__setitem__("on_delete", "CASCADE"),
            "fk_on_delete_cascade_refused",
        )
        expect_bad(
            lambda d: d["tables"][-1]["foreign_keys"][1].__setitem__("name", "a" * 50),
            "fk_name_over_63_bytes",
        )

    def test_invalid_defaults_and_checks_refused(self) -> None:
        def expect_bad(mutator, label: str) -> None:
            doc = copy.deepcopy(self.base)
            mutator(doc)
            with self.subTest(case=label):
                with self.assertRaises(ValueError):
                    GEN.validate_schema(doc, record_configuration=copy.deepcopy(self.cfg))

        def mutate_run_ref_default(d) -> None:
            for tbl in d["tables"]:
                if tbl["name"] == "run_ref":
                    for col in tbl["columns"]:
                        if col["name"] == "from_v2":
                            col["default"] = "0); DROP TABLE x;--"

        def mutate_store_header_check(d) -> None:
            for tbl in d["tables"]:
                if tbl["name"] == "store_header":
                    tbl["columns"][0]["check"] = "id = 1; DROP TABLE x"

        def mutate_codec_profile_unknown_col(d) -> None:
            d["tables"][0]["columns"][0]["check"] = "no_such_col >= 0"

        def mutate_run_ref_unknown_table_check(d) -> None:
            for tbl in d["tables"]:
                if tbl["name"] == "run_ref":
                    tbl["table_checks"].append("bogus_col <= sequence")

        def mutate_run_ref_unbalanced_parens(d) -> None:
            for tbl in d["tables"]:
                if tbl["name"] == "run_ref":
                    tbl["table_checks"].append("sequence >= 1) OR (1 = 1")

        expect_bad(mutate_run_ref_default, "default_sql_injection")
        expect_bad(mutate_store_header_check, "check_sql_injection")
        expect_bad(mutate_codec_profile_unknown_col, "check_unknown_column")
        expect_bad(mutate_run_ref_unknown_table_check, "table_check_unknown_column")
        expect_bad(mutate_run_ref_unbalanced_parens, "table_check_unbalanced_parens")

    def test_write_format_numbers_come_from_declared_data(self) -> None:
        wf_setting = next(s for s in self.cfg["settings"] if s["name"] == "write_format")
        self.assertEqual(self.base["write_formats"], {"v2": 2, "v3": 3})
        self.assertEqual(wf_setting["default"], self.base["write_formats"]["v3"])
        self.assertEqual(wf_setting["allowed"], [self.base["write_formats"]["v2"], self.base["write_formats"]["v3"]])

        alt_data = copy.deepcopy(self.base)
        alt_cfg = copy.deepcopy(self.cfg)
        alt_data["write_formats"] = {"v2": 11, "v3": 19}
        sh_tbl = next(t for t in alt_data["tables"] if t["name"] == "store_header")
        wf_col = next(c for c in sh_tbl["columns"] if c["name"] == "write_format")
        wf_col["check"] = "write_format IN (11, 19)"
        for setting in alt_cfg["settings"]:
            if setting["name"] == "write_format":
                setting["default"] = 19
                setting["allowed"] = [11, 19]
        alt_header = GEN.render_header(alt_data, record_configuration=alt_cfg)
        self.assertIn("inline constexpr std::int64_t kV2WriteFormat = 11;", alt_header)
        self.assertIn("inline constexpr std::int64_t kV3WriteFormat = 19;", alt_header)

        bad_cfg_default = copy.deepcopy(self.cfg)
        for setting in bad_cfg_default["settings"]:
            if setting["name"] == "write_format":
                setting["default"] = 2
        with self.assertRaises(ValueError):
            GEN.validate_schema(copy.deepcopy(self.base), record_configuration=bad_cfg_default)


if __name__ == "__main__":
    unittest.main()
