#!/usr/bin/env python3
"""Validate the declarative SQLite v3 schema JSON and generate sqlite_v3_schema_generated.h."""

from __future__ import annotations

import argparse
import collections
import json
import sqlite3
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

# Every generated statement names the schema of each table it reads or writes: `main`, SQLite's fixed name of the database
# file the connection opened. An unqualified table name resolves to a table of the same name in the connection's
# temporary schema first (prepare_generated_statements refuses a statement that leaves it to that resolution). Table
# definitions stay unqualified: SQLite creates an unqualified table in `main` and checks only `main` for IF NOT EXISTS.
VALID_SQLITE_TYPES: Set[str] = {"INTEGER", "TEXT", "BLOB"}
REQUIRED_STREAM_KINDS: Set[str] = {"Run", "Relation", "Lineage"}
MAX_TABLE_PREFIX_LENGTH = 64
_PREFIX_TEMPLATE_TOKEN = "{{P}}"
REQUIRED_V3_TABLES: Set[str] = {
    "codec_profile",
    "store_header",
    "owner",
    "lineage",
    "run",
    "run_ref",
    "lineage_ref",
    "relation_ref",
    "run_segment",
    "lineage_segment",
    "relation_segment",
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
}


def validate_table_prefix(prefix: str) -> str:
    if not isinstance(prefix, str):
        raise ValueError("Table prefix must be a string")
    if not prefix:
        return ""
    if len(prefix) > MAX_TABLE_PREFIX_LENGTH:
        raise ValueError(f"Table prefix exceeds {MAX_TABLE_PREFIX_LENGTH} characters: {prefix!r}")
    if not prefix.isascii() or not (prefix[0].isalpha() or prefix[0] == "_"):
        raise ValueError(f"Table prefix must start with an ASCII letter or underscore: {prefix!r}")
    if not all(ch.isalnum() or ch == "_" for ch in prefix):
        raise ValueError(f"Table prefix contains invalid SQL identifier characters: {prefix!r}")
    if prefix.lower().startswith("sqlite_"):
        raise ValueError(f"Table prefix must not start with reserved 'sqlite_' prefix: {prefix!r}")
    return prefix


def _prefixed(name: str, prefix: str = "", *, allow_template: bool = False) -> str:
    if not prefix:
        return name
    if allow_template and prefix == _PREFIX_TEMPLATE_TOKEN:
        return f"{prefix}{name}"
    return f"{validate_table_prefix(prefix)}{name}"


def _c_str(value: str) -> str:
    escaped = value.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    return f'"{escaped}"'


def _c_ident(name: str) -> str:
    return "".join(ch if (ch.isalnum() or ch == "_") else "_" for ch in name)


def _require_sql_identifier(value: Any, label: str) -> str:
    if not isinstance(value, str) or not value:
        raise ValueError(f"{label} must be a non-empty SQL identifier")
    if not value.isascii() or not (value[0].isalpha() or value[0] == "_"):
        raise ValueError(f"{label} must start with an ASCII letter or underscore: {value!r}")
    if not all(ch.isalnum() or ch == "_" for ch in value):
        raise ValueError(f"{label} contains invalid SQL identifier characters: {value!r}")
    return value


def _validate_write_formats(
    data: Dict[str, Any], record_configuration: Optional[Dict[str, Any]]
) -> Dict[str, int]:
    wf = data.get("write_formats")
    if not isinstance(wf, dict) or set(wf.keys()) != {"v2", "v3"}:
        raise ValueError("write_formats must be an object with exact keys 'v2' and 'v3'")
    for key in ("v2", "v3"):
        val = wf.get(key)
        if not isinstance(val, int) or isinstance(val, bool) or val <= 0:
            raise ValueError(f"write_formats.{key} must be a positive integer")
    if wf["v2"] >= wf["v3"]:
        raise ValueError("write_formats.v2 must be less than write_formats.v3")

    if record_configuration is not None:
        if not isinstance(record_configuration, dict):
            raise ValueError("record_configuration must be a JSON object")
        settings = record_configuration.get("settings")
        if not isinstance(settings, list):
            raise ValueError("record_configuration.settings must be a list")
        wf_entries = [s for s in settings if isinstance(s, dict) and s.get("name") == "write_format"]
        if len(wf_entries) != 1:
            raise ValueError("record_configuration.settings must contain a unique 'write_format' entry")
        wf_cfg = wf_entries[0]
        if isinstance(wf_cfg.get("default"), bool) or wf_cfg.get("default") != wf["v3"]:
            raise ValueError(
                f"record_configuration write_format default ({wf_cfg.get('default')!r}) "
                f"does not match declared write_formats.v3 ({wf['v3']!r})"
            )
        if wf_cfg.get("allowed") != [wf["v2"], wf["v3"]]:
            raise ValueError(
                f"record_configuration write_format allowed ({wf_cfg.get('allowed')!r}) "
                f"does not match declared write_formats ({[wf['v2'], wf['v3']]!r})"
            )
    return {"v2": wf["v2"], "v3": wf["v3"]}


def _validate_table_entry(
    tbl: Any,
    excluded_set: Set[str],
    seen_tables: Dict[str, Dict[str, Any]],
    unique_or_pk_sets: Dict[str, Set[tuple]],
    *,
    require_strict: bool,
    allowed_names: Optional[Set[str]] = None,
) -> None:
    if not isinstance(tbl, dict):
        raise ValueError("Each table entry must be an object")
    name = tbl.get("name")
    if not isinstance(name, str) or not name:
        raise ValueError("Table name must be a non-empty string")
    if allowed_names is not None and name not in allowed_names:
        raise ValueError(f"Legacy head table {name!r} is not listed in legacy_v2_tables")
    if name in excluded_set:
        raise ValueError(f"Excluded table {name!r} must not appear in tables")
    if name in seen_tables:
        raise ValueError(f"Duplicate table {name!r}")
    if require_strict:
        if tbl.get("strict") is not True:
            raise ValueError(f"Table {name!r} must declare strict=true")
    elif not isinstance(tbl.get("strict"), bool):
        raise ValueError(f"Table {name!r} must declare boolean strict")
    if not isinstance(tbl.get("without_rowid"), bool):
        raise ValueError(f"Table {name!r} must declare boolean without_rowid")

    columns = tbl.get("columns")
    if not isinstance(columns, list) or not columns:
        raise ValueError(f"Table {name!r} must declare non-empty columns")

    col_names: List[str] = []
    col_pk_flags: List[str] = []
    for col in columns:
        cname = col.get("name")
        ctype = col.get("type")
        if not isinstance(cname, str) or not cname:
            raise ValueError(f"Invalid column name in {name!r}")
        if cname in col_names:
            raise ValueError(f"Duplicate column {cname!r} in {name!r}")
        if ctype not in VALID_SQLITE_TYPES:
            raise ValueError(f"Invalid SQLite STRICT type {ctype!r} for {name}.{cname}")
        if col.get("autoincrement", False):
            raise ValueError(f"Column {name}.{cname} must not use AUTOINCREMENT")
        if col.get("primary_key", False):
            col_pk_flags.append(cname)
        col_names.append(cname)

    pk = tbl.get("primary_key")
    if not isinstance(pk, list) or not pk or any(c not in col_names for c in pk):
        raise ValueError(f"Table {name!r} must declare valid primary_key columns")
    if len(col_pk_flags) > 1 or (col_pk_flags and pk != col_pk_flags):
        raise ValueError(f"Inline column primary_key in {name!r} disagrees with table primary_key")
    if tbl["without_rowid"] and col_pk_flags:
        raise ValueError(f"WITHOUT ROWID table {name!r} must use table-level PRIMARY KEY")

    key_sets: Set[tuple] = {tuple(pk)}
    for col in columns:
        if col.get("unique", False):
            key_sets.add((col["name"],))
    for uniq in tbl.get("unique", []):
        if not isinstance(uniq, list) or not uniq or any(c not in col_names for c in uniq):
            raise ValueError(f"Invalid UNIQUE constraint in {name!r}")
        key_sets.add(tuple(uniq))

    for fk in tbl.get("foreign_keys", []):
        fk_cols = fk.get("columns")
        ref_tbl = fk.get("ref_table")
        ref_cols = fk.get("ref_columns")
        if "name" in fk:
            _require_sql_identifier(fk["name"], f"FK constraint name in {name!r}")
        if "on_delete" in fk:
            if fk["on_delete"] not in {"RESTRICT", "NO ACTION"}:
                raise ValueError(f"Unsupported FK on_delete {fk['on_delete']!r} in {name!r}")
        if not isinstance(fk_cols, list) or not fk_cols or any(c not in col_names for c in fk_cols):
            raise ValueError(f"Invalid FK columns in {name!r}")
        if ref_tbl not in seen_tables:
            raise ValueError(f"Table {name!r} references unknown or later table {ref_tbl!r}")
        if not isinstance(ref_cols, list) or len(ref_cols) != len(fk_cols):
            raise ValueError(f"FK arity mismatch in {name!r} -> {ref_tbl!r}")
        if tuple(ref_cols) not in unique_or_pk_sets[ref_tbl]:
            raise ValueError(f"FK target {ref_tbl}({', '.join(ref_cols)}) is not a PK/UNIQUE key")

    seen_tables[name] = tbl
    unique_or_pk_sets[name] = key_sets


def validate_schema(
    data: Dict[str, Any], record_configuration: Optional[Dict[str, Any]] = None
) -> None:
    if not isinstance(data, dict):
        raise ValueError("Schema root must be a JSON object")

    defaults = data.get("store_header_defaults")
    if not isinstance(defaults, dict):
        raise ValueError("Missing store_header_defaults object")
    for key in ("row_id", "format_version", "metadata_version"):
        val = defaults.get(key)
        if not isinstance(val, int) or isinstance(val, bool) or val <= 0:
            raise ValueError(f"store_header_defaults.{key} must be a positive integer")

    write_formats = _validate_write_formats(data, record_configuration)

    pragmas = data.get("connection_pragmas")
    if not isinstance(pragmas, dict):
        raise ValueError("Missing connection_pragmas object")
    for key in ("enable_foreign_keys", "query_foreign_keys", "synchronous_full"):
        if not isinstance(pragmas.get(key), str) or not pragmas[key].strip():
            raise ValueError(f"connection_pragmas.{key} must be a non-empty string")

    excluded = data.get("excluded_tables")
    if not isinstance(excluded, list) or not all(isinstance(x, str) and x for x in excluded):
        raise ValueError("excluded_tables must be a list of non-empty strings")
    excluded_set = set(excluded)

    tables = data.get("tables")
    if not isinstance(tables, list) or not tables:
        raise ValueError("tables must be a non-empty list")

    legacy_v2 = data.get("legacy_v2_tables")
    if not isinstance(legacy_v2, list) or not legacy_v2 or not all(isinstance(x, str) and x for x in legacy_v2):
        raise ValueError("legacy_v2_tables must be a non-empty list of non-empty strings")
    if len(set(legacy_v2)) != len(legacy_v2):
        raise ValueError("Duplicate entries in legacy_v2_tables")
    legacy_v2_set = set(legacy_v2)

    writer_gen = data.get("writer_generation")
    if not isinstance(writer_gen, int) or isinstance(writer_gen, bool) or writer_gen < 1:
        raise ValueError("writer_generation must be a positive integer")
    _require_sql_identifier(data.get("writer_generation_function"), "writer_generation_function")
    _require_sql_identifier(data.get("older_binary_guard_trigger_prefix"), "older_binary_guard_trigger_prefix")
    guard_msg = data.get("older_binary_guard_error_message")
    if (
        not isinstance(guard_msg, str)
        or not guard_msg.strip()
        or not guard_msg.isascii()
        or any(bad in guard_msg for bad in ("'", "\\", "\n", "\r"))
    ):
        raise ValueError("older_binary_guard_error_message must be a safe non-empty ASCII string")
    guarded_v2 = data.get("legacy_v2_guarded_tables")
    if not isinstance(guarded_v2, list) or not guarded_v2:
        raise ValueError("legacy_v2_guarded_tables must be a non-empty list")
    for idx, entry in enumerate(guarded_v2):
        _require_sql_identifier(entry, f"legacy_v2_guarded_tables[{idx}]")
    if len(set(guarded_v2)) != len(guarded_v2):
        raise ValueError("Duplicate entries in legacy_v2_guarded_tables")
    if not set(guarded_v2).issubset(legacy_v2_set):
        raise ValueError("legacy_v2_guarded_tables entries must appear in legacy_v2_tables")

    seen_tables: Dict[str, Dict[str, Any]] = {}
    unique_or_pk_sets: Dict[str, Set[tuple]] = {}

    for tbl in tables:
        _validate_table_entry(tbl, excluded_set, seen_tables, unique_or_pk_sets, require_strict=True)

    missing_required = sorted(REQUIRED_V3_TABLES - set(seen_tables.keys()))
    if missing_required:
        raise ValueError(f"Missing required v3 tables: {missing_required}")

    sh_id_cols = [c for c in seen_tables["store_header"]["columns"] if c["name"] == "id"]
    if len(sh_id_cols) != 1 or sh_id_cols[0].get("check") != f"id = {defaults['row_id']}":
        raise ValueError("store_header.id CHECK constraint must match store_header_defaults.row_id")

    sh_wf_cols = [c for c in seen_tables["store_header"]["columns"] if c["name"] == "write_format"]
    expected_wf_check = f"write_format IN ({write_formats['v2']}, {write_formats['v3']})"
    if len(sh_wf_cols) != 1 or sh_wf_cols[0].get("check") != expected_wf_check:
        raise ValueError(
            f"store_header.write_format CHECK constraint must equal {expected_wf_check!r}"
        )

    legacy_head_tables = data.get("legacy_v2_head_tables")
    if not isinstance(legacy_head_tables, list) or not legacy_head_tables:
        raise ValueError("legacy_v2_head_tables must be a non-empty list")
    for tbl in legacy_head_tables:
        _validate_table_entry(
            tbl,
            excluded_set,
            seen_tables,
            unique_or_pk_sets,
            require_strict=False,
            allowed_names=legacy_v2_set,
        )

    stream_segments = data.get("stream_segments")
    if not isinstance(stream_segments, list) or len(stream_segments) != len(REQUIRED_STREAM_KINDS):
        raise ValueError("stream_segments must declare Run, Relation, and Lineage segment tables")
    seen_codes: Set[int] = set()
    seen_kinds: Set[str] = set()
    for entry in stream_segments:
        kind = entry.get("kind")
        code = entry.get("code")
        tname = entry.get("table")
        scol = entry.get("subject_column")
        if kind not in REQUIRED_STREAM_KINDS or kind in seen_kinds:
            raise ValueError(f"Invalid or duplicate stream_segments kind {kind!r}")
        if not isinstance(code, int) or isinstance(code, bool) or code in seen_codes:
            raise ValueError("Invalid or duplicate stream_segments code")
        if tname not in seen_tables:
            raise ValueError(f"stream_segments references unknown table {tname!r}")
        tbl_cols = {c["name"] for c in seen_tables[tname]["columns"]}
        for req_col in ("owner_ordinal", scol, "sequence", "header", "body", "peers"):
            if req_col not in tbl_cols:
                raise ValueError(f"Segment table {tname!r} missing required column {req_col!r}")
        seen_kinds.add(kind)
        seen_codes.add(code)

    indexes = data.get("indexes", [])
    if not isinstance(indexes, list):
        raise ValueError("indexes must be a list when present")
    seen_index_names: Set[str] = set()
    for i, idx in enumerate(indexes):
        if not isinstance(idx, dict):
            raise ValueError(f"indexes[{i}] must be an object")
        iname = _require_sql_identifier(idx.get("name"), f"indexes[{i}].name")
        if iname in seen_index_names:
            raise ValueError(f"Duplicate index name {iname!r}")
        seen_index_names.add(iname)
        itbl = idx.get("table")
        if itbl not in seen_tables:
            raise ValueError(f"Index {iname!r} references unknown table {itbl!r}")
        icols = idx.get("columns")
        tbl_cols = {c["name"] for c in seen_tables[itbl]["columns"]}
        if not isinstance(icols, list) or not icols or any(not isinstance(c, str) or c not in tbl_cols for c in icols):
            raise ValueError(f"Index {iname!r} declares invalid columns {icols!r} for table {itbl!r}")


def build_create_index_statements(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> List[str]:
    out: List[str] = []
    for idx in data.get("indexes", []):
        iname = _prefixed(idx["name"], prefix, allow_template=allow_template)
        tname = _prefixed(idx["table"], prefix, allow_template=allow_template)
        out.append(f"CREATE INDEX IF NOT EXISTS {iname} ON {tname} ({', '.join(idx['columns'])});")
    return out


def build_create_table_sql(
    tbl: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> str:
    defs: List[str] = []
    inline_pk = False
    for col in tbl["columns"]:
        parts = [col["name"], col["type"]]
        if col.get("primary_key", False):
            parts.append("PRIMARY KEY")
            inline_pk = True
        if col.get("not_null", False):
            parts.append("NOT NULL")
        if col.get("unique", False):
            parts.append("UNIQUE")
        if "default" in col:
            parts.append(f"DEFAULT {col['default']}")
        if "check" in col:
            parts.append(f"CHECK ({col['check']})")
        defs.append(" ".join(parts))

    if not inline_pk:
        defs.append(f"PRIMARY KEY ({', '.join(tbl['primary_key'])})")

    for uniq in tbl.get("unique", []):
        defs.append(f"UNIQUE ({', '.join(uniq)})")

    for chk in tbl.get("table_checks", []):
        defs.append(f"CHECK ({chk})")

    for fk in tbl.get("foreign_keys", []):
        ref_tbl = _prefixed(fk["ref_table"], prefix, allow_template=allow_template)
        fk_prefix = (
            f"CONSTRAINT {_prefixed(fk['name'], prefix, allow_template=allow_template)} "
            if "name" in fk
            else ""
        )
        on_del = f" ON DELETE {fk['on_delete']}" if "on_delete" in fk else ""
        defs.append(
            f"{fk_prefix}FOREIGN KEY ({', '.join(fk['columns'])}) REFERENCES {ref_tbl} ({', '.join(fk['ref_columns'])}){on_del}"
        )

    options: List[str] = []
    if tbl["without_rowid"]:
        options.append("WITHOUT ROWID")
    if tbl["strict"]:
        options.append("STRICT")
    suffix = f" {', '.join(options)}" if options else ""
    tname = _prefixed(tbl["name"], prefix, allow_template=allow_template)
    return f"CREATE TABLE IF NOT EXISTS {tname} ({', '.join(defs)}){suffix};"


def build_create_statements(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> List[str]:
    return [
        build_create_table_sql(tbl, prefix=prefix, allow_template=allow_template)
        for tbl in data["tables"]
    ]


def build_legacy_v2_head_create_statements(data: Dict[str, Any]) -> List[str]:
    return [build_create_table_sql(tbl) for tbl in data.get("legacy_v2_head_tables", [])]


def build_older_binary_guard_trigger_statements(data: Dict[str, Any]) -> List[str]:
    gen = data["writer_generation"]
    fn = data["writer_generation_function"]
    prefix = data["older_binary_guard_trigger_prefix"]
    msg = data["older_binary_guard_error_message"]
    ops = (("ins", "INSERT"), ("upd", "UPDATE"), ("del", "DELETE"))
    out: List[str] = []
    for tbl in data["legacy_v2_guarded_tables"]:
        for suffix, sql_op in ops:
            trig = f"{prefix}{tbl}_{suffix}"
            out.append(
                f"CREATE TRIGGER IF NOT EXISTS main.{trig} "
                f"BEFORE {sql_op} ON {tbl} "
                f"BEGIN SELECT RAISE(ABORT, '{msg}') "
                f"WHERE COALESCE({fn}(), 0) < {gen}; END;"
            )
    return out


def verify_older_binary_guard_triggers(data: Dict[str, Any]) -> None:
    conn = sqlite3.connect(":memory:")
    try:
        conn.create_function(data["writer_generation_function"], 0, lambda: data["writer_generation"])
        for tbl in data["legacy_v2_guarded_tables"]:
            conn.execute(f"CREATE TABLE main.{tbl}(dummy INTEGER);")
            conn.execute(f"CREATE TEMP TABLE {tbl}(dummy INTEGER);")
        temp_index = next(row[0] for row in conn.execute("PRAGMA database_list;").fetchall() if row[1] == "temp")
        for trig_sql in build_older_binary_guard_trigger_statements(data):
            cursor = conn.execute(f"EXPLAIN\n{trig_sql}")
            program = cursor.fetchall()
            cols = [entry[0] for entry in cursor.description]
            opcode_at, schema_at = cols.index("opcode"), cols.index("p3")
            if any(row[opcode_at] in ("OpenRead", "OpenWrite") and row[schema_at] == temp_index for row in program):
                raise ValueError(f"Guard trigger leaves target schema to temp resolution: {trig_sql}")
            conn.execute(trig_sql)
    finally:
        conn.close()


def build_fetch_segments_sql(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> str:
    segs = data["stream_segments"]
    kind_cases: List[str] = []
    subject_cases: List[str] = []
    seq_coalesces: List[str] = []
    header_coalesces: List[str] = []
    body_coalesces: List[str] = []
    peers_cases: List[str] = []
    joins: List[str] = []

    for idx, entry in enumerate(segs):
        alias = f"s{idx + 1}"
        code = entry["code"]
        tname = _prefixed(entry["table"], prefix, allow_template=allow_template)
        scol = entry["subject_column"]
        kind_cases.append(f"WHEN a.kind = {code} AND {alias}.sequence IS NOT NULL THEN {code}")
        subject_cases.append(f"WHEN a.kind = {code} AND {alias}.sequence IS NOT NULL THEN {alias}.{scol}")
        seq_coalesces.append(f"{alias}.sequence")
        header_coalesces.append(f"{alias}.header")
        body_coalesces.append(f"{alias}.body")
        peers_cases.append(f"WHEN {code} THEN {alias}.peers")
        joins.append(
            f"LEFT JOIN main.{tname} {alias} "
            f"ON a.kind = {code} AND {alias}.owner_ordinal = ?1 AND {alias}.{scol} = a.subject AND {alias}.sequence = a.seq"
        )

    return "\n".join([
        "WITH RECURSIVE split(idx, rest, tok) AS (",
        "    SELECT -1, ?2, ''",
        "    UNION ALL",
        "    SELECT idx + 1,",
        "           substr(rest, instr(rest, ';') + 1),",
        "           substr(rest, 1, instr(rest, ';') - 1)",
        "    FROM split",
        "    WHERE instr(rest, ';') > 0",
        "),",
        "parts AS (",
        "    SELECT idx,",
        "           substr(tok, 1, instr(tok, ':') - 1) AS k_str,",
        "           substr(tok, instr(tok, ':') + 1) AS tail1",
        "    FROM split",
        "    WHERE idx >= 0",
        "),",
        "asked AS (",
        "    SELECT idx AS ord,",
        "           CAST(k_str AS INTEGER) AS kind,",
        "           CAST(substr(tail1, 1, instr(tail1, ':') - 1) AS INTEGER) AS subject,",
        "           CAST(substr(tail1, instr(tail1, ':') + 1) AS INTEGER) AS seq",
        "    FROM parts",
        ")",
        "SELECT a.ord,",
        f"       CASE {' '.join(kind_cases)} ELSE NULL END,",
        f"       CASE {' '.join(subject_cases)} ELSE NULL END,",
        f"       COALESCE({', '.join(seq_coalesces)}),",
        f"       COALESCE({', '.join(header_coalesces)}),",
        f"       COALESCE({', '.join(body_coalesces)}),",
        f"       CASE a.kind {' '.join(peers_cases)} ELSE NULL END",
        "FROM asked a",
        *joins,
        "ORDER BY a.ord ASC;",
    ])


def _build_pragma_statements(data: Dict[str, Any]) -> List[Tuple[str, str]]:
    pragmas = data["connection_pragmas"]
    return [
        ("kEnableForeignKeysSql", pragmas["enable_foreign_keys"]),
        ("kQueryForeignKeysSql", pragmas["query_foreign_keys"]),
        ("kSynchronousFullSql", pragmas["synchronous_full"]),
    ]


def _build_header_and_tx_statements(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> List[Tuple[str, str]]:
    def _p(tbl: str) -> str:
        return _prefixed(tbl, prefix, allow_template=allow_template)

    tables_by_name = {t["name"]: t for t in data["tables"]}
    sh_cols = [c["name"] for c in tables_by_name["store_header"]["columns"]]
    sh_non_id = [c for c in sh_cols if c != "id"]
    cp_cols = [c["name"] for c in tables_by_name["codec_profile"]["columns"]]
    row_id = data["store_header_defaults"]["row_id"]
    sh_tbl = _p("store_header")
    cp_tbl = _p("codec_profile")

    return [
        ("kSelectStoreHeaderSql", "SELECT " + ", ".join(sh_cols) + f" FROM main.{sh_tbl};"),
        (
            "kInsertStoreHeaderSql",
            f"INSERT INTO main.{sh_tbl}({', '.join(sh_cols)}) VALUES({row_id}, "
            + ", ".join(f"?{i + 1}" for i in range(len(sh_non_id)))
            + ");",
        ),
        (
            "kRaiseStoreHeaderWriteFormatSql",
            f"UPDATE main.{sh_tbl} SET write_format = ?1 WHERE id = {row_id} AND write_format < ?1;",
        ),
        (
            "kSelectCodecProfilesSql",
            "SELECT " + ", ".join(cp_cols) + f" FROM main.{cp_tbl} ORDER BY profile_id ASC;",
        ),
        (
            "kInsertCodecProfileSql",
            f"INSERT INTO main.{cp_tbl}("
            + ", ".join(cp_cols)
            + ") VALUES("
            + ", ".join(f"?{i + 1}" for i in range(len(cp_cols)))
            + ");",
        ),
        ("kBeginDeferredSql", "BEGIN DEFERRED;"),
        ("kPragmaDataVersionSql", "PRAGMA main.data_version;"),
        ("kBeginImmediateSql", "BEGIN IMMEDIATE;"),
        ("kCommitSql", "COMMIT;"),
        ("kRollbackSql", "ROLLBACK;"),
    ]


def _build_v3_statements(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> List[Tuple[str, str]]:
    tables_by_name = {t["name"]: t for t in data["tables"]}

    def _p(tbl: str) -> str:
        return _prefixed(tbl, prefix, allow_template=allow_template)

    def _non_pk_cols(tbl: str) -> List[str]:
        pk_set = set(tables_by_name[tbl]["primary_key"])
        return [c["name"] for c in tables_by_name[tbl]["columns"] if c["name"] not in pk_set]

    def _insert_sql(tbl: str) -> str:
        cols = [c["name"] for c in tables_by_name[tbl]["columns"]]
        placeholders = ", ".join(f"?{i + 1}" for i in range(len(cols)))
        phys = _p(tbl)
        return f"INSERT INTO main.{phys}({', '.join(cols)}) VALUES({placeholders});"

    def _insert_absent_sql(tbl: str, pk_cols: list[str]) -> str:
        cols = [c["name"] for c in tables_by_name[tbl]["columns"]]
        placeholders = ", ".join(f"?{i + 1}" for i in range(len(cols)))
        pred = " AND ".join(f"{pk} = ?{cols.index(pk) + 1}" for pk in pk_cols)
        phys = _p(tbl)
        return (f"INSERT INTO main.{phys}({', '.join(cols)}) SELECT {placeholders} "
                f"WHERE NOT EXISTS (SELECT 1 FROM main.{phys} WHERE {pred});")

    rr_non_pk = _non_pk_cols("run_ref")
    lr_non_pk = _non_pk_cols("lineage_ref")
    rl_non_pk = _non_pk_cols("relation_ref")

    t_owner = _p("owner")
    t_lineage = _p("lineage")
    t_lineage_ref = _p("lineage_ref")
    t_lineage_seg = _p("lineage_segment")
    t_run = _p("run")
    t_run_ref = _p("run_ref")
    t_run_seg = _p("run_segment")
    t_rel_ref = _p("relation_ref")
    t_rel_seg = _p("relation_segment")
    t_eff_idx = _p("effect_id_index")
    t_cap_idx = _p("capsule_index")
    t_syn_idx = _p("synthesis_head_index")
    t_gen_idx = _p("generation_index")
    t_child_idx = _p("child_index")
    t_gc_state = _p("gc_state")
    t_seg_edge = _p("segment_edge")
    t_mig_state = _p("migration_state")
    t_reenc = _p("reencoded_stream")
    t_sb = _p("shared_blob")
    t_sbe = _p("segment_blob_edge")
    t_sh = _p("store_header")
    row_id = data["store_header_defaults"]["row_id"]
    kind_codes = {entry["kind"]: entry["code"] for entry in data["stream_segments"]}
    run_code = kind_codes["Run"]
    rel_code = kind_codes["Relation"]

    v3_sql: List[Tuple[str, str]] = [
        # Ordinal queries and mutations
        ("kSelectOwnerOrdinalByScopeSql", f"SELECT ordinal FROM main.{t_owner} WHERE owner_scope = ?1;"),
        ("kSelectOwnerScopeByOrdinalSql", f"SELECT owner_scope FROM main.{t_owner} WHERE ordinal = ?1;"),
        ("kSelectOwnerExistsByOrdinalSql", f"SELECT 1 FROM main.{t_owner} WHERE ordinal = ?1;"),
        ("kSelectNextOwnerOrdinalSql", f"SELECT MAX(ordinal) FROM main.{t_owner};"),
        ("kInsertOwnerSql", _insert_sql("owner")),
        ("kSelectLineageOrdinalByIdSql", f"SELECT ordinal FROM main.{t_lineage} WHERE owner_ordinal = ?1 AND lineage_id = ?2;"),
        (
            "kSelectLineageOrdinalAndRefByIdSql",
            f"SELECT l.ordinal, {', '.join('lr.' + col for col in lr_non_pk)} "
            f"FROM main.{t_owner} o "
            f"JOIN main.{t_lineage} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = ?2 "
            f"LEFT JOIN main.{t_lineage_ref} lr ON lr.owner_ordinal = o.ordinal AND lr.lineage_ordinal = l.ordinal "
            "WHERE o.owner_scope = ?1;",
        ),
        ("kSelectLineageOwnerByOrdinalSql", f"SELECT owner_ordinal FROM main.{t_lineage} WHERE ordinal = ?1;"),
        ("kSelectNextLineageOrdinalSql", f"SELECT MAX(ordinal) FROM main.{t_lineage};"),
        ("kInsertLineageSql", _insert_sql("lineage")),
        ("kSelectRunOrdinalByIdSql", f"SELECT ordinal FROM main.{t_run} WHERE owner_ordinal = ?1 AND run_id = ?2;"),
        (
            "kSelectRunOrdinalAndRefByIdSql",
            f"SELECT r.ordinal, r.lineage_ordinal, {', '.join('rr.' + col for col in rr_non_pk)} "
            f"FROM main.{t_owner} o "
            f"JOIN main.{t_run} r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
            f"LEFT JOIN main.{t_run_ref} rr ON rr.owner_ordinal = o.ordinal AND rr.run_ordinal = r.ordinal "
            "WHERE o.owner_scope = ?1;",
        ),
        ("kSelectRunOwnerByOrdinalSql", f"SELECT owner_ordinal FROM main.{t_run} WHERE ordinal = ?1;"),
        ("kSelectRunLineageByOrdinalSql", f"SELECT lineage_ordinal FROM main.{t_run} WHERE ordinal = ?1;"),
        ("kSelectNextRunOrdinalSql", f"SELECT MAX(ordinal) FROM main.{t_run};"),
        ("kInsertRunSql", _insert_sql("run")),
        (
            "kUpdateRunLineageSql",
            f"UPDATE main.{t_run} SET lineage_ordinal = ?1 WHERE ordinal = ?2 AND (lineage_ordinal IS NULL OR lineage_ordinal = ?1);",
        ),
        # Ref queries and CAS mutations
        (
            "kSelectRunRefSql",
            f"SELECT {', '.join(rr_non_pk)} FROM main.{t_run_ref} WHERE owner_ordinal = ?1 AND run_ordinal = ?2;",
        ),
        (
            "kSelectRunFirstSequenceSql",
            f"SELECT CASE WHEN rr.from_v2 = 0 THEN COALESCE((SELECT COALESCE(re.initial_sequence, re.head_sequence) "
            f"FROM main.{t_reenc} re WHERE re.owner_ordinal = rr.owner_ordinal "
            f"AND re.stream_kind = {run_code} AND re.subject_ordinal = rr.run_ordinal), 1) ELSE "
            f"(SELECT MIN(rs.sequence) FROM main.{t_run_seg} rs "
            "WHERE rs.owner_ordinal = rr.owner_ordinal AND rs.run_ordinal = rr.run_ordinal) END "
            f"FROM main.{t_run_ref} rr WHERE rr.owner_ordinal = ?1 AND rr.run_ordinal = ?2;",
        ),
        ("kInsertRunRefIfAbsentSql", _insert_absent_sql("run_ref", ["owner_ordinal", "run_ordinal"])),
        (
            "kUpdateRunRefCasSql",
            f"UPDATE main.{t_run_ref} SET sequence = ?3, fence = ?4, head_id = ?5, lease_id = ?6, "
            "lease_segment_sequence = ?7, latest_command_sequence = ?8, from_v2 = ?9 "
            "WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND sequence = ?10 AND fence = ?11 "
            "AND head_id = ?12 AND from_v2 = ?13;",
        ),
        (
            "kSelectLineageRefSql",
            f"SELECT {', '.join(lr_non_pk)} FROM main.{t_lineage_ref} WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2;",
        ),
        (
            "kSelectLineageFirstSequenceSql",
            "SELECT CASE WHEN lr.from_v2 = 0 THEN 1 ELSE "
            f"(SELECT MIN(ls.sequence) FROM main.{t_lineage_seg} ls "
            "WHERE ls.owner_ordinal = lr.owner_ordinal AND ls.lineage_ordinal = lr.lineage_ordinal) END "
            f"FROM main.{t_lineage_ref} lr WHERE lr.owner_ordinal = ?1 AND lr.lineage_ordinal = ?2;",
        ),
        ("kInsertLineageRefIfAbsentSql", _insert_absent_sql("lineage_ref", ["owner_ordinal", "lineage_ordinal"])),
        (
            "kUpdateLineageRefCasSql",
            f"UPDATE main.{t_lineage_ref} SET sequence = ?3, head_id = ?4, from_v2 = ?5 "
            "WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND sequence = ?6 AND head_id = ?7 "
            "AND from_v2 = ?8;",
        ),
        (
            "kSelectRelationRefSql",
            f"SELECT {', '.join(rl_non_pk)} FROM main.{t_rel_ref} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2;",
        ),
        (
            "kSelectRelationFirstSequenceSql",
            f"SELECT CASE WHEN rl.from_v2 = 0 THEN COALESCE((SELECT COALESCE(re.initial_sequence, re.head_sequence) "
            f"FROM main.{t_reenc} re WHERE re.owner_ordinal = rl.owner_ordinal "
            f"AND re.stream_kind = {rel_code} AND re.subject_ordinal = rl.parent_run_ordinal), 1) ELSE "
            f"(SELECT MIN(rs.sequence) FROM main.{t_rel_seg} rs "
            "WHERE rs.owner_ordinal = rl.owner_ordinal AND rs.parent_run_ordinal = rl.parent_run_ordinal) END "
            f"FROM main.{t_rel_ref} rl WHERE rl.owner_ordinal = ?1 AND rl.parent_run_ordinal = ?2;",
        ),
        (
            "kSelectRelationOrdinalAndRefByIdSql",
            f"SELECT r.ordinal, {', '.join('rl.' + col for col in rl_non_pk)} "
            f"FROM main.{t_owner} o "
            f"JOIN main.{t_run} r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
            f"LEFT JOIN main.{t_rel_ref} rl ON rl.owner_ordinal = o.ordinal AND rl.parent_run_ordinal = r.ordinal "
            "WHERE o.owner_scope = ?1;",
        ),
        (
            "kInsertRelationRefIfAbsentSql",
            _insert_absent_sql("relation_ref", ["owner_ordinal", "parent_run_ordinal"]),
        ),
        (
            "kUpdateRelationRefCasSql",
            f"UPDATE main.{t_rel_ref} SET sequence = ?3, head_id = ?4, from_v2 = ?5 "
            "WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND sequence = ?6 AND head_id = ?7 "
            "AND from_v2 = ?8;",
        ),
        # Segment queries and inserts
        (
            "kSelectRunSegmentMetaSql",
            f"SELECT header, peers FROM main.{t_run_seg} WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND sequence = ?3;",
        ),
        ("kInsertRunSegmentSql", _insert_sql("run_segment")),
        (
            "kSelectLineageSegmentMetaSql",
            f"SELECT generation_ordinal, header, peers FROM main.{t_lineage_seg} WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND sequence = ?3;",
        ),
        ("kInsertLineageSegmentSql", _insert_sql("lineage_segment")),
        (
            "kSelectRelationSegmentMetaSql",
            f"SELECT child_run_ordinal, header, peers FROM main.{t_rel_seg} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND sequence = ?3;",
        ),
        ("kInsertRelationSegmentSql", _insert_sql("relation_segment")),
        # Index queries and inserts
        (
            "kSelectEffectIdSegmentSql",
            f"SELECT sequence FROM main.{t_eff_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND digest = ?3;",
        ),
        ("kInsertEffectIdIndexSql", _insert_sql("effect_id_index")),
        (
            "kSelectCapsuleSegmentSql",
            f"SELECT sequence FROM main.{t_cap_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND digest = ?3;",
        ),
        ("kInsertCapsuleIndexSql", _insert_sql("capsule_index")),
        (
            "kSelectSynthesisHeadSegmentSql",
            f"SELECT sequence FROM main.{t_syn_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND digest = ?3;",
        ),
        ("kInsertSynthesisHeadIndexSql", _insert_sql("synthesis_head_index")),
        (
            "kSelectGenerationIndexSql",
            f"SELECT lineage_segment_sequence, run_ordinal, run_segment_sequence FROM main.{t_gen_idx} "
            "WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND generation_ordinal = ?3;",
        ),
        ("kInsertGenerationIndexSql", _insert_sql("generation_index")),
        (
            "kSelectChildSegmentSql",
            f"SELECT sequence FROM main.{t_child_idx} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND child_run_ordinal = ?3 "
            "ORDER BY sequence DESC LIMIT 1;",
        ),
        (
            "kSelectChildSegmentByIdsSql",
            "SELECT ci.sequence "
            f"FROM main.{t_owner} o "
            f"JOIN main.{t_run} p ON p.owner_ordinal = o.ordinal AND p.run_id = ?2 "
            f"JOIN main.{t_run} c ON c.owner_ordinal = o.ordinal AND c.run_id = ?3 "
            f"JOIN main.{t_child_idx} ci ON ci.owner_ordinal = o.ordinal AND ci.parent_run_ordinal = p.ordinal AND ci.child_run_ordinal = c.ordinal "
            "WHERE o.owner_scope = ?1 ORDER BY ci.sequence DESC LIMIT 1;",
        ),
        (
            "kSelectHasChildRowSql",
            f"SELECT 1 FROM main.{t_child_idx} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND child_run_ordinal = ?3 AND sequence = ?4;",
        ),
        (
            "kSelectChildrenOfSql",
            f"SELECT child_run_ordinal, MAX(sequence) FROM main.{t_child_idx} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 "
            "GROUP BY child_run_ordinal ORDER BY child_run_ordinal ASC;",
        ),
        ("kInsertChildIndexSql", _insert_sql("child_index")),
        (
            "kSelectHasAnyV3StreamSql",
            f"SELECT EXISTS(SELECT 1 FROM main.{t_run_ref}) OR EXISTS(SELECT 1 FROM main.{t_lineage_ref}) OR EXISTS(SELECT 1 FROM main.{t_rel_ref});",
        ),
        ("kSelectRunIdByOrdinalSql", f"SELECT run_id FROM main.{t_run} WHERE ordinal = ?1;"),
        ("kSelectLineageIdByOrdinalSql", f"SELECT lineage_id FROM main.{t_lineage} WHERE ordinal = ?1;"),
        # GC state, segment edges, scans, retirements, and guarded whole-check deletes
        ("kSelectGcStateSql", f"SELECT gc_epoch, edges_checked FROM main.{t_gc_state} WHERE owner_ordinal = ?1;"),
        ("kInsertGcStateIfAbsentSql", _insert_absent_sql("gc_state", ["owner_ordinal"])),
        ("kBumpGcEpochSql", f"UPDATE main.{t_gc_state} SET gc_epoch = gc_epoch + 1 WHERE owner_ordinal = ?1;"),
        ("kSetGcEdgesCheckedSql", f"UPDATE main.{t_gc_state} SET edges_checked = ?2 WHERE owner_ordinal = ?1;"),
        ("kInsertSegmentEdgeSql", _insert_sql("segment_edge")),
        (
            "kSelectSegmentEdgesByOwnerSql",
            "SELECT src_stream_kind, src_subject_ordinal, src_sequence, "
            "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind "
            f"FROM main.{t_seg_edge} WHERE owner_ordinal = ?1 "
            "ORDER BY src_stream_kind ASC, src_subject_ordinal ASC, src_sequence ASC, "
            "dst_stream_kind ASC, dst_subject_ordinal ASC, dst_sequence ASC, edge_kind ASC;",
        ),
        (
            "kDeleteOutgoingSegmentEdgesBySrcSql",
            f"DELETE FROM main.{t_seg_edge} WHERE owner_ordinal = ?1 AND src_stream_kind = ?2 "
            "AND src_subject_ordinal = ?3 AND src_sequence = ?4;",
        ),
        (
            "kSelectOwnerRunSegmentsSql",
            f"SELECT run_ordinal, sequence, header, peers FROM main.{t_run_seg} "
            "WHERE owner_ordinal = ?1 ORDER BY run_ordinal ASC, sequence ASC;",
        ),
        (
            "kSelectOwnerLineageSegmentsSql",
            f"SELECT lineage_ordinal, sequence, header, peers FROM main.{t_lineage_seg} "
            "WHERE owner_ordinal = ?1 ORDER BY lineage_ordinal ASC, sequence ASC;",
        ),
        (
            "kSelectOwnerRelationSegmentsSql",
            f"SELECT parent_run_ordinal, sequence, header, peers FROM main.{t_rel_seg} "
            "WHERE owner_ordinal = ?1 ORDER BY parent_run_ordinal ASC, sequence ASC;",
        ),
        (
            "kSelectOwnerRunRefsSql",
            "SELECT r.run_id, rr.run_ordinal, rr.sequence, rr.fence, rr.head_id, rr.lease_id, "
            "rr.lease_segment_sequence, rr.latest_command_sequence, rr.from_v2 "
            f"FROM main.{t_run_ref} rr "
            f"JOIN main.{t_run} r ON r.owner_ordinal = rr.owner_ordinal AND r.ordinal = rr.run_ordinal "
            "WHERE rr.owner_ordinal = ?1 ORDER BY rr.run_ordinal ASC;",
        ),
        (
            "kSelectOwnerLineageRefsSql",
            "SELECT l.lineage_id, lr.lineage_ordinal, lr.sequence, lr.head_id, lr.from_v2 "
            f"FROM main.{t_lineage_ref} lr "
            f"JOIN main.{t_lineage} l ON l.owner_ordinal = lr.owner_ordinal AND l.ordinal = lr.lineage_ordinal "
            "WHERE lr.owner_ordinal = ?1 ORDER BY lr.lineage_ordinal ASC;",
        ),
        (
            "kSelectOwnerRelationRefsSql",
            "SELECT r.run_id, rl.parent_run_ordinal, rl.sequence, rl.head_id, rl.from_v2 "
            f"FROM main.{t_rel_ref} rl "
            f"JOIN main.{t_run} r ON r.owner_ordinal = rl.owner_ordinal AND r.ordinal = rl.parent_run_ordinal "
            "WHERE rl.owner_ordinal = ?1 ORDER BY rl.parent_run_ordinal ASC;",
        ),
        (
            "kSelectOwnerGenerationIndexesSql",
            "SELECT lineage_ordinal, generation_ordinal, lineage_segment_sequence, run_ordinal, run_segment_sequence "
            f"FROM main.{t_gen_idx} WHERE owner_ordinal = ?1;",
        ),
        ("kSelectOwnerEffectIndexesSql", f"SELECT run_ordinal, sequence FROM main.{t_eff_idx} WHERE owner_ordinal = ?1;"),
        ("kSelectOwnerCapsuleIndexesSql", f"SELECT run_ordinal, sequence FROM main.{t_cap_idx} WHERE owner_ordinal = ?1;"),
        ("kSelectOwnerSynthesisIndexesSql", f"SELECT run_ordinal, sequence FROM main.{t_syn_idx} WHERE owner_ordinal = ?1;"),
        (
            "kSelectOwnerChildIndexesSql",
            f"SELECT parent_run_ordinal, child_run_ordinal, sequence FROM main.{t_child_idx} WHERE owner_ordinal = ?1;",
        ),
        (
            "kSelectOwnerHasFromV2Sql",
            f"SELECT EXISTS(SELECT 1 FROM main.{t_run_ref} WHERE owner_ordinal = ?1 AND from_v2 = 1) "
            f"OR EXISTS(SELECT 1 FROM main.{t_lineage_ref} WHERE owner_ordinal = ?1 AND from_v2 = 1) "
            f"OR EXISTS(SELECT 1 FROM main.{t_rel_ref} WHERE owner_ordinal = ?1 AND from_v2 = 1);",
        ),
        ("kDeleteOwnerRunEffectIndexesSql", f"DELETE FROM main.{t_eff_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2;"),
        ("kDeleteOwnerRunCapsuleIndexesSql", f"DELETE FROM main.{t_cap_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2;"),
        ("kDeleteOwnerRunSynthesisIndexesSql", f"DELETE FROM main.{t_syn_idx} WHERE owner_ordinal = ?1 AND run_ordinal = ?2;"),
        ("kDeleteRunRefSql", f"DELETE FROM main.{t_run_ref} WHERE owner_ordinal = ?1 AND run_ordinal = ?2;"),
        ("kDeleteOwnerLineageGenerationsSql", f"DELETE FROM main.{t_gen_idx} WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2;"),
        ("kDeleteLineageRefSql", f"DELETE FROM main.{t_lineage_ref} WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2;"),
        ("kDeleteOwnerParentChildIndexesSql", f"DELETE FROM main.{t_child_idx} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2;"),
        ("kDeleteRelationRefSql", f"DELETE FROM main.{t_rel_ref} WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2;"),
        (
            "kDeleteRunSegmentGuardedSql",
            f"DELETE FROM main.{t_run_seg} "
            "WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND sequence = ?3 "
            f"AND EXISTS (SELECT 1 FROM main.{t_sh} sh WHERE sh.id = {row_id} AND sh.write_format = ?5) "
            f"AND EXISTS (SELECT 1 FROM main.{t_gc_state} gs WHERE gs.owner_ordinal = ?1 AND gs.gc_epoch = ?4 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_run_ref} rr2 WHERE rr2.owner_ordinal = ?1 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_lineage_ref} lr2 WHERE lr2.owner_ordinal = ?1 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_rel_ref} rl2 WHERE rl2.owner_ordinal = ?1 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_run_ref} rr WHERE rr.owner_ordinal = ?1 AND rr.run_ordinal = ?2 "
            "AND (?3 <= rr.sequence OR rr.lease_segment_sequence = ?3 OR rr.latest_command_sequence = ?3)) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_gen_idx} gi WHERE gi.owner_ordinal = ?1 AND gi.run_ordinal = ?2 AND gi.run_segment_sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_eff_idx} ei WHERE ei.owner_ordinal = ?1 AND ei.run_ordinal = ?2 AND ei.sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_cap_idx} ci WHERE ci.owner_ordinal = ?1 AND ci.run_ordinal = ?2 AND ci.sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_syn_idx} si WHERE si.owner_ordinal = ?1 AND si.run_ordinal = ?2 AND si.sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_seg_edge} se WHERE se.owner_ordinal = ?1 AND se.dst_run_ordinal = ?2 AND se.dst_run_sequence = ?3);",
        ),
        (
            "kDeleteLineageSegmentGuardedSql",
            f"DELETE FROM main.{t_lineage_seg} "
            "WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND sequence = ?3 "
            f"AND EXISTS (SELECT 1 FROM main.{t_sh} sh WHERE sh.id = {row_id} AND sh.write_format = ?5) "
            f"AND EXISTS (SELECT 1 FROM main.{t_gc_state} gs WHERE gs.owner_ordinal = ?1 AND gs.gc_epoch = ?4 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_run_ref} rr2 WHERE rr2.owner_ordinal = ?1 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_lineage_ref} lr2 WHERE lr2.owner_ordinal = ?1 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_rel_ref} rl2 WHERE rl2.owner_ordinal = ?1 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_lineage_ref} lr WHERE lr.owner_ordinal = ?1 AND lr.lineage_ordinal = ?2 AND ?3 <= lr.sequence) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_gen_idx} gi WHERE gi.owner_ordinal = ?1 AND gi.lineage_ordinal = ?2 AND gi.lineage_segment_sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_seg_edge} se WHERE se.owner_ordinal = ?1 AND se.dst_lineage_ordinal = ?2 AND se.dst_lineage_sequence = ?3);",
        ),
        (
            "kDeleteRelationSegmentGuardedSql",
            f"DELETE FROM main.{t_rel_seg} "
            "WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND sequence = ?3 "
            f"AND EXISTS (SELECT 1 FROM main.{t_sh} sh WHERE sh.id = {row_id} AND sh.write_format = ?5) "
            f"AND EXISTS (SELECT 1 FROM main.{t_gc_state} gs WHERE gs.owner_ordinal = ?1 AND gs.gc_epoch = ?4 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_run_ref} rr2 WHERE rr2.owner_ordinal = ?1 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_lineage_ref} lr2 WHERE lr2.owner_ordinal = ?1 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_rel_ref} rl2 WHERE rl2.owner_ordinal = ?1 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_rel_ref} rl WHERE rl.owner_ordinal = ?1 AND rl.parent_run_ordinal = ?2 AND ?3 <= rl.sequence) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_child_idx} ci WHERE ci.owner_ordinal = ?1 AND ci.parent_run_ordinal = ?2 AND ci.sequence = ?3) "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_seg_edge} se WHERE se.owner_ordinal = ?1 AND se.dst_relation_parent_ordinal = ?2 AND se.dst_relation_sequence = ?3);",
        ),
        (
            "kSelectMigrationStateSql",
            "SELECT status, pass_count, reencoded_runs, reencoded_lineages, reencoded_relations, "
            f"skipped_live, skipped_seeded, detail FROM main.{t_mig_state} WHERE owner_scope = ?1 AND migration_name = ?2;",
        ),
        (
            "kUpsertMigrationStateSql",
            f"INSERT INTO main.{t_mig_state}(owner_scope, migration_name, status, pass_count, reencoded_runs, "
            "reencoded_lineages, reencoded_relations, skipped_live, skipped_seeded, detail) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10) "
            "ON CONFLICT(owner_scope, migration_name) DO UPDATE SET status = excluded.status, pass_count = excluded.pass_count, "
            "reencoded_runs = excluded.reencoded_runs, reencoded_lineages = excluded.reencoded_lineages, "
            "reencoded_relations = excluded.reencoded_relations, skipped_live = excluded.skipped_live, "
            "skipped_seeded = excluded.skipped_seeded, detail = excluded.detail;",
        ),
        (
            "kSelectHasAnyReencodedStreamSql",
            f"SELECT EXISTS(SELECT 1 FROM main.{t_reenc} LIMIT 1);",
        ),
        (
            "kSelectReencodedStreamSql",
            f"SELECT head_sequence, initial_sequence FROM main.{t_reenc} "
            "WHERE owner_ordinal = ?1 AND stream_kind = ?2 AND subject_ordinal = ?3;",
        ),
        ("kInsertReencodedStreamSql", _insert_sql("reencoded_stream")),
        (
            "kDeleteReencodedStreamSql",
            f"DELETE FROM main.{t_reenc} WHERE owner_ordinal = ?1 AND stream_kind = ?2 AND subject_ordinal = ?3;",
        ),
        (
            "kSelectSharedBlobSql",
            f"SELECT codec, raw_bytes_len, max_rel_depth, body FROM main.{t_sb} "
            "WHERE owner_ordinal = ?1 AND digest = ?2;",
        ),
        (
            "kUpsertSharedBlobSql",
            f"INSERT INTO main.{t_sb}(owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6) ON CONFLICT(owner_ordinal, digest) DO NOTHING;",
        ),
        ("kInsertSegmentBlobEdgeSql", _insert_sql("segment_blob_edge")),
        (
            "kSelectHasSegmentBlobEdgeSql",
            f"SELECT 1 FROM main.{t_sbe} WHERE owner_ordinal = ?1 AND src_stream_kind = ?2 "
            "AND src_subject_ordinal = ?3 AND src_sequence = ?4 AND blob_digest = ?5 LIMIT 1;",
        ),
        (
            "kDeleteSegmentBlobEdgesBySrcSql",
            f"DELETE FROM main.{t_sbe} WHERE owner_ordinal = ?1 AND src_stream_kind = ?2 "
            "AND src_subject_ordinal = ?3 AND src_sequence = ?4;",
        ),
        (
            "kSelectUnreferencedSharedBlobDigestsSql",
            f"SELECT b.digest FROM main.{t_sb} b WHERE b.owner_ordinal = ?1 "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_sbe} e WHERE e.owner_ordinal = b.owner_ordinal "
            "AND e.blob_digest = b.digest) ORDER BY b.digest ASC;",
        ),
        (
            "kDeleteSharedBlobIfUnreferencedSql",
            f"DELETE FROM main.{t_sb} WHERE owner_ordinal = ?1 AND digest = ?2 "
            f"AND NOT EXISTS (SELECT 1 FROM main.{t_sbe} e WHERE e.owner_ordinal = ?1 "
            "AND e.blob_digest = ?2);",
        ),
    ]

    legacy_tables = set(data.get("legacy_v2_tables", []))
    if legacy_tables:
        required_v2_routing = {
            "program_transition_run_heads_v2",
            "program_run_lineage_heads_v1",
            "program_child_relation_heads_v1",
        }
        if not required_v2_routing.issubset(legacy_tables):
            missing_v2 = sorted(required_v2_routing - legacy_tables)
            raise ValueError(f"Missing required legacy_v2_tables entries for routing: {missing_v2}")
        v3_sql.extend([
            (
                "kSelectV2RunHeadExistsSql",
                "SELECT 1 FROM main.program_transition_run_heads_v2 WHERE owner_scope = ?1 AND run_id = ?2;",
            ),
            (
                "kSelectV2LineageHeadExistsSql",
                "SELECT 1 FROM main.program_run_lineage_heads_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            ),
            (
                "kSelectV2RelationHeadExistsSql",
                "SELECT 1 FROM main.program_child_relation_heads_v1 WHERE owner_scope = ?1 AND parent_run_id = ?2;",
            ),
        ])
    return v3_sql


def build_generated_statements(
    data: Dict[str, Any], prefix: str = "", *, allow_template: bool = False
) -> List[Tuple[str, str]]:
    return [
        *_build_pragma_statements(data),
        *_build_header_and_tx_statements(data, prefix=prefix, allow_template=allow_template),
        *_build_v3_statements(data, prefix=prefix, allow_template=allow_template),
        ("kFetchSegmentsSql", build_fetch_segments_sql(data, prefix=prefix, allow_template=allow_template)),
    ]


def prepare_generated_statements(
    data: Dict[str, Any], statements: Sequence[Tuple[str, str]], prefix: str = ""
) -> None:
    validated_prefix = validate_table_prefix(prefix)
    conn = sqlite3.connect(":memory:")
    null_binds: Dict[str, Any] = collections.defaultdict(lambda: None)
    try:
        conn.execute(data["connection_pragmas"]["enable_foreign_keys"])
        fk_row = conn.execute(data["connection_pragmas"]["query_foreign_keys"]).fetchone()
        if fk_row != (1,):
            raise ValueError(f"Failed to enable SQLite foreign_keys during generation: {fk_row!r}")
        for ddl in build_create_statements(data, prefix=validated_prefix):
            conn.execute(ddl)
        for ddl in build_create_index_statements(data, prefix=validated_prefix):
            conn.execute(ddl)
        for ddl in build_legacy_v2_head_create_statements(data):
            conn.execute(ddl)
        fk_violations = conn.execute("PRAGMA foreign_key_check;").fetchall()
        if fk_violations:
            raise ValueError(f"Schema failed PRAGMA foreign_key_check: {fk_violations!r}")
        for const_name, sql in statements:
            try:
                conn.execute(f"EXPLAIN\n{sql}", null_binds).fetchall()
            except sqlite3.Error as exc:
                raise ValueError(
                    f"Generated SQL {const_name} failed SQLite prepare against declared schema: {exc}"
                ) from exc
        # An empty table in the temporary schema for every declared table: a statement that leaves the schema of a table
        # to name resolution reads or writes it. Two signals of SQLite name the schema a statement uses: the authorizer
        # reports each column read and each write with its schema (it is not consulted for a table no column of which is
        # read, as in EXISTS(SELECT 1 FROM t)), and the statement's program opens a cursor on each table it reads or
        # writes, whose third operand is the index in PRAGMA database_list of the schema that holds the table.
        # Pass 1 above already prepared every statement under PRAGMA foreign_keys = ON (checking FK triggers against main).
        # Pass 2 checks statement-level schema qualification with foreign_keys disabled per statement (because EXPLAIN of
        # PRAGMA foreign_keys = ON mutates the connection setting) so older SQLite internal ON DELETE RESTRICT
        # fkActionTrigger compilation does not resolve main child tables against TEMP shadow tables.
        for tbl in data["tables"]:
            ptbl = _prefixed(tbl["name"], validated_prefix)
            conn.execute(f"CREATE TEMP TABLE {ptbl} AS SELECT * FROM main.{ptbl} WHERE 0;")
        for tbl in data.get("legacy_v2_head_tables", []):
            conn.execute(f"CREATE TEMP TABLE {tbl['name']} AS SELECT * FROM main.{tbl['name']} WHERE 0;")
        temp_index = next(row[0] for row in conn.execute("PRAGMA database_list;").fetchall() if row[1] == "temp")
        temp_accesses: List[str] = []

        def record_temp_access(action: int, first: Optional[str], second: Optional[str], schema: Optional[str],
                               _source: Optional[str]) -> int:
            if schema == "temp":
                temp_accesses.append(f"{first}.{second}" if second else str(first))
            return sqlite3.SQLITE_OK

        conn.set_authorizer(record_temp_access)
        for const_name, sql in statements:
            conn.execute("PRAGMA foreign_keys = OFF;")
            fk_disabled_row = conn.execute(data["connection_pragmas"]["query_foreign_keys"]).fetchone()
            if fk_disabled_row != (0,):
                raise ValueError(
                    f"Failed to disable SQLite foreign_keys during temp-shadow check: {fk_disabled_row!r}"
                )
            temp_accesses.clear()
            try:
                cursor = conn.execute(f"EXPLAIN\n{sql}", null_binds)
                program = cursor.fetchall()
            except sqlite3.Error as exc:
                raise ValueError(
                    f"Generated SQL {const_name} failed SQLite prepare against declared schema: {exc}"
                ) from exc
            columns = [entry[0] for entry in cursor.description]
            opcode_at, schema_at = columns.index("opcode"), columns.index("p3")
            if any(row[opcode_at] in ("OpenRead", "OpenWrite") and row[schema_at] == temp_index for row in program):
                temp_accesses.append("a cursor on a table of the temporary schema")
            if temp_accesses:
                raise ValueError(
                    f"Generated SQL {const_name} leaves the schema of a table to name resolution: "
                    f"{sorted(set(temp_accesses))}"
                )
    finally:
        conn.close()


def render_header(
    data: Dict[str, Any], record_configuration: Optional[Dict[str, Any]] = None
) -> str:
    validate_schema(data, record_configuration=record_configuration)
    generated_statements = build_generated_statements(data)
    prepare_generated_statements(data, generated_statements)
    verify_older_binary_guard_triggers(data)

    prefixed_check = "neograph_harness_v3_"
    prefixed_statements = build_generated_statements(data, prefix=prefixed_check)
    prepare_generated_statements(data, prefixed_statements, prefix=prefixed_check)

    pragma_names = {n for n, _ in _build_pragma_statements(data)}
    header_tx_names = {n for n, _ in _build_header_and_tx_statements(data)}
    tx_and_pragma_names = pragma_names | {
        "kBeginDeferredSql",
        "kPragmaDataVersionSql",
        "kBeginImmediateSql",
        "kCommitSql",
        "kRollbackSql",
    }
    tables_by_name = {t["name"]: t for t in data["tables"]}
    sh_cols = [c["name"] for c in tables_by_name["store_header"]["columns"]]
    write_formats = data["write_formats"]

    template_create_statements = build_create_statements(
        data, prefix=_PREFIX_TEMPLATE_TOKEN, allow_template=True
    )
    index_statements = build_create_index_statements(data)
    template_index_statements = build_create_index_statements(
        data, prefix=_PREFIX_TEMPLATE_TOKEN, allow_template=True
    )
    sbe_blob_fk_name = next(
        (fk["name"] for fk in tables_by_name["segment_blob_edge"].get("foreign_keys", []) if fk.get("ref_table") == "shared_blob" and "name" in fk),
        "segment_blob_edge_blob_fk",
    )
    template_statements = [
        (name, sql)
        for name, sql in build_generated_statements(
            data, prefix=_PREFIX_TEMPLATE_TOKEN, allow_template=True
        )
        if name not in tx_and_pragma_names and not name.startswith("kSelectV2")
    ]

    lines: List[str] = [
        "// Generated from src/program/sqlite_v3_schema/sqlite_v3_schema.json by cmake/sqlite_v3_schema.py.",
        "// Do not edit by hand.",
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstdint>",
        "#include <span>",
        "#include <string_view>",
        "",
        "namespace neograph::program::detail::sqlite_v3::schema {",
        "",
        "struct ForeignKeyDescriptor {",
        "    std::span<const std::string_view> columns;",
        "    std::string_view                  ref_table;",
        "    std::span<const std::string_view> ref_columns;",
        "};",
        "",
        "struct TableDescriptor {",
        "    std::string_view                     name;",
        "    std::span<const std::string_view>    columns;",
        "    std::span<const std::string_view>    primary_key;",
        "    std::span<const ForeignKeyDescriptor> foreign_keys;",
        "    bool                                 strict;",
        "    bool                                 without_rowid;",
        "    std::string_view                     create_sql;",
        "};",
        "",
        "struct StreamSegmentTable {",
        "    std::int64_t     kind_code;",
        "    std::string_view kind_name;",
        "    std::string_view table_name;",
        "    std::string_view subject_column;",
        "};",
        "",
        f"inline constexpr std::int64_t kStoreHeaderRowId = {data['store_header_defaults']['row_id']};",
        f"inline constexpr std::int64_t kFormatVersion = {data['store_header_defaults']['format_version']};",
        f"inline constexpr std::int64_t kMetadataVersion = {data['store_header_defaults']['metadata_version']};",
        f"inline constexpr std::int64_t kV2WriteFormat = {write_formats['v2']};",
        f"inline constexpr std::int64_t kV3WriteFormat = {write_formats['v3']};",
        f"inline constexpr std::int64_t kWriterGeneration = {data['writer_generation']};",
        f"inline constexpr std::string_view kWriterGenerationFunctionName = {_c_str(data['writer_generation_function'])};",
        f"inline constexpr std::string_view kSegmentBlobEdgeBlobFkConstraintName = {_c_str(sbe_blob_fk_name)};",
        "",
    ]

    for name, sql in generated_statements:
        if name in pragma_names:
            lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")

    lines.extend([
        "",
        'inline constexpr std::string_view kStoreHeaderTableName = "store_header";',
        'inline constexpr std::string_view kCodecProfileTableName = "codec_profile";',
        "",
        f"inline constexpr std::size_t kStoreHeaderColumnCount = {len(sh_cols)};",
    ])

    for name, sql in generated_statements:
        if name in header_tx_names:
            lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")
    lines.append("")

    for name, sql in generated_statements:
        if name in pragma_names or name in header_tx_names or name == "kFetchSegmentsSql":
            continue
        lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")
    lines.append("")

    fetch_sql = next(sql for name, sql in generated_statements if name == "kFetchSegmentsSql")
    lines.append('inline constexpr std::string_view kFetchSegmentsSql = R"ngsql(')
    lines.append(fetch_sql)
    lines.append(')ngsql";')
    lines.append("")

    for entry in data["tables"]:
        ident = _c_ident(entry["name"])
        cols = [c["name"] for c in entry["columns"]]
        pk = entry["primary_key"]
        create_sql = build_create_table_sql(entry)
        lines.append(
            f"inline constexpr std::array<std::string_view, {len(cols)}> kColumns_{ident} = {{"
            + ", ".join(_c_str(c) for c in cols)
            + "};"
        )
        lines.append(
            f"inline constexpr std::array<std::string_view, {len(pk)}> kPrimaryKey_{ident} = {{"
            + ", ".join(_c_str(c) for c in pk)
            + "};"
        )
        fks = entry.get("foreign_keys", [])
        for fk_idx, fk in enumerate(fks):
            fcols = fk["columns"]
            rcols = fk["ref_columns"]
            lines.append(
                f"inline constexpr std::array<std::string_view, {len(fcols)}> kFkCols_{ident}_{fk_idx} = {{"
                + ", ".join(_c_str(c) for c in fcols)
                + "};"
            )
            lines.append(
                f"inline constexpr std::array<std::string_view, {len(rcols)}> kFkRefCols_{ident}_{fk_idx} = {{"
                + ", ".join(_c_str(c) for c in rcols)
                + "};"
            )
        if fks:
            fk_items = [
                f"ForeignKeyDescriptor{{kFkCols_{ident}_{fk_idx}, {_c_str(fk['ref_table'])}, kFkRefCols_{ident}_{fk_idx}}}"
                for fk_idx, fk in enumerate(fks)
            ]
            lines.append(
                f"inline constexpr std::array<ForeignKeyDescriptor, {len(fks)}> kForeignKeys_{ident} = {{"
                + ", ".join(fk_items)
                + "};"
            )
        lines.append(f"inline constexpr std::string_view kCreateSql_{ident} = {_c_str(create_sql)};")

    lines.append("")
    lines.append(f"inline constexpr std::array<TableDescriptor, {len(data['tables'])}> kTables = {{{{")
    for entry in data["tables"]:
        ident = _c_ident(entry["name"])
        fk_span = f"kForeignKeys_{ident}" if entry.get("foreign_keys") else "std::span<const ForeignKeyDescriptor>{}"
        lines.append(
            f"    TableDescriptor{{{_c_str(entry['name'])}, kColumns_{ident}, kPrimaryKey_{ident}, {fk_span}, "
            f"{'true' if entry['strict'] else 'false'}, {'true' if entry['without_rowid'] else 'false'}, kCreateSql_{ident}}},"
        )
    lines.append("}};")
    lines.append("")

    lines.append(f"inline constexpr std::array<std::string_view, {len(data['tables'])}> kCreateTableStatements = {{")
    for entry in data["tables"]:
        lines.append(f"    kCreateSql_{_c_ident(entry['name'])},")
    lines.append("};")
    lines.append("")

    for idx_entry, idx_stmt in zip(data.get("indexes", []), index_statements):
        lines.append(f"inline constexpr std::string_view kCreateIndexSql_{_c_ident(idx_entry['name'])} = {_c_str(idx_stmt)};")
    lines.append(f"inline constexpr std::array<std::string_view, {len(index_statements)}> kCreateIndexStatements = {{")
    for idx_entry in data.get("indexes", []):
        lines.append(f"    kCreateIndexSql_{_c_ident(idx_entry['name'])},")
    lines.append("};")
    lines.append("")

    segs = data["stream_segments"]
    lines.append(f"inline constexpr std::array<StreamSegmentTable, {len(segs)}> kStreamSegmentTables = {{{{")
    for s in segs:
        lines.append(
            f"    StreamSegmentTable{{{s['code']}, {_c_str(s['kind'])}, {_c_str(s['table'])}, {_c_str(s['subject_column'])}}},"
        )
    lines.append("}};")
    lines.append("")

    excl = data["excluded_tables"]
    lines.append(f"inline constexpr std::array<std::string_view, {len(excl)}> kExcludedTables = {{")
    for item in excl:
        lines.append(f"    {_c_str(item)},")
    lines.append("};")
    lines.append("")

    v2 = data["legacy_v2_tables"]
    lines.append(f"inline constexpr std::array<std::string_view, {len(v2)}> kLegacyV2Tables = {{")
    for item in v2:
        lines.append(f"    {_c_str(item)},")
    lines.append("};")
    lines.append("")

    guard_triggers = build_older_binary_guard_trigger_statements(data)
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(guard_triggers)}> "
        f"kCreateOlderBinaryGuardTriggerStatements = {{"
    )
    for stmt in guard_triggers:
        lines.append(f"    {_c_str(stmt)},")
    lines.append("};")
    lines.append("")
    lines.append("namespace templates {")
    lines.append("")
    lines.append(f"inline constexpr std::string_view kPrefixToken = {_c_str(_PREFIX_TEMPLATE_TOKEN)};")
    lines.append('inline constexpr std::string_view kStoreHeaderTableBaseName = "store_header";')
    lines.append('inline constexpr std::string_view kCodecProfileTableBaseName = "codec_profile";')
    lines.append('inline constexpr std::string_view kSharedBlobTableBaseName = "shared_blob";')
    lines.append('inline constexpr std::string_view kSegmentBlobEdgeTableBaseName = "segment_blob_edge";')
    lines.append(
        f"inline constexpr std::string_view kOlderBinaryGuardTriggerPrefix = "
        f"{_c_str(data['older_binary_guard_trigger_prefix'])};"
    )
    lines.append(
        f"inline constexpr std::string_view kOlderBinaryGuardErrorMessage = "
        f"{_c_str(data['older_binary_guard_error_message'])};"
    )
    lines.append("")
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(data['tables'])}> kV3TableBaseNames = {{"
    )
    for entry in data["tables"]:
        lines.append(f"    {_c_str(entry['name'])},")
    lines.append("};")
    lines.append("")
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(template_create_statements)}> kCreateTableTemplates = {{"
    )
    for stmt in template_create_statements:
        lines.append(f"    {_c_str(stmt)},")
    lines.append("};")
    lines.append("")
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(template_index_statements)}> kCreateIndexTemplates = {{"
    )
    for stmt in template_index_statements:
        lines.append(f"    {_c_str(stmt)},")
    lines.append("};")
    lines.append("")
    guarded_tables = data["legacy_v2_guarded_tables"]
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(guarded_tables)}> kLegacyV2GuardedTables = {{"
    )
    for tbl in guarded_tables:
        lines.append(f"    {_c_str(tbl)},")
    lines.append("};")
    lines.append("")
    for name, sql in template_statements:
        lines.append(f"inline constexpr std::string_view {name}Template = {_c_str(sql)};")
    lines.append("")
    lines.append("}  // namespace templates")
    lines.append("")
    lines.append("}  // namespace neograph::program::detail::sqlite_v3::schema")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate SQLite v3 schema header from declarative JSON")
    sub = parser.add_subparsers(dest="command", required=True)
    gen = sub.add_parser("generate")
    gen.add_argument("--schema", required=True, type=Path)
    gen.add_argument("--record-configuration", type=Path, default=None)
    gen.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()

    data = json.loads(args.schema.read_text(encoding="utf-8"))
    record_cfg = (
        json.loads(args.record_configuration.read_text(encoding="utf-8"))
        if args.record_configuration is not None
        else None
    )
    rendered = render_header(data, record_configuration=record_cfg)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists() and args.output.read_text(encoding="utf-8") == rendered:
        return 0
    args.output.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
