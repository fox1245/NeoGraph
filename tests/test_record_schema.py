#!/usr/bin/env python3
"""Contract tests for cmake/record_schema.py (standard library only).

Every data rule refuses a minimal bad input on a temporary copy of the record schema directory, with a finding that
names the rule, the file and the member. The freeze check refuses every change to a frozen or released table that is
not an append with a new field table version. The generated tables are byte-identical across hash seeds, and the
record check walks the committed released fixture with no findings. File references stay inside their directories,
data nested deeper than the interpreter's recursion limit gives findings rather than an exception, and the sparse test
table set of tests/fixtures/record_schema/sparse generates.
"""

from __future__ import annotations

import contextlib
import copy
import importlib.util
import io
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "cmake" / "record_schema.py"
SCHEMA_DIR = ROOT / "src" / "program" / "record_schema"
JSON_SCHEMA_DIR = ROOT / "schemas"
COLUMNS_FILE = ROOT / "tests" / "fixtures" / "record_schema" / "sqlite_v2_columns.json"
SPARSE_SCHEMA_DIR = ROOT / "tests" / "fixtures" / "record_schema" / "sparse"
FIXTURE_DB = ROOT / "tests" / "fixtures" / "released" / "0.16.0" / "program" / "program.db"

spec = importlib.util.spec_from_file_location("record_schema", SCRIPT)
record_schema = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = record_schema
spec.loader.exec_module(record_schema)

EVENT = "tables/neograph-program-event.v2.json"
JOURNAL = "tables/neograph-program-journal-record.v1.json"
JOURNAL_V2 = "tables/neograph-program-journal-record.v2.json"
RUN_RECORD = "tables/neograph-program-run-record.v3.json"
INVOCATION = "tables/neograph-program-run-invocation.v1.json"
RESULT = "tables/neograph-program-result.v2.json"
PUBLICATION_V5 = "tables/neograph-program-transition-publication.v5.json"
CHILD_SYNTHESIS = "tables/neograph-program-child-synthesis-record.v1.json"
MIGRATION_RECEIPT_V1 = "tables/neograph-program-graph-migration-receipt.v1.json"
MIGRATION_RECEIPT_V2 = "tables/neograph-program-graph-migration-receipt.v2.json"
# The five fields the data change retypes from embedded to json, with the embedded target list each declares today.
# A test sets the type back to embedded from this list, so it exercises R31 before and after the data change.
RETYPED_EMBEDDED_FIELDS: List[Tuple[str, int, str, Tuple[str, ...]]] = [
    (CHILD_SYNTHESIS, 6, "parent_run", ("neograph-program-run-record",)),
    (CHILD_SYNTHESIS, 7, "parent_lineage", ("neograph-program-run-lineage",)),
    (CHILD_SYNTHESIS, 8, "parent_generation", ("neograph-program-run-generation",)),
    (MIGRATION_RECEIPT_V1, 3, "capsule", ("neograph-graph-migration-capsule",)),
    (MIGRATION_RECEIPT_V2, 3, "capsule", ("neograph-graph-migration-capsule",)),
]
# The format of JOURNAL and JOURNAL_V2, its only tables.
JOURNAL_FORMAT = "neograph-program-journal-record"
DICTIONARIES = "dictionaries.json"
CONFIGURATION = "configuration.json"
INVOCATION_SCHEMA = "schemas/program-run-invocation-v1.schema.json"
# The context artifact, context epoch and context assembly receipt tables, each with one member whose presence, set as
# given, no longer agrees with the required list of the table's JSON Schema, and the side of the comparison that member
# is then only on.
CONTEXT_TABLE_PRESENCE_EDITS: Dict[str, Tuple[str, str, str]] = {
    "tables/neograph-context-artifact.v1.json": ("source_feed_id", "absent-unless-set", "schema"),
    "tables/neograph-context-artifact.v2.json": ("stability_class", "required", "table"),
    "tables/neograph-context-epoch.v1.json": ("predecessor_id", "required", "table"),
    "tables/neograph-context-epoch.v2.json": ("break_reason", "required", "table"),
    "tables/neograph-context-assembly-receipt.v1.json": ("context_epoch_id", "absent-unless-set", "schema"),
    "tables/neograph-context-assembly-receipt.v2.json": ("encoder_family", "required", "table"),
}
DICTIONARY_ENTRY = {
    "id": 4194304,
    "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "byte_length": 2048,
    "field_table_versions": [1],
    "corpus_command": ["neograph-record-schema-corpus", "--set", "product"],
    "trainer": {"capacity": 2048, "level": 3, "d": 8, "f": 20, "steps": 4, "accel": 1, "k": 0},
}
# Positions in schema.json's table list, which the freeze's "tables" list follows.
TABLE_INDEX = {EVENT: 0, JOURNAL: 1, RUN_RECORD: 2, INVOCATION: 3, RESULT: 4, PUBLICATION_V5: 12}
# The records of the released fixture, embedded records included, per format and version.
RELEASED_FIXTURE_RECORDS = {
    "neograph-program-event/v2": 20,
    "neograph-program-journal-record/v1": 3,
    "neograph-program-result/v2": 2,
    "neograph-program-run-generation/v4": 2,
    "neograph-program-run-invocation/v1": 3,
    "neograph-program-run-lineage/v1": 5,
    "neograph-program-run-record/v3": 3,
    "neograph-program-transition-publication/v5": 2,
}
HOOK_OUTBOX_FORMAT = "neograph-hook-outbox-entry"


def _hook_outbox_entry() -> Dict[str, Any]:
    """A hook outbox entry as the journal stores it after a settled attempt: the invocation and the event are record
    texts held as strings, and the receipt is the execution receipt object with its external effect. The walk checks
    the declared types only, so the digests are well-formed placeholders."""
    invocation_id = "sha256:" + "2" * 64
    return {
        "format": HOOK_OUTBOX_FORMAT,
        "schema_version": 1,
        "id": "sha256:" + "1" * 64,
        "invocation": json.dumps({"format": "neograph-hook-invocation", "id": invocation_id}),
        "event": json.dumps({"format": "neograph-runtime-event", "id": "sha256:" + "3" * 64}),
        "state": "succeeded",
        "attempt_count": 1,
        "max_attempts": 2,
        "deadline_ms": 1000000,
        "fencing_token": 1,
        "lease_expires_at_ms": 0,
        "receipt": {
            "format": "neograph-hook-execution-receipt",
            "schema_version": 1,
            "id": "sha256:" + "4" * 64,
            "invocation_id": invocation_id,
            "attempt": 1,
            "state": "succeeded",
            "external_effect": {"receipt_id": "effect-receipt-1", "outcome_known": True, "succeeded": True,
                                "detail": "delivered"},
            "error": "",
        },
    }


# The released store fixture of the Core runtime stores, whose hook journal table holds no entry.
CORE_FIXTURE_DB = ROOT / "tests" / "fixtures" / "released" / "0.16.0" / "runtime_stores.sqlite"
CONTEXT_ARTIFACT_FORMAT = "neograph-context-artifact"
# The records the column map finds in the released Core store fixture: the one context artifact its context store
# holds, a required skill artifact that declares no stability class.
CORE_FIXTURE_RECORDS = {f"{CONTEXT_ARTIFACT_FORMAT}/v1": 1}
# The one stored column of standalone context artifacts, as (table, column): the Core context store's artifact table.
# Context epochs and the artifacts of a context publication are stored only inside the publication.
CONTEXT_ARTIFACT_COLUMN = ("ng_runtime_artifacts", "canonical")


def _context_artifact_v2() -> Dict[str, Any]:
    """A context artifact that declares its stability class, as the Core context store keeps it. The walk checks the
    declared types only, so the digests are well-formed placeholders."""
    return {
        "format": CONTEXT_ARTIFACT_FORMAT,
        "storage_schema_version": 2,
        "id": "sha256:" + "5" * 64,
        "kind": "derived_context",
        "producer_id": "summary-producer",
        "source_digest": "sha256:" + "6" * 64,
        "source_feed_id": "feed-1",
        "covers_from_sequence": 1,
        "covers_through_sequence": 2,
        "media_type": "text/markdown",
        "placement": "before_latest_user",
        "priority": 0,
        "required": False,
        "content": {"text": "The summary of the first two records."},
        "content_digest": "sha256:" + "7" * 64,
        "stability_class": "slow",
    }


# Each stored column of hook outbox entries, as (table, column): the released store fixture whose schema holds the
# table, the records the column map finds in that fixture as released, and the members other than the entry's text of
# the row the store's writer inserts for an entry. The program transition store keeps a log row per entry; the Core hook
# journal keeps one row per invocation with the number of the entry's state (succeeded is the fourth state).
HOOK_OUTBOX_COLUMNS: Dict[Tuple[str, str], Tuple[Path, Dict[str, int], Callable[[Dict[str, Any]], Dict[str, Any]]]] = {
    ("program_transition_hook_outbox_log_v1", "canonical_bytes"): (
        FIXTURE_DB,
        RELEASED_FIXTURE_RECORDS,
        lambda record: {"owner_scope": "owner-a", "run_id": "run-1",
                        "invocation_id": record["receipt"]["invocation_id"], "head_id": record["id"]},
    ),
    ("ng_hook_outbox", "canonical"): (
        CORE_FIXTURE_DB,
        CORE_FIXTURE_RECORDS,
        lambda record: {"invocation_id": record["receipt"]["invocation_id"], "state": 3},
    ),
}


Edit = Tuple[str, Callable[[Any], Any]]


def _edit_json(path: Path, fn: Callable[[Any], None]) -> None:
    with path.open("r", encoding="utf-8") as fh:
        data = json.load(fh)
    fn(data)
    with path.open("w", encoding="utf-8") as fh:
        json.dump(data, fh, indent=2)
        fh.write("\n")


def _edit_db_row(db_path: Path, table: str, column: str, fn: Callable[[Any], None]) -> None:
    conn = sqlite3.connect(str(db_path))
    try:
        row = conn.execute(
            f'SELECT rowid, "{column}" FROM "{table}" ORDER BY rowid LIMIT 1'
        ).fetchone()
        rowid, raw = row
        is_bytes = isinstance(raw, (bytes, bytearray, memoryview))
        text = bytes(raw).decode("utf-8") if is_bytes else raw
        doc = json.loads(text)
        fn(doc)
        updated_text = json.dumps(doc)
        updated_val = updated_text.encode("utf-8") if is_bytes else updated_text
        conn.execute(
            f'UPDATE "{table}" SET "{column}" = ? WHERE rowid = ?',
            (updated_val, rowid),
        )
        conn.commit()
    finally:
        conn.close()


def _swap(items: List[Any], a: int, b: int) -> None:
    items[a], items[b] = items[b], items[a]


def _swap_member(items: List[Any], a: int, b: int, key: str) -> None:
    items[a][key], items[b][key] = items[b][key], items[a][key]


def _set(path: Sequence[Any], value: Any) -> Callable[[Any], None]:
    def apply(doc: Any) -> None:
        target = doc
        for step in path[:-1]:
            target = target[step]
        target[path[-1]] = copy.deepcopy(value)

    return apply


def _delete(path: Sequence[Any]) -> Callable[[Any], None]:
    def apply(doc: Any) -> None:
        target = doc
        for step in path[:-1]:
            target = target[step]
        del target[path[-1]]

    return apply


def _configuration_doc() -> Dict[str, Any]:
    """The committed product configuration document."""
    return json.loads((SCHEMA_DIR / CONFIGURATION).read_text(encoding="utf-8"))


def _setting_index(doc: Dict[str, Any], name: str) -> int:
    """The position of the named setting in a configuration document."""
    for index, entry in enumerate(doc["settings"]):
        if entry.get("name") == name:
            return index
    raise AssertionError(f"the configuration declares no {name} setting")


def _array_row(line: str) -> str:
    """One stripped row of a generated array without what follows it: the separator, or the array's closing."""
    if line.endswith("};"):
        return line[:-2]
    return line[:-1] if line.endswith(",") else line


def _generated_array(text: str, declaration: str) -> List[str]:
    """The stripped rows of the generated array the declaration line opens, in order."""
    lines = text.split("\n")
    rows: List[str] = []
    for line in lines[lines.index(declaration) + 1:]:
        row = line.strip()
        rows.append(_array_row(row))
        if row.endswith("};"):
            return rows
    raise AssertionError(f"the array {declaration} is not closed")


def _type_nodes(type_spec: Any) -> int:
    if isinstance(type_spec, dict) and "list" in type_spec:
        return 1 + _type_nodes(type_spec["list"])
    return 1


def _committed() -> Dict[str, Any]:
    loaded, findings = record_schema.load_schema(SCHEMA_DIR)
    assert not findings, findings
    return loaded


# Deeper than the default recursion limit of every Python the generator supports, and well within what the JSON
# parser of Python 3.12 reads.
DEEP = 3000
# Deeper than any JSON parser of those Pythons reads.
BEYOND_THE_PARSER = 200000
_MARKER = "record-schema-test-marker"


def _deep_list_type(depth: int, leaf: Any) -> str:
    """The JSON text of a list type nested depth deep around leaf."""
    return '{"list": ' * depth + json.dumps(leaf) + "}" * depth


def _parser_accepts(text: str) -> bool:
    """Whether this interpreter's JSON parser reads the text (its nesting may exceed the parser's limit)."""
    try:
        json.loads(text)
        return True
    except RecursionError:
        return False


def _write_with_text(path: Path, member: Sequence[Any], text: str, append: bool = False) -> None:
    """Writes the JSON file with the member set to (or, with append, the list member extended by) the value whose JSON
    text is given. The text is placed where a marker string stands, so values of any depth are written as given."""
    _write_with_texts(path, [(member, text, append)])


def _write_with_texts(path: Path, placements: Sequence[Tuple[Sequence[Any], str, bool]]) -> None:
    """_write_with_text for several members of one file at once."""
    with path.open("r", encoding="utf-8") as fh:
        doc = json.load(fh)
    markers = []
    for index, (member, text, append) in enumerate(placements):
        marker = f"{_MARKER}-{index}"
        target = doc
        for step in member[:-1]:
            target = target[step]
        if append:
            target[member[-1]].append(marker)
        else:
            target[member[-1]] = marker
        markers.append((json.dumps(marker), text))
    written = json.dumps(doc, indent=2)
    for marker, text in markers:
        assert written.count(marker) == 1
        written = written.replace(marker, text)
    path.write_text(written + "\n", encoding="utf-8")


def _run_cli_in_process(argv: Sequence[str]) -> subprocess.CompletedProcess:
    out_buf = io.StringIO()
    err_buf = io.StringIO()
    rc = 0
    with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
        try:
            rc = record_schema.main(list(argv))
        except SystemExit as exc:
            if exc.code is None:
                rc = 0
            elif isinstance(exc.code, int):
                rc = exc.code
            else:
                print(str(exc.code), file=err_buf)
                rc = 1
    return subprocess.CompletedProcess(
        args=[str(SCRIPT), *argv],
        returncode=rc,
        stdout=out_buf.getvalue(),
        stderr=err_buf.getvalue(),
    )


class RecordSchemaTests(unittest.TestCase):
    maxDiff = None

    def _copy_dirs(self, tmp: str) -> Tuple[Path, Path, Path]:
        base = Path(tmp)
        schema_copy = base / "record_schema"
        json_schema_copy = base / "schemas"
        out_cpp = base / "a" / "b" / "out.cpp"
        shutil.copytree(SCHEMA_DIR, schema_copy)
        shutil.copytree(JSON_SCHEMA_DIR, json_schema_copy)
        return schema_copy, json_schema_copy, out_cpp

    def _run_generate(
        self, schema_dir: Path, json_schema_dir: Path, out_cpp: Path, env: Optional[Dict[str, str]] = None,
        extra: Sequence[str] = (),
    ) -> subprocess.CompletedProcess:
        argv = [
            "generate",
            "--schema-dir",
            str(schema_dir),
            "--json-schema-dir",
            str(json_schema_dir),
            "--output",
            str(out_cpp),
            *extra,
        ]
        if env is None:
            return _run_cli_in_process(argv)
        return subprocess.run(
            [sys.executable, str(SCRIPT), *argv],
            capture_output=True,
            text=True,
            env=env,
        )

    def _run_check_records(self, db_path: Path, schema_dir: Path = SCHEMA_DIR) -> subprocess.CompletedProcess:
        return _run_cli_in_process(
            [
                "check-records",
                "--schema-dir",
                str(schema_dir),
                "--columns",
                str(COLUMNS_FILE),
                "--db",
                str(db_path),
            ]
        )

    def _apply(self, s_dir: Path, js_dir: Path, edits: Sequence[Edit]) -> None:
        for rel, fn in edits:
            if rel.startswith("schemas/"):
                _edit_json(js_dir / rel[len("schemas/"):], fn)
            else:
                _edit_json(s_dir / rel, fn)

    def _generate_mutant(self, *edits: Edit) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._apply(s_dir, js_dir, edits)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if res.returncode != 0:
                self.assertFalse(out_cpp.exists(), "a refused run wrote its output")
            return res

    def _generated(self, *edits: Edit) -> str:
        """The generated text of a clean run over the committed data with the given edits."""
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._apply(s_dir, js_dir, edits)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            return out_cpp.read_text(encoding="utf-8")

    def _assert_refused(self, res: subprocess.CompletedProcess, rule: str, file_name: str, *members: str) -> None:
        """Exit 1, every stderr line is a finding, and one finding of the rule names the file and every member."""
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertNotIn("Traceback", res.stderr)
        lines = [line for line in res.stderr.splitlines() if line]
        self.assertTrue(lines, "no finding")
        for line in lines:
            self.assertTrue(line.startswith("record schema: R"), line)
        prefix = f"record schema: {rule} {file_name}: "
        matching = [line for line in lines if line.startswith(prefix) and all(m in line for m in members)]
        self.assertTrue(matching, f"no {rule} finding on {file_name} naming {members}:\n{res.stderr}")

    def _refused(self, rule: str, file_name: str, members: Sequence[str], *edits: Edit) -> None:
        self._assert_refused(self._generate_mutant(*edits), rule, file_name, *members)

    def _release(self, s_dir: Path, released_version: Optional[int] = None) -> None:
        shutil.copyfile(s_dir / "freeze" / "development.json", s_dir / "freeze" / "release-1.json")
        if released_version is not None:
            _edit_json(s_dir / "freeze" / "release-1.json", lambda d: d.__setitem__("field_table_version", released_version))
        _edit_json(s_dir / "schema.json", lambda d: d.__setitem__("released_freezes", ["freeze/release-1.json"]))

    def _set_version(self, s_dir: Path, version: int) -> None:
        _edit_json(s_dir / "schema.json", lambda d: d.__setitem__("field_table_version", version))
        _edit_json(s_dir / "freeze" / "development.json", lambda d: d.__setitem__("field_table_version", version))

    def _change_data_and_freeze(self, s_dir: Path, rel: str, fn: Callable[[Any], None]) -> None:
        """The same change in a data file and in the development freeze, as a deliberate edit makes it."""
        if rel == DICTIONARIES:
            _edit_json(s_dir / "dictionaries.json", lambda d: fn(d["dictionaries"]))
            _edit_json(s_dir / "freeze" / "development.json", lambda d: fn(d["dictionaries"]))
        elif rel in TABLE_INDEX:
            _edit_json(s_dir / rel, fn)
            _edit_json(s_dir / "freeze" / "development.json", lambda d: fn(d["tables"][TABLE_INDEX[rel]]))
        else:
            _edit_json(s_dir / rel, fn)
            _edit_json(s_dir / "freeze" / "development.json", fn)

    # ---- the committed data ----------------------------------------------------------------------------------

    def test_committed_data_generates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_cpp = Path(tmp) / "a" / "b" / "out.cpp"
            res = self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            self.assertTrue(out_cpp.exists())
            content = out_cpp.read_text(encoding="utf-8")
            self.assertIn("schema_data()", content)
            self.assertIn('"neograph-program-event"', content)
            self.assertIn('"program-run-invocation-v1.schema.json"', content)
            self.assertIn("DeclaredCodec::StreamedZstd", content)
            self.assertIn(f"static_assert(kNoIndex == {record_schema.INDEX_LIMIT},", content)

    def test_unchanged_output_is_not_rewritten(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_cpp = Path(tmp) / "out.cpp"
            self.assertEqual(self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp).returncode, 0)
            expected = out_cpp.read_bytes()
            os.utime(out_cpp, ns=(1_000_000_000, 1_000_000_000))
            self.assertEqual(self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp).returncode, 0)
            self.assertEqual(out_cpp.stat().st_mtime_ns, 1_000_000_000)
            out_cpp.write_bytes(expected[:-1])
            self.assertEqual(self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp).returncode, 0)
            self.assertEqual(out_cpp.read_bytes(), expected)
            self.assertNotIn(b"\r", expected)

    def test_generated_output_is_independent_of_hash_seeds(self) -> None:
        outputs = []
        with tempfile.TemporaryDirectory() as tmp:
            for seed in ("0", "1", "4242", "987654321"):
                env = dict(os.environ, PYTHONHASHSEED=seed)
                out_cpp = Path(tmp) / seed / "out.cpp"
                res = self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp, env=env)
                self.assertEqual(res.returncode, 0, res.stderr)
                outputs.append(out_cpp.read_bytes())
        for other in outputs[1:]:
            self.assertEqual(outputs[0], other)

    def test_findings_are_independent_of_hash_seeds(self) -> None:
        dropped = ["agent_id", "artifact", "budget", "correlation_id", "input", "run_id"]

        def drop(d: Any) -> None:
            for name in dropped:
                del d["properties"][name]
                d["required"].remove(name)

        stderrs = []
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, _ = self._copy_dirs(tmp)
            _edit_json(js_dir / "program-run-invocation-v1.schema.json", drop)
            for seed in ("0", "1", "4242", "987654321"):
                env = dict(os.environ, PYTHONHASHSEED=seed)
                res = self._run_generate(s_dir, js_dir, Path(tmp) / seed / "out.cpp", env=env)
                self.assertEqual(res.returncode, 1, res.stderr)
                stderrs.append(res.stderr)
        self.assertIn("only in the table [" + ", ".join(dropped) + "]", stderrs[0])
        for other in stderrs[1:]:
            self.assertEqual(stderrs[0], other)

    def test_generated_rows_follow_the_data(self) -> None:
        """Section 5.2, computed here from the data on its own: the rows of every generated table, in order, for the
        product's tables and for the sparse test table set."""
        sparse, findings = record_schema.load_schema(SPARSE_SCHEMA_DIR)
        self.assertEqual(findings, [])
        for name, loaded in (("product", _committed()), ("sparse", sparse)):
            with self.subTest(table_set=name):
                self._expect_generated_rows(loaded)

    def _expect_generated_rows(self, loaded: Dict[str, Any]) -> None:
        kinds = {"format": "Format", "version": "Version", "self": "SelfId", "bool": "Bool", "text": "Text",
                 "token": "Token", "digest": "Digest", "json": "Json", "link": "Link", "embedded": "Embedded",
                 "embedded-text": "EmbeddedText"}
        presences = {"required": "Required", "nullable": "Nullable", "absent-unless-set": "AbsentUnlessSet",
                     "empty-means-none": "EmptyMeansNone"}
        self_ids = {"absent": "Absent", "empty-string": "EmptyString", "none": "NoOwnId"}
        rules = {"text": "Text", "shallow": "Shallow"}
        codec_constructions = {"none": "None", "streamed-zstd": "StreamedZstd"}
        stream_enums = {"run": "Run", "relation": "Relation", "lineage": "Lineage", "core-thread": "CoreThread"}
        scope_enums = {"run": "Run", "program": "Program"}
        codes = {f["format"]: f["code"] for f in loaded["formats"]["formats"]}
        struct_positions = {s["name"]: i for i, s in enumerate(loaded["structs"]["structs"])}
        container_versions = [str(v) for v in loaded["codecs"]["container_versions"]]
        codecs = [
            f'{{{c["id"]}, "{c["name"]}", DeclaredCodec::{codec_constructions[c["construction"]]}}}'
            for c in loaded["codecs"]["codecs"]
        ]
        stream_kinds = [
            f'{{{s["code"]}, "{s["name"]}", StreamKind::{stream_enums[s["name"]]}}}'
            for s in loaded["formats"]["stream_kinds"]
        ]
        # The envelope field names: the format field's of every table, and per format its tables' version and self
        # fields' (no self field for a format without an own id).
        format_members = set()
        envelope: Dict[str, Dict[str, set]] = {f["format"]: {"version": set(), "self": set()}
                                               for f in loaded["formats"]["formats"]}
        for t in loaded["tables"]:
            for f in t["fields"]:
                if f["type"] == "format":
                    format_members.add(f["name"])
                elif f["type"] in ("version", "self"):
                    envelope[t["format"]][f["type"]].add(f["name"])
        self.assertEqual(len(format_members), 1, format_members)
        (format_member,) = format_members
        version_members: Dict[str, str] = {}
        self_members: Dict[str, str] = {}
        for f in loaded["formats"]["formats"]:
            names = envelope[f["format"]]
            self.assertEqual(len(names["version"]), 1, f["format"])
            (version_members[f["format"]],) = names["version"]
            self.assertEqual(len(names["self"]), 1 if f["own_id"] else 0, f["format"])
            self_members[f["format"]] = next(iter(names["self"]), "")
        # A format row carries the registry's domain and optional content_domain; a format whose registry entry
        # declares no domain (each of its tables declares its own) carries an empty one, as a format without an own id does.
        formats = [
            f'{{{f["code"]}, "{f["format"]}", "{f["preamble"] if f["own_id"] else ""}", '
            f'"{f["domain"] if f["own_id"] and f["domain"] is not None else ""}", '
            f'"{f.get("content_domain", "") if f["own_id"] else ""}", '
            f'RecordScope::{scope_enums[f["scope"]]}, '
            f'StreamKind::{stream_enums[f["owning_stream"]]}, '
            f'{"true" if f["reference_only"] else "false"}, {"true" if f["own_id"] else "false"}, '
            f'"{version_members[f["format"]]}", "{self_members[f["format"]]}", '
            f'{"true" if f["transaction_root"] else "false"}}}'
            for f in loaded["formats"]["formats"]
        ]
        types: List[str] = []
        fields: List[str] = []
        targets: List[str] = []
        omitted: List[str] = []

        def node(type_spec: Any) -> int:
            index = len(types)
            types.append("")
            if isinstance(type_spec, str):
                types[index] = f"{{FieldKind::{kinds[type_spec]}, 0, kNoIndex, kNoIndex, 0, 0}}"
                return index
            (key, value), = type_spec.items()
            if key in ("uint", "int"):
                types[index] = f"{{FieldKind::{'UInt' if key == 'uint' else 'Int'}, {value}, kNoIndex, kNoIndex, 0, 0}}"
            elif key == "struct":
                types[index] = f"{{FieldKind::Struct, 0, {struct_positions[value]}, kNoIndex, 0, 0}}"
            elif key == "list":
                element = node(value)
                types[index] = f"{{FieldKind::List, 0, kNoIndex, {element}, 0, 0}}"
            else:
                types[index] = f"{{FieldKind::{kinds[key]}, 0, kNoIndex, kNoIndex, {len(targets)}, {len(value)}}}"
                targets.extend(str(codes[t]) for t in value)
            return index

        def field_list(items: List[Dict[str, Any]]) -> Tuple[int, int]:
            begin = len(fields)
            positions = {f["name"]: i for i, f in enumerate(items)}
            for f in items:
                type_index = node(f["type"])
                requires = str(positions[f["requires"]]) if "requires" in f else "kNoIndex"
                fields.append(f'{{"{f["name"]}", {type_index}, Presence::{presences[f["presence"]]}, {requires}}}')
            return begin, len(items)

        structs = []
        for s in loaded["structs"]["structs"]:
            begin, count = field_list(s["fields"])
            structs.append(f'{{"{s["name"]}", {begin}, {count}}}')
        formats_by_name = {f["format"]: f for f in loaded["formats"]["formats"]}
        tables = []
        for t in loaded["tables"]:
            begin, count = field_list(t["fields"])
            omit = t["hash"]["omit"]
            omitted_begin = len(omitted) if omit else 0
            omitted.extend(f'"{m}"' for m in omit)
            # A table row carries the domain its own id is hashed under: the table's own, the registry's, or none for a
            # format without an own id.
            registered = formats_by_name[t["format"]]
            if "domain" in t["hash"]:
                domain = t["hash"]["domain"]
            else:
                domain = registered["domain"] if registered["own_id"] else ""
            tables.append(f'{{{codes[t["format"]]}, {t["storage_schema_version"]}, {begin}, {count}, {omitted_begin}, '
                          f'{len(omit)}, SelfIdInHash::{self_ids[t["hash"]["self_id"]]}, "{t.get("json_schema", "")}", '
                          f'HashRule::{rules[t["hash"].get("rule", "text")]}, "{domain}"}}')

        lines = record_schema.render_cpp(loaded).split("\n")

        def rows(declaration: str) -> List[str]:
            start = lines.index(declaration) + 1
            out = []
            for line in lines[start:]:
                row = line.strip()
                if row.endswith("};"):
                    out.append(row[:-2])
                    return out
                out.append(row[:-1] if row.endswith(",") else row)
            return out

        self.assertEqual(rows("constexpr std::uint32_t kContainerVersions[] = {"), container_versions)
        self.assertEqual(rows("constexpr CodecEntry kCodecs[] = {"), codecs)
        self.assertEqual(rows("constexpr StreamKindEntry kStreamKinds[] = {"), stream_kinds)
        self.assertEqual(rows("constexpr FormatEntry kFormats[] = {"), formats)
        self.assertEqual(rows("constexpr TypeNode kTypes[] = {"), types)
        self.assertEqual(rows("constexpr FieldDecl kFields[] = {"), fields)
        self.assertEqual(rows("constexpr StructDecl kStructs[] = {"), structs)
        self.assertEqual(rows("constexpr FieldTable kTables[] = {"), tables)
        self.assertEqual(rows("constexpr std::uint32_t kTargetCodes[] = {"), targets)
        self.assertEqual(rows("constexpr std::string_view kOmittedMembers[] = {"), omitted)
        # The format field's name is the last member of the SchemaData initializer.
        data_lines = [line.strip() for line in lines if line.strip().startswith("static constexpr SchemaData data{")]
        self.assertEqual(len(data_lines), 1, data_lines)
        self.assertTrue(data_lines[0].endswith(f', "{format_member}"}};'), data_lines[0])

    def test_render_cpp_matches_the_layout_order(self) -> None:
        loaded = _committed()
        text = record_schema.render_cpp(loaded)
        # Section 5.2: the first type nodes are RunBudget's fields, in order.
        first_struct = loaded["structs"]["structs"][0]
        self.assertIn(f'{{"{first_struct["name"]}", 0, {len(first_struct["fields"])}}}', text)
        self.assertEqual(text, record_schema.render_cpp(copy.deepcopy(loaded)))

    # ---- R14: the development freeze --------------------------------------------------------------------------

    def test_moved_field_fails(self) -> None:
        res = self._generate_mutant((RUN_RECORD, lambda d: _swap(d["fields"], 3, 4)))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R14", res.stderr)
        self.assertIn("tables[2].fields[3].name", res.stderr)
        self._assert_refused(res, "R14", "freeze/development.json", "the data differs at tables[2].fields[3].name")

    def test_changed_presence_fails(self) -> None:
        res = self._generate_mutant((JOURNAL, _set(["fields", 3, "presence"], "nullable")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R14", res.stderr)
        self.assertIn("tables[1].fields[3].presence", res.stderr)
        self._assert_refused(res, "R14", "freeze/development.json", "tables[1].fields[3].presence")

    def test_changed_width_fails(self) -> None:
        res = self._generate_mutant(("structs.json", _set(["structs", 0, "fields", 3, "type"], {"uint": 64})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R14", res.stderr)
        self.assertIn("structs[0].fields[3].type.uint", res.stderr)
        self._assert_refused(res, "R14", "freeze/development.json", "structs[0].fields[3].type.uint: data 64, freeze 32")

    def test_changed_code_fails(self) -> None:
        res = self._generate_mutant(("formats.json", _set(["formats", 0, "code"], NEXT_FREE_FORMAT_CODE)))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R14", res.stderr)
        self.assertIn("formats[0].code", res.stderr)
        self._assert_refused(res, "R14", "freeze/development.json",
                             f"formats[0].code: data {NEXT_FREE_FORMAT_CODE}, freeze 1")

    def test_appended_field_fails_without_freeze_change(self) -> None:
        res = self._generate_mutant(
            (EVENT, lambda d: d["fields"].append({"name": "extra", "type": "text", "presence": "required"}))
        )
        self.assertEqual(res.returncode, 1)
        self.assertIn("R14", res.stderr)
        self.assertIn("tables[0].fields", res.stderr)
        self.assertIn("length 16", res.stderr)
        self._assert_refused(res, "R14", "freeze/development.json", "tables[0].fields: data length 16, freeze length 15")

    def test_changed_field_table_version_fails(self) -> None:
        self._refused("R14", "freeze/development.json", ["field_table_version: data 2, freeze 1"],
                      ("schema.json", _set(["field_table_version"], 2)))

    def test_changed_freeze_alone_fails(self) -> None:
        self._refused("R14", "freeze/development.json", ["tables[0].fields[3].type.uint: data 64, freeze 32"],
                      ("freeze/development.json", _set(["tables", 0, "fields", 3, "type"], {"uint": 32})))

    # The configuration defaults are no part of the format: a changed default changes no stored byte, so no freeze
    # holds it, while a freeze file that does carry one differs from the data.
    def test_changed_configuration_default_passes_the_development_freeze(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _edit_json(s_dir / CONFIGURATION, lambda d: d["settings"][0].__setitem__("default", 9))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_changed_configuration_default_passes_a_released_freeze(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            _edit_json(s_dir / CONFIGURATION, lambda d: d["settings"][0].__setitem__("default", 9))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_a_configuration_member_in_the_development_freeze_is_refused(self) -> None:
        self._refused("R14", "freeze/development.json", ["the data differs at configuration: data missing"],
                      ("freeze/development.json", lambda d: d.__setitem__("configuration", {"settings": []})))

    def test_a_configuration_member_in_a_released_freeze_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            _edit_json(s_dir / "freeze" / "release-1.json",
                       lambda d: d.__setitem__("configuration", {"settings": []}))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json",
                                 "field_table_version", "the data differs from the released freeze at configuration")

    def _add_dictionary_to_data_and_freeze(self, s_dir: Path) -> None:
        _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
        _edit_json(s_dir / "freeze" / "development.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))

    def test_dictionary_removed_from_data_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._add_dictionary_to_data_and_freeze(s_dir)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].pop())
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R14", "freeze/development.json", "dictionaries: data length 0, freeze length 1")

    def test_dictionary_changed_in_data_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._add_dictionary_to_data_and_freeze(s_dir)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"][0].__setitem__("byte_length", 1))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R14", "freeze/development.json",
                                 "dictionaries[0].byte_length: data 1, freeze 2048")

    def test_dictionary_appended_in_data_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R14", "freeze/development.json", "dictionaries: data length 1, freeze length 0")

    def test_freeze_development_removed_json_schema(self) -> None:
        loaded = _committed()
        index = loaded["schema"]["tables"].index(INVOCATION)
        schema_name = loaded["tables"][index]["json_schema"]
        res = self._generate_mutant((INVOCATION, _delete(["json_schema"])))
        self._assert_refused(res, "R14", "freeze/development.json",
                             f'tables[{index}].json_schema: data "", freeze "{schema_name}"')

    def test_freeze_development_renamed_json_schema(self) -> None:
        loaded = _committed()
        index = loaded["schema"]["tables"].index(INVOCATION)
        schema_name = loaded["tables"][index]["json_schema"]
        renamed = f"renamed-{schema_name}"
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            (js_dir / schema_name).rename(js_dir / renamed)
            _edit_json(s_dir / INVOCATION, _set(["json_schema"], renamed))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R14", "freeze/development.json",
                                 f'tables[{index}].json_schema: data "{renamed}", freeze "{schema_name}"')

    # ---- R0 ---------------------------------------------------------------------------------------------------

    def test_unparsable_table(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            (s_dir / "tables" / "neograph-program-event.v2.json").write_text("{", encoding="utf-8")
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 1)
            self.assertIn("R0", res.stderr)
            self.assertIn("neograph-program-event.v2.json", res.stderr)
            self._assert_refused(res, "R0", EVENT)

    def test_r0_named_file_missing(self) -> None:
        self._refused("R0", "tables/nope.json", [], ("schema.json", lambda d: d["tables"].append("tables/nope.json")))

    def test_r0_schema_member_missing(self) -> None:
        self._refused("R0", "schema.json", ["codecs: missing"], ("schema.json", _delete(["codecs"])))

    def test_r0_schema_member_undeclared(self) -> None:
        self._refused("R0", "schema.json", ["extra: undeclared member"], ("schema.json", _set(["extra"], 1)))

    def test_r0_tables_not_a_list(self) -> None:
        self._refused("R0", "schema.json", ["tables:"], ("schema.json", _set(["tables"], EVENT)))

    def test_r0_file_name_not_a_string(self) -> None:
        self._refused("R0", "schema.json", ["structs:", "is not a file name"], ("schema.json", _set(["structs"], 7)))

    def test_r0_file_name_with_a_nul(self) -> None:
        loaded = _committed()
        inv_index = loaded["schema"]["tables"].index(INVOCATION)
        inv_fields = loaded["tables"][inv_index]["fields"]
        field_index = next(i for i, f in enumerate(inv_fields) if f["name"] == "message_sequence")
        self._refused("R0", "schema.json", ["formats: "],
                      ("schema.json", _set(["formats"], "formats\u0000.json")))
        with self.subTest("tables entry"):
            self._refused("R0", "schema.json", ["tables[0]: "],
                          ("schema.json", _set(["tables", 0], "tables/event\u0000.json")))
        with self.subTest("json_schema"):
            self._refused("R13", INVOCATION, ["json_schema: "],
                          (INVOCATION, _set(["json_schema"], "program-run-invocation-v1\u0000.schema.json")))
        with self.subTest("$ref"):
            self._refused("R13", INVOCATION, [f"fields[{field_index}].type: "],
                          (INVOCATION_SCHEMA, _set(["properties", "message_sequence"],
                                                   {"$ref": "other\u0000.schema.json"})))

    def test_r0_root_not_an_object(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            (s_dir / "codecs.json").write_text("[]\n", encoding="utf-8")
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R0", "codecs.json", "not a JSON object")

    def test_r0_duplicate_member(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            path = s_dir / "codecs.json"
            text = path.read_text(encoding="utf-8")
            path.write_text(text.replace('"container_versions": [1, 2],', '"container_versions": [1, 2], "container_versions": [1, 2],', 1),
                            encoding="utf-8")
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R0", "codecs.json",
                                 "duplicate member 'container_versions'")

    # ---- R1 ---------------------------------------------------------------------------------------------------

    def test_r1_duplicate_code(self) -> None:
        self._refused("R1", "formats.json", ["formats[1].code", "appears twice"],
                      ("formats.json", _set(["formats", 1, "code"], 1)))

    def test_r1_code_not_positive(self) -> None:
        self._refused("R1", "formats.json", ["formats[0].code", "positive"], ("formats.json", _set(["formats", 0, "code"], 0)))

    def test_r1_code_bool(self) -> None:
        self._refused("R1", "formats.json", ["formats[0].code"], ("formats.json", _set(["formats", 0, "code"], True)))

    def test_r1_duplicate_format(self) -> None:
        self._refused("R1", "formats.json", ["formats[1].format", "appears twice"],
                      ("formats.json", _set(["formats", 1, "format"], "neograph-program-event")))

    def test_r1_code_missing(self) -> None:
        self._refused("R1", "formats.json", ["formats[0].code: missing"], ("formats.json", _delete(["formats", 0, "code"])))

    def test_r1_undeclared_member(self) -> None:
        self._refused("R1", "formats.json", ["formats[0].extra: undeclared member"],
                      ("formats.json", _set(["formats", 0, "extra"], 1)))

    # ---- R2 ---------------------------------------------------------------------------------------------------

    def test_r2_own_id_with_empty_preamble(self) -> None:
        self._refused("R2", "formats.json", ["formats[0].preamble"], ("formats.json", _set(["formats", 0, "preamble"], "")))

    def test_r2_own_id_with_null_domain_needs_a_domain_on_each_table(self) -> None:
        """A format with an own id may leave its domain to its tables; a table that then declares none is a finding
        on the table, and the registry entry is not."""
        res = self._generate_mutant(("formats.json", _set(["formats", 0, "domain"], None)))
        self._assert_refused(res, "R30", EVENT, "hash.domain: missing", "neograph-program-event")
        self.assertNotIn("record schema: R2 ", res.stderr)

    def test_r2_own_id_with_empty_domain(self) -> None:
        self._refused("R2", "formats.json", ["formats[0].domain", "is not a non-empty string or null"],
                      ("formats.json", _set(["formats", 0, "domain"], "")))

    def test_r2_own_id_with_a_domain_that_is_not_a_string(self) -> None:
        for bad in (7, True, ["program-event/v1"], {"domain": "program-event/v1"}):
            with self.subTest(bad=bad):
                self._refused("R2", "formats.json", ["formats[0].domain", "is not a non-empty string or null"],
                              ("formats.json", _set(["formats", 0, "domain"], bad)))

    def test_r2_no_own_id_with_preamble(self) -> None:
        self._refused("R2", "formats.json", ["formats[11].preamble", "not null"],
                      ("formats.json", _set(["formats", 11, "preamble"], "NeoGraph Program identity v1")))

    def test_r2_no_own_id_without_the_members(self) -> None:
        res = self._generate_mutant(
            ("formats.json", lambda d: (d["formats"][11].pop("preamble"), d["formats"][11].pop("domain"))),
            ("freeze/development.json", lambda d: (d["formats"][11].pop("preamble"), d["formats"][11].pop("domain"))),
        )
        self._assert_refused(res, "R2", "formats.json", "formats[11].preamble: missing")
        self._assert_refused(res, "R2", "formats.json", "formats[11].domain: missing")

    def test_r2_own_id_not_bool(self) -> None:
        self._refused("R2", "formats.json", ["formats[0].own_id"], ("formats.json", _set(["formats", 0, "own_id"], 1)))

    # ---- R3 ---------------------------------------------------------------------------------------------------

    def test_r3_duplicate_stream_code(self) -> None:
        self._refused("R3", "formats.json", ["stream_kinds[1].code", "appears twice"],
                      ("formats.json", _set(["stream_kinds", 1, "code"], 1)))

    def test_r3_stream_code_not_positive(self) -> None:
        self._refused("R3", "formats.json", ["stream_kinds[0].code"], ("formats.json", _set(["stream_kinds", 0, "code"], 0)))

    def test_r3_stream_name_outside_the_vocabulary(self) -> None:
        self._refused("R3", "formats.json", ["stream_kinds[3].name"],
                      ("formats.json", _set(["stream_kinds", 3, "name"], "thread")))

    def test_r3_duplicate_stream_name(self) -> None:
        self._refused("R3", "formats.json", ["stream_kinds[1].name", "appears twice"],
                      ("formats.json", _set(["stream_kinds", 1, "name"], "run")))

    def test_r3_bad_scope(self) -> None:
        self._refused("R3", "formats.json", ["formats[0].scope"], ("formats.json", _set(["formats", 0, "scope"], "global")))

    def test_r3_owning_stream_not_declared(self) -> None:
        # "lineage" is in the vocabulary but no longer declared in stream_kinds.
        self._refused("R3", "formats.json", ["formats[5].owning_stream", "neograph-program-run-generation"],
                      ("formats.json", lambda d: d["stream_kinds"].pop(2)))

    def test_r3_reference_only_not_bool(self) -> None:
        self._refused("R3", "formats.json", ["formats[0].reference_only"],
                      ("formats.json", _set(["formats", 0, "reference_only"], 0)))

    # ---- R4 ---------------------------------------------------------------------------------------------------

    def test_r4_duplicate_codec_id(self) -> None:
        self._refused("R4", "codecs.json", ["codecs[1].id", "appears twice"], ("codecs.json", _set(["codecs", 1, "id"], 0)))

    def test_r4_negative_codec_id(self) -> None:
        self._refused("R4", "codecs.json", ["codecs[0].id"], ("codecs.json", _set(["codecs", 0, "id"], -1)))

    def test_r4_bool_codec_id(self) -> None:
        self._refused("R4", "codecs.json", ["codecs[0].id"], ("codecs.json", _set(["codecs", 0, "id"], False)))

    def test_r4_bad_construction(self) -> None:
        self._refused("R4", "codecs.json", ["codecs[1].construction"],
                      ("codecs.json", _set(["codecs", 1, "construction"], "zstd")))

    def test_r4_empty_container_versions(self) -> None:
        self._refused("R4", "codecs.json", ["container_versions"], ("codecs.json", _set(["container_versions"], [])))

    def test_r4_duplicate_container_version(self) -> None:
        self._refused("R4", "codecs.json", ["container_versions[1]", "appears twice"],
                      ("codecs.json", _set(["container_versions"], [1, 1])))

    def test_r4_container_version_not_positive(self) -> None:
        self._refused("R4", "codecs.json", ["container_versions[0]"], ("codecs.json", _set(["container_versions"], [0])))

    def test_r4_write_container_version_missing(self) -> None:
        self._refused("R4", "codecs.json", ["write_container_version: missing"],
                      ("codecs.json", _delete(["write_container_version"])))

    def test_r4_write_container_version_not_an_integer(self) -> None:
        for bad in (False, True, "1", 1.5, None, [1], {}):
            with self.subTest(bad=bad):
                self._refused("R4", "codecs.json", ["write_container_version", "is not an integer"],
                              ("codecs.json", _set(["write_container_version"], bad)))

    def test_r4_write_container_version_not_in_container_versions(self) -> None:
        for bad in (3, 0, -1):
            with self.subTest(bad=bad):
                self._refused("R4", "codecs.json", ["write_container_version", "container_versions"],
                              ("codecs.json", _set(["write_container_version"], bad)))
        self._refused(
            "R4",
            "codecs.json",
            ["write_container_version", "container_versions"],
            ("codecs.json", lambda d: (d.__setitem__("container_versions", [4, 2]),
                                       d.__setitem__("write_container_version", 1))),
        )

    def test_write_container_version_is_generated_and_unfrozen(self) -> None:
        default_lines = [line.strip() for line in self._generated().split("\n")
                         if line.strip().startswith("static constexpr SchemaData data{")]
        self.assertEqual(len(default_lines), 1, default_lines)
        self.assertTrue(default_lines[0].endswith(', 2, "format"};'), default_lines[0])

        text = self._generated(
            ("codecs.json", lambda d: (d.__setitem__("container_versions", [1, 2]),
                                       d.__setitem__("write_container_version", 2))),
            ("freeze/development.json", _set(["container_versions"], [1, 2])),
        )
        data_lines = [line.strip() for line in text.split("\n")
                      if line.strip().startswith("static constexpr SchemaData data{")]
        self.assertEqual(len(data_lines), 1, data_lines)
        self.assertTrue(data_lines[0].endswith(', 2, "format"};'), data_lines[0])

        # Changing the write version within an already-frozen container version list requires no freeze change.
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _edit_json(s_dir / "codecs.json", _set(["container_versions"], [1, 2]))
            _edit_json(s_dir / "freeze" / "development.json", _set(["container_versions"], [1, 2]))
            self._release(s_dir)
            _edit_json(s_dir / "codecs.json", _set(["write_container_version"], 2))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    # ---- R17-R19: the dictionary manifest ---------------------------------------------------------------------

    def _refused_dictionary(self, rule: str, members: Sequence[str], edit: Callable[[List[Any]], None]) -> None:
        """An entry the data and the development freeze both hold, changed the same way in both."""
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._add_dictionary_to_data_and_freeze(s_dir)
            _edit_json(s_dir / DICTIONARIES, lambda d: edit(d["dictionaries"]))
            _edit_json(s_dir / "freeze" / "development.json", lambda d: edit(d["dictionaries"]))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), rule, DICTIONARIES, *members)

    def test_dictionary_added_to_data_and_freeze_generates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._add_dictionary_to_data_and_freeze(s_dir)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")

    def test_r17_dictionaries_member_missing(self) -> None:
        self._refused("R17", DICTIONARIES, ["dictionaries: missing"],
                      (DICTIONARIES, _delete(["dictionaries"])),
                      ("freeze/development.json", _delete(["dictionaries"])))

    def test_r17_document_member_undeclared(self) -> None:
        self._refused("R17", DICTIONARIES, ["extra: undeclared member"],
                      (DICTIONARIES, _set(["extra"], 1)),
                      ("freeze/development.json", _set(["extra"], 1)))

    def test_r17_entry_member_missing(self) -> None:
        for member in sorted(DICTIONARY_ENTRY):
            with self.subTest(member=member):
                self._refused_dictionary("R17", [f"dictionaries[0].{member}: missing"],
                                         lambda entries, member=member: entries[0].pop(member))

    def test_r17_entry_member_undeclared(self) -> None:
        self._refused_dictionary("R17", ["dictionaries[0].extra: undeclared member"],
                                 lambda entries: entries[0].__setitem__("extra", 1))

    def test_r17_trainer_member_missing(self) -> None:
        for member in sorted(DICTIONARY_ENTRY["trainer"]):
            with self.subTest(member=member):
                self._refused_dictionary("R17", [f"dictionaries[0].trainer.{member}: missing"],
                                         lambda entries, member=member: entries[0]["trainer"].pop(member))

    def test_r17_trainer_member_undeclared(self) -> None:
        self._refused_dictionary("R17", ["dictionaries[0].trainer.extra: undeclared member"],
                                 lambda entries: entries[0]["trainer"].__setitem__("extra", 0))

    def test_r18_dictionaries_not_a_list(self) -> None:
        self._refused("R18", DICTIONARIES, ["dictionaries: ", "is not a list of dictionaries"],
                      (DICTIONARIES, _set(["dictionaries"], {})),
                      ("freeze/development.json", _set(["dictionaries"], {})))

    def test_r18_entry_not_an_object(self) -> None:
        self._refused_dictionary("R18", ["dictionaries[0]: ", "is not a dictionary object"],
                                 lambda entries: entries.__setitem__(0, []))

    def test_r18_id_out_of_range_or_not_an_integer(self) -> None:
        for value in (0, -1, True, 1 << 32, "4194304", 1.5):
            with self.subTest(value=value):
                self._refused_dictionary("R18", ["dictionaries[0].id"],
                                         lambda entries, value=value: entries[0].__setitem__("id", value))

    def test_r18_sha256_not_64_lower_case_hexadecimal_digits(self) -> None:
        digest = DICTIONARY_ENTRY["sha256"]
        for value in (digest[:-1], digest + "0", "A" + digest[1:], "g" + digest[1:], digest.upper(), 7, None,
                      [digest]):
            with self.subTest(value=value):
                self._refused_dictionary("R18", ["dictionaries[0].sha256"],
                                         lambda entries, value=value: entries[0].__setitem__("sha256", value))

    def test_r18_byte_length_out_of_range_or_not_an_integer(self) -> None:
        for value in (0, -1, True, 1 << 64, "2048", 1.5):
            with self.subTest(value=value):
                self._refused_dictionary("R18", ["dictionaries[0].byte_length"],
                                         lambda entries, value=value: entries[0].__setitem__("byte_length", value))

    def test_r18_field_table_versions_not_a_list_of_positive_integers(self) -> None:
        for value in ([], 3, [0], [-1], ["3"], [True]):
            with self.subTest(value=value):
                self._refused_dictionary(
                    "R18", ["dictionaries[0].field_table_versions"],
                    lambda entries, value=value: entries[0].__setitem__("field_table_versions", value))

    def test_r18_field_table_versions_element_not_positive(self) -> None:
        self._refused_dictionary("R18", ["dictionaries[0].field_table_versions[1]"],
                                 lambda entries: entries[0]["field_table_versions"].append(0))

    def test_r18_corpus_command_not_a_list_of_non_empty_strings(self) -> None:
        for value in ([], "", "neograph-record-schema-corpus", [""], [3], [None]):
            with self.subTest(value=value):
                self._refused_dictionary(
                    "R18", ["dictionaries[0].corpus_command"],
                    lambda entries, value=value: entries[0].__setitem__("corpus_command", value))

    def test_r18_corpus_command_argument_not_a_string(self) -> None:
        self._refused_dictionary("R18", ["dictionaries[0].corpus_command[0]"],
                                 lambda entries: entries[0]["corpus_command"].__setitem__(0, ""))

    def test_r18_trainer_not_an_object(self) -> None:
        for value in (5, [], "trainer"):
            with self.subTest(value=value):
                self._refused_dictionary("R18", ["dictionaries[0].trainer: ", "is not an object"],
                                         lambda entries, value=value: entries[0].__setitem__("trainer", value))

    def test_r18_trainer_member_not_an_integer(self) -> None:
        for member in sorted(DICTIONARY_ENTRY["trainer"]):
            for value in ("3", True, 3.5):
                with self.subTest(member=member, value=value):
                    self._refused_dictionary(
                        "R18", [f"dictionaries[0].trainer.{member}"],
                        lambda entries, member=member, value=value:
                            entries[0]["trainer"].__setitem__(member, value))

    def test_r19_duplicate_dictionary_id(self) -> None:
        self._refused_dictionary("R19", ["dictionaries[1].id", "appears twice"],
                                 lambda entries: entries.append(dict(entries[0])))

    # ---- R20-R28: the declared configuration defaults ---------------------------------------------------------

    def _refused_configuration(self, rule: str, members: Sequence[str],
                               edit: Callable[[Dict[str, Any]], None]) -> None:
        self._refused(rule, CONFIGURATION, members, (CONFIGURATION, edit))

    def test_r20_configuration_member_missing(self) -> None:
        self._refused_configuration("R20", ["settings: missing"], _delete(["settings"]))

    def test_r20_configuration_member_undeclared(self) -> None:
        self._refused_configuration("R20", ["extra: undeclared member"], _set(["extra"], 1))

    def test_r20_setting_member_missing(self) -> None:
        self._refused_configuration("R20", ["settings[0].name: missing"],
                                    lambda d: d["settings"][0].pop("name"))

    def test_r20_setting_member_undeclared(self) -> None:
        self._refused_configuration("R20", ["settings[0].extra: undeclared member"],
                                    lambda d: d["settings"][0].__setitem__("extra", 1))

    def test_r21_settings_not_a_list(self) -> None:
        self._refused_configuration("R21", ["settings: ", "is not a list of settings"],
                                    _set(["settings"], {}))

    def test_r21_setting_not_an_object(self) -> None:
        self._refused_configuration("R21", ["settings[0]: ", "is not a setting object"],
                                    _set(["settings", 0], []))

    def test_r21_name_not_a_setting_name(self) -> None:
        for value in ("", 7, None, []):
            with self.subTest(value=value):
                self._refused_configuration("R21", ["settings[0].name"],
                                            _set(["settings", 0, "name"], value))

    def test_r21_default_not_an_integer_or_null(self) -> None:
        for value in ("3", True, 3.5, [], {}):
            with self.subTest(value=value):
                self._refused_configuration("R21", ["settings[0].default"],
                                            _set(["settings", 0, "default"], value))

    def test_r21_min_not_an_integer(self) -> None:
        for value in ("1", True, 1.5, []):
            with self.subTest(value=value):
                self._refused_configuration("R21", ["settings[1].min"],
                                            _set(["settings", 1, "min"], value))

    def test_r21_allowed_not_a_non_empty_list_of_integers(self) -> None:
        for value in (2, [], [2, "3"], [2, True], [2, 3.5]):
            with self.subTest(value=value):
                self._refused_configuration("R21", ["settings[6].allowed"],
                                            _set(["settings", 6, "allowed"], value))

    def test_r21_default_from_not_a_source_name(self) -> None:
        index = _setting_index(_configuration_doc(), "decoder_max_body_bytes")
        for value in ("", 7, None, []):
            with self.subTest(value=value):
                self._refused_configuration("R21", [f"settings[{index}].default_from"],
                                            _set(["settings", index, "default_from"], value))

    def test_r22_default_below_min(self) -> None:
        self._refused_configuration("R22", ["settings[1].default", "below the minimum 1"],
                                    _set(["settings", 1, "default"], 0))

    def test_r22_default_outside_allowed(self) -> None:
        self._refused_configuration("R22", ["settings[6].default", "not one of [2, 3]"],
                                    _set(["settings", 6, "default"], 4))

    def test_r23_both_default_and_default_from(self) -> None:
        self._refused_configuration("R23", ["settings[0]", "both default and default_from"],
                                    _set(["settings", 0, "default_from"], "canonical_json_max_bytes"))

    def test_r23_neither_default_nor_default_from(self) -> None:
        self._refused_configuration("R23", ["settings[0]", "neither default nor default_from"],
                                    _delete(["settings", 0, "default"]))

    def test_r24_unknown_source(self) -> None:
        index = _setting_index(_configuration_doc(), "decoder_max_body_bytes")
        self._refused_configuration("R24", [f"settings[{index}].default_from", "canonical_json_max_nothing"],
                                    _set(["settings", index, "default_from"], "canonical_json_max_nothing"))

    def test_r25_duplicate_setting_name(self) -> None:
        index = len(_configuration_doc()["settings"])
        self._refused_configuration("R25", [f"settings[{index}].name", "appears twice"],
                                    lambda d: d["settings"].append(copy.deepcopy(d["settings"][0])))

    def test_r26_missing_setting(self) -> None:
        self._refused_configuration("R26", ["settings", "the setting compression_level is missing"],
                                    lambda d: d["settings"].pop(0))

    def test_r26_unknown_setting(self) -> None:
        self._refused_configuration("R26", ["settings[0].name", "compression_level_extra"],
                                    _set(["settings", 0, "name"], "compression_level_extra"))

    def test_r27_null_default_on_a_setting_that_takes_a_number(self) -> None:
        self._refused_configuration("R27", ["settings[1].default", "not an integer on restart_frame_k"],
                                    _set(["settings", 1, "default"], None))

    def test_r27_default_on_a_setting_that_reads_a_product_constant(self) -> None:
        index = _setting_index(_configuration_doc(), "decoder_max_body_bytes")

        def edit(d: Dict[str, Any]) -> None:
            d["settings"][index].pop("default_from")
            d["settings"][index]["default"] = 1

        self._refused_configuration("R27", [f"settings[{index}].default", "takes its value from the source"],
                                    edit)

    def test_r27_default_from_on_a_setting_that_takes_a_number(self) -> None:
        def edit(d: Dict[str, Any]) -> None:
            d["settings"][0].pop("default")
            d["settings"][0]["default_from"] = "canonical_json_max_bytes"

        self._refused_configuration("R27", ["settings[0].default_from", "takes a number, not a source"],
                                    edit)

    def test_r27_default_from_naming_another_settings_source(self) -> None:
        index = _setting_index(_configuration_doc(), "decoder_max_body_bytes")
        self._refused_configuration("R27", [f"settings[{index}].default_from", "is not the source of decoder_max_body_bytes"],
                                    _set(["settings", index, "default_from"], "canonical_json_max_depth"))

    def test_r27_min_on_a_setting_that_reads_a_product_constant(self) -> None:
        doc = _configuration_doc()
        for name in ("decoder_max_body_bytes", "decoder_max_depth"):
            index = _setting_index(doc, name)
            with self.subTest(name=name):
                self._refused_configuration("R27", [f"settings[{index}].min", "takes its value from the source"],
                                            _set(["settings", index, "min"], 1))

    def test_r27_allowed_on_a_setting_that_reads_a_product_constant(self) -> None:
        doc = _configuration_doc()
        for name in ("decoder_max_body_bytes", "decoder_max_depth"):
            index = _setting_index(doc, name)
            with self.subTest(name=name):
                self._refused_configuration("R27", [f"settings[{index}].allowed", "takes its value from the source"],
                                            _set(["settings", index, "allowed"], [1]))

    def test_r28_default_outside_the_64_bit_signed_range(self) -> None:
        for value in (1 << 63, -(1 << 63) - 1):
            with self.subTest(value=value):
                self._refused_configuration("R28", ["settings[0].default", "does not fit in the 64-bit signed range"],
                                            _set(["settings", 0, "default"], value))

    def test_r28_min_outside_the_64_bit_signed_range(self) -> None:
        self._refused_configuration("R28", ["settings[1].min", "does not fit in the 64-bit signed range"],
                                    _set(["settings", 1, "min"], 1 << 63))

    def test_r28_allowed_value_outside_the_64_bit_signed_range(self) -> None:
        self._refused_configuration("R28", ["settings[6].allowed", "does not fit in the 64-bit signed range"],
                                    _set(["settings", 6, "allowed"], [2, -(1 << 63) - 1]))

    def test_r28_64_bit_minimum_is_generated_as_a_compilable_constant(self) -> None:
        for member, edit in (
            ("default", _set(["settings", 0, "default"], -(1 << 63))),
            ("min", _set(["settings", 1, "min"], -(1 << 63))),
            ("allowed", _set(["settings", 6, "allowed"], [3, -(1 << 63)])),
        ):
            with self.subTest(member=member):
                text = self._generated((CONFIGURATION, edit))
                self.assertIn("(-9223372036854775807 - 1)", text)
                self.assertNotIn("-9223372036854775808", text)

    def test_r28_64_bit_maximum_is_generated_as_it_is(self) -> None:
        text = self._generated((CONFIGURATION, _set(["settings", 0, "default"], (1 << 63) - 1)))
        self.assertIn("Configuration{9223372036854775807,", text)
        self.assertNotIn("(-9223372036854775807 - 1)", text)

    def test_configuration_values_are_generated(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_cpp = Path(tmp) / "out.cpp"
            res = self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)
            text = out_cpp.read_text(encoding="utf-8")
            self.assertIn('#include "canonical_json.h"', text)
            self.assertIn("Configuration{3, 8, 19, std::nullopt, 32, 1, 3, 0, "
                          "static_cast<std::int64_t>(::neograph::detail::MAX_JSON_BYTES), "
                          "static_cast<std::int64_t>(::neograph::detail::MAX_JSON_DEPTH), 64, 32, 67108864, "
                          "4096, 33554432}", text)

    # ---- R33: the declared write codec ------------------------------------------------------------------------

    def _write_codec_setting(self, loaded: Dict[str, Any]) -> Dict[str, Any]:
        """The loaded write_codec setting; red until the data declares it."""
        for entry in loaded["configuration"]["settings"]:
            if entry.get("name") == "write_codec":
                return entry
        raise AssertionError("the data declares no write_codec setting")

    def test_product_configuration_declares_write_codec(self) -> None:
        loaded = _committed()
        settings = loaded["configuration"]["settings"]
        names = [entry["name"] for entry in settings]
        self.assertIn("write_codec", names)
        # It is the tenth setting, declared directly after write_format.
        self.assertEqual(names.index("write_codec"), names.index("write_format") + 1)
        entry = settings[names.index("write_codec")]
        self.assertEqual(entry.get("default"), 0)
        self.assertEqual(entry.get("allowed"), [0, 1])

    def test_r33_write_codec_setting_missing_is_refused(self) -> None:
        loaded = _committed()
        loaded["configuration"]["settings"] = [
            entry for entry in loaded["configuration"]["settings"] if entry.get("name") != "write_codec"]
        # The setting joins the closed set R26 requires; R33 does not duplicate that refusal.
        findings = self._findings_of(loaded, "R26")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("settings: the setting write_codec is missing", findings[0])
        self.assertEqual(self._findings_of(loaded, "R33"), [])

    def test_r33_write_codec_must_declare_allowed(self) -> None:
        loaded = _committed()
        entry = self._write_codec_setting(loaded)
        del entry["allowed"]
        index = _setting_index(loaded["configuration"], "write_codec")
        findings = self._findings_of(loaded, "R33")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].allowed: missing", findings[0])

    def test_r33_write_codec_must_declare_a_default_not_default_from(self) -> None:
        loaded = _committed()
        entry = self._write_codec_setting(loaded)
        del entry["default"]
        entry["default_from"] = "canonical_json_max_bytes"
        index = _setting_index(loaded["configuration"], "write_codec")
        findings = self._findings_of(loaded, "R33")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].default: missing", findings[0])

    def test_r33_write_codec_default_may_not_be_null(self) -> None:
        loaded = _committed()
        entry = self._write_codec_setting(loaded)
        entry["default"] = None
        index = _setting_index(loaded["configuration"], "write_codec")
        findings = self._findings_of(loaded, "R33")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].default", findings[0])
        self.assertIn("null", findings[0])

    def test_r33_allowed_value_is_not_a_declared_codec(self) -> None:
        loaded = _committed()
        entry = self._write_codec_setting(loaded)
        entry["allowed"] = [0, 2]
        index = _setting_index(loaded["configuration"], "write_codec")
        findings = self._findings_of(loaded, "R33")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].allowed[1]", findings[0])
        self.assertIn("2", findings[0])

    def test_r33_default_is_not_a_declared_codec(self) -> None:
        loaded = _committed()
        entry = self._write_codec_setting(loaded)
        # The allowed list contains the default, so R22 is not what refuses it.
        entry["default"] = 2
        entry["allowed"] = [2, 0]
        index = _setting_index(loaded["configuration"], "write_codec")
        self.assertEqual(self._findings_of(loaded, "R22"), [])
        findings = self._findings_of(loaded, "R33")
        default_findings = [line for line in findings if f"settings[{index}].default" in line]
        self.assertEqual(len(default_findings), 1, findings)
        self.assertIn("2", default_findings[0])

    def test_r33_allowed_may_not_name_a_codec_the_loaded_registry_lacks(self) -> None:
        loaded = _committed()
        # The loaded registry declares id 0 only, and the setting's allowed list names a second codec.
        loaded["codecs"]["codecs"] = [codec for codec in loaded["codecs"]["codecs"] if codec.get("id") == 0]
        index = _setting_index(loaded["configuration"], "write_codec")
        findings = self._findings_of(loaded, "R33")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].allowed[1]", findings[0])
        self.assertIn("1", findings[0])

    def test_write_codec_is_generated(self) -> None:
        text = self._generated()
        # The configuration initializer carries the setting's default in its declared position, after write_format.
        self.assertIn("Configuration{3, 8, 19, std::nullopt, 32, 1, 3, 0, ", text)
        # Its bounds span the allowed list the data declares.
        self.assertIn(".write_codec = {std::nullopt, std::span<const std::int64_t>(kConfigurationAllowed7)}", text)

    # ---- R34: the largest restart frame size a reader accepts --------------------------------------------------

    def _setting_of(self, loaded: Dict[str, Any], name: str) -> Dict[str, Any]:
        """The loaded setting of the name; red until the data declares it."""
        for entry in loaded["configuration"]["settings"]:
            if entry.get("name") == name:
                return entry
        raise AssertionError(f"the data declares no {name} setting")

    def test_product_configuration_declares_decoder_max_restart_frame_k(self) -> None:
        loaded = _committed()
        settings = loaded["configuration"]["settings"]
        names = [entry["name"] for entry in settings]
        self.assertIn("decoder_max_restart_frame_k", names)
        # It is the eleventh setting, declared after decoder_max_depth.
        self.assertEqual(names.index("decoder_max_restart_frame_k"), names.index("decoder_max_depth") + 1)
        entry = settings[names.index("decoder_max_restart_frame_k")]
        self.assertEqual(entry.get("default"), 64)
        self.assertEqual(entry.get("min"), 1)

    def test_decoder_max_restart_frame_k_setting_missing_is_refused_by_r26(self) -> None:
        loaded = _committed()
        loaded["configuration"]["settings"] = [
            entry for entry in loaded["configuration"]["settings"]
            if entry.get("name") != "decoder_max_restart_frame_k"]
        findings = self._findings_of(loaded, "R26")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("settings: the setting decoder_max_restart_frame_k is missing", findings[0])
        self.assertEqual(self._findings_of(loaded, "R34"), [])

    def test_r34_the_default_restart_frame_size_may_not_exceed_the_default_maximum(self) -> None:
        loaded = _committed()
        self._setting_of(loaded, "restart_frame_k")["default"] = 65
        index = _setting_index(loaded["configuration"], "restart_frame_k")
        findings = self._findings_of(loaded, "R34")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].default", findings[0])
        self.assertIn("65", findings[0])
        self.assertIn("64", findings[0])

    def test_r34_a_lowered_maximum_below_the_default_restart_frame_size_is_refused(self) -> None:
        loaded = _committed()
        self._setting_of(loaded, "decoder_max_restart_frame_k")["default"] = 7
        findings = self._findings_of(loaded, "R34")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("decoder_max_restart_frame_k", findings[0])

    def test_r34_equal_defaults_are_accepted(self) -> None:
        loaded = _committed()
        self._setting_of(loaded, "decoder_max_restart_frame_k")["default"] = 8
        self.assertEqual(self._findings_of(loaded, "R34"), [])

    def test_decoder_max_restart_frame_k_is_generated(self) -> None:
        text = self._generated()
        self.assertIn("static_cast<std::int64_t>(::neograph::detail::MAX_JSON_DEPTH), 64, ", text)
        self.assertIn(".decoder_max_restart_frame_k = {1, {}}", text)

    def test_product_configuration_declares_history_chunk_entries(self) -> None:
        loaded = _committed()
        settings = loaded["configuration"]["settings"]
        names = [entry["name"] for entry in settings]
        self.assertIn("history_chunk_entries", names)
        self.assertEqual(names.index("history_chunk_entries"), names.index("decoder_max_restart_frame_k") + 1)
        entry = settings[names.index("history_chunk_entries")]
        self.assertEqual(entry.get("default"), 32)
        self.assertEqual(entry.get("min"), 1)

    def test_history_chunk_entries_setting_missing_is_refused_by_r26(self) -> None:
        loaded = _committed()
        loaded["configuration"]["settings"] = [
            entry for entry in loaded["configuration"]["settings"]
            if entry.get("name") != "history_chunk_entries"]
        findings = self._findings_of(loaded, "R26")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("settings: the setting history_chunk_entries is missing", findings[0])

    def test_r22_history_chunk_entries_default_below_min_is_refused(self) -> None:
        loaded = _committed()
        self._setting_of(loaded, "history_chunk_entries")["default"] = 0
        index = _setting_index(loaded["configuration"], "history_chunk_entries")
        findings = self._findings_of(loaded, "R22")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].default", findings[0])
        self.assertIn("below the minimum 1", findings[0])

    def test_history_chunk_entries_is_generated(self) -> None:
        text = self._generated()
        self.assertIn("static_cast<std::int64_t>(::neograph::detail::MAX_JSON_DEPTH), 64, 32", text)
        self.assertIn(".history_chunk_entries = {1, {}}", text)

    def test_product_configuration_declares_kept_scopes_budget_bytes(self) -> None:
        loaded = _committed()
        settings = loaded["configuration"]["settings"]
        names = [entry["name"] for entry in settings]
        self.assertIn("kept_scopes_budget_bytes", names)
        self.assertEqual(names.index("kept_scopes_budget_bytes"), names.index("history_chunk_entries") + 1)
        entry = settings[names.index("kept_scopes_budget_bytes")]
        self.assertEqual(entry.get("default"), 67108864)
        self.assertEqual(entry.get("min"), 0)

    def test_kept_scopes_budget_bytes_setting_missing_is_refused_by_r26(self) -> None:
        loaded = _committed()
        loaded["configuration"]["settings"] = [
            entry for entry in loaded["configuration"]["settings"]
            if entry.get("name") != "kept_scopes_budget_bytes"]
        findings = self._findings_of(loaded, "R26")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("settings: the setting kept_scopes_budget_bytes is missing", findings[0])

    def test_r22_kept_scopes_budget_bytes_zero_is_accepted_and_negative_is_refused(self) -> None:
        loaded = _committed()
        self._setting_of(loaded, "kept_scopes_budget_bytes")["default"] = 0
        self.assertEqual(self._findings_of(loaded, "R22"), [])
        self._setting_of(loaded, "kept_scopes_budget_bytes")["default"] = -1
        index = _setting_index(loaded["configuration"], "kept_scopes_budget_bytes")
        findings = self._findings_of(loaded, "R22")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"settings[{index}].default", findings[0])
        self.assertIn("below the minimum 0", findings[0])

    def test_kept_scopes_budget_bytes_is_generated(self) -> None:
        text = self._generated()
        self.assertIn(
            "static_cast<std::int64_t>(::neograph::detail::MAX_JSON_DEPTH), 64, 32, 67108864, 4096, 33554432}",
            text)
        self.assertIn(".kept_scopes_budget_bytes = {0, {}}", text)

    # ---- R29: the envelope member names -----------------------------------------------------------------------

    def test_r29_format_field_named_otherwise_in_one_table(self) -> None:
        self._refused("R29", JOURNAL, ["fields[0].name", "the format field is named record_format", EVENT,
                                       "names it format"],
                      (JOURNAL, _set(["fields", 0, "name"], "record_format")))

    def test_r29_version_field_named_otherwise_in_one_table_of_a_format(self) -> None:
        self._refused("R29", JOURNAL_V2, ["fields[1].name", "neograph-program-journal-record", "named schema_version",
                                          JOURNAL, "names it storage_schema_version"],
                      (JOURNAL_V2, _set(["fields", 1, "name"], "schema_version")))

    def test_r29_self_field_named_otherwise_in_one_table_of_a_format(self) -> None:
        self._refused("R29", JOURNAL_V2, ["fields[2].name", "neograph-program-journal-record", "named record_id",
                                          JOURNAL, "names it id"],
                      (JOURNAL_V2, _set(["fields", 2, "name"], "record_id")))

    def test_r29_registered_format_without_a_table(self) -> None:
        formats = _committed()["formats"]["formats"]
        orphan = dict(formats[0], code=NEXT_FREE_FORMAT_CODE, format="neograph-program-orphan")
        self._refused("R29", "formats.json", [f"formats[{len(formats)}]", "neograph-program-orphan has no table"],
                      ("formats.json", lambda d: d["formats"].append(orphan)))

    def test_r29_registered_format_whose_tables_are_unlisted(self) -> None:
        self._refused("R29", "formats.json", ["formats[0]", "neograph-program-event has no table"],
                      ("schema.json", lambda d: d["tables"].remove(EVENT)))

    def test_r29_names_shared_by_every_table_of_a_format_are_generated(self) -> None:
        """Every table of the event format names its version field schema_version and its self field event_id: the
        data passes, and the event's generated format row carries both names."""
        def rename(table: Any) -> None:
            table["fields"][1]["name"] = "schema_version"
            table["fields"][2]["name"] = "event_id"

        text = self._generated((EVENT, rename),
                               ("freeze/development.json", lambda d: rename(d["tables"][TABLE_INDEX[EVENT]])))
        event_rows = [_array_row(line.strip()) for line in text.split("\n")
                      if line.strip().startswith('{1, "neograph-program-event", ')]
        self.assertEqual(len(event_rows), 1, event_rows)
        self.assertTrue(event_rows[0].endswith(', "schema_version", "event_id", false}'), event_rows[0])

    # ---- R30: the identity domain of each table ---------------------------------------------------------------

    def _domain_edits(self, registry: Dict[str, Any], tables: Dict[str, Any]) -> List[Edit]:
        """Edits that set the registry domain of each named format and the hash.domain of each named table, in the
        data and in the development freeze alike, as a deliberate change makes them."""
        loaded = _committed()
        edits: List[Edit] = []
        for name, domain in registry.items():
            def set_registry_domain(doc: Any, name: str = name, domain: Any = domain) -> None:
                matching = [entry for entry in doc["formats"] if entry["format"] == name]
                assert len(matching) == 1, name
                matching[0]["domain"] = copy.deepcopy(domain)

            edits += [("formats.json", set_registry_domain), ("freeze/development.json", set_registry_domain)]
        for rel, domain in tables.items():
            index = loaded["schema"]["tables"].index(rel)
            edits += [(rel, _set(["hash", "domain"], domain)),
                      ("freeze/development.json", _set(["tables", index, "hash", "domain"], domain))]
        return edits

    def test_r30_tables_of_a_format_without_a_registry_domain_carry_their_own(self) -> None:
        """A format with an own id whose registry entry declares no domain generates when each of its tables declares
        one: its format row carries an empty domain, each of its table rows carries that table's domain, and every
        other table row carries the domain that holds for it: its format's registry domain, the table's own when the
        registry entry declares none, and none for a format without an own id."""
        domains = {JOURNAL: "program-journal-record/v1", JOURNAL_V2: "program-journal-record/v2"}
        text = self._generated(*self._domain_edits({JOURNAL_FORMAT: None}, domains))
        loaded = _committed()
        journal = next(f for f in loaded["formats"]["formats"] if f["format"] == JOURNAL_FORMAT)
        format_rows = [row for row in _generated_array(text, "constexpr FormatEntry kFormats[] = {")
                       if row.startswith(f'{{{journal["code"]}, "{JOURNAL_FORMAT}", ')]
        self.assertEqual(len(format_rows), 1, format_rows)
        self.assertTrue(format_rows[0].startswith(f'{{{journal["code"]}, "{JOURNAL_FORMAT}", "{journal["preamble"]}", "", '),
                        format_rows[0])

        table_rows = _generated_array(text, "constexpr FieldTable kTables[] = {")
        self.assertEqual(len(table_rows), len(loaded["tables"]))
        by_name = {f["format"]: f for f in loaded["formats"]["formats"]}
        for rel, table, row in zip(loaded["schema"]["tables"], loaded["tables"], table_rows):
            registered = by_name[table["format"]]
            if rel in domains:
                expected = domains[rel]
            elif not registered["own_id"]:
                expected = ""
            elif "domain" in table["hash"]:
                expected = table["hash"]["domain"]
            else:
                expected = registered["domain"]
            self.assertTrue(row.startswith(f'{{{registered["code"]}, {table["storage_schema_version"]}, '), (rel, row))
            self.assertTrue(row.endswith(f', "{expected}"}}'), (rel, row))

    def test_r30_a_table_without_a_domain_under_a_format_without_one(self) -> None:
        self._refused("R30", JOURNAL_V2, ["hash.domain: missing", JOURNAL_FORMAT],
                      *self._domain_edits({JOURNAL_FORMAT: None}, {JOURNAL: "program-journal-record/v1"}))

    def test_r30_a_table_domain_under_a_format_that_declares_one(self) -> None:
        event = _committed()["formats"]["formats"][0]
        text = self._generated(*self._domain_edits({}, {EVENT: "program-event/v2"}))
        format_rows = [row for row in _generated_array(text, "constexpr FormatEntry kFormats[] = {")
                       if row.startswith(f'{{{event["code"]}, "{event["format"]}", ')]
        self.assertEqual(len(format_rows), 1, format_rows)
        self.assertIn(f'"{event["domain"]}"', format_rows[0])
        table_rows = _generated_array(text, "constexpr FieldTable kTables[] = {")
        self.assertTrue(table_rows[0].endswith(', "program-event/v2"}'), table_rows[0])

    def test_r30_a_table_domain_under_a_format_without_an_own_id(self) -> None:
        publication = _committed()["tables"][TABLE_INDEX[PUBLICATION_V5]]["format"]
        self._refused("R30", PUBLICATION_V5, ["hash.domain", publication, "has no own id"],
                      *self._domain_edits({}, {PUBLICATION_V5: "program-transition-publication/v5"}))

    def test_r11_table_domain_not_a_non_empty_string(self) -> None:
        for bad in ("", 7, None, True, ["program-journal-record/v1"]):
            with self.subTest(bad=bad):
                self._refused("R11", JOURNAL, ["hash.domain", "is not a non-empty string"],
                              *self._domain_edits({JOURNAL_FORMAT: None},
                                                  {JOURNAL: bad, JOURNAL_V2: "program-journal-record/v2"}))

    def test_render_refuses_an_own_id_table_without_a_domain(self) -> None:
        """The generated tables never hold an own-id table without the domain its own id is hashed under, even for
        data no check ran over: each such table is named."""
        for name, table_domain in (("no domain anywhere", None), ("an empty table domain", "")):
            with self.subTest(name):
                loaded = _committed()
                for entry in loaded["formats"]["formats"]:
                    if entry["format"] == JOURNAL_FORMAT:
                        entry["domain"] = None
                if table_domain is not None:
                    for table in loaded["tables"]:
                        if table["format"] == JOURNAL_FORMAT:
                            table["hash"]["domain"] = table_domain
                with self.assertRaises(ValueError) as caught:
                    record_schema.render_cpp(loaded)
                self.assertIn(JOURNAL, str(caught.exception))
                self.assertIn(JOURNAL_V2, str(caught.exception))

    def test_render_refuses_a_table_whose_domain_has_two_sources(self) -> None:
        """A table that declares a domain under a format without an own id is never rendered, even for data no check
        ran over, while an own-id table declaring hash.domain overrides its format's registry domain."""
        loaded = _committed()
        pub_index = loaded["schema"]["tables"].index(PUBLICATION_V5)
        loaded["tables"][pub_index]["hash"]["domain"] = "program-domain/v9"
        with self.assertRaises(ValueError) as caught:
            record_schema.render_cpp(loaded)
        self.assertIn(PUBLICATION_V5, str(caught.exception))

        loaded_override = _committed()
        journal_index = loaded_override["schema"]["tables"].index(JOURNAL)
        loaded_override["tables"][journal_index]["hash"]["domain"] = "program-domain/v9"
        text = record_schema.render_cpp(loaded_override)
        table_rows = _generated_array(text, "constexpr FieldTable kTables[] = {")
        self.assertTrue(table_rows[journal_index].endswith(', "program-domain/v9"}'), table_rows[journal_index])
        journal_v2_index = loaded_override["schema"]["tables"].index(JOURNAL_V2)
        self.assertTrue(table_rows[journal_v2_index].endswith(', "program-journal-record/v1"}'),
                        table_rows[journal_v2_index])

    # ---- R31: the root table, and R32: cross-stream targeting ------------------------------------------------

    def _findings_of(self, loaded: Dict[str, Any], *rules: str) -> List[str]:
        """The findings of the given rules over loaded data, in the generator's own finding lines."""
        prefixes = tuple(f"record schema: {rule} " for rule in rules)
        return [line for line in record_schema.check_data(loaded, JSON_SCHEMA_DIR) if line.startswith(prefixes)]

    def _loaded_from(self, schema_dir: Path) -> Dict[str, Any]:
        loaded, findings = record_schema.load_schema(schema_dir)
        self.assertEqual(findings, [])
        return loaded

    def _table_in(self, loaded: Dict[str, Any], rel: str) -> Dict[str, Any]:
        return loaded["tables"][loaded["schema"]["tables"].index(rel)]

    def _expect_r31_for_retyped_field(self, rel: str, index: int, name: str,
                                      targets: Tuple[str, ...]) -> None:
        """The field the data change retypes is declared embedded again, with the target list it holds today: the
        table's format is not a transaction root, so it is exactly one R31 finding at the field's path."""
        loaded = _committed()
        field = self._table_in(loaded, rel)["fields"][index]
        self.assertEqual(field["name"], name)
        field["type"] = {"embedded": list(targets)}
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"{rel}: fields[{index}]", findings[0])
        self.assertIn(name, findings[0])

    def test_r31_a_non_root_table_may_not_embed_a_format_that_is_not_reference_only(self) -> None:
        """fixture-gamma is not the sparse set's transaction root, and fixture-delta is not reference_only."""
        loaded = self._loaded_from(SPARSE_SCHEMA_DIR)
        gamma = self._table_in(loaded, "tables/fixture-gamma.v2.json")
        gamma["fields"].append({"name": "carried_embedded", "type": {"embedded": ["fixture-delta"]},
                                "presence": "required"})
        index = len(gamma["fields"]) - 1
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"tables/fixture-gamma.v2.json: fields[{index}]", findings[0])

    def _add_carrier(self, loaded: Dict[str, Any], wrapper: Callable[[Any], Any]) -> int:
        """A struct with an embedded field of fixture-delta, and a field of fixture-gamma's table that reaches it."""
        loaded["structs"]["structs"].append({
            "name": "FixtureCarrier",
            "fields": [{"name": "carried", "type": {"embedded": ["fixture-delta"]}, "presence": "required"}],
        })
        gamma = self._table_in(loaded, "tables/fixture-gamma.v2.json")
        gamma["fields"].append({"name": "carrier", "type": wrapper({"struct": "FixtureCarrier"}),
                                "presence": "required"})
        return len(gamma["fields"]) - 1

    def test_r31_a_struct_used_by_a_non_root_table_is_checked_through_it(self) -> None:
        loaded = self._loaded_from(SPARSE_SCHEMA_DIR)
        index = self._add_carrier(loaded, lambda carrier: carrier)
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"tables/fixture-gamma.v2.json: fields[{index}]", findings[0])
        self.assertIn("FixtureCarrier", findings[0])

    def test_r31_a_list_element_is_checked_through_the_table_that_uses_it(self) -> None:
        loaded = self._loaded_from(SPARSE_SCHEMA_DIR)
        index = self._add_carrier(loaded, lambda carrier: {"list": carrier})
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn(f"tables/fixture-gamma.v2.json: fields[{index}]", findings[0])
        self.assertIn("FixtureCarrier", findings[0])

    def test_r32_a_cross_stream_target_may_not_have_a_table_that_embeds(self) -> None:
        """fixture-alpha is the sparse set's transaction root and its lineage stream differs from fixture-gamma's
        core-thread stream. Once a table of fixture-gamma declares an embedded field (through its list of
        FixtureEntry), alpha's embedded target names a format that needs a further record, an R32 finding.

        fixture-beta becomes a reference-only format with an own id first, so the embedded field that makes
        fixture-gamma embed is itself legal under R31."""
        loaded = self._loaded_from(SPARSE_SCHEMA_DIR)
        beta = next(entry for entry in loaded["formats"]["formats"] if entry["format"] == "fixture-beta")
        beta["own_id"] = True
        beta["preamble"] = "Fixture identity v1"
        beta["domain"] = "fixture-beta/v1"
        beta_table = self._table_in(loaded, "tables/fixture-beta.v1.json")
        beta_table["hash"]["self_id"] = "absent"
        beta_table["fields"].append({"name": "beta_id", "type": "self", "presence": "required"})
        entry = next(st for st in loaded["structs"]["structs"] if st["name"] == "FixtureEntry")
        entry["fields"].append({"name": "note_record", "type": {"embedded": ["fixture-beta"]},
                                "presence": "required"})
        findings = self._findings_of(loaded, "R32")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("tables/fixture-alpha.v5.json: fields[6]", findings[0])

    def test_r31_transaction_root_is_present(self) -> None:
        loaded = _committed()
        del loaded["formats"]["formats"][0]["transaction_root"]
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("formats.json: formats[0].transaction_root", findings[0])
        self.assertIn("missing", findings[0])

    def test_r31_transaction_root_is_a_boolean(self) -> None:
        loaded = _committed()
        loaded["formats"]["formats"][0]["transaction_root"] = 1
        findings = self._findings_of(loaded, "R31")
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("formats.json: formats[0].transaction_root", findings[0])
        self.assertIn("not a bool", findings[0])

    def test_product_data_has_no_r31_or_r32_finding(self) -> None:
        """The shipped data declares the member on every format and retypes the five fields to json, so neither rule
        reports. Before the data change the first two checks fail, and the rule reports nothing because it is absent."""
        loaded = _committed()
        for entry in loaded["formats"]["formats"]:
            self.assertIsInstance(entry.get("transaction_root"), bool, entry["format"])
        for rel, index, name, _ in RETYPED_EMBEDDED_FIELDS:
            self.assertEqual(self._table_in(loaded, rel)["fields"][index]["type"], "json", (rel, name))
        self.assertEqual(self._findings_of(loaded, "R31", "R32"), [])

    def test_shallow_rules_and_content_domain(self) -> None:
        """A shallow table belongs to an own-id format, reaches at least one embedded field at some struct or list
        depth, requires content_domain on any embedded target format whose tables omit any member (envelope members
        included) from their own-id hash, allows table.hash.domain to override a non-null registry domain, requires
        own_id: true on content_domain, and leaves frozen hash and released format entries immutable."""
        committed = _committed()
        formats = committed["formats"]["formats"]
        inv_fmt = next(entry for entry in formats if entry["code"] == 4)
        self.assertEqual(inv_fmt["format"], "neograph-program-run-invocation")
        self.assertEqual(inv_fmt.get("content_domain"), "program-run-invocation-content/v1")
        for entry in formats:
            if entry["code"] != 4:
                self.assertNotIn("content_domain", entry, entry["format"])

        inv_table = self._table_in(committed, INVOCATION)
        self.assertEqual(inv_table["hash"],
                         {"omit": ["format", "storage_schema_version", "idempotency_key"], "self_id": "absent"})
        self.assertEqual(committed["schema"]["released_freezes"], [])

        rendered = record_schema.render_cpp(committed)
        format_rows = _generated_array(rendered, "constexpr FormatEntry kFormats[] = {")
        inv_rows = [row for row in format_rows if row.startswith('{4, "neograph-program-run-invocation", ')]
        self.assertEqual(len(inv_rows), 1, inv_rows)
        self.assertIn('"program-run-invocation-content/v1"', inv_rows[0])
        table_rows = _generated_array(rendered, "constexpr FieldTable kTables[] = {")
        self.assertEqual(len(table_rows), len(committed["tables"]))
        for rel, row in zip(committed["schema"]["tables"], table_rows):
            if rel in ("tables/neograph-program-run-record.v8.json",
                       "tables/neograph-program-child-relation.v2.json"):
                self.assertIn("HashRule::Shallow", row)
            else:
                self.assertIn("HashRule::Text", row)

        run_v8_rel = "tables/neograph-program-run-record.v8.json"
        rel_v2_rel = "tables/neograph-program-child-relation.v2.json"

        def make_synthetic_shallow_tables(target_dir: Optional[Path] = None,
                                          loaded: Optional[Dict[str, Any]] = None) -> None:
            run_v8 = copy.deepcopy(self._table_in(committed, run_v8_rel))
            rel_v2 = copy.deepcopy(self._table_in(committed, rel_v2_rel))

            if target_dir is not None:
                schema_doc = json.loads((target_dir / "schema.json").read_text(encoding="utf-8"))
                missing_rels: List[Tuple[str, Dict[str, Any]]] = []
                if run_v8_rel not in schema_doc["tables"]:
                    (target_dir / run_v8_rel).write_text(json.dumps(run_v8, indent=2) + "\n", encoding="utf-8")
                    missing_rels.append((run_v8_rel, run_v8))
                if rel_v2_rel not in schema_doc["tables"]:
                    (target_dir / rel_v2_rel).write_text(json.dumps(rel_v2, indent=2) + "\n", encoding="utf-8")
                    missing_rels.append((rel_v2_rel, rel_v2))
                if missing_rels:
                    _edit_json(target_dir / "schema.json",
                               lambda d: d["tables"].extend(rel for rel, _ in missing_rels))
                    _edit_json(target_dir / "freeze" / "development.json", lambda d: d["tables"].extend([
                        {
                            "format": tbl["format"],
                            "storage_schema_version": tbl["storage_schema_version"],
                            "hash": tbl["hash"],
                            "fields": tbl["fields"],
                            "json_schema": tbl.get("json_schema", ""),
                        }
                        for _, tbl in missing_rels
                    ]))
            if loaded is not None:
                if run_v8_rel not in loaded["schema"]["tables"]:
                    loaded["schema"]["tables"].append(run_v8_rel)
                    loaded["tables"].append(run_v8)
                if rel_v2_rel not in loaded["schema"]["tables"]:
                    loaded["schema"]["tables"].append(rel_v2_rel)
                    loaded["tables"].append(rel_v2)

        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            make_synthetic_shallow_tables(target_dir=s_dir)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            generated_tables = _generated_array(out_cpp.read_text(encoding="utf-8"),
                                                "constexpr FieldTable kTables[] = {")
            run_v8_rows = [row for row in generated_tables if row.startswith("{3, 8, ")]
            run_v7_rows = [row for row in generated_tables if row.startswith("{3, 7, ")]
            rel_v2_rows = [row for row in generated_tables if row.startswith("{8, 2, ")]
            self.assertEqual(len(run_v8_rows), 1, run_v8_rows)
            self.assertEqual(len(run_v7_rows), 1, run_v7_rows)
            self.assertEqual(len(rel_v2_rows), 1, rel_v2_rows)
            self.assertIn("HashRule::Shallow", run_v8_rows[0])
            self.assertTrue(run_v8_rows[0].endswith(', "program-run-record/v2"}'), run_v8_rows[0])
            self.assertIn("HashRule::Text", run_v7_rows[0])
            self.assertTrue(run_v7_rows[0].endswith(', "program-run-record/v1"}'), run_v7_rows[0])
            self.assertIn("HashRule::Shallow", rel_v2_rows[0])
            self.assertTrue(rel_v2_rows[0].endswith(', "program-child-relation/v2"}'), rel_v2_rows[0])

        loaded_list = _committed()
        make_synthetic_shallow_tables(loaded=loaded_list)
        rel_v2_table = self._table_in(loaded_list, rel_v2_rel)
        child_field = next(f for f in rel_v2_table["fields"] if f["name"] == "child")
        child_field["type"] = {"list": {"struct": "ChildRecord"}}
        self.assertEqual(record_schema.check_data(loaded_list, JSON_SCHEMA_DIR), [])

        loaded_explicit_text = _committed()
        self._table_in(loaded_explicit_text, EVENT)["hash"]["rule"] = "text"
        self.assertEqual(record_schema.check_data(loaded_explicit_text, JSON_SCHEMA_DIR), [])
        explicit_text_rows = _generated_array(record_schema.render_cpp(loaded_explicit_text),
                                              "constexpr FieldTable kTables[] = {")
        self.assertIn("HashRule::Text", explicit_text_rows[0])

        for bad in ("deep", "", None, True, 1, []):
            with self.subTest(bad_rule=bad):
                loaded_bad = _committed()
                self._table_in(loaded_bad, EVENT)["hash"]["rule"] = bad
                findings = self._findings_of(loaded_bad, "R11")
                self.assertTrue(any(f.startswith(f"record schema: R11 {EVENT}: hash.rule:") for f in findings),
                                findings)
                with self.assertRaises((KeyError, ValueError)):
                    record_schema.render_cpp(loaded_bad)

        loaded_pub = _committed()
        self._table_in(loaded_pub, PUBLICATION_V5)["hash"]["rule"] = "shallow"
        pub_findings = self._findings_of(loaded_pub, "R35")
        self.assertTrue(any(f.startswith(f"record schema: R35 {PUBLICATION_V5}: hash.rule:") for f in pub_findings),
                        pub_findings)
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_pub)

        sparse_bad = self._loaded_from(SPARSE_SCHEMA_DIR)
        self._table_in(sparse_bad, "tables/fixture-beta.v1.json")["hash"]["rule"] = "shallow"
        sparse_findings = [line for line in record_schema.check_data(sparse_bad, None)
                           if line.startswith("record schema: R35 ")]
        self.assertTrue(any("tables/fixture-beta.v1.json: hash.rule:" in line for line in sparse_findings),
                        sparse_findings)
        with self.assertRaises(ValueError):
            record_schema.render_cpp(sparse_bad)

        for rel in (EVENT, CHILD_SYNTHESIS):
            with self.subTest(no_embedded=rel):
                loaded_no_emb = _committed()
                self._table_in(loaded_no_emb, rel)["hash"]["rule"] = "shallow"
                findings = self._findings_of(loaded_no_emb, "R35")
                self.assertTrue(any(f.startswith(f"record schema: R35 {rel}: hash.rule:") for f in findings), findings)

        loaded_emb_text = _committed()
        ev_tbl = self._table_in(loaded_emb_text, EVENT)
        ev_tbl["hash"]["rule"] = "shallow"
        ev_tbl["fields"][14]["type"] = {"embedded-text": ["neograph-program-result"]}
        emb_text_findings = self._findings_of(loaded_emb_text, "R35")
        self.assertTrue(any(f.startswith(f"record schema: R35 {EVENT}: hash.rule:") for f in emb_text_findings),
                        emb_text_findings)

        loaded_no_cd = _committed()
        make_synthetic_shallow_tables(loaded=loaded_no_cd)
        del next(f for f in loaded_no_cd["formats"]["formats"] if f["code"] == 4)["content_domain"]
        no_cd_findings = self._findings_of(loaded_no_cd, "R35")
        self.assertTrue(any(
            f.startswith(f"record schema: R35 {run_v8_rel}: ")
            and "neograph-program-run-invocation" in f and "content_domain" in f
            for f in no_cd_findings), no_cd_findings)

        for env_omit in (["format"], ["format", "storage_schema_version"]):
            with self.subTest(env_omit=env_omit):
                loaded_env = _committed()
                make_synthetic_shallow_tables(loaded=loaded_env)
                self._table_in(loaded_env, RESULT)["hash"]["omit"] = list(env_omit)
                env_findings = self._findings_of(loaded_env, "R35")
                self.assertTrue(any(
                    f.startswith(f"record schema: R35 {rel_v2_rel}: ")
                    and "ChildRecord" in f and "neograph-program-result" in f and "content_domain" in f
                    for f in env_findings), env_findings)

                next(f for f in loaded_env["formats"]["formats"] if f["code"] == 5)["content_domain"] = (
                    "program-result-content/v1")
                self.assertEqual(record_schema.check_data(loaded_env, JSON_SCHEMA_DIR), [])

        loaded_pub_cd = _committed()
        loaded_pub_cd["formats"]["formats"][11]["content_domain"] = "pub-content/v1"
        pub_cd_findings = self._findings_of(loaded_pub_cd, "R2")
        self.assertTrue(any("formats.json: formats[11].content_domain:" in f for f in pub_cd_findings),
                        pub_cd_findings)
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_pub_cd)

        for bad in ("", None, 7, True, ["x"]):
            with self.subTest(bad_content_domain=bad):
                loaded_bad_cd = _committed()
                loaded_bad_cd["formats"]["formats"][3]["content_domain"] = bad
                bad_cd_findings = self._findings_of(loaded_bad_cd, "R2")
                self.assertTrue(any("formats.json: formats[3].content_domain:" in f for f in bad_cd_findings),
                                bad_cd_findings)
                with self.assertRaises(ValueError):
                    record_schema.render_cpp(loaded_bad_cd)

        self._refused("R14", "freeze/development.json", ["tables[0].hash.rule"],
                      (EVENT, _set(["hash", "rule"], "text")))

        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            self._change_data_and_freeze(s_dir, EVENT, _set(["hash", "rule"], "text"))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json",
                                 "tables[0].hash: has changed")

        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            self._change_data_and_freeze(s_dir, "formats.json",
                                         _set(["formats", 0, "content_domain"], "program-event-content/v1"))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json",
                                 "formats[0]: has changed")

    def test_r35_refuses_omit_format_without_content_domain_wherever_asked(self) -> None:
        """A format whose tables omit a member without a content_domain is refused by R35 wherever a shallow table
        embeds it or an embedded field could match a text-free entry of a shallow stream."""
        committed = _committed()

        def add_shallow_run_v8(loaded: Dict[str, Any]) -> Dict[str, Any]:
            rel = "tables/neograph-program-run-record.v8.json"
            if rel in loaded["schema"]["tables"]:
                return self._table_in(loaded, rel)
            run_v8 = copy.deepcopy(self._table_in(loaded, "tables/neograph-program-run-record.v7.json"))
            run_v8["storage_schema_version"] = 8
            run_v8["hash"] = {"omit": [], "self_id": "absent", "rule": "shallow", "domain": "program-run-record/v2"}
            loaded["schema"]["tables"].append(rel)
            loaded["tables"].append(run_v8)
            return run_v8

        # A non-shallow table embedding an omit-bearing format without content_domain on a stream with a shallow table
        # is refused by R35.
        loaded_pub = copy.deepcopy(committed)
        add_shallow_run_v8(loaded_pub)
        pub_tbl = self._table_in(loaded_pub, PUBLICATION_V5)
        pub_tbl["fields"].append(
            {"name": "outbox", "type": {"embedded": [HOOK_OUTBOX_FORMAT]}, "presence": "absent-unless-set"}
        )
        pub_findings = self._findings_of(loaded_pub, "R35")
        self.assertTrue(
            any(
                f.startswith(f"record schema: R35 {PUBLICATION_V5}: ")
                and HOOK_OUTBOX_FORMAT in f
                and "content_domain" in f
                for f in pub_findings
            ),
            pub_findings,
        )

        # A shallow table referencing an omit-bearing format via embedded-text without content_domain is refused by R35.
        loaded_emb_text = copy.deepcopy(committed)
        run_v8 = add_shallow_run_v8(loaded_emb_text)
        run_v8["fields"].append(
            {"name": "outbox_text", "type": {"embedded-text": [HOOK_OUTBOX_FORMAT]}, "presence": "absent-unless-set"}
        )
        emb_text_findings = self._findings_of(loaded_emb_text, "R35")
        self.assertTrue(
            any(
                f.startswith("record schema: R35 tables/neograph-program-run-record.v8.json: ")
                and HOOK_OUTBOX_FORMAT in f
                and "content_domain" in f
                for f in emb_text_findings
            ),
            emb_text_findings,
        )

        # Sparse schema passes without shallow tables, and refuses fixture-alpha -> fixture-gamma once core-thread
        # carries a shallow table.
        sparse_ok = self._loaded_from(SPARSE_SCHEMA_DIR)
        self.assertEqual(record_schema.check_data(sparse_ok, None), [])

        sparse_with_shallow = self._loaded_from(SPARSE_SCHEMA_DIR)
        next_code = max(f["code"] for f in sparse_with_shallow["formats"]["formats"]) + 1
        delta_fmt = next(f for f in sparse_with_shallow["formats"]["formats"] if f["format"] == "fixture-delta")
        delta_fmt["reference_only"] = True
        sparse_with_shallow["formats"]["formats"].append(
            {
                "code": next_code,
                "format": "fixture-epsilon",
                "preamble": "Fixture identity v1",
                "domain": "fixture-epsilon/v1",
                "scope": "run",
                "owning_stream": "core-thread",
                "reference_only": False,
                "own_id": True,
                "transaction_root": True,
            }
        )
        sparse_with_shallow["schema"]["tables"].append("tables/fixture-epsilon.v1.json")
        sparse_with_shallow["tables"].append(
            {
                "format": "fixture-epsilon",
                "storage_schema_version": 1,
                "hash": {"omit": [], "self_id": "absent", "rule": "shallow"},
                "fields": [
                    {"name": "record_format", "type": "format", "presence": "required"},
                    {"name": "schema_version", "type": "version", "presence": "required"},
                    {"name": "epsilon_id", "type": "self", "presence": "required"},
                    {"name": "delta", "type": {"embedded": ["fixture-delta"]}, "presence": "required"},
                ],
            }
        )
        sparse_findings = [
            line for line in record_schema.check_data(sparse_with_shallow, None) if line.startswith("record schema: R35 ")
        ]
        self.assertTrue(
            any(
                line.startswith("record schema: R35 tables/fixture-alpha.v5.json: ")
                and "fixture-gamma" in line
                and "content_domain" in line
                for line in sparse_findings
            ),
            sparse_findings,
        )

    def test_duplicate_domains_across_formats_and_direct_render_cpp_runs_every_check(self) -> None:
        """Two formats never share a content_domain or an id domain, and render_cpp refuses what check_data refuses even
        when it is called directly, without check_data."""
        committed = _committed()
        formats = lambda loaded: loaded["formats"]["formats"]  # noqa: E731
        own_id_formats = [f for f in formats(committed) if f["own_id"] is True]
        with_content = next(f for f in own_id_formats if "content_domain" in f)
        other = next(f for f in own_id_formats if "content_domain" not in f and f["code"] != with_content["code"])

        # The same content_domain on a second format.
        loaded = copy.deepcopy(committed)
        next(f for f in formats(loaded) if f["code"] == other["code"])["content_domain"] = with_content["content_domain"]
        findings = self._findings_of(loaded, "R2")
        self.assertTrue(
            any("content_domain" in f and with_content["content_domain"] in f for f in findings), findings
        )
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

        # The same id domain on two formats.
        domain_owner = next(f for f in own_id_formats if f["domain"] is not None)
        other_with_domain = next(
            f for f in own_id_formats if f["domain"] is not None and f["code"] != domain_owner["code"]
        )
        loaded = copy.deepcopy(committed)
        next(f for f in formats(loaded) if f["code"] == other_with_domain["code"])["domain"] = domain_owner["domain"]
        findings = self._findings_of(loaded, "R2")
        self.assertTrue(any(domain_owner["domain"] in f for f in findings), findings)
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

        # A table of one format hashing under the id domain of another format.
        loaded = copy.deepcopy(committed)
        table = self._table_in(loaded, "tables/neograph-context-artifact.v1.json")
        table["hash"]["domain"] = domain_owner["domain"]
        findings = self._findings_of(loaded, "R2")
        self.assertTrue(any(domain_owner["domain"] in f for f in findings), findings)
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

        # The tables of one format share its id domain across versions: that is no duplicate.
        self.assertEqual(self._findings_of(copy.deepcopy(committed), "R2"), [])

        # render_cpp() called directly refuses a struct cycle (R5) and a table without a domain (R30).
        loaded = copy.deepcopy(committed)
        looping = loaded["structs"]["structs"][0]
        looping["fields"].append(
            {"name": "again", "type": {"struct": looping["name"]}, "presence": "absent-unless-set"}
        )
        self.assertTrue(self._findings_of(loaded, "R5"))
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

        loaded = copy.deepcopy(committed)
        del self._table_in(loaded, "tables/neograph-context-artifact.v1.json")["hash"]["domain"]
        self.assertTrue(self._findings_of(loaded, "R30"))
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

    def test_content_domain_colliding_with_id_domain_and_direct_render_cpp_refusals(self) -> None:
        """A content_domain equal to any id domain is refused, and render_cpp fails closed on shallow schema
        errors even when called directly without check_data."""
        committed = _committed()

        def add_shallow_run_v8(loaded: Dict[str, Any]) -> Dict[str, Any]:
            rel = "tables/neograph-program-run-record.v8.json"
            if rel in loaded["schema"]["tables"]:
                return self._table_in(loaded, rel)
            run_v8 = copy.deepcopy(self._table_in(loaded, "tables/neograph-program-run-record.v7.json"))
            run_v8["storage_schema_version"] = 8
            run_v8["hash"] = {"omit": [], "self_id": "absent", "rule": "shallow", "domain": "program-run-record/v2"}
            loaded["schema"]["tables"].append(rel)
            loaded["tables"].append(run_v8)
            return run_v8

        def add_shallow_rel_v2(loaded: Dict[str, Any]) -> Dict[str, Any]:
            rel = "tables/neograph-program-child-relation.v2.json"
            if rel in loaded["schema"]["tables"]:
                return self._table_in(loaded, rel)
            rel_v2 = copy.deepcopy(self._table_in(loaded, "tables/neograph-program-child-relation.v1.json"))
            rel_v2["storage_schema_version"] = 2
            rel_v2["hash"] = {"omit": [], "self_id": "absent", "rule": "shallow", "domain": "program-child-relation/v2"}
            loaded["schema"]["tables"].append(rel)
            loaded["tables"].append(rel_v2)
            return rel_v2

        # Any content_domain colliding with an own id domain (same format, another format, or a table override) is
        # refused by the schema check and by direct render_cpp().
        self._refused(
            "R2",
            "formats.json",
            ["formats[3].content_domain", "program-run-invocation/v1"],
            ("formats.json", _set(["formats", 3, "content_domain"], "program-run-invocation/v1")),
        )

        context_artifact_domain = self._table_in(committed, "tables/neograph-context-artifact.v1.json")["hash"]["domain"]
        for label, colliding_domain in (
            ("own_format_domain", "program-run-invocation/v1"),
            ("other_format_domain", "program-event/v1"),
            ("shallow_table_domain", "program-run-record/v2"),
            ("table_override_domain", context_artifact_domain),
        ):
            with self.subTest(collision=label, domain=colliding_domain):
                loaded = copy.deepcopy(committed)
                add_shallow_run_v8(loaded)
                next(f for f in loaded["formats"]["formats"] if f["code"] == 4)["content_domain"] = colliding_domain
                findings = self._findings_of(loaded, "R2")
                self.assertTrue(
                    any(
                        f.startswith("record schema: R2 formats.json: formats[3].content_domain:")
                        and colliding_domain in f
                        for f in findings
                    ),
                    findings,
                )
                with self.assertRaises(ValueError):
                    record_schema.render_cpp(loaded)

        # Direct render_cpp() without check_data refuses shallow tables with zero embedded fields.
        for rel in (EVENT, CHILD_SYNTHESIS):
            with self.subTest(direct_render_no_embedded=rel):
                loaded = copy.deepcopy(committed)
                self._table_in(loaded, rel)["hash"]["rule"] = "shallow"
                with self.assertRaises(ValueError):
                    record_schema.render_cpp(loaded)

        loaded_emb_text = copy.deepcopy(committed)
        ev_tbl = self._table_in(loaded_emb_text, EVENT)
        ev_tbl["hash"]["rule"] = "shallow"
        ev_tbl["fields"][14]["type"] = {"embedded-text": ["neograph-program-result"]}
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_emb_text)

        # Direct render_cpp() without check_data refuses targets that need a content_domain and lack one.
        loaded_no_inv_cd = copy.deepcopy(committed)
        add_shallow_run_v8(loaded_no_inv_cd)
        del next(f for f in loaded_no_inv_cd["formats"]["formats"] if f["code"] == 4)["content_domain"]
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_no_inv_cd)

        loaded_no_res_cd = copy.deepcopy(committed)
        add_shallow_rel_v2(loaded_no_res_cd)
        self._table_in(loaded_no_res_cd, RESULT)["hash"]["omit"] = ["format"]
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_no_res_cd)

        loaded_pub = copy.deepcopy(committed)
        add_shallow_run_v8(loaded_pub)
        self._table_in(loaded_pub, PUBLICATION_V5)["fields"].append(
            {"name": "outbox", "type": {"embedded": [HOOK_OUTBOX_FORMAT]}, "presence": "absent-unless-set"}
        )
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded_pub)

        sparse_with_shallow = self._loaded_from(SPARSE_SCHEMA_DIR)
        next_code = max(f["code"] for f in sparse_with_shallow["formats"]["formats"]) + 1
        delta_fmt = next(f for f in sparse_with_shallow["formats"]["formats"] if f["format"] == "fixture-delta")
        delta_fmt["reference_only"] = True
        sparse_with_shallow["formats"]["formats"].append(
            {
                "code": next_code,
                "format": "fixture-epsilon",
                "preamble": "Fixture identity v1",
                "domain": "fixture-epsilon/v1",
                "scope": "run",
                "owning_stream": "core-thread",
                "reference_only": False,
                "own_id": True,
                "transaction_root": True,
            }
        )
        sparse_with_shallow["schema"]["tables"].append("tables/fixture-epsilon.v1.json")
        sparse_with_shallow["tables"].append(
            {
                "format": "fixture-epsilon",
                "storage_schema_version": 1,
                "hash": {"omit": [], "self_id": "absent", "rule": "shallow"},
                "fields": [
                    {"name": "record_format", "type": "format", "presence": "required"},
                    {"name": "schema_version", "type": "version", "presence": "required"},
                    {"name": "epsilon_id", "type": "self", "presence": "required"},
                    {"name": "delta", "type": {"embedded": ["fixture-delta"]}, "presence": "required"},
                ],
            }
        )
        with self.assertRaises(ValueError):
            record_schema.render_cpp(sparse_with_shallow)

    # ---- R5 ---------------------------------------------------------------------------------------------------

    def test_struct_cycle(self) -> None:
        res = self._generate_mutant(
            ("structs.json", lambda d: d["structs"][0]["fields"].append(
                {"name": "loop", "type": {"list": {"struct": "RunBudget"}}, "presence": "absent-unless-set"}))
        )
        self.assertEqual(res.returncode, 1)
        self.assertIn("R5", res.stderr)
        self._assert_refused(res, "R5", "structs.json", "structs[0]", "RunBudget.loop")

    def test_r5_indirect_struct_cycle(self) -> None:
        def edit(d: Any) -> None:
            d["structs"][0]["fields"].append({"name": "a", "type": {"struct": "ModuleLinkBudget"}, "presence": "required"})
            d["structs"][1]["fields"].append({"name": "b", "type": {"struct": "RunBudget"}, "presence": "required"})

        self._refused("R5", "structs.json", ["structs[0]", "RunBudget.a.b"], ("structs.json", edit))

    def test_r5_duplicate_struct_name(self) -> None:
        self._refused("R5", "structs.json", ["structs[1].name", "appears twice"],
                      ("structs.json", _set(["structs", 1, "name"], "RunBudget")))

    def test_r5_duplicate_struct_field(self) -> None:
        self._refused("R5", "structs.json", ["structs[0].fields[10].name", "appears twice"],
                      ("structs.json", lambda d: d["structs"][0]["fields"].append(dict(d["structs"][0]["fields"][0]))))

    def test_r5_fields_not_a_list(self) -> None:
        self._refused("R5", "structs.json", ["structs[0].fields"], ("structs.json", _set(["structs", 0, "fields"], None)))

    # ---- R6 ---------------------------------------------------------------------------------------------------

    def test_duplicate_field(self) -> None:
        res = self._generate_mutant((EVENT, lambda d: d["fields"].append(dict(d["fields"][13]))))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R6", res.stderr)
        self._assert_refused(res, "R6", EVENT, "fields[15].name", "kind appears twice")

    def test_r6_unregistered_table_format(self) -> None:
        self._refused("R6", EVENT, ["format", "neograph-program-nothing"],
                      (EVENT, _set(["format"], "neograph-program-nothing")))

    def test_r6_duplicate_table(self) -> None:
        self._refused("R6", EVENT, ["storage_schema_version", "already has a table"],
                      ("schema.json", lambda d: d["tables"].append(EVENT)))

    def test_r6_version_not_positive(self) -> None:
        self._refused("R6", EVENT, ["storage_schema_version"], (EVENT, _set(["storage_schema_version"], 0)))

    def test_r6_version_bool(self) -> None:
        self._refused("R6", EVENT, ["storage_schema_version"], (EVENT, _set(["storage_schema_version"], True)))

    def test_r6_field_table_version_not_positive(self) -> None:
        self._refused("R6", "schema.json", ["field_table_version"], ("schema.json", _set(["field_table_version"], 0)))

    def test_r6_fields_not_a_list_on_a_table_with_a_json_schema(self) -> None:
        self._refused("R6", INVOCATION, ["fields: null is not a list of fields"], (INVOCATION, _set(["fields"], None)))

    def test_r6_table_member_undeclared(self) -> None:
        # A misspelled json_schema would otherwise turn the JSON Schema check off without a finding.
        self._refused("R6", INVOCATION, ["json_shema: undeclared member"],
                      (INVOCATION, lambda d: d.__setitem__("json_shema", d.pop("json_schema"))))

    def test_r6_field_member_undeclared(self) -> None:
        # A misspelled requires would otherwise drop the condition without a finding.
        self._refused("R6", PUBLICATION_V5, ["fields[8].require: undeclared member"],
                      (PUBLICATION_V5, lambda d: d["fields"][8].__setitem__("require", d["fields"][8].pop("requires"))))

    # ---- R7 ---------------------------------------------------------------------------------------------------

    def test_unknown_link_target(self) -> None:
        res = self._generate_mutant((JOURNAL, _set(["fields", 3, "type"], {"link": ["neograph-program-nothing"]})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R7", res.stderr)
        self._assert_refused(res, "R7", JOURNAL, "fields[3].type.link[0]", "previous_id")

    def test_embedded_target_without_own_id(self) -> None:
        res = self._generate_mutant(
            (RUN_RECORD, _set(["fields", 8, "type"], {"embedded": ["neograph-program-transition-publication"]})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R7", res.stderr)
        self._assert_refused(res, "R7", RUN_RECORD, "fields[8].type.embedded[0]", "no own id", "invocation")

    def test_bad_width(self) -> None:
        res = self._generate_mutant((EVENT, _set(["fields", 3, "type"], {"uint": 16})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R7", res.stderr)
        self._assert_refused(res, "R7", EVENT, "fields[3].type.uint", "sequence")

    def test_r7_float_width(self) -> None:
        self._refused("R7", EVENT, ["fields[3].type.uint"], (EVENT, _set(["fields", 3, "type"], {"uint": 64.0})))

    def test_r7_unknown_type_name(self) -> None:
        self._refused("R7", EVENT, ["fields[3].type", "sequence"], (EVENT, _set(["fields", 3, "type"], "uint")))

    def test_r7_unknown_struct(self) -> None:
        self._refused("R7", EVENT, ["fields[3].type.struct"], (EVENT, _set(["fields", 3, "type"], {"struct": "Nope"})))

    def test_r7_empty_target_list(self) -> None:
        self._refused("R7", JOURNAL, ["fields[3].type.link"], (JOURNAL, _set(["fields", 3, "type"], {"link": []})))

    def test_r7_embedded_text_target_without_own_id(self) -> None:
        self._refused("R7", EVENT, ["fields[14].type.embedded-text[0]", "no own id"],
                      (EVENT, _set(["fields", 14, "type"], {"embedded-text": ["neograph-program-transition-publication"]})))

    def test_r7_two_type_forms(self) -> None:
        self._refused("R7", EVENT, ["fields[3].type"], (EVENT, _set(["fields", 3, "type"], {"uint": 64, "int": 64})))

    def test_r7_envelope_type_in_a_list(self) -> None:
        self._refused("R7", EVENT, ["fields[14].type.list", "envelope"], (EVENT, _set(["fields", 14, "type"], {"list": "format"})))

    # ---- R8 ---------------------------------------------------------------------------------------------------

    def test_requires_unknown_sibling(self) -> None:
        res = self._generate_mutant((PUBLICATION_V5, _set(["fields", 8, "requires"], "nope")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R8", res.stderr)
        self._assert_refused(res, "R8", PUBLICATION_V5, "fields[8].requires", "nope")

    def test_requires_required_sibling(self) -> None:
        res = self._generate_mutant((PUBLICATION_V5, _set(["fields", 8, "requires"], "run_record")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R8", res.stderr)
        self._assert_refused(res, "R8", PUBLICATION_V5, "fields[8].requires", "run_record", "absent-unless-set")

    def test_r8_requires_itself(self) -> None:
        self._refused("R8", PUBLICATION_V5, ["fields[9].requires", "itself"],
                      (PUBLICATION_V5, _set(["fields", 9, "requires"], "run_lineage")))

    def test_r8_requires_not_a_name(self) -> None:
        self._refused("R8", PUBLICATION_V5, ["fields[8].requires"], (PUBLICATION_V5, _set(["fields", 8, "requires"], 9)))

    def test_r8_unknown_presence(self) -> None:
        self._refused("R8", EVENT, ["fields[3].presence", "sequence"], (EVENT, _set(["fields", 3, "presence"], "optional")))

    # ---- R9 ---------------------------------------------------------------------------------------------------

    def test_envelope_in_struct(self) -> None:
        res = self._generate_mutant(
            ("structs.json", lambda d: d["structs"][0]["fields"].append({"name": "f", "type": "format", "presence": "required"})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R9", res.stderr)
        self._assert_refused(res, "R9", "structs.json", "structs[0].fields[10].type")

    def test_r9_table_without_format_field(self) -> None:
        self._refused("R9", EVENT, ["fields:", "0 fields of type format"], (EVENT, lambda d: d["fields"].pop(0)))

    def test_r9_table_with_two_version_fields(self) -> None:
        self._refused("R9", EVENT, ["fields:", "2 fields of type version"], (EVENT, _set(["fields", 3, "type"], "version")))

    def test_r9_own_id_table_without_self_field(self) -> None:
        self._refused("R9", EVENT, ["fields:", "0 fields of type self"], (EVENT, lambda d: d["fields"].pop(2)))

    def test_r9_table_without_own_id_with_self_field(self) -> None:
        self._refused("R9", PUBLICATION_V5, ["fields:", "1 fields of type self"],
                      (PUBLICATION_V5, lambda d: d["fields"].append({"name": "id", "type": "self", "presence": "required"})))

    def test_r9_envelope_not_required(self) -> None:
        self._refused("R9", EVENT, ["fields[0]", "not plainly required"], (EVENT, _set(["fields", 0, "presence"], "nullable")))

    def test_r9_envelope_with_requires(self) -> None:
        def edit(d: Any) -> None:
            d["fields"][14]["presence"] = "absent-unless-set"
            d["fields"][2]["requires"] = "payload"

        self._refused("R9", EVENT, ["fields[2]", "not plainly required"], (EVENT, edit))

    # ---- R10 --------------------------------------------------------------------------------------------------

    def test_empty_means_none_on_uint(self) -> None:
        res = self._generate_mutant((EVENT, _set(["fields", 3, "presence"], "empty-means-none")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R10", res.stderr)
        self._assert_refused(res, "R10", EVENT, "fields[3].presence", "sequence")

    def test_r10_empty_means_none_on_text(self) -> None:
        self._refused("R10", EVENT, ["fields[11].presence", "trace_id"], (EVENT, _set(["fields", 11, "presence"], "empty-means-none")))

    # ---- R11 --------------------------------------------------------------------------------------------------

    def test_hash_omits_unknown_member(self) -> None:
        res = self._generate_mutant((INVOCATION, lambda d: d["hash"]["omit"].append("nope")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R11", res.stderr)
        self._assert_refused(res, "R11", INVOCATION, "hash.omit[3]", "nope")

    def test_self_id_none_with_own_id(self) -> None:
        res = self._generate_mutant((EVENT, _set(["hash", "self_id"], "none")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R11", res.stderr)
        self._assert_refused(res, "R11", EVENT, "hash.self_id")

    def test_r11_self_id_absent_without_own_id(self) -> None:
        self._refused("R11", PUBLICATION_V5, ["hash.self_id"], (PUBLICATION_V5, _set(["hash", "self_id"], "absent")))

    def test_r11_unknown_self_id(self) -> None:
        self._refused("R11", EVENT, ["hash.self_id"], (EVENT, _set(["hash", "self_id"], "missing")))

    def test_r11_hash_omits_the_own_id(self) -> None:
        self._refused("R11", EVENT, ["hash.omit[0]", "own id"], (EVENT, _set(["hash", "omit"], ["id"])))

    def test_r11_hash_missing(self) -> None:
        self._refused("R11", EVENT, ["hash: missing"], (EVENT, _delete(["hash"])))

    def test_r11_hash_not_an_object(self) -> None:
        self._refused("R11", EVENT, ["hash:", "is not an object"], (EVENT, _set(["hash"], "absent")))

    def test_r11_omit_not_a_list(self) -> None:
        self._refused("R11", EVENT, ["hash.omit:", "is not a list"], (EVENT, _set(["hash", "omit"], "id")))

    # ---- R12 --------------------------------------------------------------------------------------------------

    def test_non_ascii_name(self) -> None:
        res = self._generate_mutant((EVENT, _set(["fields", 14, "name"], "paylöad")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R12", res.stderr)
        self._assert_refused(res, "R12", EVENT, "fields[14].name")

    def test_r12_control_character_in_a_struct(self) -> None:
        self._refused("R12", "structs.json", ["structs[0].fields[0].name"],
                      ("structs.json", _set(["structs", 0, "fields", 0, "name"], "wall\u001ftime")))

    def test_r12_delete_character_in_a_preamble(self) -> None:
        self._refused("R12", "formats.json", ["formats[0].preamble"],
                      ("formats.json", _set(["formats", 0, "preamble"], "NeoGraph\u007f")))

    def test_r12_non_ascii_member_name(self) -> None:
        self._refused("R12", EVENT, ["na\\u00efve", "member name"], (EVENT, _set(["naïve"], 1)))

    def test_r12_non_ascii_file_name(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            renamed = "tables/neograph-program-évent.v2.json"
            shutil.copyfile(s_dir / EVENT, s_dir / renamed)
            _edit_json(s_dir / "schema.json", lambda d: d["tables"].__setitem__(0, renamed))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R12", "schema.json", "tables[0]")

    # ---- R13 --------------------------------------------------------------------------------------------------

    def test_json_schema_missing_property(self) -> None:
        res = self._generate_mutant((INVOCATION_SCHEMA, lambda d: d["properties"].pop("artifact")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R13", res.stderr)
        self._assert_refused(res, "R13", INVOCATION, "only in the table [artifact]")

    def test_json_schema_required_differs(self) -> None:
        res = self._generate_mutant((INVOCATION_SCHEMA, lambda d: d["required"].remove("artifact")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R13", res.stderr)
        self._assert_refused(res, "R13", INVOCATION, "required", "only in the table [artifact]")

    def test_json_schema_type_differs(self) -> None:
        res = self._generate_mutant((INVOCATION_SCHEMA, _set(["properties", "message_sequence"], {"type": "string"})))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R13", res.stderr)
        self._assert_refused(res, "R13", INVOCATION, "fields[11].type", "message_sequence")

    def test_json_schema_file_missing(self) -> None:
        res = self._generate_mutant((INVOCATION, _set(["json_schema"], "nope.schema.json")))
        self.assertEqual(res.returncode, 1)
        self.assertIn("R13", res.stderr)
        self._assert_refused(res, "R13", INVOCATION, "json_schema", "nope.schema.json")

    def test_r13_json_schema_not_a_file_name(self) -> None:
        for bad in ("", None, 0, []):
            with self.subTest(bad=bad):
                self._refused("R13", INVOCATION, ["json_schema: ", "is not a file name"],
                              (INVOCATION, _set(["json_schema"], bad)))

    def test_r13_extra_schema_property(self) -> None:
        self._refused("R13", INVOCATION, ["only in the schema [extra]"],
                      (INVOCATION_SCHEMA, _set(["properties", "extra"], {"type": "string"})))

    def test_r13_nullable_needs_null_in_the_schema(self) -> None:
        self._refused("R13", INVOCATION, ["fields[14].type", "artifact"],
                      (INVOCATION_SCHEMA, _set(["properties", "artifact"], {"$ref": "#/$defs/artifact"})))

    def test_r13_ref_cycle(self) -> None:
        def edit(d: Any) -> None:
            d["$defs"]["loop"] = {"$ref": "#/$defs/loop"}
            d["properties"]["message_sequence"] = {"$ref": "#/$defs/loop"}

        self._refused("R13", INVOCATION, ["fields[11].type", "refers back to itself"], (INVOCATION_SCHEMA, edit))

    def test_r13_unresolvable_ref(self) -> None:
        self._refused("R13", INVOCATION, ["fields[11].type", "does not resolve"],
                      (INVOCATION_SCHEMA, _set(["properties", "message_sequence"], {"$ref": "#/$defs/nope"})))

    def test_r13_external_ref_resolves(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            (js_dir / "x-integer.schema.json").write_text('{"type": "integer"}\n', encoding="utf-8")
            _edit_json(js_dir / "program-run-invocation-v1.schema.json",
                       _set(["properties", "message_sequence"], {"$ref": "x-integer.schema.json"}))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_r13_external_ref_is_loaded(self) -> None:
        def edit(d: Any) -> None:
            d["properties"]["message_sequence"] = {"$ref": "program-activation-v1.schema.json"}

        self._refused("R13", INVOCATION, ["fields[11].type", "message_sequence"], (INVOCATION_SCHEMA, edit))

    def test_r13_checks_each_context_table_against_its_json_schema(self) -> None:
        """Each context artifact, context epoch and context assembly receipt table names the JSON Schema of its version
        and agrees with it: the committed data generates, and a table one of whose members no longer has the presence
        the schema's required list gives it is refused under R13."""
        self._generated()
        for table_file, (name, presence, side) in CONTEXT_TABLE_PRESENCE_EDITS.items():

            def set_presence(doc: Any, name: str = name, presence: str = presence) -> None:
                matching = [f for f in doc["fields"] if f["name"] == name]
                self.assertEqual(len(matching), 1, name)
                matching[0]["presence"] = presence

            with self.subTest(table=table_file):
                self._refused("R13", table_file, ["required fields differ", f"only in the {side} [{name}]"],
                              (table_file, set_presence))

    def test_r13_checks_a_receipt_boundary_against_the_definition_it_refers_to(self) -> None:
        """The JSON Schema of the context assembly receipt's later version gives each boundary as a reference to one
        object definition. A table that types a boundary as anything but an object is refused under R13."""
        table_file = "tables/neograph-context-assembly-receipt.v2.json"
        loaded = json.loads((SCHEMA_DIR / table_file).read_text(encoding="utf-8"))
        positions = [i for i, f in enumerate(loaded["fields"]) if f["name"] in ("stable_boundary", "prefix_boundary")]
        self.assertEqual(len(positions), 2)
        for index in positions:
            name = loaded["fields"][index]["name"]
            with self.subTest(field=name):
                self._refused("R13", table_file, [f"fields[{index}].type", name, "[object]"],
                              (table_file, _set(["fields", index, "type"], "digest")))

    # ---- R15: released freezes --------------------------------------------------------------------------------

    def test_released_freeze_equal_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_released_freeze_label_is_not_data(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            _edit_json(s_dir / "freeze" / "release-1.json", lambda d: d.__setitem__("freeze", "release-1"))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_released_freeze_needs_new_table_version(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            extra = {"name": "extra", "type": "text", "presence": "required"}
            self._change_data_and_freeze(s_dir, EVENT, lambda d: d["fields"].append(dict(extra)))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 1)
            self.assertIn("R15", res.stderr)
            self._assert_refused(res, "R15", "freeze/release-1.json", "field_table_version",
                                 "not greater than the released 1", "tables[0].fields")

    def test_released_freeze_append_with_new_version_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            extra = {"name": "extra", "type": "text", "presence": "required"}
            self._change_data_and_freeze(s_dir, EVENT, lambda d: d["fields"].append(dict(extra)))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_released_freeze_moved_field_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            self._change_data_and_freeze(s_dir, RUN_RECORD, lambda d: _swap(d["fields"], 3, 4))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 1)
            self.assertIn("R15", res.stderr)
            self.assertIn("tables[2]", res.stderr)
            self._assert_refused(res, "R15", "freeze/release-1.json", "tables[2].fields: is not a prefix")

    def test_released_freeze_version_rollback_fails(self) -> None:
        # The released freeze is at field table version 2; the data and its development freeze went back to 1.
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir, released_version=2)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R15", "freeze/release-1.json", "field_table_version",
                                 "1 is not greater than the released 2")

    def test_released_freeze_malformed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            _edit_json(s_dir / "freeze" / "release-1.json", _set(["tables"], {"not": "a list"}))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json", "tables")

    def test_released_freeze_dictionary_removed_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            _edit_json(s_dir / "freeze" / "development.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            self._release(s_dir)
            self._set_version(s_dir, 2)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].pop())
            _edit_json(s_dir / "freeze" / "development.json", lambda d: d["dictionaries"].pop())
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R15", "freeze/release-1.json",
                                 "dictionaries[0]: is missing from the current list")

    def test_released_freeze_dictionary_changed_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            _edit_json(s_dir / "freeze" / "development.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            self._release(s_dir)
            self._set_version(s_dir, 2)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"][0].__setitem__("byte_length", 1))
            _edit_json(s_dir / "freeze" / "development.json",
                       lambda d: d["dictionaries"][0].__setitem__("byte_length", 1))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self._assert_refused(res, "R15", "freeze/release-1.json", "dictionaries[0]: has changed")

    def test_released_freeze_dictionary_appended_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            _edit_json(s_dir / "dictionaries.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            _edit_json(s_dir / "freeze" / "development.json", lambda d: d["dictionaries"].append(dict(DICTIONARY_ENTRY)))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

    # ---- R16: widths of the generated tables ------------------------------------------------------------------

    def test_r16_type_index_stays_below_no_index(self) -> None:
        loaded = _committed()
        nodes = sum(_type_nodes(f["type"]) for s in loaded["structs"]["structs"] for f in s["fields"])
        nodes += sum(_type_nodes(f["type"]) for t in loaded["tables"] for f in t["fields"])
        limit = record_schema.INDEX_LIMIT
        fill = loaded["structs"]["structs"][0]["fields"]
        fill.extend({"name": f"f{i}", "type": "text", "presence": "required"} for i in range(limit - nodes))
        self.assertEqual(record_schema.check_data(loaded, JSON_SCHEMA_DIR), [])
        self.assertEqual(record_schema.check_widths(loaded), [])  # the last type index is kNoIndex - 1
        fill.append({"name": "one_more", "type": "text", "presence": "required"})
        findings = record_schema.check_widths(loaded)
        last_table = loaded["schema"]["tables"][-1]
        last_fields = loaded["tables"][-1]["fields"]
        last_field = len(last_fields) - 1
        # The last type node is the last field's type, or the element of each list it wraps, so its path follows that nesting.
        last_type = "type"
        last_type_spec = last_fields[last_field]["type"]
        while isinstance(last_type_spec, dict) and "list" in last_type_spec:
            last_type += ".list"
            last_type_spec = last_type_spec["list"]
        self.assertIn(f"record schema: R16 {last_table}: fields[{last_field}].{last_type}: the type is node {limit} ", "\n".join(findings))
        with self.assertRaises(ValueError):
            record_schema.render_cpp(loaded)

    def test_r16_field_spans_fit(self) -> None:
        loaded = _committed()
        limit = record_schema.INDEX_LIMIT
        loaded["structs"]["structs"][0]["fields"].extend(
            {"name": f"f{i}", "type": "text", "presence": "required"} for i in range(limit + 1))
        findings = "\n".join(record_schema.check_widths(loaded))
        self.assertIn("record schema: R16 structs.json: structs[0].fields: the fields start at 0 with", findings)
        self.assertIn(f"record schema: R16 {EVENT}: fields: the fields start at", findings)

    def test_r16_struct_index_stays_below_no_index(self) -> None:
        loaded = _committed()
        structs = loaded["structs"]["structs"]
        limit = record_schema.INDEX_LIMIT
        structs.extend({"name": f"S{i}", "fields": []} for i in range(limit + 1 - len(structs)))
        findings = "\n".join(record_schema.check_widths(loaded))
        self.assertIn(f"record schema: R16 structs.json: structs[{limit}]: the struct is entry {limit} ", findings)

    def test_r16_target_span_fits(self) -> None:
        loaded = _committed()
        targets = ["neograph-program-event"] * (record_schema.INDEX_LIMIT + 1)
        loaded["tables"][0]["fields"][14]["type"] = {"link": targets}
        findings = "\n".join(record_schema.check_widths(loaded))
        self.assertIn(f"record schema: R16 {EVENT}: fields[14].type: its targets start at", findings)

    def test_r16_omitted_span_fits(self) -> None:
        loaded = _committed()
        loaded["tables"][0]["hash"]["omit"] = ["kind"] * (record_schema.INDEX_LIMIT + 1)
        findings = "\n".join(record_schema.check_widths(loaded))
        self.assertIn(f"record schema: R16 {EVENT}: hash.omit: the omitted members start at", findings)

    def test_r16_codes_and_versions_fit_uint32(self) -> None:
        too_big = (1 << 32)
        cases = [
            (lambda l, v: l["schema"].__setitem__("field_table_version", v), "schema.json: field_table_version:"),
            (lambda l, v: l["codecs"]["container_versions"].__setitem__(0, v), "codecs.json: container_versions[0]:"),
            (lambda l, v: l["codecs"]["codecs"][1].__setitem__("id", v), "codecs.json: codecs[1].id:"),
            (lambda l, v: l["formats"]["stream_kinds"][0].__setitem__("code", v), "formats.json: stream_kinds[0].code:"),
            (lambda l, v: l["formats"]["formats"][0].__setitem__("code", v), "formats.json: formats[0].code:"),
            (lambda l, v: l["tables"][0].__setitem__("storage_schema_version", v), f"{EVENT}: storage_schema_version:"),
        ]
        for edit, where in cases:
            with self.subTest(where=where):
                loaded = _committed()
                edit(loaded, too_big - 1)
                self.assertEqual(record_schema.check_widths(loaded), [])
                edit(loaded, too_big)
                self.assertIn(f"record schema: R16 {where} {too_big} does not fit", "\n".join(record_schema.check_widths(loaded)))

    def test_r16_through_generate(self) -> None:
        big = (1 << 32)
        res = self._generate_mutant(("formats.json", _set(["formats", 0, "code"], big)),
                                    ("freeze/development.json", _set(["formats", 0, "code"], big)))
        self._assert_refused(res, "R16", "formats.json", "formats[0].code", "does not fit")

    def test_r16_write_container_version_fits_uint32(self) -> None:
        too_big = (1 << 32)
        for value, expects_ok in ((too_big - 1, True), (too_big, False)):
            with self.subTest(value=value):
                loaded = _committed()
                loaded["codecs"]["container_versions"] = [value]
                loaded["codecs"]["write_container_version"] = value
                findings = record_schema.check_widths(loaded)
                if expects_ok:
                    self.assertEqual(findings, [])
                else:
                    self.assertIn(f"record schema: R16 codecs.json: write_container_version: {too_big} does not fit",
                                  "\n".join(findings))

    # ---- every member, malformed ------------------------------------------------------------------------------

    def test_malformed_members_give_findings_not_exceptions(self) -> None:
        """Each kind of member of each data file, removed or set to a value of another JSON type, gives findings.

        A kind of member is its path with the list positions left out (formats[*].code, fields[*].type.list, ...);
        the first member of each kind in each file is changed, so every kind the data declares is reached.
        """
        base = _committed()
        # A case changes one member of one file, so it copies that file and shares every other file with `base`; the
        # checks must leave the shared files alone, which the comparison with this untouched copy proves at the end.
        untouched = copy.deepcopy(base)
        replacements: List[Any] = [None, False, 0, "", [], {}]

        def json_kind(value: Any) -> str:
            return record_schema._json_value_type(value)

        def with_copied_file(key: str, index: Optional[int]) -> Tuple[Dict[str, Any], Any]:
            """The loaded data sharing `base`'s files, except the copied file the case changes, and that file."""
            shared = dict(base)
            if index is None:
                shared[key] = copy.deepcopy(base[key])
                return shared, shared[key]
            shared[key] = list(base[key])
            shared[key][index] = copy.deepcopy(base[key][index])
            return shared, shared[key][index]

        def paths(value: Any, prefix: Tuple[Any, ...] = ()) -> List[Tuple[Any, ...]]:
            out = [prefix]
            if isinstance(value, dict):
                for key in value:
                    out.extend(paths(value[key], prefix + (key,)))
            elif isinstance(value, list):
                for index, item in enumerate(value):
                    out.extend(paths(item, prefix + (index,)))
            return out

        roots: List[Tuple[str, Optional[int]]] = [("formats", None), ("codecs", None), ("structs", None),
                                                  ("dictionaries", None)]
        roots += [("tables", i) for i in range(len(base["tables"]))]
        count = 0
        for key, index in roots:
            doc = base[key] if index is None else base[key][index]
            kinds_seen = set()
            for path in paths(doc)[1:]:
                kind_of_member = tuple("[*]" if isinstance(step, int) else step for step in path)
                if kind_of_member in kinds_seen:
                    continue
                kinds_seen.add(kind_of_member)
                parent_path, last = path[:-1], path[-1]
                for replacement in ["remove"] + replacements:
                    loaded, parent = with_copied_file(key, index)
                    for step in parent_path:
                        parent = parent[step]
                    if replacement == "remove":
                        if isinstance(parent, dict):
                            del parent[last]
                        else:
                            parent.pop(last)
                    else:
                        if json_kind(parent[last]) == json_kind(replacement):
                            continue
                        parent[last] = copy.deepcopy(replacement)
                    count += 1
                    try:
                        findings = record_schema.check_data(loaded, JSON_SCHEMA_DIR)
                        if replacement == "remove":
                            findings = findings or record_schema.check_freeze(loaded)
                    except Exception as exc:  # the test reports what raised
                        self.fail(f"{key}{'' if index is None else [index]} {path} = {replacement!r}: {exc!r}")
                    if key == "tables" and path == ("json_schema",) and replacement == "remove":
                        continue
                    self.assertTrue(findings, f"{key} {index} {path} = {replacement!r} gave no finding")
                    for line in findings:
                        self.assertTrue(line.startswith("record schema: R"), line)
        self.assertGreater(count, 500)
        self.assertEqual(base, untouched, "a case changed the data shared between cases")

    # ---- file references stay inside their directories --------------------------------------------------------

    def test_r0_file_outside_the_schema_directory(self) -> None:
        """A file name in schema.json that leaves the schema directory, naming an exact copy of the file it replaces, so
        nothing but its place is wrong."""
        module_link = "tables/neograph-program-module-link.v1.json"
        cases: List[Tuple[str, str, Callable[[Path], str], str]] = [
            ("parent directory, a table", module_link, lambda target: f"../outside/{target.name}", "tables[9]"),
            ("absolute path, a table", module_link, lambda target: str(target), "tables[9]"),
            ("parent directory, the freeze", "freeze/development.json", lambda target: f"../outside/{target.name}",
             "freeze"),
        ]
        for name, rel, reference, member in cases:
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
                outside = s_dir.parent / "outside"
                outside.mkdir()
                copy_path = outside / Path(rel).name
                shutil.copyfile(s_dir / rel, copy_path)

                def point(d: Any) -> None:
                    if member == "freeze":
                        d["freeze"] = reference(copy_path)
                    else:
                        d["tables"][9] = reference(copy_path)

                self.assertEqual(json.loads((s_dir / "schema.json").read_text(encoding="utf-8"))["tables"][9], module_link)
                _edit_json(s_dir / "schema.json", point)
                self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R0", "schema.json",
                                     f"{member}: ", "names a file outside the schema directory")

    def test_r0_released_freeze_outside_the_schema_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            outside = s_dir.parent / "outside"
            outside.mkdir()
            shutil.copyfile(s_dir / "freeze" / "development.json", outside / "release-1.json")
            _edit_json(s_dir / "schema.json", _set(["released_freezes"], ["../outside/release-1.json"]))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R0", "schema.json",
                                 "released_freezes[0]: ", "names a file outside the schema directory")

    def test_r0_symlink_outside_the_schema_directory(self) -> None:
        """A table file that is a symbolic link to a file outside the directory is refused; a link that stays inside
        is a file of the directory."""
        module_link = "tables/neograph-program-module-link.v1.json"
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            outside = s_dir.parent / "outside"
            outside.mkdir()
            shutil.copyfile(s_dir / module_link, outside / "module-link.json")
            inside_link = s_dir / "tables" / "inside-link.json"
            try:
                inside_link.symlink_to(s_dir / module_link)
            except (OSError, NotImplementedError) as exc:
                self.skipTest(f"no symbolic links here: {exc}")
            _edit_json(s_dir / "schema.json", _set(["tables", 9], "tables/inside-link.json"))
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)

            (s_dir / module_link).unlink()
            (s_dir / module_link).symlink_to(outside / "module-link.json")
            _edit_json(s_dir / "schema.json", _set(["tables", 9], module_link))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R0", "schema.json",
                                 "tables[9]: ", "names a file outside the schema directory")

    def test_r13_json_schema_outside_the_json_schema_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            shutil.copyfile(js_dir / "program-run-invocation-v1.schema.json", js_dir.parent / "outside.schema.json")
            _edit_json(s_dir / INVOCATION, _set(["json_schema"], "../outside.schema.json"))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R13", INVOCATION,
                                 "json_schema: ", "outside the JSON Schema directory")

    def test_r13_ref_outside_the_json_schema_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            (js_dir.parent / "outside.schema.json").write_text('{"type": "integer"}\n', encoding="utf-8")
            _edit_json(js_dir / "program-run-invocation-v1.schema.json",
                       _set(["properties", "message_sequence"], {"$ref": "../outside.schema.json"}))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R13", INVOCATION,
                                 "fields[11].type", "outside the JSON Schema directory")

    # ---- nesting depth ----------------------------------------------------------------------------------------

    def test_deep_list_type_gives_a_finding(self) -> None:
        """A list type nested DEEP levels, with the development freeze left as it was."""
        deep = _deep_list_type(DEEP, "text")
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _write_with_text(s_dir / EVENT, ["fields", 3, "type"], deep)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if _parser_accepts(deep):
                self._assert_refused(res, "R14", "freeze/development.json",
                                     'the data differs at tables[0].fields[3].type.list: data {"list": {"list": ')
            else:
                self._assert_refused(res, "R0", EVENT, "nested deeper than the parser accepts")

    def test_deep_list_types_matched_by_the_freeze_generate(self) -> None:
        """List types nested DEEP levels in a table and in a struct, frozen as well: every check walks them, and the
        generated tables hold one node per list."""
        in_table = _deep_list_type(DEEP, "text")
        in_struct = _deep_list_type(DEEP, {"struct": "ModuleLinkBudget"})
        member = '{"name": "deep", "type": ' + in_struct + ', "presence": "absent-unless-set"}'
        base_lists = record_schema.render_cpp(_committed()).count("FieldKind::List")
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _write_with_text(s_dir / EVENT, ["fields", 3, "type"], in_table)
            _write_with_text(s_dir / "structs.json", ["structs", 0, "fields"], member, append=True)
            _write_with_texts(s_dir / "freeze" / "development.json",
                              [(["tables", 0, "fields", 3, "type"], in_table, False),
                               (["structs", 0, "fields"], member, True)])
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if _parser_accepts(in_struct):
                self.assertEqual(res.returncode, 0, res.stderr[:2000])
                self.assertEqual(out_cpp.read_text(encoding="utf-8").count("FieldKind::List"), base_lists + 2 * DEEP)
            else:
                self._assert_refused(res, "R0", EVENT, "nested deeper than the parser accepts")

    def test_nesting_beyond_the_parser_gives_a_finding(self) -> None:
        deep = _deep_list_type(BEYOND_THE_PARSER, "text")
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _write_with_text(s_dir / EVENT, ["fields", 3, "type"], deep)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if _parser_accepts(deep):
                self._assert_refused(res, "R14", "freeze/development.json", "tables[0].fields[3].type.list")
            else:
                self._assert_refused(res, "R0", EVENT, "nested deeper than the parser accepts")

    def test_r13_deep_one_of(self) -> None:
        """A property whose oneOf alternatives nest DEEP levels: its type set is still resolved."""
        deep = '{"oneOf": [' * DEEP + '{"type": "string"}' + "]}" * DEEP
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            _write_with_text(js_dir / "program-run-invocation-v1.schema.json", ["properties", "message_sequence"], deep)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if _parser_accepts(deep):
                self._assert_refused(res, "R13", INVOCATION, "fields[11].type",
                                     "has the JSON types [integer], and program-run-invocation-v1.schema.json declares [string]")
            else:
                self._assert_refused(res, "R13", INVOCATION, "json_schema", "nested deeper than the parser accepts")

    def test_show_writes_what_json_dumps_writes(self) -> None:
        values = [None, True, 0, -3, 1.5, "", "a\"b\\cé", [], {}, [1, [2, {"a": [None]}]],
                  {"b": 1, "a": {"c": [], "d": {}}}, _committed()["tables"][2]]
        for value in values:
            self.assertEqual(record_schema._show(value), json.dumps(value))
        deep = json.loads(_deep_list_type(DEEP, "text")) if _parser_accepts(_deep_list_type(DEEP, "text")) else None
        if deep is not None:
            self.assertEqual(record_schema._show(deep), _deep_list_type(DEEP, "text"))

    # ---- released freezes pin a table's json_schema -----------------------------------------------------------

    def _release_with_json_schema(self, s_dir: Path, value: Any) -> None:
        self._release(s_dir)
        _edit_json(s_dir / "freeze" / "release-1.json",
                   lambda d: d["tables"][TABLE_INDEX[INVOCATION]].__setitem__("json_schema", value))

    def test_released_freeze_keeps_a_json_schema(self) -> None:
        schema_name = "program-run-invocation-v1.schema.json"
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release_with_json_schema(s_dir, schema_name)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            self.assertEqual(res.returncode, 0, res.stderr)  # the member is no difference from the released data

            self._set_version(s_dir, 2)
            _edit_json(s_dir / INVOCATION, _delete(["json_schema"]))
            _edit_json(s_dir / "freeze" / "development.json",
                       lambda d: d["tables"][TABLE_INDEX[INVOCATION]].__setitem__("json_schema", ""))
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json",
                                 "tables[3].json_schema: has changed")

    def test_released_freeze_json_schema_change_is_a_finding(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release_with_json_schema(s_dir, 5)
            self._assert_refused(self._run_generate(s_dir, js_dir, out_cpp), "R15", "freeze/release-1.json",
                                 "tables[3].json_schema: has changed")

    # ---- the accessor and the sparse table set ----------------------------------------------------------------

    def test_generate_names_the_accessor(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_cpp = Path(tmp) / "default.cpp"
            self.assertEqual(self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp).returncode, 0)
            self.assertIn("const SchemaData& schema_data() noexcept {", out_cpp.read_text(encoding="utf-8"))

            other = Path(tmp) / "other.cpp"
            res = self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, other, extra=["--accessor", "other_tables"])
            self.assertEqual(res.returncode, 0, res.stderr)
            text = other.read_text(encoding="utf-8")
            self.assertIn("const SchemaData& other_tables() noexcept {", text)
            self.assertNotIn("schema_data()", text)

            for bad in ("two words", "9lives", "tablés", "a-b", ""):
                with self.subTest(bad=bad):
                    res = self._run_generate(SCHEMA_DIR, JSON_SCHEMA_DIR, Path(tmp) / "bad.cpp", extra=["--accessor", bad])
                    self.assertEqual(res.returncode, 2, res.stderr)
                    self.assertIn("is not an ASCII identifier", res.stderr)
                    self.assertFalse((Path(tmp) / "bad.cpp").exists())

    def test_sparse_fixture_generates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_cpp = Path(tmp) / "sparse.cpp"
            res = self._run_generate(SPARSE_SCHEMA_DIR, JSON_SCHEMA_DIR, out_cpp,
                                     extra=["--accessor", "sparse_schema_data"])
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            text = out_cpp.read_text(encoding="utf-8")
            self.assertIn("const SchemaData& sparse_schema_data() noexcept {", text)
            manifest = json.loads((SPARSE_SCHEMA_DIR / DICTIONARIES).read_text(encoding="utf-8"))["dictionaries"]
            self.assertEqual(len(manifest), 1)
            entry = manifest[0]
            row = "{" + str(entry["id"]) + ', "' + entry["sha256"] + '", ' + str(entry["byte_length"]) + "}"
            self.assertIn("constexpr DictionaryManifestEntry kDictionaries[] = {\n    " + row + "};", text)
            # The set names its envelope fields otherwise than the product does, and the rows carry its names.
            lines = [line.strip() for line in text.split("\n")]
            for prefix, names in (('{40, "fixture-alpha", ', '"alpha_version", "alpha_id", true}'),
                                  ('{7, "fixture-beta", ', '"beta_version", "", false}'),
                                  ('{23, "fixture-gamma", ', '"schema_version", "gamma_id", false}'),
                                  ('{61, "fixture-delta", ', '"delta_version", "delta_id", false}')):
                rows = [_array_row(line) for line in lines if line.startswith(prefix)]
                self.assertEqual(len(rows), 1, (prefix, rows))
                self.assertTrue(rows[0].endswith(", " + names), rows[0])
            # The delta format declares no domain in the registry, so its row carries none, and each of its tables
            # carries its own; every other own-id table carries its format's.
            delta_rows = [_array_row(line) for line in lines if line.startswith('{61, "fixture-delta", ')]
            self.assertTrue(delta_rows[0].startswith('{61, "fixture-delta", "Fixture identity v1", "", '), delta_rows[0])
            table_rows = _generated_array(text, "constexpr FieldTable kTables[] = {")
            for prefix, domain in (("{23, 2, ", "fixture-gamma/v2"), ("{40, 5, ", "fixture-alpha/v1"), ("{7, 1, ", ""),
                                   ("{61, 1, ", "fixture-delta/v1"), ("{61, 2, ", "fixture-delta/v2")):
                rows = [row for row in table_rows if row.startswith(prefix)]
                self.assertEqual(len(rows), 1, (prefix, rows))
                self.assertTrue(rows[0].endswith(f', "{domain}"}}'), rows[0])
            data_lines = [line for line in lines if line.startswith("static constexpr SchemaData data{")]
            self.assertEqual(len(data_lines), 1, data_lines)
            self.assertTrue(data_lines[0].endswith(', "record_format"};'), data_lines[0])

    # ---- first_difference -------------------------------------------------------------------------------------

    def test_first_difference(self) -> None:
        diff1 = record_schema.first_difference({"a": [1, 2]}, {"a": [1, 3]})
        self.assertIsNotNone(diff1)
        self.assertIn("a[1]", diff1)

        diff2 = record_schema.first_difference({"a": 1}, {"b": 1})
        self.assertIsNotNone(diff2)
        self.assertIn("a", diff2)
        self.assertIn("missing", diff2)

        diff3 = record_schema.first_difference([1], [1, 2])
        self.assertIsNotNone(diff3)
        self.assertIn("length 1", diff3)
        self.assertIn("length 2", diff3)

        self.assertIsNone(record_schema.first_difference({"x": [1, 2]}, {"x": [1, 2]}))

    def test_first_difference_exact_reports(self) -> None:
        self.assertEqual(record_schema.first_difference({"a": [1, 2]}, {"a": [1, 3]}), "a[1]: data 2, freeze 3")
        self.assertEqual(record_schema.first_difference({"a": 1}, {"b": 1}), "a: data 1, freeze missing")
        self.assertEqual(record_schema.first_difference({"b": 1}, {"a": 1}), "a: data missing, freeze 1")
        self.assertEqual(record_schema.first_difference([1], [1, 2]), ": data length 1, freeze length 2")
        self.assertEqual(record_schema.first_difference({"t": [{"n": 1}]}, {"t": [{"n": 2}]}), "t[0].n: data 1, freeze 2")
        # Sorted keys: "a" comes before "b" whatever the insertion order.
        self.assertEqual(record_schema.first_difference({"b": 1, "a": 1}, {"b": 2, "a": 2}), "a: data 1, freeze 2")
        # Parsed JSON values: true, 1 and 1.0 differ.
        self.assertEqual(record_schema.first_difference({"a": True}, {"a": 1}), "a: data true, freeze 1")
        self.assertEqual(record_schema.first_difference({"a": 1.0}, {"a": 1}), "a: data 1.0, freeze 1")

    # ---- check-records ----------------------------------------------------------------------------------------

    def test_check_records_released_fixture(self) -> None:
        res = self._run_check_records(FIXTURE_DB)
        self.assertEqual(res.returncode, 0, res.stderr)
        out = json.loads(res.stdout)
        self.assertEqual(out["records"], RELEASED_FIXTURE_RECORDS)
        self.assertEqual(out["findings"], [])

    def test_check_records_reads_the_version_member_each_format_declares(self) -> None:
        """Every table of the event format names its version field schema_version, and so does every stored event text,
        top-level and embedded: the walk finds each event's table under that name and gives the same counts."""
        event_format = "neograph-program-event"
        version_field = 1
        old_name = "storage_schema_version"
        new_name = "schema_version"

        def rename_in_tables(doc: Any) -> None:
            self.assertEqual(doc["format"], event_format)
            self.assertEqual(doc["fields"][version_field]["type"], "version")
            self.assertEqual(doc["fields"][version_field]["name"], old_name)
            doc["fields"][version_field]["name"] = new_name

        def rename_in_record(record: Any) -> int:
            """Renames the member in every event object of the record, nested ones included; returns how many."""
            renamed = 0
            pending = [record]
            while pending:
                value = pending.pop()
                if isinstance(value, dict):
                    if value.get("format") == event_format and old_name in value:
                        value[new_name] = value.pop(old_name)
                        renamed += 1
                    pending.extend(value.values())
                elif isinstance(value, list):
                    pending.extend(value)
            return renamed

        with tempfile.TemporaryDirectory() as tmp:
            s_dir, _, _ = self._copy_dirs(tmp)
            event_tables = [rel for rel, table in zip(_committed()["schema"]["tables"], _committed()["tables"])
                            if table["format"] == event_format]
            self.assertTrue(event_tables)
            for rel in event_tables:
                _edit_json(s_dir / rel, rename_in_tables)

            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            columns = json.loads(COLUMNS_FILE.read_text(encoding="utf-8"))["columns"]
            renamed = 0
            conn = sqlite3.connect(str(db_copy))
            try:
                existing = {row[0] for row in conn.execute("SELECT name FROM sqlite_master WHERE type='table'")}
                for column in columns:
                    if column["table"] not in existing:
                        continue
                    rows = conn.execute(f'SELECT rowid, "{column["column"]}" FROM "{column["table"]}" '
                                        f'WHERE "{column["column"]}" IS NOT NULL').fetchall()
                    for rowid, raw in rows:
                        is_bytes = isinstance(raw, (bytes, bytearray, memoryview))
                        record = json.loads(bytes(raw).decode("utf-8") if is_bytes else raw)
                        count = rename_in_record(record)
                        if count == 0:
                            continue
                        renamed += count
                        text = json.dumps(record)
                        conn.execute(f'UPDATE "{column["table"]}" SET "{column["column"]}" = ? WHERE rowid = ?',
                                     (text.encode("utf-8") if is_bytes else text, rowid))
                conn.commit()
            finally:
                conn.close()
            self.assertEqual(renamed, RELEASED_FIXTURE_RECORDS[f"{event_format}/v2"])

            res = self._run_check_records(db_copy, schema_dir=s_dir)
            self.assertNotIn("Traceback", res.stderr)
            self.assertEqual(res.returncode, 0, res.stderr)
            out = json.loads(res.stdout)
            self.assertEqual(out["records"], RELEASED_FIXTURE_RECORDS)
            self.assertEqual(out["findings"], [])

    def test_check_records_walks_every_hook_outbox_column(self) -> None:
        """The column map names each stored column of hook outbox entries: the program transition store's hook outbox
        log and the Core hook journal's table. An entry stored in either, in a copy of the released store fixture that
        holds the table, is walked under its table and its receipt under the declared structs, and is counted beside
        the records that fixture holds; a member the receipt's external effect does not declare is a finding in that
        column."""
        columns = {(c["table"], c["column"]) for c in json.loads(COLUMNS_FILE.read_text(encoding="utf-8"))["columns"]
                   if c["format"] == HOOK_OUTBOX_FORMAT}
        self.assertEqual(columns, set(HOOK_OUTBOX_COLUMNS))

        def stored(tmp: str, fixture: Path, table: str, row: Dict[str, Any]) -> Path:
            db_copy = Path(tmp) / fixture.name
            shutil.copyfile(fixture, db_copy)
            names = ", ".join(f'"{name}"' for name in row)
            places = ", ".join("?" for _ in row)
            conn = sqlite3.connect(str(db_copy))
            try:
                conn.execute(f'INSERT INTO "{table}" ({names}) VALUES ({places})', tuple(row.values()))
                conn.commit()
            finally:
                conn.close()
            return db_copy

        for (table, column), (fixture, released, other_members) in HOOK_OUTBOX_COLUMNS.items():
            with self.subTest(table=table, column=column):
                with tempfile.TemporaryDirectory() as tmp:
                    record = _hook_outbox_entry()
                    row = {**other_members(record), column: json.dumps(record).encode("utf-8")}
                    res = self._run_check_records(stored(tmp, fixture, table, row))
                    self.assertNotIn("Traceback", res.stderr)
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    out = json.loads(res.stdout)
                    self.assertEqual(out["records"], {**released, f"{HOOK_OUTBOX_FORMAT}/v1": 1})
                    self.assertEqual(out["findings"], [])

                with tempfile.TemporaryDirectory() as tmp:
                    record = _hook_outbox_entry()
                    record["receipt"]["external_effect"]["extra"] = 1
                    row = {**other_members(record), column: json.dumps(record).encode("utf-8")}
                    res = self._run_check_records(stored(tmp, fixture, table, row))
                    self.assertNotIn("Traceback", res.stderr)
                    self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
                    findings = json.loads(res.stdout)["findings"]
                    self.assertEqual(len(findings), 1, findings)
                    self.assertIn(f"{table}.{column} ", findings[0])
                    self.assertIn("receipt.external_effect.extra: undeclared member extra", findings[0])

    def test_check_records_walks_the_core_context_artifacts(self) -> None:
        """The column map names the one stored column of standalone context artifacts: the Core context store's
        artifact table. The artifact the released Core store fixture holds is walked under the artifact's version 1
        table. An artifact that declares its stability class, stored in a copy of that fixture, is walked under the
        version 2 table and counted beside it; a member its table does not declare is a finding in that column, and so
        is a declared stability class in a text that names version 1."""
        table, column = CONTEXT_ARTIFACT_COLUMN
        columns = {(c["table"], c["column"]) for c in json.loads(COLUMNS_FILE.read_text(encoding="utf-8"))["columns"]
                   if c["format"] == CONTEXT_ARTIFACT_FORMAT}
        self.assertEqual(columns, {CONTEXT_ARTIFACT_COLUMN})

        def stored(tmp: str, record: Optional[Dict[str, Any]]) -> Path:
            db_copy = Path(tmp) / CORE_FIXTURE_DB.name
            shutil.copyfile(CORE_FIXTURE_DB, db_copy)
            if record is not None:
                conn = sqlite3.connect(str(db_copy))
                try:
                    # The context store keeps the artifact's text under its owner and its id.
                    conn.execute(f'INSERT INTO "{table}" (owner_id, artifact_id, "{column}") VALUES (?, ?, ?)',
                                 ("owner-a", record["id"], json.dumps(record)))
                    conn.commit()
                finally:
                    conn.close()
            return db_copy

        def walk(record: Optional[Dict[str, Any]]) -> subprocess.CompletedProcess:
            with tempfile.TemporaryDirectory() as tmp:
                res = self._run_check_records(stored(tmp, record))
            self.assertNotIn("Traceback", res.stderr)
            return res

        res = walk(None)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        out = json.loads(res.stdout)
        self.assertEqual(out["records"], CORE_FIXTURE_RECORDS)
        self.assertEqual(out["findings"], [])

        res = walk(_context_artifact_v2())
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        out = json.loads(res.stdout)
        self.assertEqual(out["records"], {**CORE_FIXTURE_RECORDS, f"{CONTEXT_ARTIFACT_FORMAT}/v2": 1})
        self.assertEqual(out["findings"], [])

        def undeclared(record: Dict[str, Any]) -> None:
            record["extra"] = 1

        def named_version_1(record: Dict[str, Any]) -> None:
            record["storage_schema_version"] = 1

        for edit, finding in ((undeclared, "extra: undeclared member extra"),
                              (named_version_1, "stability_class: undeclared member stability_class")):
            with self.subTest(finding=finding):
                record = _context_artifact_v2()
                edit(record)
                res = walk(record)
                self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
                findings = json.loads(res.stdout)["findings"]
                self.assertEqual(len(findings), 1, findings)
                self.assertIn(f"{table}.{column} ", findings[0])
                self.assertIn(finding, findings[0])

    def test_check_records_undeclared_member(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            _edit_db_row(
                db_copy,
                "program_transition_event_log_v2",
                "canonical_bytes",
                lambda d: d.__setitem__("x", 1),
            )
            res = self._run_check_records(db_copy)
            self.assertEqual(res.returncode, 1)
            out = json.loads(res.stdout)
            self.assertEqual(len(out["findings"]), 1)
            self.assertIn("undeclared member x", out["findings"][0])

    def test_check_records_unknown_version(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            _edit_db_row(
                db_copy,
                "program_transition_run_heads_v2",
                "run_record_bytes",
                lambda d: d.__setitem__("storage_schema_version", 9),
            )
            res = self._run_check_records(db_copy)
            self.assertEqual(res.returncode, 1)
            out = json.loads(res.stdout)
            self.assertTrue(
                any(
                    "no table for neograph-program-run-record v9" in f
                    for f in out["findings"]
                ),
                out["findings"],
            )

    def test_check_records_bad_token(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            _edit_db_row(
                db_copy,
                "program_transition_run_heads_v2",
                "journal_record_bytes",
                lambda d: d.__setitem__("run_id", ""),
            )
            res = self._run_check_records(db_copy)
            self.assertEqual(res.returncode, 1)
            out = json.loads(res.stdout)
            self.assertTrue(any("run_id" in f for f in out["findings"]), out["findings"])

    def test_check_records_nested_presence(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            _edit_db_row(
                db_copy,
                "program_transition_run_heads_v2",
                "run_record_bytes",
                lambda d: d["invocation"].pop("artifact"),
            )
            res = self._run_check_records(db_copy)
            self.assertEqual(res.returncode, 1)
            out = json.loads(res.stdout)
            self.assertTrue(
                any(
                    "invocation" in f and "nullable member absent" in f
                    for f in out["findings"]
                ),
                out["findings"],
            )

    def test_check_records_runs_the_data_checks_first(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, _, _ = self._copy_dirs(tmp)
            _edit_json(s_dir / "structs.json", lambda d: d["structs"][0]["fields"].append(
                {"name": "loop", "type": {"list": {"struct": "RunBudget"}}, "presence": "absent-unless-set"}))
            res = self._run_check_records(FIXTURE_DB, schema_dir=s_dir)
            self._assert_refused(res, "R5", "structs.json", "structs[0]", "RunBudget.loop")
            self.assertEqual(res.stdout, "")

    def test_check_records_duplicate_member(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            conn = sqlite3.connect(str(db_copy))
            try:
                rowid, raw = conn.execute(
                    "SELECT rowid, canonical_bytes FROM program_transition_event_log_v2 ORDER BY rowid LIMIT 1").fetchone()
                text = bytes(raw).decode("utf-8") if isinstance(raw, (bytes, bytearray, memoryview)) else raw
                doubled = text[:-1] + ',"kind":"again"}'
                value = doubled.encode("utf-8") if isinstance(raw, (bytes, bytearray, memoryview)) else doubled
                conn.execute("UPDATE program_transition_event_log_v2 SET canonical_bytes = ? WHERE rowid = ?", (value, rowid))
                conn.commit()
            finally:
                conn.close()
            res = self._run_check_records(db_copy)
            self.assertEqual(res.returncode, 1)
            out = json.loads(res.stdout)
            self.assertTrue(any("duplicate member 'kind'" in f for f in out["findings"]), out["findings"])

    def test_check_records_requires_presence(self) -> None:
        def make_v8(d: Any) -> None:
            d["storage_schema_version"] = 8
            d["child_relations"] = {}

        def set_replay_source(d: Any) -> None:
            make_v8(d)
            d["recorded_replay_source"] = {
                "run_id": d["run_record"]["run_id"],
                "run_record_id": d["run_record"]["id"],
                "journal_head": d["journal_record"]["id"],
                "lineage_head_id": d["run_lineage"]["id"],
            }
            d.pop("recorded_replay_source_lineage", None)

        def set_replay_source_lineage(d: Any) -> None:
            make_v8(d)
            d.pop("recorded_replay_source", None)
            d["recorded_replay_source_lineage"] = copy.deepcopy(d["run_lineage"])

        cases: List[Tuple[str, Callable[[Any], None], str]] = [
            ("run_generation without run_lineage",
             lambda d: (d.setdefault("run_generation", None), d.pop("run_lineage", None)),
             "run_generation: presence differs from run_lineage"),
            ("run_lineage without run_generation",
             lambda d: d.pop("run_generation", None),
             "run_generation: presence differs from run_lineage"),
            ("recorded_replay_source without recorded_replay_source_lineage",
             set_replay_source,
             "recorded_replay_source_lineage: presence differs from recorded_replay_source"),
            ("recorded_replay_source_lineage without recorded_replay_source",
             set_replay_source_lineage,
             "recorded_replay_source_lineage: presence differs from recorded_replay_source"),
        ]
        for label, edit, expected in cases:
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                db_copy = Path(tmp) / "program.db"
                shutil.copyfile(FIXTURE_DB, db_copy)
                _edit_db_row(db_copy, "program_transition_run_heads_v2", "last_publication_bytes", edit)
                res = self._run_check_records(db_copy)
                self.assertEqual(res.returncode, 1)
                out = json.loads(res.stdout)
                self.assertEqual(len(out["findings"]), 1, out["findings"])
                self.assertIn(expected, out["findings"][0])

    def test_check_records_unreadable_db(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "missing.db"
            text_db = Path(tmp) / "not-a-db.txt"
            text_db.write_text("not a sqlite database\n", encoding="utf-8")
            for bad_db in (missing, text_db):
                with self.subTest(db=bad_db.name):
                    res = self._run_check_records(bad_db)
                    self.assertEqual(res.returncode, 1, res.stderr)
                    self.assertNotIn("Traceback", res.stderr)
                    out = json.loads(res.stdout)
                    self.assertEqual(out["records"], {})
                    self.assertEqual(len(out["findings"]), 1)
                    self.assertTrue(out["findings"][0].startswith(f"{bad_db.name}: cannot be read: "), out["findings"])
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "check-records",
                    "--schema-dir",
                    str(SCHEMA_DIR),
                    "--columns",
                    str(COLUMNS_FILE),
                    "--db",
                    str(missing),
                    str(FIXTURE_DB),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertNotIn("Traceback", res.stderr)
            out = json.loads(res.stdout)
            self.assertTrue(out["records"])
            self.assertEqual(len(out["findings"]), 1)
            self.assertTrue(out["findings"][0].startswith(f"{missing.name}: cannot be read: "), out["findings"])

    def test_check_records_walks_a_deep_list_type(self) -> None:
        """The event payload declared as a list type nested DEEP levels around bool, and one stored payload nested as
        deep around 1: the walk reaches the innermost value."""
        type_text = _deep_list_type(DEEP, "bool")
        value_text = "[" * DEEP + "1" + "]" * DEEP
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, _, _ = self._copy_dirs(tmp)
            _write_with_text(s_dir / EVENT, ["fields", 14, "type"], type_text)
            db_copy = Path(tmp) / "program.db"
            shutil.copyfile(FIXTURE_DB, db_copy)
            conn = sqlite3.connect(str(db_copy))
            try:
                rowid, raw = conn.execute(
                    "SELECT rowid, canonical_bytes FROM program_transition_event_log_v2 ORDER BY rowid LIMIT 1").fetchone()
                is_bytes = isinstance(raw, (bytes, bytearray, memoryview))
                record = json.loads(bytes(raw).decode("utf-8") if is_bytes else raw)
                record["payload"] = _MARKER
                text = json.dumps(record).replace(json.dumps(_MARKER), value_text)
                conn.execute("UPDATE program_transition_event_log_v2 SET canonical_bytes = ? WHERE rowid = ?",
                             (text.encode("utf-8") if is_bytes else text, rowid))
                conn.commit()
            finally:
                conn.close()
            res = self._run_check_records(db_copy, schema_dir=s_dir)
            self.assertNotIn("Traceback", res.stderr)
            if not _parser_accepts(type_text):
                self._assert_refused(res, "R0", EVENT, "nested deeper than the parser accepts")
                return
            self.assertEqual(res.returncode, 1)
            findings = json.loads(res.stdout)["findings"]
            innermost = f"rowid {rowid}: payload{'[0]' * DEEP}: not a bool"
            self.assertTrue(any(f.endswith(innermost) for f in findings), [f[:200] for f in findings])


# A change to a table that a release froze, applied to the data and to the development freeze alike, the way a
# deliberate edit makes it. Each row: (name, file, change, R14 report when the development freeze is left as it was,
# R15 report when the change is frozen and the field table version rises to 2, or None when that is allowed).
# A format code no committed format uses, so changing one format's code keeps every code unique.
NEXT_FREE_FORMAT_CODE = max(f["code"] for f in _committed()["formats"]["formats"]) + 1

FREEZE_CHANGES: List[Tuple[str, str, Callable[[Any], None], str, Optional[str]]] = [
    ("reordered_fields", RUN_RECORD, lambda d: _swap(d["fields"], 3, 4),
     "tables[2].fields[3].name", "tables[2].fields: is not a prefix"),
    ("changed_type", RUN_RECORD, _set(["fields", 9, "type"], {"uint": 64}),
     "tables[2].fields[9].type.uint", "tables[2].fields: is not a prefix"),
    ("changed_presence", RUN_RECORD, _set(["fields", 12, "presence"], "required"),
     "tables[2].fields[12].presence", "tables[2].fields: is not a prefix"),
    ("removed_field", RUN_RECORD, lambda d: d["fields"].pop(27),
     "tables[2].fields: data length 27, freeze length 28", "tables[2].fields: is not a prefix"),
    ("field_added_in_the_middle", RUN_RECORD,
     lambda d: d["fields"].insert(5, {"name": "extra", "type": "text", "presence": "absent-unless-set"}),
     "tables[2].fields[5].name", "tables[2].fields: is not a prefix"),
    ("field_added_at_the_end", RUN_RECORD,
     lambda d: d["fields"].append({"name": "extra", "type": "text", "presence": "absent-unless-set"}),
     "tables[2].fields: data length 29, freeze length 28", None),
    ("renamed_struct_member", "structs.json", _set(["structs", 6, "fields", 2, "name"], "link_text"),
     "structs[6].fields[2].name", "structs[6].fields: is not a prefix"),
    ("changed_nested_struct", "structs.json", _set(["structs", 3, "fields", 1, "type"], "token"),
     "structs[3].fields[1].type", "structs[3].fields: is not a prefix"),
    ("swapped_nested_struct", RUN_RECORD, _set(["fields", 12, "type"], {"struct": "CoreCheckpointIdentity"}),
     "tables[2].fields[12].type.struct", "tables[2].fields: is not a prefix"),
    ("changed_list_element_type", RESULT, _set(["fields", 15, "type"], {"list": "text"}),
     "tables[4].fields[15].type.list", "tables[4].fields: is not a prefix"),
    ("changed_format_code", "formats.json", _set(["formats", 0, "code"], NEXT_FREE_FORMAT_CODE),
     f"formats[0].code: data {NEXT_FREE_FORMAT_CODE}, freeze 1", "formats[0]: is missing from the current list"),
    ("changed_hash_projection", INVOCATION, lambda d: d["hash"]["omit"].remove("idempotency_key"),
     "tables[3].hash.omit", "tables[3].hash: has changed"),
    ("changed_codec", "codecs.json", _set(["codecs", 1, "name"], "zstd"),
     "codecs[1].name", "codecs[1]: has changed"),
    ("removed_container_version", "codecs.json",
     lambda d: (d.__setitem__("container_versions", [2]),
                d.__setitem__("write_container_version", 2) if "write_container_version" in d else None),
     "container_versions[0]: data 2, freeze 1", "container_versions[0]: is missing from the current list"),
    # The stream kind codes are what a reference's stream tag carries.
    ("changed_stream_kind_code", "formats.json", _set(["stream_kinds", 0, "code"], 5),
     "stream_kinds[0].code: data 5, freeze 1", "stream_kinds[0]: is missing from the current list (no code 1)"),
    ("changed_stream_kind_name", "formats.json", lambda d: _swap_member(d["stream_kinds"], 0, 1, "name"),
     'stream_kinds[0].name: data "relation", freeze "run"', "stream_kinds[0]: has changed"),
    ("removed_stream_kind", "formats.json", lambda d: d["stream_kinds"].pop(3),
     "stream_kinds: data length 3, freeze length 4", "stream_kinds[3]: is missing from the current list (no code 4)"),
    ("reordered_stream_kinds", "formats.json", lambda d: _swap(d["stream_kinds"], 0, 1),
     "stream_kinds[0].code: data 2, freeze 1", "stream_kinds[0]: has moved to stream_kinds[1]"),
]


def _freeze_r14_test(rel: str, change: Callable[[Any], None], r14: str) -> Callable[[RecordSchemaTests], None]:
    def test(self: RecordSchemaTests) -> None:
        self._refused("R14", "freeze/development.json", [r14], (rel, change))

    return test


def _freeze_r15_test(rel: str, change: Callable[[Any], None], r15: Optional[str]) -> Callable[[RecordSchemaTests], None]:
    def test(self: RecordSchemaTests) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            s_dir, js_dir, out_cpp = self._copy_dirs(tmp)
            self._release(s_dir)
            self._set_version(s_dir, 2)
            self._change_data_and_freeze(s_dir, rel, change)
            res = self._run_generate(s_dir, js_dir, out_cpp)
            if r15 is None:
                self.assertEqual(res.returncode, 0, res.stderr)
            else:
                self._assert_refused(res, "R15", "freeze/release-1.json", r15)

    return test


for _name, _rel, _change, _r14, _r15 in FREEZE_CHANGES:
    setattr(RecordSchemaTests, f"test_freeze_development_{_name}", _freeze_r14_test(_rel, _change, _r14))
    setattr(RecordSchemaTests, f"test_freeze_released_{_name}", _freeze_r15_test(_rel, _change, _r15))


# One R31 test per field the data change retypes, named for its table and its field.
def _retyped_field_test(rel: str, index: int, name: str,
                        targets: Tuple[str, ...]) -> Callable[[RecordSchemaTests], None]:
    def test(self: RecordSchemaTests) -> None:
        self._expect_r31_for_retyped_field(rel, index, name, targets)

    return test


for _rel, _index, _name, _targets in RETYPED_EMBEDDED_FIELDS:
    _slug = f"{Path(_rel).stem.replace('.', '_')}_{_name}"
    setattr(RecordSchemaTests, f"test_r31_retyped_field_{_slug}", _retyped_field_test(_rel, _index, _name, _targets))


if __name__ == "__main__":
    unittest.main()
