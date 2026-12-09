#!/usr/bin/env python3
"""Validate the declarative PostgreSQL v3 schema JSON and generate postgres_v3_schema_generated.h."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

VALID_PG_TYPES: Set[str] = {"BIGINT", "TEXT", "BYTEA"}
PG_CAST_TYPES: Dict[str, str] = {
    "BIGINT": "int8",
    "TEXT": "text",
    "BYTEA": "bytea",
}
REQUIRED_STREAM_KINDS: Set[str] = {"Run", "Relation", "Lineage"}
IDENTITY_TABLES: Set[str] = {"owner", "lineage", "run"}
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
_PG_IDENTIFIER_MAX_BYTES = 63
_RESERVED_WORDS_PATH = (
    Path(__file__).resolve().parent.parent / "src" / "program" / "postgres_v3_schema" / "postgres_reserved_words.json"
)


def _load_reserved_words() -> Set[str]:
    doc = json.loads(_RESERVED_WORDS_PATH.read_text(encoding="utf-8"))
    words = doc.get("reserved")
    if not isinstance(words, list) or not words or not all(isinstance(w, str) and w for w in words):
        raise ValueError(f"{_RESERVED_WORDS_PATH} must hold a non-empty list of strings under 'reserved'")
    return {w.lower() for w in words}


# Words PostgreSQL reserves: an identifier equal to one would have to be quoted, and the generator emits none quoted.
RESERVED_WORDS: Set[str] = _load_reserved_words()
_CHECK_KEYWORDS: Set[str] = {"AND", "OR", "IS", "NULL", "NOT", "IN", "octet_length"}


def _require_sql_identifier(
    value: Any, what: str, *, allow_uppercase: bool = False, max_bytes: int = _PG_IDENTIFIER_MAX_BYTES
) -> str:
    if not isinstance(value, str) or not value:
        raise ValueError(f"{what} must be a non-empty string")
    if not (value.isascii() and value.isidentifier()):
        raise ValueError(f"{what} must be a valid ASCII SQL identifier, got {value!r}")
    if not allow_uppercase and value != value.lower():
        raise ValueError(f"{what} must be lower-case, got {value!r}")
    if len(value.encode("ascii")) > max_bytes:
        raise ValueError(f"{what} exceeds {max_bytes} bytes: {value!r}")
    if value.lower() in RESERVED_WORDS:
        raise ValueError(f"{what} is a reserved SQL word that the generator does not quote: {value!r}")
    return value


def _require_writer_generation_setting(value: Any) -> str:
    if not isinstance(value, str) or not value:
        raise ValueError("writer_generation_setting must be a non-empty string")
    parts = value.split(".")
    if len(parts) != 2:
        raise ValueError(f"writer_generation_setting must have '<prefix>.<name>' shape, got {value!r}")
    for idx, part in enumerate(parts):
        if not part or not part.isascii() or not part.isidentifier() or part != part.lower():
            raise ValueError(f"writer_generation_setting segment {idx} is invalid: {value!r}")
        if part in RESERVED_WORDS:
            raise ValueError(f"writer_generation_setting segment {part!r} is a reserved SQL word")
    if len(value.encode("ascii")) > _PG_IDENTIFIER_MAX_BYTES:
        raise ValueError(f"writer_generation_setting exceeds {_PG_IDENTIFIER_MAX_BYTES} bytes: {value!r}")
    return value


def _require_safe_sql_message(value: Any, what: str) -> str:
    if not isinstance(value, str) or not value or not value.isascii():
        raise ValueError(f"{what} must be a non-empty ASCII string")
    for ch in value:
        if ord(ch) < 0x20 or ord(ch) > 0x7E or ch in ("'", '"', "\\", "$"):
            raise ValueError(f"{what} contains disallowed SQL string character {ch!r}")
    return value


def _validate_default_expr(default_val: Any, col_type: str, where: str) -> None:
    if not isinstance(default_val, str) or not default_val or not default_val.isascii():
        raise ValueError(f"Column default on {where} must be a non-empty ASCII string")
    if col_type != "BIGINT":
        raise ValueError(f"Unsupported column default type {col_type!r} on {where}")
    digits = default_val[1:] if default_val.startswith("-") else default_val
    if not digits or not digits.isdigit():
        raise ValueError(f"Column default on {where} must be an integer literal, got {default_val!r}")


def _validate_check_expr(expr: Any, allowed_cols: Set[str], where: str) -> None:
    if not isinstance(expr, str) or not expr.strip() or not expr.isascii():
        raise ValueError(f"CHECK expression in {where} must be a non-empty ASCII string")
    tokens: List[Tuple[str, str]] = []
    i = 0
    n = len(expr)
    depth = 0
    while i < n:
        ch = expr[i]
        if ch in (" ", "\t"):
            i += 1
            continue
        if ch == "(":
            depth += 1
            tokens.append(("LPAREN", ch))
            i += 1
            continue
        if ch == ")":
            depth -= 1
            if depth < 0:
                raise ValueError(f"Unbalanced parentheses in CHECK expression in {where}: {expr!r}")
            tokens.append(("RPAREN", ch))
            i += 1
            continue
        if ch == ",":
            tokens.append(("COMMA", ch))
            i += 1
            continue
        if expr.startswith(">=", i) or expr.startswith("<=", i) or expr.startswith("<>", i) or expr.startswith("!=", i):
            tokens.append(("OP", expr[i : i + 2]))
            i += 2
            continue
        if ch in ("=", ">", "<"):
            tokens.append(("OP", ch))
            i += 1
            continue
        if ch == "-":
            j = i + 1
            if j >= n or not expr[j].isdigit():
                raise ValueError(f"Unexpected '-' in CHECK expression in {where}: {expr!r}")
            while j < n and expr[j].isdigit():
                j += 1
            tokens.append(("NUM", expr[i:j]))
            i = j
            continue
        if ch.isdigit():
            j = i + 1
            while j < n and expr[j].isdigit():
                j += 1
            tokens.append(("NUM", expr[i:j]))
            i = j
            continue
        if ch.isalpha() or ch == "_":
            j = i + 1
            while j < n and (expr[j].isalnum() or expr[j] == "_"):
                j += 1
            word = expr[i:j]
            if word == "octet_length":
                tokens.append(("FUNC", word))
            elif word in _CHECK_KEYWORDS:
                tokens.append(("KW", word))
            elif word in allowed_cols:
                tokens.append(("COL", word))
            else:
                raise ValueError(f"Unknown identifier {word!r} in CHECK expression in {where}: {expr!r}")
            i = j
            continue
        raise ValueError(f"Disallowed character {ch!r} in CHECK expression in {where}: {expr!r}")

    if depth != 0:
        raise ValueError(f"Unbalanced parentheses in CHECK expression in {where}: {expr!r}")
    if not any(kind == "COL" for kind, _ in tokens):
        raise ValueError(f"CHECK expression in {where} must reference a declared column: {expr!r}")
    for idx, (kind, val) in enumerate(tokens):
        if kind == "FUNC":
            if (
                idx + 3 >= len(tokens)
                or tokens[idx + 1][0] != "LPAREN"
                or tokens[idx + 2][0] != "COL"
                or tokens[idx + 3][0] != "RPAREN"
            ):
                raise ValueError(f"Invalid {val}() invocation in CHECK expression in {where}: {expr!r}")


def _c_str(value: str) -> str:
    escaped = value.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    return f'"{escaped}"'


def _c_ident(name: str) -> str:
    return "".join(ch if (ch.isalnum() or ch == "_") else "_" for ch in name)


def _sql_table(data: Dict[str, Any], logical_name: str) -> str:
    return f"{data['table_prefix']}{logical_name}"


def _pg_cast(col_type: str) -> str:
    return PG_CAST_TYPES[col_type]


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
    is_v3: bool,
    table_prefix: str = "",
    digest_bytes: int = 0,
    allowed_names: Optional[Set[str]] = None,
) -> None:
    if not isinstance(tbl, dict):
        raise ValueError("Each table entry must be an object")
    name = _require_sql_identifier(tbl.get("name"), "Table name")
    if is_v3:
        _require_sql_identifier(f"{table_prefix}{name}", f"Prefixed table name {table_prefix}{name}")
    if allowed_names is not None and name not in allowed_names:
        raise ValueError(f"Legacy head table {name!r} is not listed in legacy_v2_tables")
    if name in excluded_set:
        raise ValueError(f"Excluded table {name!r} must not appear in tables")
    if name in seen_tables:
        raise ValueError(f"Duplicate table {name!r}")

    columns = tbl.get("columns")
    if not isinstance(columns, list) or not columns:
        raise ValueError(f"Table {name!r} must declare non-empty columns")

    col_names: List[str] = []
    col_pk_flags: List[str] = []
    required_v3_checks: Dict[Tuple[str, str], str] = {
        ("codec_profile", "profile_id"): "profile_id >= 0",
        ("codec_profile", "container_version"): "container_version >= 1",
        ("codec_profile", "field_table_version"): "field_table_version >= 1",
        ("codec_profile", "codec_id"): "codec_id >= 0",
        ("codec_profile", "restart_frame_k"): "restart_frame_k IS NULL OR restart_frame_k >= 1",
        ("store_header", "format_version"): "format_version >= 1",
        ("store_header", "metadata_version"): "metadata_version >= 1",
        ("run_segment", "header"): "octet_length(header) > 0",
        ("lineage_segment", "header"): "octet_length(header) > 0",
        ("relation_segment", "header"): "octet_length(header) > 0",
        ("effect_id_index", "digest"): f"octet_length(digest) = {digest_bytes}",
        ("capsule_index", "digest"): f"octet_length(digest) = {digest_bytes}",
        ("synthesis_head_index", "digest"): f"octet_length(digest) = {digest_bytes}",
    }
    for col in columns:
        if not isinstance(col, dict):
            raise ValueError(f"Column entry in {name!r} must be an object")
        cname = _require_sql_identifier(col.get("name"), f"Column name in {name!r}")
        ctype = col.get("type")
        if cname in col_names:
            raise ValueError(f"Duplicate column {cname!r} in {name!r}")
        if ctype not in VALID_PG_TYPES:
            raise ValueError(f"Invalid PostgreSQL type {ctype!r} for {name}.{cname}")
        is_identity = col.get("identity", False)
        if not isinstance(is_identity, bool):
            raise ValueError(f"Column {name}.{cname} identity flag must be boolean")
        if is_identity:
            if not is_v3 or name not in IDENTITY_TABLES or cname != "ordinal" or ctype != "BIGINT":
                raise ValueError(f"Column {name}.{cname} is not an allowed identity column")
        if col.get("primary_key", False):
            col_pk_flags.append(cname)
        if "default" in col:
            _validate_default_expr(col["default"], ctype, f"{name}.{cname}")
        if "check" in col:
            _validate_check_expr(col["check"], {cname}, f"{name}.{cname}")
        if is_v3 and (cname.endswith("ordinal") or cname == "fence" or cname.endswith("sequence")):
            is_not_null = bool(col.get("not_null", False) or col.get("primary_key", False))
            expected_check = f"{cname} >= 1" if is_not_null else f"{cname} IS NULL OR {cname} >= 1"
            if col.get("check") != expected_check:
                raise ValueError(
                    f"Column {name}.{cname} CHECK constraint must equal {expected_check!r}, got {col.get('check')!r}"
                )
        if is_v3 and (name, cname) in required_v3_checks:
            expected_req = required_v3_checks[(name, cname)]
            if col.get("check") != expected_req:
                raise ValueError(
                    f"Column {name}.{cname} CHECK constraint must equal {expected_req!r}, got {col.get('check')!r}"
                )
        col_names.append(cname)

    table_checks = tbl.get("table_checks", [])
    if not isinstance(table_checks, list):
        raise ValueError(f"Table {name!r} table_checks must be a list")
    col_set = set(col_names)
    for chk in table_checks:
        _validate_check_expr(chk, col_set, f"{name}.table_checks")

    if is_v3 and name in IDENTITY_TABLES:
        ordinal_cols = [c for c in columns if c["name"] == "ordinal"]
        if len(ordinal_cols) != 1 or not ordinal_cols[0].get("identity", False):
            raise ValueError(f"Ordinal table {name!r} must declare ordinal as identity")

    pk = tbl.get("primary_key")
    if not isinstance(pk, list) or not pk or any(c not in col_names for c in pk):
        raise ValueError(f"Table {name!r} must declare valid primary_key columns")
    if len(col_pk_flags) > 1 or (col_pk_flags and pk != col_pk_flags):
        raise ValueError(f"Inline column primary_key in {name!r} disagrees with table primary_key")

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
            fk_name = _require_sql_identifier(fk["name"], f"FK constraint name in {name!r}")
            if is_v3:
                _require_sql_identifier(f"{table_prefix}{fk_name}", f"Prefixed FK constraint name in {name!r}")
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

    for str_key in (
        "table_prefix",
        "legacy_table_prefix",
        "schema_lock_key",
        "legacy_relation_migration_lock_key",
        "cas_guard_table",
        "cas_guard_constraint",
        "v2_write_guard_function",
        "v2_write_guard_trigger",
        "v2_v3_stream_guard_function",
        "v2_v3_stream_guard_trigger",
        "v2_write_guard_lock_key",
        "v2_write_targets_v3_constraint",
    ):
        _require_sql_identifier(data.get(str_key), str_key)
    if data["v2_write_guard_trigger"] >= data["v2_v3_stream_guard_trigger"]:
        raise ValueError("v2_write_guard_trigger must sort before v2_v3_stream_guard_trigger alphabetically")
    if data["v2_write_guard_function"] == data["v2_v3_stream_guard_function"]:
        raise ValueError("v2_write_guard_function and v2_v3_stream_guard_function must be distinct")
    if data["cas_guard_constraint"] == data["v2_write_targets_v3_constraint"]:
        raise ValueError("v2_write_targets_v3_constraint must differ from cas_guard_constraint")
    _require_writer_generation_setting(data.get("writer_generation_setting"))
    _require_safe_sql_message(data.get("older_binary_guard_error_message"), "older_binary_guard_error_message")
    writer_gen = data.get("writer_generation")
    if not isinstance(writer_gen, int) or isinstance(writer_gen, bool) or writer_gen < 1:
        raise ValueError("writer_generation must be a positive integer")
    if data.get("text_collation") != "C":
        raise ValueError("text_collation must be 'C'")

    for int_key in ("digest_bytes", "max_param_bytes", "fetch_batch_keys"):
        val = data.get(int_key)
        if not isinstance(val, int) or isinstance(val, bool) or val <= 0:
            raise ValueError(f"{int_key} must be a positive integer")
    if data["max_param_bytes"] >= (1 << 30):
        raise ValueError("max_param_bytes must stay below PostgreSQL MaxAllocSize (1 GiB)")
    # A SQLSTATE is five characters, each a digit or an upper-case ASCII letter (PostgreSQL's Appendix A).
    for sqlstate_key in (
        "unique_violation_sqlstate",
        "foreign_key_violation_sqlstate",
        "serialization_failure_sqlstate",
    ):
        sqlstate = data.get(sqlstate_key)
        if (
            not isinstance(sqlstate, str)
            or len(sqlstate) != 5
            or not sqlstate.isascii()
            or not all(ch.isdigit() or ch.isupper() for ch in sqlstate)
        ):
            raise ValueError(f"{sqlstate_key} must be a five-character SQLSTATE")
    digest_bytes = data["digest_bytes"]

    defaults = data.get("store_header_defaults")
    if not isinstance(defaults, dict):
        raise ValueError("Missing store_header_defaults object")
    for key in ("row_id", "format_version", "metadata_version"):
        val = defaults.get(key)
        if not isinstance(val, int) or isinstance(val, bool) or val <= 0:
            raise ValueError(f"store_header_defaults.{key} must be a positive integer")

    write_formats = _validate_write_formats(data, record_configuration)

    prefix = data["table_prefix"]
    excluded = data.get("excluded_tables")
    if not isinstance(excluded, list):
        raise ValueError("excluded_tables must be a list of identifiers")
    for idx, entry in enumerate(excluded):
        ident = _require_sql_identifier(entry, f"excluded_tables[{idx}]")
        _require_sql_identifier(f"{prefix}{ident}", f"prefixed excluded_tables[{idx}]")
    excluded_set = set(excluded)

    tables = data.get("tables")
    if not isinstance(tables, list) or not tables:
        raise ValueError("tables must be a non-empty list")

    legacy_v2 = data.get("legacy_v2_tables")
    if not isinstance(legacy_v2, list) or not legacy_v2:
        raise ValueError("legacy_v2_tables must be a non-empty list of SQL identifiers")
    for idx, entry in enumerate(legacy_v2):
        _require_sql_identifier(entry, f"legacy_v2_tables[{idx}]")
    if len(set(legacy_v2)) != len(legacy_v2):
        raise ValueError("Duplicate entries in legacy_v2_tables")
    legacy_prefix = data["legacy_table_prefix"]
    if any(not entry.startswith(legacy_prefix) for entry in legacy_v2):
        raise ValueError("Every legacy_v2_tables entry must begin with legacy_table_prefix")
    legacy_v2_set = set(legacy_v2)

    legacy_idx = data.get("legacy_v2_indexes")
    if not isinstance(legacy_idx, list) or not legacy_idx:
        raise ValueError("legacy_v2_indexes must be a non-empty list of SQL identifiers")
    for idx, entry in enumerate(legacy_idx):
        _require_sql_identifier(entry, f"legacy_v2_indexes[{idx}]")
    if len(set(legacy_idx)) != len(legacy_idx):
        raise ValueError("Duplicate entries in legacy_v2_indexes")
    if any(not entry.startswith(legacy_prefix) for entry in legacy_idx):
        raise ValueError("Every legacy_v2_indexes entry must begin with legacy_table_prefix")

    guarded_v2 = data.get("legacy_v2_guarded_tables")
    if not isinstance(guarded_v2, list) or not guarded_v2:
        raise ValueError("legacy_v2_guarded_tables must be a non-empty list of SQL identifiers")
    for idx, entry in enumerate(guarded_v2):
        _require_sql_identifier(entry, f"legacy_v2_guarded_tables[{idx}]")
    if len(set(guarded_v2)) != len(guarded_v2):
        raise ValueError("Duplicate entries in legacy_v2_guarded_tables")
    if any(not entry.startswith(legacy_prefix) for entry in guarded_v2):
        raise ValueError("Every legacy_v2_guarded_tables entry must begin with legacy_table_prefix")
    unknown_guarded = sorted(set(guarded_v2) - legacy_v2_set)
    if unknown_guarded:
        raise ValueError(f"legacy_v2_guarded_tables entries must be declared in legacy_v2_tables: {unknown_guarded}")
    required_stream_guard_tables = {
        f"{legacy_prefix}program_transition_run_heads_v2",
        f"{legacy_prefix}program_run_lineage_heads_v1",
        f"{legacy_prefix}program_child_relation_heads_v1",
        f"{legacy_prefix}program_child_relations_v1",
    }
    missing_stream_guarded = sorted(required_stream_guard_tables - set(guarded_v2))
    if missing_stream_guarded:
        raise ValueError(f"legacy_v2_guarded_tables missing required stream tables: {missing_stream_guarded}")

    seen_tables: Dict[str, Dict[str, Any]] = {}
    unique_or_pk_sets: Dict[str, Set[tuple]] = {}

    for tbl in tables:
        _validate_table_entry(
            tbl,
            excluded_set,
            seen_tables,
            unique_or_pk_sets,
            is_v3=True,
            table_prefix=prefix,
            digest_bytes=digest_bytes,
        )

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
            is_v3=False,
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
        _require_sql_identifier(f"{prefix}{iname}", f"Prefixed indexes[{i}].name")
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


def build_create_table_sql(data: Dict[str, Any], tbl: Dict[str, Any]) -> str:
    collation = data["text_collation"]
    prefix = data["table_prefix"]
    defs: List[str] = []
    inline_pk = False
    for col in tbl["columns"]:
        parts = [col["name"], col["type"]]
        if col["type"] == "TEXT":
            parts.append(f'COLLATE "{collation}"')
        if col.get("identity", False):
            parts.append("GENERATED BY DEFAULT AS IDENTITY")
        if col.get("primary_key", False):
            parts.append("PRIMARY KEY")
            inline_pk = True
        if col.get("not_null", False) and not col.get("identity", False):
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
        fk_prefix = f"CONSTRAINT {prefix}{fk['name']} " if "name" in fk else ""
        on_del = f" ON DELETE {fk['on_delete']}" if "on_delete" in fk else ""
        defs.append(
            f"{fk_prefix}FOREIGN KEY ({', '.join(fk['columns'])}) REFERENCES {prefix}{fk['ref_table']} ({', '.join(fk['ref_columns'])}){on_del}"
        )

    return f"CREATE TABLE IF NOT EXISTS {prefix}{tbl['name']} ({', '.join(defs)});"


def build_create_statements(data: Dict[str, Any]) -> List[str]:
    return [build_create_table_sql(data, tbl) for tbl in data["tables"]]


def build_create_index_statements(data: Dict[str, Any]) -> List[str]:
    prefix = data["table_prefix"]
    return [
        f"CREATE INDEX IF NOT EXISTS {prefix}{idx['name']} ON {prefix}{idx['table']} ({', '.join(idx['columns'])});"
        for idx in data.get("indexes", [])
    ]


def build_drop_statements(data: Dict[str, Any]) -> List[str]:
    prefix = data["table_prefix"]
    return [f"DROP TABLE IF EXISTS {prefix}{tbl['name']};" for tbl in reversed(data["tables"])]


def build_fetch_segments_sql(data: Dict[str, Any]) -> str:
    segs = data["stream_segments"]
    prefix = data["table_prefix"]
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
        tname = f"{prefix}{entry['table']}"
        scol = entry["subject_column"]
        kind_cases.append(f"WHEN a.kind = {code} AND {alias}.sequence IS NOT NULL THEN {code}::int2")
        subject_cases.append(f"WHEN a.kind = {code} AND {alias}.sequence IS NOT NULL THEN {alias}.{scol}")
        seq_coalesces.append(f"{alias}.sequence")
        header_coalesces.append(f"{alias}.header")
        body_coalesces.append(f"{alias}.body")
        peers_cases.append(f"WHEN {code} THEN {alias}.peers")
        joins.append(
            f"LEFT JOIN {tname} {alias} "
            f"ON a.kind = {code} AND {alias}.owner_ordinal = $1::int8 AND {alias}.{scol} = a.subject AND {alias}.sequence = a.seq"
        )

    return "\n".join([
        "WITH asked AS (",
        "    SELECT (a.ord - 1)::int8 AS ord, a.kind, a.subject, a.seq",
        "    FROM unnest($2::int2[], $3::int8[], $4::int8[]) WITH ORDINALITY AS a(kind, subject, seq, ord)",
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
        "ORDER BY a.ord ASC",
    ])


def _stream_guard_legacy_tables(data: Dict[str, Any]) -> Tuple[str, str, str, str]:
    legacy_prefix = data["legacy_table_prefix"]
    return (
        f"{legacy_prefix}program_transition_run_heads_v2",
        f"{legacy_prefix}program_run_lineage_heads_v1",
        f"{legacy_prefix}program_child_relation_heads_v1",
        f"{legacy_prefix}program_child_relations_v1",
    )


def _build_install_legacy_v2_write_guard_sql(data: Dict[str, Any]) -> str:
    fn_name = data["v2_write_guard_function"]
    trig_name = data["v2_write_guard_trigger"]
    lock_key = data["v2_write_guard_lock_key"]
    setting = data["writer_generation_setting"]
    writer_gen = data["writer_generation"]
    err_msg = data["older_binary_guard_error_message"]
    guarded_arr = ", ".join(f"'{t}'" for t in data["legacy_v2_guarded_tables"])
    return "\n".join([
        "DO $ng$",
        "DECLARE",
        "    v_schema text := pg_catalog.current_schema();",
        f"    v_tables text[] := ARRAY[{guarded_arr}];",
        "    v_tbl text;",
        "    v_existing_tables int;",
        "    v_existing_trigs int;",
        "    v_fn_exists boolean;",
        "BEGIN",
        "    SELECT COUNT(*) INTO v_existing_tables",
        "    FROM pg_catalog.pg_class c",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = ANY(v_tables);",
        "    IF v_existing_tables = 0 THEN",
        "        RETURN;",
        "    END IF;",
        "    SELECT COUNT(*) INTO v_existing_trigs",
        "    FROM pg_catalog.pg_trigger t",
        "    JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND NOT t.tgisinternal",
        f"      AND t.tgname = '{trig_name}' AND c.relname = ANY(v_tables);",
        "    SELECT EXISTS (",
        "        SELECT 1 FROM pg_catalog.pg_proc p",
        "        JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace",
        f"        WHERE n.nspname = v_schema AND p.proname = '{fn_name}' AND p.pronargs = 0",
        "          AND p.prosrc LIKE '%NEW IS NOT DISTINCT FROM OLD%'",
        "    ) INTO v_fn_exists;",
        "    IF v_fn_exists AND v_existing_trigs = v_existing_tables THEN",
        "        RETURN;",
        "    END IF;",
        "    PERFORM pg_catalog.pg_advisory_xact_lock(",
        f"        pg_catalog.hashtext('{lock_key}'), pg_catalog.hashtext(v_schema));",
        "    SELECT COUNT(*) INTO v_existing_tables",
        "    FROM pg_catalog.pg_class c",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = ANY(v_tables);",
        "    IF v_existing_tables = 0 THEN",
        "        RETURN;",
        "    END IF;",
        "    SELECT COUNT(*) INTO v_existing_trigs",
        "    FROM pg_catalog.pg_trigger t",
        "    JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND NOT t.tgisinternal",
        f"      AND t.tgname = '{trig_name}' AND c.relname = ANY(v_tables);",
        "    SELECT EXISTS (",
        "        SELECT 1 FROM pg_catalog.pg_proc p",
        "        JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace",
        f"        WHERE n.nspname = v_schema AND p.proname = '{fn_name}' AND p.pronargs = 0",
        "          AND p.prosrc LIKE '%NEW IS NOT DISTINCT FROM OLD%'",
        "    ) INTO v_fn_exists;",
        "    IF NOT v_fn_exists OR v_existing_trigs < v_existing_tables THEN",
        "        EXECUTE pg_catalog.format(",
        "            $fn$CREATE OR REPLACE FUNCTION %1$I.%2$I() RETURNS trigger LANGUAGE plpgsql AS $body$",
        "            DECLARE",
        "                v_raw text;",
        "                v_gen bigint;",
        "            BEGIN",
        "                IF TG_OP = 'UPDATE' AND NEW IS NOT DISTINCT FROM OLD THEN",
        "                    RETURN NEW;",
        "                END IF;",
        f"                v_raw := pg_catalog.current_setting('{setting}', true);",
        "                IF v_raw IS NULL OR v_raw = '' THEN",
        f"                    RAISE EXCEPTION '{err_msg}' USING ERRCODE = 'P0001';",
        "                END IF;",
        "                BEGIN",
        "                    v_gen := v_raw::bigint;",
        "                EXCEPTION WHEN invalid_text_representation OR numeric_value_out_of_range THEN",
        f"                    RAISE EXCEPTION '{err_msg}' USING ERRCODE = 'P0001';",
        "                END;",
        f"                IF v_gen < {writer_gen} THEN",
        f"                    RAISE EXCEPTION '{err_msg}' USING ERRCODE = 'P0001';",
        "                END IF;",
        "                IF TG_OP = 'DELETE' THEN",
        "                    RETURN OLD;",
        "                END IF;",
        "                RETURN NEW;",
        "            END;",
        "            $body$;$fn$,",
        f"            v_schema, '{fn_name}');",
        "    END IF;",
        "    FOREACH v_tbl IN ARRAY v_tables LOOP",
        "        IF EXISTS (",
        "            SELECT 1 FROM pg_catalog.pg_class c",
        "            JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "            WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = v_tbl",
        "        ) AND NOT EXISTS (",
        "            SELECT 1 FROM pg_catalog.pg_trigger t",
        "            JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "            JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "            WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = v_tbl",
        f"              AND NOT t.tgisinternal AND t.tgname = '{trig_name}'",
        "        ) THEN",
        "            EXECUTE pg_catalog.format(",
        "                'CREATE TRIGGER %1$I BEFORE INSERT OR UPDATE OR DELETE ON %2$I.%3$I "
        "FOR EACH ROW EXECUTE FUNCTION %2$I.%4$I()',",
        f"                '{trig_name}', v_schema, v_tbl, '{fn_name}');",
        "        END IF;",
        "    END LOOP;",
        "END;",
        "$ng$;",
    ])


def _build_install_v2_v3_stream_guard_sql(data: Dict[str, Any]) -> str:
    fn_name = data["v2_v3_stream_guard_function"]
    trig_name = data["v2_v3_stream_guard_trigger"]
    lock_key = data["v2_write_guard_lock_key"]
    constraint_name = data["v2_write_targets_v3_constraint"]
    v2_run_tbl, v2_lin_tbl, v2_rel_tbl, v2_rel_row_tbl = _stream_guard_legacy_tables(data)
    guarded_arr = ", ".join(f"'{t}'" for t in (v2_run_tbl, v2_lin_tbl, v2_rel_tbl, v2_rel_row_tbl))

    owner_t = _sql_table(data, "owner")
    run_t = _sql_table(data, "run")
    run_ref_t = _sql_table(data, "run_ref")
    lineage_t = _sql_table(data, "lineage")
    lineage_ref_t = _sql_table(data, "lineage_ref")
    relation_ref_t = _sql_table(data, "relation_ref")
    refuse_stmt = (
        "RAISE EXCEPTION 'PostgreSQL write_format=2 write targets a Format v3 stream' "
        f"USING ERRCODE = 'P0002', CONSTRAINT = '{constraint_name}';"
    )

    return "\n".join([
        "DO $ng$",
        "DECLARE",
        "    v_schema text := pg_catalog.current_schema();",
        f"    v_tables text[] := ARRAY[{guarded_arr}];",
        "    v_tbl text;",
        "    v_existing_tables int;",
        "    v_existing_trigs int;",
        "    v_fn_exists boolean;",
        "BEGIN",
        "    SELECT COUNT(*) INTO v_existing_tables",
        "    FROM pg_catalog.pg_class c",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = ANY(v_tables);",
        "    IF v_existing_tables = 0 THEN",
        "        RETURN;",
        "    END IF;",
        "    SELECT COUNT(*) INTO v_existing_trigs",
        "    FROM pg_catalog.pg_trigger t",
        "    JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND NOT t.tgisinternal",
        f"      AND t.tgname = '{trig_name}' AND c.relname = ANY(v_tables);",
        "    SELECT EXISTS (",
        "        SELECT 1 FROM pg_catalog.pg_proc p",
        "        JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace",
        f"        WHERE n.nspname = v_schema AND p.proname = '{fn_name}' AND p.pronargs = 0",
        "          AND p.prosrc LIKE '%NEW IS NOT DISTINCT FROM OLD%'",
        "    ) INTO v_fn_exists;",
        "    IF v_fn_exists AND v_existing_trigs = v_existing_tables THEN",
        "        RETURN;",
        "    END IF;",
        "    PERFORM pg_catalog.pg_advisory_xact_lock(",
        f"        pg_catalog.hashtext('{lock_key}'), pg_catalog.hashtext(v_schema));",
        "    SELECT COUNT(*) INTO v_existing_tables",
        "    FROM pg_catalog.pg_class c",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = ANY(v_tables);",
        "    IF v_existing_tables = 0 THEN",
        "        RETURN;",
        "    END IF;",
        "    SELECT COUNT(*) INTO v_existing_trigs",
        "    FROM pg_catalog.pg_trigger t",
        "    JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "    WHERE n.nspname = v_schema AND c.relkind = 'r' AND NOT t.tgisinternal",
        f"      AND t.tgname = '{trig_name}' AND c.relname = ANY(v_tables);",
        "    SELECT EXISTS (",
        "        SELECT 1 FROM pg_catalog.pg_proc p",
        "        JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace",
        f"        WHERE n.nspname = v_schema AND p.proname = '{fn_name}' AND p.pronargs = 0",
        "          AND p.prosrc LIKE '%NEW IS NOT DISTINCT FROM OLD%'",
        "    ) INTO v_fn_exists;",
        "    IF NOT v_fn_exists OR v_existing_trigs < v_existing_tables THEN",
        "        EXECUTE pg_catalog.format(",
        "            $fn$CREATE OR REPLACE FUNCTION %1$I.%2$I() RETURNS trigger LANGUAGE plpgsql AS $body$",
        "            BEGIN",
        "                IF TG_OP = 'UPDATE' AND NEW IS NOT DISTINCT FROM OLD THEN",
        "                    RETURN NEW;",
        "                END IF;",
        f"                IF TG_TABLE_NAME = '{v2_run_tbl}' THEN",
        "                    IF EXISTS (",
        "                        SELECT 1 FROM %1$I.%3$I o",
        "                        JOIN %1$I.%4$I r ON r.owner_ordinal = o.ordinal AND r.run_id = NEW.run_id",
        "                        LEFT JOIN %1$I.%5$I rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%8$I rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%7$I lr ON lr.owner_ordinal = r.owner_ordinal AND lr.lineage_ordinal = r.lineage_ordinal",
        "                        WHERE o.owner_scope = NEW.owner_scope",
        "                          AND (rr.run_ordinal IS NOT NULL OR rl.parent_run_ordinal IS NOT NULL OR lr.lineage_ordinal IS NOT NULL)",
        "                    ) THEN",
        f"                        {refuse_stmt}",
        "                    END IF;",
        f"                ELSIF TG_TABLE_NAME = '{v2_lin_tbl}' THEN",
        "                    IF EXISTS (",
        "                        SELECT 1 FROM %1$I.%3$I o",
        "                        JOIN %1$I.%6$I l ON l.owner_ordinal = o.ordinal AND l.lineage_id = NEW.lineage_id",
        "                        JOIN %1$I.%7$I lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal",
        "                        WHERE o.owner_scope = NEW.owner_scope",
        "                    ) THEN",
        f"                        {refuse_stmt}",
        "                    END IF;",
        f"                ELSIF TG_TABLE_NAME = '{v2_rel_tbl}' THEN",
        "                    IF EXISTS (",
        "                        SELECT 1 FROM %1$I.%3$I o",
        "                        JOIN %1$I.%4$I r ON r.owner_ordinal = o.ordinal AND r.run_id = NEW.parent_run_id",
        "                        LEFT JOIN %1$I.%8$I rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%5$I rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%7$I lr ON lr.owner_ordinal = r.owner_ordinal AND lr.lineage_ordinal = r.lineage_ordinal",
        "                        WHERE o.owner_scope = NEW.owner_scope",
        "                          AND (rl.parent_run_ordinal IS NOT NULL OR rr.run_ordinal IS NOT NULL OR lr.lineage_ordinal IS NOT NULL)",
        "                    ) THEN",
        f"                        {refuse_stmt}",
        "                    END IF;",
        f"                ELSIF TG_TABLE_NAME = '{v2_rel_row_tbl}' THEN",
        "                    IF EXISTS (",
        "                        SELECT 1 FROM %1$I.%3$I o",
        "                        JOIN %1$I.%4$I r ON r.owner_ordinal = o.ordinal AND r.run_id IN (NEW.parent_run_id, NEW.child_run_id)",
        "                        LEFT JOIN %1$I.%8$I rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%5$I rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal",
        "                        LEFT JOIN %1$I.%7$I lr ON lr.owner_ordinal = r.owner_ordinal AND lr.lineage_ordinal = r.lineage_ordinal",
        "                        WHERE o.owner_scope = NEW.owner_scope",
        "                          AND (rl.parent_run_ordinal IS NOT NULL OR rr.run_ordinal IS NOT NULL OR lr.lineage_ordinal IS NOT NULL)",
        "                    ) THEN",
        f"                        {refuse_stmt}",
        "                    END IF;",
        "                END IF;",
        "                RETURN NEW;",
        "            END;",
        "            $body$;$fn$,",
        f"            v_schema, '{fn_name}', '{owner_t}', '{run_t}', '{run_ref_t}', '{lineage_t}', '{lineage_ref_t}', '{relation_ref_t}');",
        "    END IF;",
        "    FOREACH v_tbl IN ARRAY v_tables LOOP",
        "        IF EXISTS (",
        "            SELECT 1 FROM pg_catalog.pg_class c",
        "            JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "            WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = v_tbl",
        "        ) AND NOT EXISTS (",
        "            SELECT 1 FROM pg_catalog.pg_trigger t",
        "            JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid",
        "            JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace",
        "            WHERE n.nspname = v_schema AND c.relkind = 'r' AND c.relname = v_tbl",
        f"              AND NOT t.tgisinternal AND t.tgname = '{trig_name}'",
        "        ) THEN",
        "            EXECUTE pg_catalog.format(",
        "                'CREATE TRIGGER %1$I BEFORE INSERT OR UPDATE ON %2$I.%3$I "
        "FOR EACH ROW EXECUTE FUNCTION %2$I.%4$I()',",
        f"                '{trig_name}', v_schema, v_tbl, '{fn_name}');",
        "        END IF;",
        "    END LOOP;",
        "END;",
        "$ng$;",
    ])


def _build_drop_function_sql(fn_name: str) -> str:
    return (
        "DO $ng$ BEGIN "
        "EXECUTE pg_catalog.format('DROP FUNCTION IF EXISTS %I.%I() CASCADE', "
        f"pg_catalog.current_schema(), '{fn_name}'); "
        "END; $ng$;"
    )


def _build_bootstrap_statements(data: Dict[str, Any]) -> Tuple[List[Tuple[str, str]], List[Tuple[str, str]]]:
    tables_by_name = {t["name"]: t for t in data["tables"]}
    sh_cols = [c["name"] for c in tables_by_name["store_header"]["columns"]]
    sh_types = {c["name"]: _pg_cast(c["type"]) for c in tables_by_name["store_header"]["columns"]}
    sh_non_id = [c for c in sh_cols if c != "id"]
    sh_tbl = _sql_table(data, "store_header")

    cp_cols = [c["name"] for c in tables_by_name["codec_profile"]["columns"]]
    cp_types = [_pg_cast(c["type"]) for c in tables_by_name["codec_profile"]["columns"]]
    cp_tbl = _sql_table(data, "codec_profile")

    row_id = data["store_header_defaults"]["row_id"]

    non_preparable: List[Tuple[str, str]] = [
        ("kBeginSql", "BEGIN"),
        ("kBeginReadCommittedSql", "BEGIN ISOLATION LEVEL READ COMMITTED"),
        ("kBeginRepeatableReadSql", "BEGIN ISOLATION LEVEL REPEATABLE READ"),
        ("kBeginRepeatableReadOnlySql", "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"),
        ("kCommitSql", "COMMIT"),
        ("kRollbackSql", "ROLLBACK"),
        ("kSavepointGcBlobDeleteSql", "SAVEPOINT ng_gc_blob_del"),
        ("kRollbackToSavepointGcBlobDeleteSql", "ROLLBACK TO SAVEPOINT ng_gc_blob_del"),
        ("kReleaseSavepointGcBlobDeleteSql", "RELEASE SAVEPOINT ng_gc_blob_del"),
        (
            "kCreateCasGuardTableSql",
            f"CREATE TABLE IF NOT EXISTS {data['cas_guard_table']} "
            f"(ok BOOLEAN NOT NULL, CONSTRAINT {data['cas_guard_constraint']} CHECK (ok));",
        ),
        ("kInstallLegacyV2WriteGuardSql", _build_install_legacy_v2_write_guard_sql(data)),
        ("kInstallV2V3StreamGuardSql", _build_install_v2_v3_stream_guard_sql(data)),
        ("kDropV2WriteGuardFunctionSql", _build_drop_function_sql(data["v2_write_guard_function"])),
        ("kDropV2V3StreamGuardFunctionSql", _build_drop_function_sql(data["v2_v3_stream_guard_function"])),
    ]

    sh_placeholders = ", ".join(f"${i + 1}::{sh_types[c]}" for i, c in enumerate(sh_non_id))
    cp_placeholders = ", ".join(f"${i + 1}::{t}" for i, t in enumerate(cp_types))
    legacy_tables_sql = ", ".join(f"'{name}'" for name in [data["cas_guard_table"], *data["legacy_v2_tables"]])
    legacy_indexes_sql = ", ".join(f"'{name}'" for name in data["legacy_v2_indexes"])
    guarded_v2 = data["legacy_v2_guarded_tables"]
    guarded_v2_sql = ", ".join(f"'{name}'" for name in guarded_v2)
    stream_guarded_v2 = _stream_guard_legacy_tables(data)
    stream_guarded_v2_sql = ", ".join(f"'{name}'" for name in stream_guarded_v2)
    total_legacy_relations = 1 + len(data["legacy_v2_tables"]) + len(data["legacy_v2_indexes"])
    total_guarded_v2 = len(guarded_v2)
    total_stream_guarded_v2 = len(stream_guarded_v2)
    v2_write_trig = data["v2_write_guard_trigger"]
    v2_v3_trig = data["v2_v3_stream_guard_trigger"]
    setting = data["writer_generation_setting"]
    writer_gen = data["writer_generation"]
    preparable: List[Tuple[str, str]] = [
        ("kAcquireSchemaLockSql", "SELECT pg_advisory_xact_lock(hashtext($1::text), hashtext($2::text))"),
        # The two-integer form of the advisory lock: a different key space from the owner locks, which are one bigint.
        (
            "kAcquireLegacyRelationMigrationLockSql",
            "SELECT pg_advisory_xact_lock(hashtext($1::text), hashtext($2::text)), "
            f"pg_catalog.set_config('{setting}', '{writer_gen}', false)",
        ),
        (
            "kAcquireV2WriteGuardLockSql",
            "SELECT pg_catalog.pg_advisory_xact_lock(pg_catalog.hashtext($1::text), pg_catalog.hashtext(current_schema()))",
        ),
        (
            "kSelectTableExistsSql",
            "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname = $1::text)",
        ),
        (
            "kSelectV3HeaderAndProfilePresenceSql",
            "SELECT "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname = $1::text), "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname = $2::text)",
        ),
        (
            "kSelectOpenTablePresenceSql",
            "SELECT "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname = $1::text), "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname = $2::text), "
            "((SELECT COUNT(*) FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            f"WHERE n.nspname = current_schema() AND ((c.relkind = 'r' AND c.relname IN ({legacy_tables_sql})) "
            f"OR (c.relkind = 'i' AND c.relname IN ({legacy_indexes_sql})))) = {total_legacy_relations} "
            "AND (SELECT COUNT(*) FROM pg_catalog.pg_trigger t "
            "JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND NOT t.tgisinternal "
            f"AND t.tgname = '{v2_write_trig}' AND c.relname IN ({guarded_v2_sql})) = {total_guarded_v2}), "
            "COALESCE((SELECT bool_and(pg_catalog.has_table_privilege(c.oid, 'SELECT')) FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname IN ($1::text, $2::text)), true), "
            "((SELECT COUNT(*) FROM pg_catalog.pg_trigger t "
            "JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND NOT t.tgisinternal "
            f"AND t.tgname = '{v2_v3_trig}' AND c.relname IN ({stream_guarded_v2_sql})) = {total_stream_guarded_v2})",
        ),
        ("kSelectStoreHeaderSql", f"SELECT {', '.join(sh_cols)} FROM {sh_tbl}"),
        (
            "kInsertStoreHeaderIfAbsentSql",
            f"INSERT INTO {sh_tbl}({', '.join(sh_cols)}) VALUES({row_id}, {sh_placeholders}) "
            f"ON CONFLICT (id) DO NOTHING",
        ),
        (
            "kRaiseStoreHeaderWriteFormatSql",
            f"UPDATE {sh_tbl} SET write_format = $1::int8 WHERE id = {row_id} AND write_format < $1::int8",
        ),
        ("kSelectCodecProfilesSql", f"SELECT {', '.join(cp_cols)} FROM {cp_tbl} ORDER BY profile_id ASC"),
        ("kSelectCodecProfileCountSql", f"SELECT COUNT(*) FROM {cp_tbl}"),
        (
            "kInsertCodecProfileSql",
            f"INSERT INTO {cp_tbl}({', '.join(cp_cols)}) VALUES({cp_placeholders})",
        ),
    ]
    return non_preparable, preparable


def _build_v3_statements(data: Dict[str, Any]) -> List[Tuple[str, str]]:
    tables_by_name = {t["name"]: t for t in data["tables"]}

    def _tbl(name: str) -> str:
        return _sql_table(data, name)

    def _non_pk_cols(tbl: str) -> List[str]:
        pk_set = set(tables_by_name[tbl]["primary_key"])
        return [c["name"] for c in tables_by_name[tbl]["columns"] if c["name"] not in pk_set]

    def _col_types(tbl: str) -> Dict[str, str]:
        return {c["name"]: _pg_cast(c["type"]) for c in tables_by_name[tbl]["columns"]}

    def _insert_sql(tbl: str) -> str:
        cols = [c["name"] for c in tables_by_name[tbl]["columns"]]
        types = _col_types(tbl)
        placeholders = ", ".join(f"${i + 1}::{types[c]}" for i, c in enumerate(cols))
        return f"INSERT INTO {_tbl(tbl)}({', '.join(cols)}) VALUES({placeholders})"

    def _insert_absent_sql(tbl: str, pk_cols: List[str]) -> str:
        cols = [c["name"] for c in tables_by_name[tbl]["columns"]]
        types = _col_types(tbl)
        placeholders = ", ".join(f"${i + 1}::{types[c]}" for i, c in enumerate(cols))
        return (
            f"INSERT INTO {_tbl(tbl)}({', '.join(cols)}) VALUES({placeholders}) "
            f"ON CONFLICT ({', '.join(pk_cols)}) DO NOTHING"
        )

    rr_non_pk = _non_pk_cols("run_ref")
    lr_non_pk = _non_pk_cols("lineage_ref")
    rl_non_pk = _non_pk_cols("relation_ref")

    owner_t = _tbl("owner")
    lineage_t = _tbl("lineage")
    run_t = _tbl("run")
    run_ref_t = _tbl("run_ref")
    lineage_ref_t = _tbl("lineage_ref")
    relation_ref_t = _tbl("relation_ref")
    run_seg_t = _tbl("run_segment")
    lineage_seg_t = _tbl("lineage_segment")
    relation_seg_t = _tbl("relation_segment")
    effect_idx_t = _tbl("effect_id_index")
    capsule_idx_t = _tbl("capsule_index")
    synth_idx_t = _tbl("synthesis_head_index")
    gen_idx_t = _tbl("generation_index")
    child_idx_t = _tbl("child_index")
    gc_state_t = _tbl("gc_state")
    seg_edge_t = _tbl("segment_edge")
    reenc_t = _tbl("reencoded_stream")
    sb_t = _tbl("shared_blob")
    sbe_t = _tbl("segment_blob_edge")
    sh_tbl = _tbl("store_header")
    row_id = data["store_header_defaults"]["row_id"]
    kind_codes = {entry["kind"]: entry["code"] for entry in data["stream_segments"]}
    run_code = kind_codes["Run"]
    rel_code = kind_codes["Relation"]
    lin_code = kind_codes["Lineage"]

    v3_sql: List[Tuple[str, str]] = [
        ("kSelectOwnerOrdinalByScopeSql", f"SELECT ordinal FROM {owner_t} WHERE owner_scope = $1::text"),
        ("kSelectOwnerScopeByOrdinalSql", f"SELECT owner_scope FROM {owner_t} WHERE ordinal = $1::int8"),
        ("kSelectOwnerExistsByOrdinalSql", f"SELECT 1 FROM {owner_t} WHERE ordinal = $1::int8"),
        (
            "kInsertOwnerSql",
            f"INSERT INTO {owner_t}(owner_scope) VALUES($1::text) "
            f"ON CONFLICT (owner_scope) DO NOTHING RETURNING ordinal",
        ),
        (
            "kSelectLineageOrdinalByIdSql",
            f"SELECT ordinal FROM {lineage_t} WHERE owner_ordinal = $1::int8 AND lineage_id = $2::text",
        ),
        (
            "kSelectLineageOrdinalAndRefByIdSql",
            f"SELECT l.ordinal, {', '.join('lr.' + col for col in lr_non_pk)} "
            f"FROM {owner_t} o "
            f"JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = $2::text "
            f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = o.ordinal AND lr.lineage_ordinal = l.ordinal "
            f"WHERE o.owner_scope = $1::text",
        ),
        (
            "kSelectLineageOrdinalByScopeAndIdSql",
            f"SELECT l.ordinal FROM {owner_t} o "
            f"JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = $2::text "
            f"WHERE o.owner_scope = $1::text",
        ),
        ("kSelectLineageOwnerByOrdinalSql", f"SELECT owner_ordinal FROM {lineage_t} WHERE ordinal = $1::int8"),
        (
            "kInsertLineageSql",
            f"INSERT INTO {lineage_t}(owner_ordinal, lineage_id) VALUES($1::int8, $2::text) "
            f"ON CONFLICT (owner_ordinal, lineage_id) DO NOTHING RETURNING ordinal",
        ),
        (
            "kSelectRunOrdinalByIdSql",
            f"SELECT ordinal FROM {run_t} WHERE owner_ordinal = $1::int8 AND run_id = $2::text",
        ),
        (
            "kSelectRunOrdinalAndRefByIdSql",
            f"SELECT r.ordinal, r.lineage_ordinal, {', '.join('rr.' + col for col in rr_non_pk)} "
            f"FROM {owner_t} o "
            f"JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
            f"LEFT JOIN {run_ref_t} rr ON rr.owner_ordinal = o.ordinal AND rr.run_ordinal = r.ordinal "
            f"WHERE o.owner_scope = $1::text",
        ),
        (
            "kSelectRunOrdinalByScopeAndIdSql",
            f"SELECT r.ordinal, r.lineage_ordinal FROM {owner_t} o "
            f"JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
            f"WHERE o.owner_scope = $1::text",
        ),
        (
            "kSelectRunLineageIdByScopeSql",
            f"SELECT r.ordinal, r.lineage_ordinal, l.lineage_id FROM {owner_t} o "
            f"JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
            f"LEFT JOIN {lineage_t} l ON l.owner_ordinal = r.owner_ordinal AND l.ordinal = r.lineage_ordinal "
            f"WHERE o.owner_scope = $1::text",
        ),
        (
            "kLockLineageRefUpdateSql",
            f"SELECT 1 FROM {lineage_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 FOR UPDATE",
        ),
        (
            "kLockLineageRefShareSql",
            f"SELECT 1 FROM {lineage_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 FOR SHARE",
        ),
        (
            "kLockRunRefUpdateSql",
            f"SELECT 1 FROM {run_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 FOR UPDATE",
        ),
        (
            "kLockRunRefShareSql",
            f"SELECT 1 FROM {run_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 FOR SHARE",
        ),
        (
            "kLockRelationRefUpdateSql",
            f"SELECT 1 FROM {relation_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 FOR UPDATE",
        ),
        (
            "kLockRelationRefShareSql",
            f"SELECT 1 FROM {relation_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 FOR SHARE",
        ),
        (
            "kLockLineageRefsBatchUpdateSql",
            f"SELECT lineage_ordinal FROM {lineage_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = ANY($2::int8[]) "
            f"ORDER BY lineage_ordinal ASC FOR UPDATE",
        ),
        (
            "kLockLineageRefsBatchShareSql",
            f"SELECT lineage_ordinal FROM {lineage_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = ANY($2::int8[]) "
            f"ORDER BY lineage_ordinal ASC FOR SHARE",
        ),
        (
            "kLockRunRefsBatchUpdateSql",
            f"SELECT run_ordinal FROM {run_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = ANY($2::int8[]) "
            f"ORDER BY run_ordinal ASC FOR UPDATE",
        ),
        (
            "kLockRunRefsBatchShareSql",
            f"SELECT run_ordinal FROM {run_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = ANY($2::int8[]) "
            f"ORDER BY run_ordinal ASC FOR SHARE",
        ),
        (
            "kLockRelationRefsBatchUpdateSql",
            f"SELECT parent_run_ordinal FROM {relation_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = ANY($2::int8[]) "
            f"ORDER BY parent_run_ordinal ASC FOR UPDATE",
        ),
        (
            "kLockRelationRefsBatchShareSql",
            f"SELECT parent_run_ordinal FROM {relation_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = ANY($2::int8[]) "
            f"ORDER BY parent_run_ordinal ASC FOR SHARE",
        ),
        ("kSelectRunOwnerByOrdinalSql", f"SELECT owner_ordinal FROM {run_t} WHERE ordinal = $1::int8"),
        ("kSelectRunLineageByOrdinalSql", f"SELECT lineage_ordinal FROM {run_t} WHERE ordinal = $1::int8"),
        (
            "kInsertRunSql",
            f"INSERT INTO {run_t}(owner_ordinal, run_id, lineage_ordinal) VALUES($1::int8, $2::text, $3::int8) "
            f"ON CONFLICT (owner_ordinal, run_id) DO NOTHING RETURNING ordinal",
        ),
        (
            "kUpdateRunLineageSql",
            f"UPDATE {run_t} SET lineage_ordinal = $1::int8 "
            f"WHERE ordinal = $2::int8 AND (lineage_ordinal IS NULL OR lineage_ordinal = $1::int8)",
        ),
        (
            "kSelectRunRefSql",
            f"SELECT {', '.join(rr_non_pk)} FROM {run_ref_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8",
        ),
        (
            "kSelectRunFirstSequenceSql",
            f"SELECT MIN(sequence) FROM {run_seg_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8",
        ),
        (
            "kSelectRunRefByOrdinalSql",
            f"SELECT {', '.join('rr.' + col for col in rr_non_pk)} "
            f"FROM {run_t} r "
            f"JOIN {run_ref_t} rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        (
            "kSelectRunRefObserverByOrdinalSql",
            f"SELECT o.owner_scope, r.run_id, {', '.join('rr.' + col for col in rr_non_pk)} "
            f"FROM {run_t} r "
            f"JOIN {owner_t} o ON o.ordinal = r.owner_ordinal "
            f"LEFT JOIN {run_ref_t} rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        ("kInsertRunRefIfAbsentSql", _insert_absent_sql("run_ref", ["owner_ordinal", "run_ordinal"])),
        (
            "kUpdateRunRefCasSql",
            f"UPDATE {run_ref_t} SET sequence = $3::int8, fence = $4::int8, head_id = $5::text, "
            f"lease_id = $6::text, lease_segment_sequence = $7::int8, latest_command_sequence = $8::int8, "
            f"from_v2 = $9::int8 "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND sequence = $10::int8 "
            f"AND fence = $11::int8 AND head_id = $12::text AND from_v2 = $9::int8",
        ),
        (
            "kSelectLineageRefSql",
            f"SELECT {', '.join(lr_non_pk)} FROM {lineage_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8",
        ),
        (
            "kSelectLineageFirstSequenceSql",
            f"SELECT MIN(sequence) FROM {lineage_seg_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8",
        ),
        (
            "kSelectLineageRefByOrdinalSql",
            f"SELECT {', '.join('lr.' + col for col in lr_non_pk)} "
            f"FROM {lineage_t} l "
            f"JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal "
            f"WHERE l.ordinal = $1::int8",
        ),
        (
            "kSelectLineageRefObserverByOrdinalSql",
            f"SELECT o.owner_scope, l.lineage_id, {', '.join('lr.' + col for col in lr_non_pk)} "
            f"FROM {lineage_t} l "
            f"JOIN {owner_t} o ON o.ordinal = l.owner_ordinal "
            f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal "
            f"WHERE l.ordinal = $1::int8",
        ),
        ("kInsertLineageRefIfAbsentSql", _insert_absent_sql("lineage_ref", ["owner_ordinal", "lineage_ordinal"])),
        (
            "kUpdateLineageRefCasSql",
            f"UPDATE {lineage_ref_t} SET sequence = $3::int8, head_id = $4::text, from_v2 = $5::int8 "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 "
            f"AND sequence = $6::int8 AND head_id = $7::text AND from_v2 = $5::int8",
        ),
        (
            "kSelectRelationRefSql",
            f"SELECT {', '.join(rl_non_pk)} FROM {relation_ref_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8",
        ),
        (
            "kSelectRelationFirstSequenceSql",
            f"SELECT MIN(sequence) FROM {relation_seg_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8",
        ),
        (
            "kSelectRelationRefByOrdinalSql",
            f"SELECT {', '.join('rl.' + col for col in rl_non_pk)} "
            f"FROM {run_t} r "
            f"JOIN {relation_ref_t} rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        (
            "kSelectRelationRefObserverByOrdinalSql",
            f"SELECT o.owner_scope, r.run_id, {', '.join('rl.' + col for col in rl_non_pk)} "
            f"FROM {run_t} r "
            f"JOIN {owner_t} o ON o.ordinal = r.owner_ordinal "
            f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        # A stream's ref by the ordinal of its entity, with the owner the entity's row names (column 0) and the ref's
        # columns after it (NULL when the stream has no ref), plus the stream's first v3 sequence as a trailing
        # column (NULL when absent, 1 when unseeded, MIN(sequence) when from_v2 = 1); no row when no entity has the
        # ordinal. The reads that fetch the refs of the peers their segments name use these, so a peer's stream is
        # held under the owner its own row names.
        (
            "kReadRunRefByOrdinalSql",
            f"SELECT r.owner_ordinal, {', '.join('rr.' + col for col in rr_non_pk)}, "
            f"CASE WHEN rr.run_ordinal IS NULL THEN NULL "
            f"WHEN rr.from_v2 = 0 THEN COALESCE(rs.initial_sequence, rs.head_sequence, 1::int8) "
            f"ELSE (SELECT MIN(f.sequence) FROM {run_seg_t} f "
            f"WHERE f.owner_ordinal = rr.owner_ordinal AND f.run_ordinal = rr.run_ordinal) END "
            f"FROM {run_t} r "
            f"LEFT JOIN {run_ref_t} rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal "
            f"LEFT JOIN {reenc_t} rs ON rs.owner_ordinal = rr.owner_ordinal "
            f"AND rs.stream_kind = {run_code} AND rs.subject_ordinal = rr.run_ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        (
            "kReadLineageRefByOrdinalSql",
            f"SELECT l.owner_ordinal, {', '.join('lr.' + col for col in lr_non_pk)}, "
            f"CASE WHEN lr.lineage_ordinal IS NULL THEN NULL WHEN lr.from_v2 = 0 THEN 1::int8 "
            f"ELSE (SELECT MIN(f.sequence) FROM {lineage_seg_t} f "
            f"WHERE f.owner_ordinal = lr.owner_ordinal AND f.lineage_ordinal = lr.lineage_ordinal) END "
            f"FROM {lineage_t} l "
            f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal "
            f"WHERE l.ordinal = $1::int8",
        ),
        (
            "kReadRelationRefByOrdinalSql",
            f"SELECT r.owner_ordinal, {', '.join('rl.' + col for col in rl_non_pk)}, "
            f"CASE WHEN rl.parent_run_ordinal IS NULL THEN NULL "
            f"WHEN rl.from_v2 = 0 THEN COALESCE(rs.initial_sequence, rs.head_sequence, 1::int8) "
            f"ELSE (SELECT MIN(f.sequence) FROM {relation_seg_t} f "
            f"WHERE f.owner_ordinal = rl.owner_ordinal AND f.parent_run_ordinal = rl.parent_run_ordinal) END "
            f"FROM {run_t} r "
            f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal "
            f"LEFT JOIN {reenc_t} rs ON rs.owner_ordinal = rl.owner_ordinal "
            f"AND rs.stream_kind = {rel_code} AND rs.subject_ordinal = rl.parent_run_ordinal "
            f"WHERE r.ordinal = $1::int8",
        ),
        (
            "kSelectRelationOrdinalAndRefByIdSql",
            f"SELECT r.ordinal, {', '.join('rl.' + col for col in rl_non_pk)} "
            f"FROM {owner_t} o "
            f"JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
            f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = o.ordinal AND rl.parent_run_ordinal = r.ordinal "
            f"WHERE o.owner_scope = $1::text",
        ),
        (
            "kInsertRelationRefIfAbsentSql",
            _insert_absent_sql("relation_ref", ["owner_ordinal", "parent_run_ordinal"]),
        ),
        (
            "kUpdateRelationRefCasSql",
            f"UPDATE {relation_ref_t} SET sequence = $3::int8, head_id = $4::text, from_v2 = $5::int8 "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 "
            f"AND sequence = $6::int8 AND head_id = $7::text AND from_v2 = $5::int8",
        ),
        (
            "kSelectRunSegmentMetaSql",
            f"SELECT header, peers FROM {run_seg_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND sequence = $3::int8",
        ),
        ("kInsertRunSegmentSql", _insert_sql("run_segment")),
        (
            "kSelectLineageSegmentMetaSql",
            f"SELECT generation_ordinal, header, peers FROM {lineage_seg_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 AND sequence = $3::int8",
        ),
        ("kInsertLineageSegmentSql", _insert_sql("lineage_segment")),
        (
            "kSelectRelationSegmentMetaSql",
            f"SELECT child_run_ordinal, header, peers FROM {relation_seg_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 AND sequence = $3::int8",
        ),
        ("kInsertRelationSegmentSql", _insert_sql("relation_segment")),
        (
            "kSelectEffectIdSegmentSql",
            f"SELECT sequence FROM {effect_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND digest = $3::bytea",
        ),
        ("kInsertEffectIdIndexSql", _insert_sql("effect_id_index")),
        (
            "kSelectCapsuleSegmentSql",
            f"SELECT sequence FROM {capsule_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND digest = $3::bytea",
        ),
        ("kInsertCapsuleIndexSql", _insert_sql("capsule_index")),
        (
            "kSelectSynthesisHeadSegmentSql",
            f"SELECT sequence FROM {synth_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND digest = $3::bytea",
        ),
        ("kInsertSynthesisHeadIndexSql", _insert_sql("synthesis_head_index")),
        (
            "kSelectGenerationIndexSql",
            f"SELECT lineage_segment_sequence, run_ordinal, run_segment_sequence FROM {gen_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 AND generation_ordinal = $3::int8",
        ),
        ("kInsertGenerationIndexSql", _insert_sql("generation_index")),
        (
            "kSelectChildSegmentSql",
            f"SELECT sequence FROM {child_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 AND child_run_ordinal = $3::int8 "
            f"ORDER BY sequence DESC LIMIT 1",
        ),
        (
            "kSelectChildSegmentObserverSql",
            f"SELECT "
            f"(SELECT ci.sequence FROM {child_idx_t} ci "
            f"WHERE ci.owner_ordinal = $1::int8 AND ci.parent_run_ordinal = $2::int8 "
            f"AND ci.child_run_ordinal = $3::int8 ORDER BY ci.sequence DESC LIMIT 1), "
            f"(SELECT o.owner_scope FROM {owner_t} o WHERE o.ordinal = $1::int8), "
            f"(SELECT p.run_id FROM {run_t} p WHERE p.ordinal = $2::int8), "
            f"(SELECT c.run_id FROM {run_t} c WHERE c.ordinal = $3::int8)",
        ),
        (
            "kSelectChildSegmentByIdsSql",
            f"SELECT ci.sequence "
            f"FROM {owner_t} o "
            f"JOIN {run_t} p ON p.owner_ordinal = o.ordinal AND p.run_id = $2::text "
            f"JOIN {run_t} c ON c.owner_ordinal = o.ordinal AND c.run_id = $3::text "
            f"JOIN {child_idx_t} ci ON ci.owner_ordinal = o.ordinal "
            f"AND ci.parent_run_ordinal = p.ordinal AND ci.child_run_ordinal = c.ordinal "
            f"WHERE o.owner_scope = $1::text ORDER BY ci.sequence DESC LIMIT 1",
        ),
        (
            "kSelectHasChildRowSql",
            f"SELECT 1 FROM {child_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 "
            f"AND child_run_ordinal = $3::int8 AND sequence = $4::int8",
        ),
        (
            "kSelectChildrenOfSql",
            f"SELECT child_run_ordinal, MAX(sequence) FROM {child_idx_t} "
            f"WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 "
            f"GROUP BY child_run_ordinal ORDER BY child_run_ordinal ASC",
        ),
        ("kInsertChildIndexSql", _insert_sql("child_index")),
        (
            "kSelectHasAnyV3StreamSql",
            f"SELECT EXISTS(SELECT 1 FROM {run_ref_t}) "
            f"OR EXISTS(SELECT 1 FROM {lineage_ref_t}) "
            f"OR EXISTS(SELECT 1 FROM {relation_ref_t})",
        ),
        ("kSelectRunIdByOrdinalSql", f"SELECT run_id FROM {run_t} WHERE ordinal = $1::int8"),
        ("kSelectLineageIdByOrdinalSql", f"SELECT lineage_id FROM {lineage_t} WHERE ordinal = $1::int8"),
    ]

    # The statements of a v3 write that must change exactly one row, or find the ref they expect, carry the CAS guard:
    # on a miss they insert a row the guard table's check refuses, so the server aborts the transaction and a COMMIT
    # sent after them in the same pipeline is skipped.
    guard_t = data["cas_guard_table"]
    sql_by_name = dict(v3_sql)

    def _guarded(target: str) -> str:
        return (
            f"WITH changed AS ({target} RETURNING 1) INSERT INTO {guard_t}(ok) "
            f"SELECT false WHERE (SELECT count(*) FROM changed) <> 1"
        )

    def _ref_match(tbl: str, subject_col: str, with_fence: bool) -> str:
        fence = " AND fence = $4::int8" if with_fence else ""
        head = "$5::text" if with_fence else "$4::text"
        return (
            f"SELECT 1 FROM {_tbl(tbl)} WHERE owner_ordinal = $1::int8 AND {subject_col} = $2::int8 "
            f"AND sequence = $3::int8{fence} AND head_id = {head} FOR SHARE"
        )

    def _ref_present(tbl: str, subject_col: str) -> str:
        return f"SELECT 1 FROM {_tbl(tbl)} WHERE owner_ordinal = $1::int8 AND {subject_col} = $2::int8"

    def _refs_absent_batch(tbl: str, subject_col: str) -> str:
        return (
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE EXISTS ("
            f"SELECT 1 FROM unnest($1::int8[], $2::int8[]) AS req(owner_ordinal, {subject_col}) "
            f"JOIN {_tbl(tbl)} r ON r.owner_ordinal = req.owner_ordinal AND r.{subject_col} = req.{subject_col})"
        )

    v3_sql.extend([
        (
            # The run's lineage ordinal is set once: an unset one is set, an equal one stays, another one is refused.
            "kSetRunLineageGuardedSql",
            f"WITH changed AS (UPDATE {run_t} SET lineage_ordinal = $1::int8 "
            f"WHERE ordinal = $2::int8 AND lineage_ordinal IS NULL RETURNING 1) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE NOT EXISTS (SELECT 1 FROM changed) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_t} WHERE ordinal = $2::int8 AND lineage_ordinal = $1::int8)",
        ),
        ("kInsertRunRefGuardedSql", _guarded(sql_by_name["kInsertRunRefIfAbsentSql"])),
        ("kUpdateRunRefCasGuardedSql", _guarded(sql_by_name["kUpdateRunRefCasSql"])),
        ("kInsertLineageRefGuardedSql", _guarded(sql_by_name["kInsertLineageRefIfAbsentSql"])),
        ("kUpdateLineageRefCasGuardedSql", _guarded(sql_by_name["kUpdateLineageRefCasSql"])),
        ("kInsertRelationRefGuardedSql", _guarded(sql_by_name["kInsertRelationRefIfAbsentSql"])),
        ("kUpdateRelationRefCasGuardedSql", _guarded(sql_by_name["kUpdateRelationRefCasSql"])),
        # A ref the write read and does not move: held at the tuple it was read at (and locked against a move until
        # the commit), or still absent.
        (
            "kExpectRunRefGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE NOT EXISTS ({_ref_match('run_ref', 'run_ordinal', True)})",
        ),
        (
            "kExpectRunRefAbsentGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE EXISTS ({_ref_present('run_ref', 'run_ordinal')})",
        ),
        (
            "kExpectRunRefsAbsentGuardedBatchSql",
            _refs_absent_batch("run_ref", "run_ordinal"),
        ),
        (
            "kExpectLineageRefGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE NOT EXISTS "
            f"({_ref_match('lineage_ref', 'lineage_ordinal', False)})",
        ),
        (
            "kExpectLineageRefAbsentGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE EXISTS ({_ref_present('lineage_ref', 'lineage_ordinal')})",
        ),
        (
            "kExpectLineageRefsAbsentGuardedBatchSql",
            _refs_absent_batch("lineage_ref", "lineage_ordinal"),
        ),
        (
            "kExpectRelationRefGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE NOT EXISTS "
            f"({_ref_match('relation_ref', 'parent_run_ordinal', False)})",
        ),
        (
            "kExpectRelationRefAbsentGuardedSql",
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE EXISTS "
            f"({_ref_present('relation_ref', 'parent_run_ordinal')})",
        ),
        (
            "kExpectRelationRefsAbsentGuardedBatchSql",
            _refs_absent_batch("relation_ref", "parent_run_ordinal"),
        ),
        ("kInsertGcStateIfAbsentSql", _insert_absent_sql("gc_state", ["owner_ordinal"])),
        (
            "kInsertOwnerWithGcStateSql",
            f"WITH ins AS (INSERT INTO {owner_t}(owner_scope) VALUES($1::text) "
            f"ON CONFLICT (owner_scope) DO NOTHING RETURNING ordinal), "
            f"gs AS (INSERT INTO {gc_state_t}(owner_ordinal, gc_epoch, edges_checked) "
            f"SELECT ordinal, 0::int8, 1::int8 FROM ins ON CONFLICT (owner_ordinal) DO NOTHING) "
            f"SELECT ordinal FROM ins",
        ),
        (
            "kInsertSegmentEdgeSql",
            _insert_absent_sql(
                "segment_edge",
                [
                    "owner_ordinal",
                    "src_stream_kind",
                    "src_subject_ordinal",
                    "src_sequence",
                    "dst_stream_kind",
                    "dst_subject_ordinal",
                    "dst_sequence",
                    "edge_kind",
                ],
            ),
        ),
        (
            "kInsertSegmentEdgesBatchSql",
            f"INSERT INTO {seg_edge_t}("
            "owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, "
            "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind, "
            "dst_run_ordinal, dst_run_sequence, dst_relation_parent_ordinal, dst_relation_sequence, "
            "dst_lineage_ordinal, dst_lineage_sequence) "
            "SELECT * FROM unnest("
            "$1::int8[], $2::int8[], $3::int8[], $4::int8[], "
            "$5::int8[], $6::int8[], $7::int8[], $8::int8[], "
            "$9::int8[], $10::int8[], $11::int8[], $12::int8[], "
            "$13::int8[], $14::int8[]) "
            "ON CONFLICT (owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, "
            "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind) DO NOTHING",
        ),
        (
            "kInsertRunSegmentsBatchSql",
            f"INSERT INTO {run_seg_t}(owner_ordinal, run_ordinal, sequence, header, body, peers) "
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::bytea[], $5::bytea[], $6::bytea[])",
        ),
        (
            "kInsertLineageSegmentsBatchSql",
            f"INSERT INTO {lineage_seg_t}(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body, peers) "
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::bytea[], $6::bytea[], $7::bytea[])",
        ),
        (
            "kInsertRelationSegmentsBatchSql",
            f"INSERT INTO {relation_seg_t}(owner_ordinal, parent_run_ordinal, sequence, child_run_ordinal, header, body, peers) "
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::bytea[], $6::bytea[], $7::bytea[])",
        ),
        (
            "kInsertChildIndexBatchSql",
            f"INSERT INTO {child_idx_t}(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) "
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[])",
        ),
        (
            "kInsertGenerationIndexBatchSql",
            f"INSERT INTO {gen_idx_t}(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, run_ordinal, run_segment_sequence) "
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::int8[], $6::int8[])",
        ),
        (
            "kInsertRunsByScopeBatchSql",
            "WITH req(run_id, req_ord) AS (SELECT * FROM unnest($2::text[]) WITH ORDINALITY), "
            f"ins AS (INSERT INTO {run_t}(owner_ordinal, run_id) SELECT o.ordinal, req.run_id "
            f"FROM {owner_t} o CROSS JOIN req WHERE o.owner_scope = $1::text "
            "ON CONFLICT (owner_ordinal, run_id) DO NOTHING RETURNING run_id, ordinal) "
            "SELECT req.run_id, ins.ordinal FROM req LEFT JOIN ins ON ins.run_id = req.run_id "
            "ORDER BY req.req_ord ASC",
        ),
        (
            "kInsertLineagesByScopeBatchSql",
            "WITH req(lineage_id, req_ord) AS (SELECT * FROM unnest($2::text[]) WITH ORDINALITY), "
            f"ins AS (INSERT INTO {lineage_t}(owner_ordinal, lineage_id) SELECT o.ordinal, req.lineage_id "
            f"FROM {owner_t} o CROSS JOIN req WHERE o.owner_scope = $1::text "
            "ON CONFLICT (owner_ordinal, lineage_id) DO NOTHING RETURNING lineage_id, ordinal) "
            "SELECT req.lineage_id, ins.ordinal FROM req LEFT JOIN ins ON ins.lineage_id = req.lineage_id "
            "ORDER BY req.req_ord ASC",
        ),
        (
            "kSetRunLineagesGuardedBatchSql",
            "WITH req(lineage_ordinal, run_ordinal) AS (SELECT * FROM unnest($1::int8[], $2::int8[])), "
            f"changed AS (UPDATE {run_t} t SET lineage_ordinal = req.lineage_ordinal FROM req "
            "WHERE t.ordinal = req.run_ordinal AND t.lineage_ordinal IS NULL RETURNING req.run_ordinal) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE EXISTS ("
            "SELECT 1 FROM req "
            "WHERE NOT EXISTS (SELECT 1 FROM changed c WHERE c.run_ordinal = req.run_ordinal) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_t} r WHERE r.ordinal = req.run_ordinal AND r.lineage_ordinal = req.lineage_ordinal))",
        ),
        (
            "kInsertRunRefsGuardedBatchSql",
            "WITH req(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, "
            "lease_segment_sequence, latest_command_sequence, from_v2) AS ("
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::text[], "
            "$6::text[], $7::int8[], $8::int8[], $9::int8[])), "
            f"changed AS (INSERT INTO {run_ref_t}(owner_ordinal, run_ordinal, sequence, fence, head_id, "
            "lease_id, lease_segment_sequence, latest_command_sequence, from_v2) "
            "SELECT * FROM req ON CONFLICT (owner_ordinal, run_ordinal) DO NOTHING RETURNING 1) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE (SELECT count(*) FROM changed) <> (SELECT count(*) FROM req)",
        ),
        (
            "kUpdateRunRefsCasGuardedBatchSql",
            "WITH req(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, "
            "lease_segment_sequence, latest_command_sequence, from_v2, expected_sequence, expected_fence, expected_head_id) AS ("
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::text[], "
            "$6::text[], $7::int8[], $8::int8[], $9::int8[], $10::int8[], $11::int8[], $12::text[])), "
            f"changed AS (UPDATE {run_ref_t} t SET sequence = req.sequence, fence = req.fence, head_id = req.head_id, "
            "lease_id = req.lease_id, lease_segment_sequence = req.lease_segment_sequence, "
            "latest_command_sequence = req.latest_command_sequence, from_v2 = req.from_v2 FROM req "
            "WHERE t.owner_ordinal = req.owner_ordinal AND t.run_ordinal = req.run_ordinal "
            "AND t.sequence = req.expected_sequence AND t.fence = req.expected_fence "
            "AND t.head_id = req.expected_head_id AND t.from_v2 = req.from_v2 RETURNING 1) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE (SELECT count(*) FROM changed) <> (SELECT count(*) FROM req)",
        ),
        (
            "kInsertLineageRefsGuardedBatchSql",
            "WITH req(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) AS ("
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::text[], $5::int8[])), "
            f"changed AS (INSERT INTO {lineage_ref_t}(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) "
            "SELECT * FROM req ON CONFLICT (owner_ordinal, lineage_ordinal) DO NOTHING RETURNING 1) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE (SELECT count(*) FROM changed) <> (SELECT count(*) FROM req)",
        ),
        (
            "kUpdateLineageRefsCasGuardedBatchSql",
            "WITH req(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2, expected_sequence, expected_head_id) AS ("
            "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::text[], $5::int8[], $6::int8[], $7::text[])), "
            f"changed AS (UPDATE {lineage_ref_t} t SET sequence = req.sequence, head_id = req.head_id, from_v2 = req.from_v2 FROM req "
            "WHERE t.owner_ordinal = req.owner_ordinal AND t.lineage_ordinal = req.lineage_ordinal "
            "AND t.sequence = req.expected_sequence AND t.head_id = req.expected_head_id AND t.from_v2 = req.from_v2 RETURNING 1) "
            f"INSERT INTO {guard_t}(ok) SELECT false WHERE (SELECT count(*) FROM changed) <> (SELECT count(*) FROM req)",
        ),
        ("kSelectGcStateSql", f"SELECT gc_epoch, edges_checked FROM {gc_state_t} WHERE owner_ordinal = $1::int8"),
        (
            "kSelectGcStateForUpdateSql",
            f"SELECT gc_epoch, edges_checked FROM {gc_state_t} WHERE owner_ordinal = $1::int8 FOR UPDATE",
        ),
        (
            "kSetGcEdgesCheckedSql",
            f"UPDATE {gc_state_t} SET edges_checked = $2::int8 WHERE owner_ordinal = $1::int8",
        ),
        (
            "kBumpGcEpochSql",
            f"UPDATE {gc_state_t} SET gc_epoch = gc_epoch + 1 WHERE owner_ordinal = $1::int8 RETURNING gc_epoch",
        ),
        (
            "kSelectSegmentEdgesByOwnerSql",
            "SELECT src_stream_kind, src_subject_ordinal, src_sequence, "
            "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind "
            f"FROM {seg_edge_t} WHERE owner_ordinal = $1::int8 "
            "ORDER BY src_stream_kind ASC, src_subject_ordinal ASC, src_sequence ASC, "
            "dst_stream_kind ASC, dst_subject_ordinal ASC, dst_sequence ASC, edge_kind ASC",
        ),
        (
            "kDeleteOutgoingSegmentEdgesBySrcSql",
            f"DELETE FROM {seg_edge_t} WHERE owner_ordinal = $1::int8 AND src_stream_kind = $2::int8 "
            "AND src_subject_ordinal = $3::int8 AND src_sequence = $4::int8",
        ),
        (
            "kSelectOwnerRunSegmentsSql",
            f"SELECT run_ordinal, sequence, header, peers FROM {run_seg_t} "
            "WHERE owner_ordinal = $1::int8 ORDER BY run_ordinal ASC, sequence ASC",
        ),
        (
            "kSelectOwnerLineageSegmentsSql",
            f"SELECT lineage_ordinal, sequence, header, peers FROM {lineage_seg_t} "
            "WHERE owner_ordinal = $1::int8 ORDER BY lineage_ordinal ASC, sequence ASC",
        ),
        (
            "kSelectOwnerRelationSegmentsSql",
            f"SELECT parent_run_ordinal, sequence, header, peers FROM {relation_seg_t} "
            "WHERE owner_ordinal = $1::int8 ORDER BY parent_run_ordinal ASC, sequence ASC",
        ),
        (
            "kSelectOwnerRunRefsSql",
            "SELECT r.run_id, rr.run_ordinal, rr.sequence, rr.fence, rr.head_id, rr.lease_id, "
            "rr.lease_segment_sequence, rr.latest_command_sequence, rr.from_v2 "
            f"FROM {run_ref_t} rr "
            f"JOIN {run_t} r ON r.owner_ordinal = rr.owner_ordinal AND r.ordinal = rr.run_ordinal "
            "WHERE rr.owner_ordinal = $1::int8 ORDER BY rr.run_ordinal ASC",
        ),
        (
            "kSelectOwnerLineageRefsSql",
            "SELECT l.lineage_id, lr.lineage_ordinal, lr.sequence, lr.head_id, lr.from_v2 "
            f"FROM {lineage_ref_t} lr "
            f"JOIN {lineage_t} l ON l.owner_ordinal = lr.owner_ordinal AND l.ordinal = lr.lineage_ordinal "
            "WHERE lr.owner_ordinal = $1::int8 ORDER BY lr.lineage_ordinal ASC",
        ),
        (
            "kSelectOwnerRelationRefsSql",
            "SELECT r.run_id, rl.parent_run_ordinal, rl.sequence, rl.head_id, rl.from_v2 "
            f"FROM {relation_ref_t} rl "
            f"JOIN {run_t} r ON r.owner_ordinal = rl.owner_ordinal AND r.ordinal = rl.parent_run_ordinal "
            "WHERE rl.owner_ordinal = $1::int8 ORDER BY rl.parent_run_ordinal ASC",
        ),
        (
            "kSelectOwnerGenerationIndexesSql",
            "SELECT lineage_ordinal, generation_ordinal, lineage_segment_sequence, run_ordinal, run_segment_sequence "
            f"FROM {gen_idx_t} WHERE owner_ordinal = $1::int8",
        ),
        ("kSelectOwnerEffectIndexesSql", f"SELECT run_ordinal, sequence FROM {effect_idx_t} WHERE owner_ordinal = $1::int8"),
        ("kSelectOwnerCapsuleIndexesSql", f"SELECT run_ordinal, sequence FROM {capsule_idx_t} WHERE owner_ordinal = $1::int8"),
        ("kSelectOwnerSynthesisIndexesSql", f"SELECT run_ordinal, sequence FROM {synth_idx_t} WHERE owner_ordinal = $1::int8"),
        (
            "kSelectOwnerChildIndexesSql",
            f"SELECT parent_run_ordinal, child_run_ordinal, sequence FROM {child_idx_t} WHERE owner_ordinal = $1::int8",
        ),
        (
            "kSelectOwnerHasFromV2Sql",
            f"SELECT (EXISTS (SELECT 1 FROM {run_ref_t} WHERE owner_ordinal = $1::int8 AND from_v2 = 1) "
            f"OR EXISTS (SELECT 1 FROM {lineage_ref_t} WHERE owner_ordinal = $1::int8 AND from_v2 = 1) "
            f"OR EXISTS (SELECT 1 FROM {relation_ref_t} WHERE owner_ordinal = $1::int8 AND from_v2 = 1))",
        ),
        (
            "kDeleteOwnerRunEffectIndexesSql",
            f"DELETE FROM {effect_idx_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8",
        ),
        (
            "kDeleteOwnerRunCapsuleIndexesSql",
            f"DELETE FROM {capsule_idx_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8",
        ),
        (
            "kDeleteOwnerRunSynthesisIndexesSql",
            f"DELETE FROM {synth_idx_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8",
        ),
        ("kDeleteRunRefSql", f"DELETE FROM {run_ref_t} WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8"),
        (
            "kDeleteOwnerLineageGenerationsSql",
            f"DELETE FROM {gen_idx_t} WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8",
        ),
        ("kDeleteLineageRefSql", f"DELETE FROM {lineage_ref_t} WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8"),
        (
            "kDeleteOwnerParentChildIndexesSql",
            f"DELETE FROM {child_idx_t} WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8",
        ),
        (
            "kDeleteRelationRefSql",
            f"DELETE FROM {relation_ref_t} WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8",
        ),
        (
            "kDeleteRunSegmentGuardedSql",
            f"DELETE FROM {run_seg_t} "
            "WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND sequence = $3::int8 "
            f"AND EXISTS (SELECT 1 FROM {sh_tbl} sh WHERE sh.id = {row_id} AND sh.write_format = $5::int8) "
            f"AND EXISTS (SELECT 1 FROM {gc_state_t} gs WHERE gs.owner_ordinal = $1::int8 AND gs.gc_epoch = $4::int8 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_ref_t} rr2 WHERE rr2.owner_ordinal = $1::int8 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {lineage_ref_t} lr2 WHERE lr2.owner_ordinal = $1::int8 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {relation_ref_t} rl2 WHERE rl2.owner_ordinal = $1::int8 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_ref_t} rr WHERE rr.owner_ordinal = $1::int8 AND rr.run_ordinal = $2::int8 "
            "AND ($3::int8 <= rr.sequence OR rr.lease_segment_sequence = $3::int8 OR rr.latest_command_sequence = $3::int8)) "
            f"AND NOT EXISTS (SELECT 1 FROM {gen_idx_t} gi WHERE gi.owner_ordinal = $1::int8 AND gi.run_ordinal = $2::int8 AND gi.run_segment_sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {effect_idx_t} ei WHERE ei.owner_ordinal = $1::int8 AND ei.run_ordinal = $2::int8 AND ei.sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {capsule_idx_t} ci WHERE ci.owner_ordinal = $1::int8 AND ci.run_ordinal = $2::int8 AND ci.sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {synth_idx_t} si WHERE si.owner_ordinal = $1::int8 AND si.run_ordinal = $2::int8 AND si.sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {seg_edge_t} se WHERE se.owner_ordinal = $1::int8 AND se.dst_run_ordinal = $2::int8 AND se.dst_run_sequence = $3::int8)",
        ),
        (
            "kDeleteLineageSegmentGuardedSql",
            f"DELETE FROM {lineage_seg_t} "
            "WHERE owner_ordinal = $1::int8 AND lineage_ordinal = $2::int8 AND sequence = $3::int8 "
            f"AND EXISTS (SELECT 1 FROM {sh_tbl} sh WHERE sh.id = {row_id} AND sh.write_format = $5::int8) "
            f"AND EXISTS (SELECT 1 FROM {gc_state_t} gs WHERE gs.owner_ordinal = $1::int8 AND gs.gc_epoch = $4::int8 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_ref_t} rr2 WHERE rr2.owner_ordinal = $1::int8 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {lineage_ref_t} lr2 WHERE lr2.owner_ordinal = $1::int8 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {relation_ref_t} rl2 WHERE rl2.owner_ordinal = $1::int8 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {lineage_ref_t} lr WHERE lr.owner_ordinal = $1::int8 AND lr.lineage_ordinal = $2::int8 AND $3::int8 <= lr.sequence) "
            f"AND NOT EXISTS (SELECT 1 FROM {gen_idx_t} gi WHERE gi.owner_ordinal = $1::int8 AND gi.lineage_ordinal = $2::int8 AND gi.lineage_segment_sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {seg_edge_t} se WHERE se.owner_ordinal = $1::int8 AND se.dst_lineage_ordinal = $2::int8 AND se.dst_lineage_sequence = $3::int8)",
        ),
        (
            "kDeleteRelationSegmentGuardedSql",
            f"DELETE FROM {relation_seg_t} "
            "WHERE owner_ordinal = $1::int8 AND parent_run_ordinal = $2::int8 AND sequence = $3::int8 "
            f"AND EXISTS (SELECT 1 FROM {sh_tbl} sh WHERE sh.id = {row_id} AND sh.write_format = $5::int8) "
            f"AND EXISTS (SELECT 1 FROM {gc_state_t} gs WHERE gs.owner_ordinal = $1::int8 AND gs.gc_epoch = $4::int8 AND gs.edges_checked = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {run_ref_t} rr2 WHERE rr2.owner_ordinal = $1::int8 AND rr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {lineage_ref_t} lr2 WHERE lr2.owner_ordinal = $1::int8 AND lr2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {relation_ref_t} rl2 WHERE rl2.owner_ordinal = $1::int8 AND rl2.from_v2 = 1) "
            f"AND NOT EXISTS (SELECT 1 FROM {relation_ref_t} rl WHERE rl.owner_ordinal = $1::int8 AND rl.parent_run_ordinal = $2::int8 AND $3::int8 <= rl.sequence) "
            f"AND NOT EXISTS (SELECT 1 FROM {child_idx_t} ci WHERE ci.owner_ordinal = $1::int8 AND ci.parent_run_ordinal = $2::int8 AND ci.sequence = $3::int8) "
            f"AND NOT EXISTS (SELECT 1 FROM {seg_edge_t} se WHERE se.owner_ordinal = $1::int8 AND se.dst_relation_parent_ordinal = $2::int8 AND se.dst_relation_sequence = $3::int8)",
        ),
    ])

    mig_state_t = _sql_table(data, "migration_state")

    v3_sql.extend([
        (
            "kSelectMigrationStateSql",
            "SELECT status, pass_count, reencoded_runs, reencoded_lineages, reencoded_relations, "
            f"skipped_live, skipped_seeded, detail FROM {mig_state_t} WHERE owner_scope = $1::text AND migration_name = $2::text",
        ),
        (
            "kUpsertMigrationStateSql",
            f"INSERT INTO {mig_state_t}(owner_scope, migration_name, status, pass_count, reencoded_runs, "
            "reencoded_lineages, reencoded_relations, skipped_live, skipped_seeded, detail) "
            "VALUES($1::text, $2::text, $3::int8, $4::int8, $5::int8, $6::int8, $7::int8, $8::int8, $9::int8, $10::text) "
            "ON CONFLICT (owner_scope, migration_name) DO UPDATE SET status = EXCLUDED.status, pass_count = EXCLUDED.pass_count, "
            "reencoded_runs = EXCLUDED.reencoded_runs, reencoded_lineages = EXCLUDED.reencoded_lineages, "
            "reencoded_relations = EXCLUDED.reencoded_relations, skipped_live = EXCLUDED.skipped_live, "
            "skipped_seeded = EXCLUDED.skipped_seeded, detail = EXCLUDED.detail",
        ),
        (
            "kSelectHasAnyReencodedStreamSql",
            f"SELECT EXISTS (SELECT 1 FROM {reenc_t} LIMIT 1)",
        ),
        (
            "kSelectReencodedStreamSql",
            f"SELECT head_sequence, initial_sequence FROM {reenc_t} "
            "WHERE owner_ordinal = $1::int8 AND stream_kind = $2::int8 AND subject_ordinal = $3::int8",
        ),
        ("kInsertReencodedStreamSql", _insert_sql("reencoded_stream")),
        (
            "kDeleteReencodedStreamSql",
            f"DELETE FROM {reenc_t} WHERE owner_ordinal = $1::int8 AND stream_kind = $2::int8 AND subject_ordinal = $3::int8",
        ),
    ])

    legacy_prefix = data["legacy_table_prefix"]
    legacy_tables = set(data.get("legacy_v2_tables", []))
    if legacy_tables:
        v2_run_tbl = f"{legacy_prefix}program_transition_run_heads_v2"
        v2_lin_tbl = f"{legacy_prefix}program_run_lineage_heads_v1"
        v2_rel_tbl = f"{legacy_prefix}program_child_relation_heads_v1"
        required_v2_routing = {v2_run_tbl, v2_lin_tbl, v2_rel_tbl}
        if not required_v2_routing.issubset(legacy_tables):
            missing_v2 = sorted(required_v2_routing - legacy_tables)
            raise ValueError(f"Missing required legacy_v2_tables entries for routing: {missing_v2}")
        v3_sql.extend([
            (
                "kSelectV2RunHeadExistsSql",
                f"SELECT 1 FROM {v2_run_tbl} WHERE owner_scope = $1::text AND run_id = $2::text",
            ),
            (
                "kSelectV2LineageHeadExistsSql",
                f"SELECT 1 FROM {v2_lin_tbl} WHERE owner_scope = $1::text AND lineage_id = $2::text",
            ),
            (
                "kSelectV2RelationHeadExistsSql",
                f"SELECT 1 FROM {v2_rel_tbl} WHERE owner_scope = $1::text AND parent_run_id = $2::text",
            ),
            (
                "kSelectV2HeadTablesPresenceSql",
                "SELECT "
                "EXISTS (SELECT 1 FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                f"WHERE n.nspname = current_schema() AND c.relkind IN ('r', 'p') AND c.relname = '{v2_run_tbl}'), "
                "EXISTS (SELECT 1 FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                f"WHERE n.nspname = current_schema() AND c.relkind IN ('r', 'p') AND c.relname = '{v2_lin_tbl}'), "
                "EXISTS (SELECT 1 FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                f"WHERE n.nspname = current_schema() AND c.relkind IN ('r', 'p') AND c.relname = '{v2_rel_tbl}')",
            ),
            ("kSelectAnyV2RunHeadSql", f"SELECT EXISTS (SELECT 1 FROM {v2_run_tbl})"),
            ("kSelectAnyV2LineageHeadSql", f"SELECT EXISTS (SELECT 1 FROM {v2_lin_tbl})"),
            ("kSelectAnyV2RelationHeadSql", f"SELECT EXISTS (SELECT 1 FROM {v2_rel_tbl})"),
            # Which layouts hold a stream: the older layout's head row, the binary layout's ref, and whether that
            # ref was seeded from v2, in one statement.
            (
                "kSelectRunStreamPresenceSql",
                f"SELECT EXISTS (SELECT 1 FROM {v2_run_tbl} WHERE owner_scope = $1::text AND run_id = $2::text), "
                "rr.run_ordinal IS NOT NULL, "
                "COALESCE(rr.from_v2 = 1, false) "
                f"FROM (SELECT $1::text AS owner_scope) k "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = k.owner_scope "
                f"LEFT JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
                f"LEFT JOIN {run_ref_t} rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal",
            ),
            (
                "kSelectLineageStreamPresenceSql",
                f"SELECT EXISTS (SELECT 1 FROM {v2_lin_tbl} WHERE owner_scope = $1::text AND lineage_id = $2::text), "
                "lr.lineage_ordinal IS NOT NULL, "
                "COALESCE(lr.from_v2 = 1, false) "
                f"FROM (SELECT $1::text AS owner_scope) k "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = k.owner_scope "
                f"LEFT JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = $2::text "
                f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal",
            ),
            (
                "kSelectRelationStreamPresenceSql",
                f"SELECT EXISTS (SELECT 1 FROM {v2_rel_tbl} WHERE owner_scope = $1::text AND parent_run_id = $2::text), "
                "rl.parent_run_ordinal IS NOT NULL, "
                "COALESCE(rl.from_v2 = 1, false) "
                f"FROM (SELECT $1::text AS owner_scope) k "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = k.owner_scope "
                f"LEFT JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
                f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal",
            ),
            (
                "kLockV2RunHeadSql",
                f"UPDATE {v2_run_tbl} SET run_id = run_id WHERE owner_scope = $1::text AND run_id = $2::text",
            ),
            (
                "kLockV2LineageHeadSql",
                f"UPDATE {v2_lin_tbl} SET lineage_id = lineage_id WHERE owner_scope = $1::text AND lineage_id = $2::text",
            ),
            (
                "kLockV2RelationHeadSql",
                f"UPDATE {v2_rel_tbl} SET parent_run_id = parent_run_id WHERE owner_scope = $1::text AND parent_run_id = $2::text",
            ),
            (
                "kShareLockV2RunHeadSql",
                f"SELECT 1 FROM {v2_run_tbl} WHERE owner_scope = $1::text AND run_id = $2::text FOR SHARE",
            ),
            (
                "kShareLockV2RelationHeadSql",
                f"SELECT 1 FROM {v2_rel_tbl} WHERE owner_scope = $1::text AND parent_run_id = $2::text FOR SHARE",
            ),
        ])
        # The owner scope's lock: a session hold taken before the write's transaction begins (so that the transaction's
        # snapshot is taken after it is granted), the transaction hold taken inside it, and the session hold released.
        # The key is the one the older layout's writers take inside their transactions.
        owner_key = "hashtextextended($1::text, 0)"
        v3_sql.extend([
            ("kLockOwnerSessionSql", f"SELECT pg_advisory_lock({owner_key})"),
            ("kLockOwnerTransactionSql", f"SELECT pg_advisory_xact_lock({owner_key})"),
            ("kLockOwnerSharedTransactionSql", f"SELECT pg_advisory_xact_lock_shared({owner_key})"),
            ("kUnlockOwnerSessionSql", f"SELECT pg_advisory_unlock({owner_key})"),
            # The write's transaction id, read in its first batch, and the status of that transaction after its
            # COMMIT answer was lost: committed, aborted, in progress, or NULL when the server no longer knows it.
            ("kSelectCurrentXactIdSql", "SELECT pg_current_xact_id()::text"),
            ("kSelectXactStatusSql", "SELECT pg_xact_status($1::xid8)"),
            (
                "kSelectSessionActivitySql",
                "SELECT state, wait_event_type, wait_event, backend_xid::text "
                "FROM pg_stat_activity WHERE pid = $1::int4 AND backend_start = $2::timestamptz",
            ),
            # Ends a session after a lost COMMIT answer unless, in this statement's own view, a synchronous standby is
            # configured or the session waits for one to acknowledge its COMMIT ($3: the caller treats it as waiting).
            # Answers whether it was seen waiting and whether it was ended; no row when the session is gone.
            (
                "kEndSessionUnlessItWaitsForStandbySql",
                "SELECT w.waits, CASE WHEN w.waits THEN false ELSE pg_terminate_backend(w.pid) END FROM ("
                "SELECT pid, ($3::bool OR current_setting('synchronous_standby_names') <> '' "
                "OR (wait_event_type IS NOT DISTINCT FROM 'IPC' AND wait_event IS NOT DISTINCT FROM 'SyncRep')) AS waits "
                "FROM pg_stat_activity WHERE pid = $1::int4 AND backend_start = $2::timestamptz) w",
            ),
            # Bounds the lock waits of the transaction it runs in ($1: a duration the server reads, as '30000ms').
            ("kSetLocalLockTimeoutSql", "SELECT set_config('lock_timeout', $1::text, true)"),
        ])
        # The seed of a write: for one stream, by id, its owner, its entity ordinal(s), its ref, whether the older
        # layout holds it, and the segments of its head frame and its first v3 segment ($3: the longest restart frame of
        # the profiles the codec holds). One row per segment; one row of NULL segment columns when none is read.
        # For unseeded streams (from_v2 = 0), first_sequence comes from reencoded_stream (initial_sequence / head_sequence)
        # when present, else 1; for seeded streams (from_v2 = 1), MIN(sequence).
        def _first_seq_lateral(ref_alias: str, subj_col: str, seg_table: str, stream_code: int | None = None) -> str:
            if stream_code is not None:
                unseeded_first = (
                    f"COALESCE((SELECT COALESCE(rs_f.initial_sequence, rs_f.head_sequence) "
                    f"FROM {reenc_t} rs_f WHERE rs_f.owner_ordinal = {ref_alias}.owner_ordinal "
                    f"AND rs_f.stream_kind = {stream_code} AND rs_f.subject_ordinal = {ref_alias}.{subj_col}), 1::int8)"
                )
            else:
                unseeded_first = "1::int8"
            return (
                "LEFT JOIN LATERAL ("
                f"SELECT CASE WHEN {ref_alias}.from_v2 = 0 THEN {unseeded_first} "
                f"ELSE (SELECT MIN(f.sequence) FROM {seg_table} f "
                f"WHERE f.owner_ordinal = {ref_alias}.owner_ordinal "
                f"AND f.{subj_col} = {ref_alias}.{subj_col}) END AS first_sequence"
                f") fs ON {ref_alias}.{subj_col} IS NOT NULL "
            )

        def _read_first_seq_lateral(ref_alias: str, subj_col: str, seg_table: str, stream_code: int) -> str:
            return (
                f"LEFT JOIN {reenc_t} rs ON rs.owner_ordinal = {ref_alias}.owner_ordinal "
                f"AND rs.stream_kind = {stream_code} AND rs.subject_ordinal = {ref_alias}.{subj_col} "
                "LEFT JOIN LATERAL ("
                f"SELECT CASE WHEN {ref_alias}.from_v2 = 0 THEN COALESCE(rs.initial_sequence, rs.head_sequence, 1::int8) "
                f"ELSE (SELECT MIN(f.sequence) FROM {seg_table} f "
                f"WHERE f.owner_ordinal = {ref_alias}.owner_ordinal "
                f"AND f.{subj_col} = {ref_alias}.{subj_col}) END AS first_sequence"
                f") fs ON {ref_alias}.{subj_col} IS NOT NULL "
            )

        # The window of a frame that ends at the segment {seq}: that segment, the ones before it within {k} segments,
        # and the stream's first v3 segment. The seeds end it at the stream's ref; the reads end it where they read.
        frame_at = "AND s.sequence <= {seq} AND (s.sequence = fs.first_sequence OR s.sequence > {seq} - {k}::int8)"
        frame = frame_at.format(seq="{ref}.sequence", k="$3")
        # A run's seed also reads the frames of the segments its ref names besides the head: its latest command and its
        # lease.
        run_windows = (
            "({seq} = fs.first_sequence OR ({seq} > rr.sequence - $3::int8 AND {seq} <= rr.sequence) "
            "OR ({seq} > rr.latest_command_sequence - $3::int8 AND {seq} <= rr.latest_command_sequence) "
            "OR ({seq} > rr.lease_segment_sequence - $3::int8 AND {seq} <= rr.lease_segment_sequence))"
        )
        seed_from = f"FROM (SELECT $1::text AS owner_scope) k LEFT JOIN {owner_t} o ON o.owner_scope = k.owner_scope "
        # The columns and joins a run's seed and a run's read share (a read adds the id of the run's lineage, then
        # fs.first_sequence as trailing column).
        def _run_columns(id_expr: str) -> str:
            return (
                "o.ordinal, r.ordinal, r.lineage_ordinal, rr.sequence, rr.fence, rr.head_id, rr.lease_id, "
                "rr.lease_segment_sequence, rr.latest_command_sequence, rr.from_v2, "
                f"EXISTS (SELECT 1 FROM {v2_run_tbl} WHERE owner_scope = $1::text AND run_id = {id_expr}), "
                "s.sequence, s.header, s.body, s.peers"
            )

        def _run_ref_joins(id_expr: str) -> str:
            return (
                f"LEFT JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = {id_expr} "
                f"LEFT JOIN {run_ref_t} rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal "
                + _read_first_seq_lateral("rr", "run_ordinal", run_seg_t, run_code)
            )

        run_columns = _run_columns("$2::text")
        run_ref_joins = _run_ref_joins("$2::text")
        read_run_ref_joins = run_ref_joins

        def _peer_prefetch_lateral(
            src_kind_code: int, src_subj_expr: str, frame_param: str, target_cond: str,
            skip_runs_param: str | None = None, skip_lineages_param: str | None = None,
            include_reencoded_lineage_head: bool = False
        ) -> str:
            skip_filter = ""
            if skip_runs_param is not None:
                skip_filter += (
                    f" AND NOT (e.dst_stream_kind = {run_code} AND e.dst_subject_ordinal = ANY({skip_runs_param}::int8[]) "
                    f"AND EXISTS (SELECT 1 FROM {run_ref_t} rr_skip WHERE rr_skip.owner_ordinal = e.owner_ordinal "
                    f"AND rr_skip.run_ordinal = e.dst_subject_ordinal "
                    f"AND (e.dst_sequence = rr_skip.sequence "
                    f"OR (rr_skip.from_v2 = 0 AND rr_skip.sequence <= {frame_param}::int8 + 1 AND e.dst_sequence <= rr_skip.sequence))))"
                )
            if skip_lineages_param is not None:
                skip_filter += (
                    f" AND NOT (e.dst_stream_kind = {lin_code} AND e.dst_subject_ordinal = ANY({skip_lineages_param}::int8[]) "
                    f"AND EXISTS (SELECT 1 FROM {lineage_ref_t} lr_skip WHERE lr_skip.owner_ordinal = e.owner_ordinal "
                    f"AND lr_skip.lineage_ordinal = e.dst_subject_ordinal "
                    f"AND (e.dst_sequence = lr_skip.sequence "
                    f"OR (lr_skip.from_v2 = 0 AND lr_skip.sequence <= {frame_param}::int8 + 1 AND e.dst_sequence <= lr_skip.sequence))))"
                )
            if include_reencoded_lineage_head:
                lin_targets_cte = (
                    "), lin_targets AS ("
                    f"SELECT dst_subject_ordinal AS lineage_ordinal, dst_sequence AS target_sequence "
                    f"FROM peer_edges WHERE dst_stream_kind = {lin_code} "
                    "UNION "
                    "SELECT plr.lineage_ordinal, plr.sequence AS target_sequence "
                    "FROM peer_lin_fs plr "
                    "WHERE rs.head_sequence IS NOT NULL AND s.sequence = rs.head_sequence "
                    "AND r.lineage_ordinal = plr.lineage_ordinal "
                    "UNION "
                    "SELECT gi.lineage_ordinal, gi.lineage_segment_sequence AS target_sequence "
                    "FROM peer_lin_fs plr "
                    f"JOIN {gen_idx_t} gi ON gi.owner_ordinal = plr.owner_ordinal AND gi.lineage_ordinal = plr.lineage_ordinal "
                    "WHERE rs.head_sequence IS NOT NULL AND s.sequence = rs.head_sequence "
                    "AND r.lineage_ordinal = plr.lineage_ordinal "
                    "AND (gi.run_ordinal = r.ordinal OR gi.generation_ordinal = ("
                    f"SELECT gi0.generation_ordinal + 1 FROM {gen_idx_t} gi0 "
                    "WHERE gi0.owner_ordinal = plr.owner_ordinal AND gi0.lineage_ordinal = plr.lineage_ordinal "
                    "AND gi0.run_ordinal = r.ordinal LIMIT 1))"
                )
                lin_seg_select = (
                    f"SELECT DISTINCT 'S|{lin_code}|' || pseg.lineage_ordinal || '|' || pseg.sequence || '|' || COALESCE(pseg.generation_ordinal::text, '-') || '|' || encode(pseg.header, 'hex') || '|' || encode(pseg.body, 'hex') || '|' || COALESCE(encode(pseg.peers, 'hex'), '-') AS line "
                    f"FROM lin_targets lt JOIN peer_lin_fs plr ON plr.lineage_ordinal = lt.lineage_ordinal "
                    f"JOIN {lineage_seg_t} pseg ON pseg.owner_ordinal = plr.owner_ordinal AND pseg.lineage_ordinal = plr.lineage_ordinal "
                    f"AND pseg.sequence <= lt.target_sequence AND (pseg.sequence = plr.first_sequence OR pseg.sequence > lt.target_sequence - {frame_param}::int8)"
                )
            else:
                lin_targets_cte = ""
                lin_seg_select = (
                    f"SELECT DISTINCT 'S|{lin_code}|' || pseg.lineage_ordinal || '|' || pseg.sequence || '|' || COALESCE(pseg.generation_ordinal::text, '-') || '|' || encode(pseg.header, 'hex') || '|' || encode(pseg.body, 'hex') || '|' || COALESCE(encode(pseg.peers, 'hex'), '-') AS line "
                    f"FROM peer_edges pe JOIN peer_lin_fs plr ON pe.dst_stream_kind = {lin_code} AND plr.lineage_ordinal = pe.dst_subject_ordinal "
                    f"JOIN {lineage_seg_t} pseg ON pseg.owner_ordinal = plr.owner_ordinal AND pseg.lineage_ordinal = plr.lineage_ordinal "
                    f"AND pseg.sequence <= pe.dst_sequence AND (pseg.sequence = plr.first_sequence OR pseg.sequence > pe.dst_sequence - {frame_param}::int8)"
                )
            return (
                "LEFT JOIN LATERAL ("
                "WITH peer_edges AS ("
                "SELECT DISTINCT e.dst_stream_kind, e.dst_subject_ordinal, e.dst_sequence "
                f"FROM {seg_edge_t} e "
                "WHERE s.sequence IS NOT NULL AND s.peers IS NOT NULL "
                f"AND ({target_cond}) "
                "AND e.owner_ordinal = s.owner_ordinal "
                f"AND e.src_stream_kind = {src_kind_code} "
                f"AND e.src_subject_ordinal = {src_subj_expr} "
                "AND e.src_sequence = s.sequence "
                "AND e.edge_kind = 2"
                f"{skip_filter}"
                "), peer_streams AS ("
                "SELECT DISTINCT dst_stream_kind, dst_subject_ordinal FROM peer_edges"
                "), peer_run_fs AS ("
                "SELECT prr.owner_ordinal, prr.run_ordinal, "
                "CASE WHEN prr.from_v2 = 0 THEN COALESCE(prs.initial_sequence, prs.head_sequence, 1::int8) ELSE COALESCE(("
                f"SELECT MIN(f.sequence) FROM {run_seg_t} f "
                "WHERE f.owner_ordinal = prr.owner_ordinal AND f.run_ordinal = prr.run_ordinal"
                "), 1::int8) END AS first_sequence, "
                "prr.sequence, prr.fence, prr.head_id, prr.lease_id, "
                "prr.lease_segment_sequence, prr.latest_command_sequence, prr.from_v2 "
                "FROM peer_streams ps "
                f"JOIN {run_ref_t} prr ON ps.dst_stream_kind = {run_code} "
                "AND prr.owner_ordinal = s.owner_ordinal AND prr.run_ordinal = ps.dst_subject_ordinal "
                f"LEFT JOIN {reenc_t} prs ON prs.owner_ordinal = prr.owner_ordinal "
                f"AND prs.stream_kind = {run_code} AND prs.subject_ordinal = prr.run_ordinal"
                "), peer_rel_fs AS ("
                "SELECT prl.owner_ordinal, prl.parent_run_ordinal, "
                "CASE WHEN prl.from_v2 = 0 THEN COALESCE(prs.initial_sequence, prs.head_sequence, 1::int8) ELSE COALESCE(("
                f"SELECT MIN(f.sequence) FROM {relation_seg_t} f "
                "WHERE f.owner_ordinal = prl.owner_ordinal AND f.parent_run_ordinal = prl.parent_run_ordinal"
                "), 1::int8) END AS first_sequence, "
                "prl.sequence, prl.head_id, prl.from_v2 "
                "FROM peer_streams ps "
                f"JOIN {relation_ref_t} prl ON ps.dst_stream_kind = {rel_code} "
                "AND prl.owner_ordinal = s.owner_ordinal AND prl.parent_run_ordinal = ps.dst_subject_ordinal "
                f"LEFT JOIN {reenc_t} prs ON prs.owner_ordinal = prl.owner_ordinal "
                f"AND prs.stream_kind = {rel_code} AND prs.subject_ordinal = prl.parent_run_ordinal"
                "), peer_lin_fs AS ("
                "SELECT plr.owner_ordinal, plr.lineage_ordinal, "
                "CASE WHEN plr.from_v2 = 0 THEN 1::int8 ELSE COALESCE(("
                f"SELECT MIN(f.sequence) FROM {lineage_seg_t} f "
                "WHERE f.owner_ordinal = plr.owner_ordinal AND f.lineage_ordinal = plr.lineage_ordinal"
                "), 1::int8) END AS first_sequence, "
                "plr.sequence, plr.head_id, plr.from_v2 "
                "FROM peer_streams ps "
                f"JOIN {lineage_ref_t} plr ON ps.dst_stream_kind = {lin_code} "
                "AND plr.owner_ordinal = s.owner_ordinal AND plr.lineage_ordinal = ps.dst_subject_ordinal"
                f"{lin_targets_cte}"
                ") "
                "SELECT string_agg(line, E'\\n') AS peer_bundle FROM ("
                f"SELECT 'R|{run_code}|' || prr.run_ordinal || '|' || prr.first_sequence || '|' || prr.sequence || '|' || prr.fence || '|' || encode(convert_to(prr.head_id, 'UTF8'), 'hex') || '|' || COALESCE(encode(convert_to(prr.lease_id, 'UTF8'), 'hex'), '-') || '|' || COALESCE(prr.lease_segment_sequence::text, '-') || '|' || COALESCE(prr.latest_command_sequence::text, '-') || '|' || prr.from_v2 AS line FROM peer_run_fs prr "
                "UNION ALL "
                f"SELECT 'R|{rel_code}|' || prl.parent_run_ordinal || '|' || prl.first_sequence || '|' || prl.sequence || '|' || encode(convert_to(prl.head_id, 'UTF8'), 'hex') || '|' || prl.from_v2 AS line FROM peer_rel_fs prl "
                "UNION ALL "
                f"SELECT 'R|{lin_code}|' || plr.lineage_ordinal || '|' || plr.first_sequence || '|' || plr.sequence || '|' || encode(convert_to(plr.head_id, 'UTF8'), 'hex') || '|' || plr.from_v2 AS line FROM peer_lin_fs plr "
                "UNION ALL "
                f"SELECT DISTINCT 'S|{run_code}|' || pseg.run_ordinal || '|' || pseg.sequence || '|-|' || encode(pseg.header, 'hex') || '|' || encode(pseg.body, 'hex') || '|' || COALESCE(encode(pseg.peers, 'hex'), '-') AS line "
                f"FROM peer_edges pe JOIN peer_run_fs prr ON pe.dst_stream_kind = {run_code} AND prr.run_ordinal = pe.dst_subject_ordinal "
                f"JOIN {run_seg_t} pseg ON pseg.owner_ordinal = prr.owner_ordinal AND pseg.run_ordinal = prr.run_ordinal "
                f"AND pseg.sequence <= pe.dst_sequence AND (pseg.sequence = prr.first_sequence OR pseg.sequence > pe.dst_sequence - {frame_param}::int8) "
                "UNION ALL "
                f"SELECT DISTINCT 'S|{rel_code}|' || pseg.parent_run_ordinal || '|' || pseg.sequence || '|' || COALESCE(pseg.child_run_ordinal::text, '-') || '|' || encode(pseg.header, 'hex') || '|' || encode(pseg.body, 'hex') || '|' || COALESCE(encode(pseg.peers, 'hex'), '-') AS line "
                f"FROM peer_edges pe JOIN peer_rel_fs prl ON pe.dst_stream_kind = {rel_code} AND prl.parent_run_ordinal = pe.dst_subject_ordinal "
                f"JOIN {relation_seg_t} pseg ON pseg.owner_ordinal = prl.owner_ordinal AND pseg.parent_run_ordinal = prl.parent_run_ordinal "
                f"AND pseg.sequence <= pe.dst_sequence AND (pseg.sequence = prl.first_sequence OR pseg.sequence > pe.dst_sequence - {frame_param}::int8) "
                "UNION ALL "
                f"{lin_seg_select}"
                ") entries) pb ON TRUE "
            )

        run_target_cond = (
            "s.sequence = rr.sequence "
            "OR (rr.lease_segment_sequence IS NOT NULL AND s.sequence = rr.lease_segment_sequence) "
            "OR (rr.latest_command_sequence IS NOT NULL AND s.sequence = rr.latest_command_sequence)"
        )
        run_peer_lateral_read = _peer_prefetch_lateral(
            run_code, "s.run_ordinal", "$3", run_target_cond, include_reencoded_lineage_head=True
        )
        run_peer_lateral_seed = _peer_prefetch_lateral(
            run_code, "s.run_ordinal", "$3", run_target_cond, skip_lineages_param="$4",
            include_reencoded_lineage_head=True
        )
        lin_seed_peer_lateral = _peer_prefetch_lateral(lin_code, "s.lineage_ordinal", "$3", "s.sequence = lr.sequence")
        lin_gen_peer_lateral = _peer_prefetch_lateral(
            lin_code, "s.lineage_ordinal", "$4", "s.sequence = g.lineage_segment_sequence"
        )
        rel_head_peer_lateral_read = _peer_prefetch_lateral(
            rel_code, "s.parent_run_ordinal", "$3", "s.sequence = rl.sequence"
        )
        rel_head_peer_lateral_seed = _peer_prefetch_lateral(
            rel_code, "s.parent_run_ordinal", "$3", "s.sequence = rl.sequence",
            skip_runs_param="$4", skip_lineages_param="$5"
        )
        rel_row_peer_lateral = _peer_prefetch_lateral(rel_code, "s.parent_run_ordinal", "$4", "s.sequence = ci.sequence")

        run_segments_join = (
            f"LEFT JOIN {run_seg_t} s ON s.owner_ordinal = rr.owner_ordinal AND s.run_ordinal = rr.run_ordinal "
            "AND " + run_windows.format(seq="s.sequence") + " "
        )
        run_segments_read = run_segments_join + run_peer_lateral_read + "ORDER BY s.sequence ASC"
        run_segments_seed = run_segments_join + run_peer_lateral_seed + "ORDER BY s.sequence ASC"
        # The columns of a relation set's seed and of its reads: the parent, its ref, whether the older layout holds it,
        # and per relation segment its child and whether the child index holds the row the segment names.
        def _relation_columns(id_expr: str) -> str:
            return (
                "o.ordinal, r.ordinal, rl.sequence, rl.head_id, rl.from_v2, "
                f"EXISTS (SELECT 1 FROM {v2_rel_tbl} WHERE owner_scope = $1::text AND parent_run_id = {id_expr}), "
                "s.sequence, s.child_run_ordinal, s.header, s.body, s.peers, "
                f"EXISTS (SELECT 1 FROM {child_idx_t} c WHERE c.owner_ordinal = s.owner_ordinal "
                "AND c.parent_run_ordinal = s.parent_run_ordinal AND c.child_run_ordinal = s.child_run_ordinal "
                "AND c.sequence = s.sequence)"
            )

        def _relation_ref_joins(id_expr: str) -> str:
            return (
                f"LEFT JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = {id_expr} "
                f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = r.owner_ordinal AND rl.parent_run_ordinal = r.ordinal "
                + _read_first_seq_lateral("rl", "parent_run_ordinal", relation_seg_t, rel_code)
            )

        reencoded_children_lateral = (
            "LEFT JOIN LATERAL ("
            "SELECT string_agg("
            "cx.child_run_ordinal::text || '|' || COALESCE(encode(convert_to(rch.run_id, 'UTF8'), 'hex'), '-'), "
            "E'\\n' ORDER BY cx.child_run_ordinal ASC) AS reencoded_children_bundle "
            f"FROM {child_idx_t} cx "
            f"LEFT JOIN {run_t} rch ON rch.owner_ordinal = cx.owner_ordinal AND rch.ordinal = cx.child_run_ordinal "
            "WHERE s.sequence IS NOT NULL "
            "AND s.child_run_ordinal IS NULL "
            "AND rs.head_sequence IS NOT NULL "
            "AND s.sequence = rs.head_sequence "
            "AND cx.owner_ordinal = s.owner_ordinal "
            "AND cx.parent_run_ordinal = s.parent_run_ordinal "
            "AND cx.sequence = s.sequence"
            ") rcb ON TRUE "
        )

        relation_columns = _relation_columns("$2::text")
        relation_ref_joins = _relation_ref_joins("$2::text")
        read_relation_ref_joins = relation_ref_joins
        relation_head_segments = (
            f"LEFT JOIN {relation_seg_t} s ON s.owner_ordinal = rl.owner_ordinal "
            "AND s.parent_run_ordinal = rl.parent_run_ordinal " + frame.format(ref="rl")
        )
        # The columns of a lineage's seed and of its generation's read.
        def _lineage_columns(id_expr: str) -> str:
            return (
                f"o.ordinal, l.ordinal, {id_expr}, lr.sequence, lr.head_id, lr.from_v2, "
                f"EXISTS (SELECT 1 FROM {v2_lin_tbl} WHERE owner_scope = $1::text AND lineage_id = {id_expr}), "
                "s.sequence, s.generation_ordinal, s.header, s.body, s.peers"
            )

        def _lineage_ref_joins(id_expr: str) -> str:
            return (
                f"LEFT JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = {id_expr} "
                f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal "
                + _first_seq_lateral("lr", "lineage_ordinal", lineage_seg_t)
            )

        lineage_columns = _lineage_columns("$2::text")
        lineage_ref_joins = _lineage_ref_joins("$2::text")
        # The columns of a lineage's generation list.
        generation_columns = "g.generation_ordinal, g.lineage_segment_sequence, g.run_ordinal, g.run_segment_sequence"
        # A run's owner and run ordinals, one row read by the run's id ($1: the owner scope, $2: the run id).
        run_key = (
            f"(SELECT r.owner_ordinal, r.ordinal FROM {owner_t} o JOIN {run_t} r ON r.owner_ordinal = o.ordinal "
            "AND r.run_id = $2::text WHERE o.owner_scope = $1::text)"
        )
        run_idx_first_lateral = (
            "CROSS JOIN LATERAL ("
            "SELECT CASE WHEN rr.from_v2 = 0 THEN COALESCE(("
            f"SELECT COALESCE(rs_f.initial_sequence, rs_f.head_sequence) FROM {reenc_t} rs_f "
            f"WHERE rs_f.owner_ordinal = rr.owner_ordinal AND rs_f.stream_kind = {run_code} "
            "AND rs_f.subject_ordinal = rr.run_ordinal), 1::int8) "
            f"ELSE (SELECT MIN(f.sequence) FROM {run_seg_t} f "
            "WHERE f.owner_ordinal = rr.owner_ordinal AND f.run_ordinal = rr.run_ordinal) END AS first_sequence"
            ") fs "
        )
        v3_sql.extend([
            (
                "kSeedRunSql",
                "SELECT " + run_columns + ", fs.first_sequence, pb.peer_bundle, rs.head_sequence, rs.initial_sequence "
                + seed_from + run_ref_joins + run_segments_seed,
            ),
            (
                "kSeedRunsBatchSql",
                "SELECT " + _run_columns("req.run_id") + ", fs.first_sequence, pb.peer_bundle, req.run_id, rs.head_sequence, rs.initial_sequence "
                f"FROM unnest($2::text[]) WITH ORDINALITY AS req(run_id, req_ord) "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = $1::text "
                + _run_ref_joins("req.run_id") + run_segments_join + run_peer_lateral_seed +
                "ORDER BY req.req_ord ASC, s.sequence ASC",
            ),
            (
                # the effect and synthesis index rows of the segments a run's seed reads (0: effect, 1: synthesis): the
                # run's owner and run ordinals are one row that a subquery reads once by the run's id, and the run's ref
                # and the index rows are read by their keys with them. (Joined by the run's id, the tables can be planned
                # as a read of every ref of the owner scope with a look-up of the index rows per ref.)
                "kSeedRunIndexRowsSql",
                "SELECT 0::int8, e.digest, e.sequence "
                f"FROM {run_ref_t} rr " + run_idx_first_lateral +
                f"JOIN {effect_idx_t} e ON e.owner_ordinal = rr.owner_ordinal "
                "AND e.run_ordinal = rr.run_ordinal AND " + run_windows.format(seq="e.sequence") + " "
                "WHERE (rr.owner_ordinal, rr.run_ordinal) = " + run_key + " "
                "UNION ALL SELECT 1::int8, y.digest, y.sequence "
                f"FROM {run_ref_t} rr " + run_idx_first_lateral +
                f"JOIN {synth_idx_t} y ON y.owner_ordinal = rr.owner_ordinal "
                "AND y.run_ordinal = rr.run_ordinal AND " + run_windows.format(seq="y.sequence") + " "
                "WHERE (rr.owner_ordinal, rr.run_ordinal) = " + run_key,
            ),
            (
                "kSeedRunIndexRowsBatchSql",
                f"WITH req_runs AS (SELECT r.owner_ordinal, r.ordinal, r.run_id FROM {owner_t} o "
                f"JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = ANY($2::text[]) "
                "WHERE o.owner_scope = $1::text) "
                "SELECT rr_id.run_id, 0::int8, e.digest, e.sequence "
                f"FROM req_runs rr_id JOIN {run_ref_t} rr ON rr.owner_ordinal = rr_id.owner_ordinal "
                "AND rr.run_ordinal = rr_id.ordinal " + run_idx_first_lateral +
                f"JOIN {effect_idx_t} e ON e.owner_ordinal = rr.owner_ordinal "
                "AND e.run_ordinal = rr.run_ordinal AND " + run_windows.format(seq="e.sequence") + " "
                "UNION ALL SELECT rr_id.run_id, 1::int8, y.digest, y.sequence "
                f"FROM req_runs rr_id JOIN {run_ref_t} rr ON rr.owner_ordinal = rr_id.owner_ordinal "
                "AND rr.run_ordinal = rr_id.ordinal " + run_idx_first_lateral +
                f"JOIN {synth_idx_t} y ON y.owner_ordinal = rr.owner_ordinal "
                "AND y.run_ordinal = rr.run_ordinal AND " + run_windows.format(seq="y.sequence"),
            ),
            (
                "kSeedLineageSql",
                "SELECT " + lineage_columns + ", fs.first_sequence, pb.peer_bundle " + seed_from + lineage_ref_joins +
                f"LEFT JOIN {lineage_seg_t} s ON s.owner_ordinal = lr.owner_ordinal "
                "AND s.lineage_ordinal = lr.lineage_ordinal " + frame.format(ref="lr") + " "
                + lin_seed_peer_lateral + "ORDER BY s.sequence ASC",
            ),
            (
                "kSeedLineagesBatchSql",
                "SELECT " + _lineage_columns("req.lineage_id") + ", fs.first_sequence, pb.peer_bundle "
                f"FROM unnest($2::text[]) WITH ORDINALITY AS req(lineage_id, req_ord) "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = $1::text "
                + _lineage_ref_joins("req.lineage_id") +
                f"LEFT JOIN {lineage_seg_t} s ON s.owner_ordinal = lr.owner_ordinal "
                "AND s.lineage_ordinal = lr.lineage_ordinal " + frame.format(ref="lr") + " "
                + lin_seed_peer_lateral + "ORDER BY req.req_ord ASC, s.sequence ASC",
            ),
            (
                "kSeedRunLineageSql",
                "SELECT o.ordinal, l.ordinal, l.lineage_id, lr.sequence, lr.head_id, lr.from_v2, "
                f"EXISTS (SELECT 1 FROM {v2_lin_tbl} WHERE owner_scope = $1::text AND lineage_id = l.lineage_id), "
                "s.sequence, s.generation_ordinal, s.header, s.body, s.peers, fs.first_sequence, pb.peer_bundle "
                + seed_from +
                f"LEFT JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
                f"LEFT JOIN {lineage_t} l ON l.owner_ordinal = r.owner_ordinal AND l.ordinal = r.lineage_ordinal "
                f"LEFT JOIN {lineage_ref_t} lr ON lr.owner_ordinal = l.owner_ordinal AND lr.lineage_ordinal = l.ordinal "
                + _first_seq_lateral("lr", "lineage_ordinal", lineage_seg_t) +
                f"LEFT JOIN {lineage_seg_t} s ON s.owner_ordinal = lr.owner_ordinal "
                "AND s.lineage_ordinal = lr.lineage_ordinal " + frame.format(ref="lr") + " "
                + lin_seed_peer_lateral + "ORDER BY s.sequence ASC",
            ),
            (
                "kSeedRelationSql",
                "SELECT " + relation_columns + ", ch.run_id, fs.first_sequence, pb.peer_bundle, rs.head_sequence, rs.initial_sequence, rcb.reencoded_children_bundle "
                + seed_from + relation_ref_joins + relation_head_segments +
                f" LEFT JOIN {run_t} ch ON ch.owner_ordinal = s.owner_ordinal AND ch.ordinal = s.child_run_ordinal "
                + rel_head_peer_lateral_seed + reencoded_children_lateral + "ORDER BY s.sequence ASC",
            ),
            (
                "kSeedRelationsBatchSql",
                "SELECT " + _relation_columns("req.parent_run_id") +
                ", ch.run_id, fs.first_sequence, pb.peer_bundle, req.parent_run_id, rs.head_sequence, rs.initial_sequence, rcb.reencoded_children_bundle "
                f"FROM unnest($2::text[]) WITH ORDINALITY AS req(parent_run_id, req_ord) "
                f"LEFT JOIN {owner_t} o ON o.owner_scope = $1::text "
                + _relation_ref_joins("req.parent_run_id") + relation_head_segments +
                f" LEFT JOIN {run_t} ch ON ch.owner_ordinal = s.owner_ordinal AND ch.ordinal = s.child_run_ordinal "
                + rel_head_peer_lateral_seed + reencoded_children_lateral + "ORDER BY req.req_ord ASC, s.sequence ASC",
            ),
            (
                "kSeedGenerationsSql",
                "SELECT " + generation_columns + " "
                f"FROM {owner_t} o JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = $2::text "
                f"JOIN {gen_idx_t} g ON g.owner_ordinal = l.owner_ordinal AND g.lineage_ordinal = l.ordinal "
                "WHERE o.owner_scope = $1::text ORDER BY g.generation_ordinal ASC",
            ),
            (
                "kSeedGenerationsBatchSql",
                "SELECT l.lineage_id, " + generation_columns + " "
                f"FROM {owner_t} o JOIN {lineage_t} l ON l.owner_ordinal = o.ordinal AND l.lineage_id = ANY($2::text[]) "
                f"JOIN {gen_idx_t} g ON g.owner_ordinal = l.owner_ordinal AND g.lineage_ordinal = l.ordinal "
                "WHERE o.owner_scope = $1::text ORDER BY l.lineage_id ASC, g.generation_ordinal ASC",
            ),
            # The generation list of a run's lineage, as a write's first batch and a read send it: the run's owner and
            # lineage ordinals are one row that a subquery reads once by the run's id, and the generation index is read
            # by its key with them. (Joined, the generation index and the run table can be planned as a look-up of the
            # run per generation row of the owner scope, which reads the run table once per generation row.)
            (
                "kSeedRunLineageGenerationsSql",
                "SELECT " + generation_columns + f" FROM {gen_idx_t} g "
                "WHERE (g.owner_ordinal, g.lineage_ordinal) = (SELECT r.owner_ordinal, r.lineage_ordinal "
                f"FROM {owner_t} o JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
                "WHERE o.owner_scope = $1::text) ORDER BY g.generation_ordinal ASC",
            ),
            (
                # every child index row of a parent, with the child's run id
                "kSeedChildrenSql",
                "SELECT c.child_run_ordinal, ch.run_id, c.sequence "
                f"FROM {owner_t} o JOIN {run_t} p ON p.owner_ordinal = o.ordinal AND p.run_id = $2::text "
                f"JOIN {child_idx_t} c ON c.owner_ordinal = o.ordinal AND c.parent_run_ordinal = p.ordinal "
                f"JOIN {run_t} ch ON ch.ordinal = c.child_run_ordinal "
                "WHERE o.owner_scope = $1::text ORDER BY c.child_run_ordinal ASC, c.sequence ASC",
            ),
            (
                # child index rows of a parent filtered to the specific child run ids named by a write ($4: longest
                # restart frame); LEFT JOIN lets a present child with 0 child_index rows be seeded as empty without a miss.
                # Also fetches any unseeded relation segment frame of each child index row (plus peer_bundle) when it
                # falls outside kSeedRelationSql's head frame window.
                "kSeedChildrenForChildrenSql",
                "SELECT ch.ordinal, ch.run_id, c.sequence, "
                "s.sequence, s.child_run_ordinal, s.header, s.body, s.peers, "
                f"EXISTS (SELECT 1 FROM {child_idx_t} cx WHERE cx.owner_ordinal = s.owner_ordinal "
                "AND cx.parent_run_ordinal = s.parent_run_ordinal AND cx.child_run_ordinal = s.child_run_ordinal "
                "AND cx.sequence = s.sequence), seg_ch.run_id, pb.peer_bundle "
                f"FROM {owner_t} o JOIN {run_t} p ON p.owner_ordinal = o.ordinal AND p.run_id = $2::text "
                f"JOIN {run_t} ch ON ch.owner_ordinal = o.ordinal AND ch.run_id = ANY($3::text[]) "
                f"LEFT JOIN {child_idx_t} c ON c.owner_ordinal = o.ordinal AND c.parent_run_ordinal = p.ordinal "
                "AND c.child_run_ordinal = ch.ordinal "
                f"LEFT JOIN {relation_ref_t} rl ON rl.owner_ordinal = o.ordinal AND rl.parent_run_ordinal = p.ordinal "
                + _first_seq_lateral("rl", "parent_run_ordinal", relation_seg_t, rel_code)
                + f"LEFT JOIN {relation_seg_t} s ON s.owner_ordinal = o.ordinal AND s.parent_run_ordinal = p.ordinal "
                "AND c.sequence IS NOT NULL AND s.sequence <= c.sequence "
                "AND (s.sequence = fs.first_sequence OR s.sequence > c.sequence - $4::int8) "
                "AND (rl.sequence IS NULL OR s.sequence <= rl.sequence - $4::int8) "
                f"LEFT JOIN {run_t} seg_ch ON seg_ch.owner_ordinal = s.owner_ordinal AND seg_ch.ordinal = s.child_run_ordinal "
                + _peer_prefetch_lateral(rel_code, "s.parent_run_ordinal", "$4", "s.sequence = c.sequence",
                                         skip_runs_param="$5", skip_lineages_param="$6")
                + "WHERE o.owner_scope = $1::text ORDER BY ch.ordinal ASC, c.sequence ASC, s.sequence ASC",
            ),
            (
                # the effect ids of a publication that its run already holds ($3: the ids' index digests)
                "kSeedEffectIdsSql",
                "SELECT e.digest, e.sequence "
                f"FROM {owner_t} o JOIN {run_t} r ON r.owner_ordinal = o.ordinal AND r.run_id = $2::text "
                f"JOIN {effect_idx_t} e ON e.owner_ordinal = o.ordinal AND e.run_ordinal = r.ordinal "
                "AND e.digest = ANY($3::bytea[]) WHERE o.owner_scope = $1::text",
            ),
            # The reads of the store, each one statement that a read sends with the others of its kind in one pipeline
            # (in one read-only snapshot): the columns of the seed of its stream, and what the read needs besides.
            # A run's read: the seed of the run, the id of the lineage the run names (column 15), fs.first_sequence (16),
            # peer_bundle (17), and any reencoded_stream metadata (columns 18..19).
            (
                "kReadRunSql",
                "SELECT " + run_columns + ", l.lineage_id, fs.first_sequence, pb.peer_bundle, rs.head_sequence, rs.initial_sequence "
                + seed_from + read_run_ref_joins +
                f"LEFT JOIN {lineage_t} l ON l.owner_ordinal = r.owner_ordinal AND l.ordinal = r.lineage_ordinal " +
                run_segments_read,
            ),
            # A relation set's head: the seed of the set, the run id of each segment's child (column 12), a run of
            # the set's own owner scope, fs.first_sequence (column 13), peer_bundle (column 14), reencoded_stream
            # metadata (columns 15..16), and any multi-child re-encoded children bundle (column 17).
            (
                "kReadRelationHeadSql",
                "SELECT " + relation_columns + ", ch.run_id, fs.first_sequence, pb.peer_bundle, rs.head_sequence, rs.initial_sequence, rcb.reencoded_children_bundle "
                + seed_from + read_relation_ref_joins +
                relation_head_segments +
                f" LEFT JOIN {run_t} ch ON ch.owner_ordinal = s.owner_ordinal AND ch.ordinal = s.child_run_ordinal "
                + rel_head_peer_lateral_read
                + reencoded_children_lateral
                + "ORDER BY s.sequence ASC",
            ),
            # One child's row of a relation set ($3: the child's run id, $4: the longest restart frame): the set's
            # columns, the child's ordinal (column 12) and the newest child index row of the child (column 13),
            # fs.first_sequence (column 14), peer_bundle (column 15), reencoded_stream metadata (columns 16..17),
            # any multi-child re-encoded children bundle (column 18), and the relation segment that row names with
            # the segments of its frame (the window ends at that row's segment, not at the set's ref).
            (
                "kReadRelationRowSql",
                "SELECT " + relation_columns + ", c.ordinal, ci.sequence, fs.first_sequence, pb.peer_bundle, rs.head_sequence, rs.initial_sequence, rcb.reencoded_children_bundle "
                + seed_from + read_relation_ref_joins +
                f"LEFT JOIN {run_t} c ON c.owner_ordinal = o.ordinal AND c.run_id = $3::text "
                f"LEFT JOIN LATERAL (SELECT i.sequence FROM {child_idx_t} i WHERE i.owner_ordinal = r.owner_ordinal "
                "AND i.parent_run_ordinal = r.ordinal AND i.child_run_ordinal = c.ordinal "
                "ORDER BY i.sequence DESC LIMIT 1) ci ON TRUE "
                f"LEFT JOIN {relation_seg_t} s ON s.owner_ordinal = r.owner_ordinal "
                "AND s.parent_run_ordinal = r.ordinal " + frame_at.format(seq="ci.sequence", k="$4") + " "
                + rel_row_peer_lateral
                + reencoded_children_lateral
                + "ORDER BY s.sequence ASC",
            ),
            # One generation of a lineage ($3: the generation's ordinal, $4: the longest restart frame): the lineage's
            # columns, the generation's index row (columns 12 to 14), fs.first_sequence (column 15), peer_bundle (column 16), and the lineage
            # segment that row names with the segments of its frame.
            (
                "kReadGenerationSql",
                "SELECT " + lineage_columns +
                ", g.lineage_segment_sequence, g.run_ordinal, g.run_segment_sequence, fs.first_sequence, pb.peer_bundle "
                + seed_from + lineage_ref_joins +
                f"LEFT JOIN {gen_idx_t} g ON g.owner_ordinal = l.owner_ordinal AND g.lineage_ordinal = l.ordinal "
                "AND g.generation_ordinal = $3::int8 "
                f"LEFT JOIN {lineage_seg_t} s ON s.owner_ordinal = g.owner_ordinal "
                "AND s.lineage_ordinal = g.lineage_ordinal " + frame_at.format(seq="g.lineage_segment_sequence", k="$4") + " "
                + lin_gen_peer_lateral + "ORDER BY s.sequence ASC",
            ),
            # Identity rows a write needs and the seed found absent, inserted by id in one pipeline after the seed.
            (
                "kInsertRunByScopeSql",
                f"INSERT INTO {run_t}(owner_ordinal, run_id) SELECT o.ordinal, $2::text FROM {owner_t} o "
                "WHERE o.owner_scope = $1::text ON CONFLICT (owner_ordinal, run_id) DO NOTHING RETURNING ordinal",
            ),
            (
                "kInsertLineageByScopeSql",
                f"INSERT INTO {lineage_t}(owner_ordinal, lineage_id) SELECT o.ordinal, $2::text FROM {owner_t} o "
                "WHERE o.owner_scope = $1::text ON CONFLICT (owner_ordinal, lineage_id) DO NOTHING RETURNING ordinal",
            ),
            # Shared-blob deduplication and GC sweep SQL statements.
            (
                "kSelectSharedBlobSql",
                f"SELECT codec, raw_bytes_len, max_rel_depth, body FROM {sb_t} "
                "WHERE owner_ordinal = $1::int8 AND digest = $2::bytea",
            ),
            (
                "kSelectSharedBlobsBatchSql",
                f"SELECT digest, codec, raw_bytes_len, max_rel_depth, body FROM {sb_t} "
                "WHERE owner_ordinal = $1::int8 AND digest = ANY($2::bytea[])",
            ),
            (
                "kUpsertSharedBlobSql",
                f"INSERT INTO {sb_t}(owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body) "
                "VALUES($1::int8, $2::bytea, $3::int8, $4::int8, $5::int8, $6::bytea) "
                "ON CONFLICT (owner_ordinal, digest) DO NOTHING",
            ),
            (
                "kUpsertSharedBlobsBatchSql",
                f"INSERT INTO {sb_t}(owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body) "
                "SELECT * FROM unnest($1::int8[], $2::bytea[], $3::int8[], $4::int8[], $5::int8[], $6::bytea[]) "
                "ON CONFLICT (owner_ordinal, digest) DO NOTHING",
            ),
            (
                "kInsertSegmentBlobEdgeSql",
                f"INSERT INTO {sbe_t}(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest) "
                "VALUES($1::int8, $2::int8, $3::int8, $4::int8, $5::bytea) "
                "ON CONFLICT (owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest) DO NOTHING",
            ),
            (
                "kInsertSegmentBlobEdgesBatchSql",
                f"INSERT INTO {sbe_t}(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest) "
                "SELECT * FROM unnest($1::int8[], $2::int8[], $3::int8[], $4::int8[], $5::bytea[]) "
                "ON CONFLICT (owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest) DO NOTHING",
            ),
            (
                "kSelectHasSegmentBlobEdgeSql",
                f"SELECT 1 FROM {sbe_t} "
                "WHERE owner_ordinal = $1::int8 AND src_stream_kind = $2::int8 "
                "AND src_subject_ordinal = $3::int8 AND src_sequence = $4::int8 AND blob_digest = $5::bytea LIMIT 1",
            ),
            (
                "kDeleteSegmentBlobEdgesBySrcSql",
                f"DELETE FROM {sbe_t} "
                "WHERE owner_ordinal = $1::int8 AND src_stream_kind = $2::int8 "
                "AND src_subject_ordinal = $3::int8 AND src_sequence = $4::int8",
            ),
            (
                "kSelectUnreferencedSharedBlobDigestsSql",
                f"SELECT sb.digest FROM {sb_t} sb "
                f"WHERE sb.owner_ordinal = $1::int8 AND NOT EXISTS ("
                f"SELECT 1 FROM {sbe_t} e WHERE e.owner_ordinal = $1::int8 AND e.blob_digest = sb.digest"
                ") ORDER BY sb.digest ASC",
            ),
            (
                "kDeleteSharedBlobIfUnreferencedSql",
                f"DELETE FROM {sb_t} WHERE owner_ordinal = $1::int8 AND digest = $2::bytea "
                f"AND NOT EXISTS (SELECT 1 FROM {sbe_t} e WHERE e.owner_ordinal = $1::int8 AND e.blob_digest = $2::bytea)",
            ),
        ])
    return v3_sql


def build_generated_statements(
    data: Dict[str, Any]
) -> Tuple[List[Tuple[str, str]], List[Tuple[str, str]]]:
    non_preparable, preparable_bootstrap = _build_bootstrap_statements(data)
    preparable: List[Tuple[str, str]] = [
        *preparable_bootstrap,
        *_build_v3_statements(data),
        ("kFetchSegmentsSql", build_fetch_segments_sql(data)),
    ]
    return non_preparable, preparable


def render_header(
    data: Dict[str, Any], record_configuration: Optional[Dict[str, Any]] = None
) -> str:
    validate_schema(data, record_configuration=record_configuration)
    non_preparable, preparable = build_generated_statements(data)

    tables_by_name = {t["name"]: t for t in data["tables"]}
    sh_cols = [c["name"] for c in tables_by_name["store_header"]["columns"]]
    cp_cols = [c["name"] for c in tables_by_name["codec_profile"]["columns"]]
    write_formats = data["write_formats"]

    lines: List[str] = [
        "// Generated from src/program/postgres_v3_schema/postgres_v3_schema.json by cmake/postgres_v3_schema.py.",
        "// Do not edit by hand.",
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <span>",
        "#include <string_view>",
        "",
        "namespace neograph::program::detail::postgres_v3::schema {",
        "",
        "struct ForeignKeyDescriptor {",
        "    std::span<const std::string_view> columns;",
        "    std::string_view                  ref_table;",
        "    std::span<const std::string_view> ref_columns;",
        "};",
        "",
        "struct TableDescriptor {",
        "    std::string_view                      logical_name;",
        "    std::string_view                      sql_name;",
        "    std::span<const std::string_view>     columns;",
        "    std::span<const std::string_view>     primary_key;",
        "    std::span<const ForeignKeyDescriptor> foreign_keys;",
        "    std::string_view                      create_sql;",
        "};",
        "",
        "struct StreamSegmentTable {",
        "    std::int64_t     kind_code;",
        "    std::string_view kind_name;",
        "    std::string_view table_name;",
        "    std::string_view subject_column;",
        "};",
        "",
        "struct NamedSqlStatement {",
        "    std::string_view name;",
        "    std::string_view sql;",
        "};",
        "",
        f"inline constexpr std::string_view kTablePrefix = {_c_str(data['table_prefix'])};",
        f"inline constexpr std::string_view kLegacyTablePrefix = {_c_str(data['legacy_table_prefix'])};",
        f"inline constexpr std::string_view kTextCollation = {_c_str(data['text_collation'])};",
        f"inline constexpr std::string_view kSchemaLockKey = {_c_str(data['schema_lock_key'])};",
        f"inline constexpr std::string_view kLegacyRelationMigrationLockKey = {_c_str(data['legacy_relation_migration_lock_key'])};",
        f"inline constexpr std::string_view kCasGuardTableName = {_c_str(data['cas_guard_table'])};",
        f"inline constexpr std::string_view kCasGuardConstraintName = {_c_str(data['cas_guard_constraint'])};",
        f"inline constexpr std::int64_t kWriterGeneration = {data['writer_generation']};",
        f"inline constexpr std::string_view kWriterGenerationSetting = {_c_str(data['writer_generation_setting'])};",
        f"inline constexpr std::string_view kV2WriteGuardFunctionName = {_c_str(data['v2_write_guard_function'])};",
        f"inline constexpr std::string_view kV2WriteGuardTriggerName = {_c_str(data['v2_write_guard_trigger'])};",
        f"inline constexpr std::string_view kV2V3StreamGuardFunctionName = {_c_str(data['v2_v3_stream_guard_function'])};",
        f"inline constexpr std::string_view kV2V3StreamGuardTriggerName = {_c_str(data['v2_v3_stream_guard_trigger'])};",
        f"inline constexpr std::string_view kV2WriteGuardLockKey = {_c_str(data['v2_write_guard_lock_key'])};",
        f"inline constexpr std::string_view kV2WriteTargetsV3ConstraintName = {_c_str(data['v2_write_targets_v3_constraint'])};",
        f"inline constexpr std::string_view kOlderBinaryGuardErrorMessage = {_c_str(data['older_binary_guard_error_message'])};",
        "",
        f"inline constexpr std::int64_t kStoreHeaderRowId = {data['store_header_defaults']['row_id']};",
        f"inline constexpr std::int64_t kFormatVersion = {data['store_header_defaults']['format_version']};",
        f"inline constexpr std::int64_t kMetadataVersion = {data['store_header_defaults']['metadata_version']};",
        f"inline constexpr std::int64_t kV2WriteFormat = {write_formats['v2']};",
        f"inline constexpr std::int64_t kV3WriteFormat = {write_formats['v3']};",
        f"inline constexpr std::size_t kDigestBytes = {data['digest_bytes']}u;",
        f"inline constexpr std::size_t kMaxParamBytes = {data['max_param_bytes']}u;",
        f"inline constexpr std::size_t kFetchBatchKeys = {data['fetch_batch_keys']}u;",
        f"inline constexpr std::string_view kUniqueViolationSqlState = {_c_str(data['unique_violation_sqlstate'])};",
        f"inline constexpr std::string_view kForeignKeyViolationSqlState = "
        f"{_c_str(data['foreign_key_violation_sqlstate'])};",
        f"inline constexpr std::string_view kSerializationFailureSqlState = "
        f"{_c_str(data['serialization_failure_sqlstate'])};",
        'inline constexpr std::string_view kDeadlockDetectedSqlState = "40P01";',
        'inline constexpr std::string_view kUndefinedTableSqlState = "42P01";',
        "",
        f"inline constexpr std::string_view kStoreHeaderTableName = {_c_str(_sql_table(data, 'store_header'))};",
        f"inline constexpr std::string_view kCodecProfileTableName = {_c_str(_sql_table(data, 'codec_profile'))};",
        f"inline constexpr std::string_view kSharedBlobTableName = {_c_str(_sql_table(data, 'shared_blob'))};",
        f"inline constexpr std::string_view kSegmentBlobEdgeTableName = {_c_str(_sql_table(data, 'segment_blob_edge'))};",
        f"inline constexpr std::string_view kSegmentBlobEdgeBlobFkName = {_c_str(_sql_table(data, 'segment_blob_edge_blob_fk'))};",
        f"inline constexpr std::size_t kStoreHeaderColumnCount = {len(sh_cols)};",
        f"inline constexpr std::size_t kCodecProfileColumnCount = {len(cp_cols)};",
        "",
    ]

    for name, sql in non_preparable:
        lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")
    lines.append("")

    for name, sql in preparable:
        if name == "kFetchSegmentsSql":
            continue
        lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")
    lines.append("")

    fetch_sql = next(sql for name, sql in preparable if name == "kFetchSegmentsSql")
    lines.append('inline constexpr std::string_view kFetchSegmentsSql = R"ngsql(')
    lines.append(fetch_sql)
    lines.append(')ngsql";')
    lines.append("")

    for entry in data["tables"]:
        ident = _c_ident(entry["name"])
        cols = [c["name"] for c in entry["columns"]]
        pk = entry["primary_key"]
        create_sql = build_create_table_sql(data, entry)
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
                f"ForeignKeyDescriptor{{kFkCols_{ident}_{fk_idx}, {_c_str(_sql_table(data, fk['ref_table']))}, kFkRefCols_{ident}_{fk_idx}}}"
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
            f"    TableDescriptor{{{_c_str(entry['name'])}, {_c_str(_sql_table(data, entry['name']))}, "
            f"kColumns_{ident}, kPrimaryKey_{ident}, {fk_span}, kCreateSql_{ident}}},"
        )
    lines.append("}};")
    lines.append("")

    lines.append(f"inline constexpr std::array<std::string_view, {len(data['tables'])}> kCreateTableStatements = {{")
    for entry in data["tables"]:
        lines.append(f"    kCreateSql_{_c_ident(entry['name'])},")
    lines.append("};")
    lines.append("")

    index_statements = build_create_index_statements(data)
    for idx_entry, idx_stmt in zip(data.get("indexes", []), index_statements):
        lines.append(
            f"inline constexpr std::string_view kCreateIndexSql_{_c_ident(idx_entry['name'])} = {_c_str(idx_stmt)};"
        )
    lines.append(
        f"inline constexpr std::array<std::string_view, {len(index_statements)}> kCreateIndexStatements = {{"
    )
    for idx_entry in data.get("indexes", []):
        lines.append(f"    kCreateIndexSql_{_c_ident(idx_entry['name'])},")
    lines.append("};")
    lines.append("")

    drops = build_drop_statements(data)
    lines.append(f"inline constexpr std::array<std::string_view, {len(drops)}> kDropTableStatements = {{")
    for stmt in drops:
        lines.append(f"    {_c_str(stmt)},")
    lines.append("};")
    lines.append("")

    segs = data["stream_segments"]
    lines.append(f"inline constexpr std::array<StreamSegmentTable, {len(segs)}> kStreamSegmentTables = {{{{")
    for s in segs:
        lines.append(
            f"    StreamSegmentTable{{{s['code']}, {_c_str(s['kind'])}, "
            f"{_c_str(_sql_table(data, s['table']))}, {_c_str(s['subject_column'])}}},"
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

    v2_idx = data["legacy_v2_indexes"]
    lines.append(f"inline constexpr std::array<std::string_view, {len(v2_idx)}> kLegacyV2Indexes = {{")
    for item in v2_idx:
        lines.append(f"    {_c_str(item)},")
    lines.append("};")
    lines.append("")

    guarded_v2 = data["legacy_v2_guarded_tables"]
    lines.append(f"inline constexpr std::array<std::string_view, {len(guarded_v2)}> kLegacyV2GuardedTables = {{")
    for item in guarded_v2:
        lines.append(f"    {_c_str(item)},")
    lines.append("};")
    lines.append("")

    lines.append(f"inline constexpr std::array<NamedSqlStatement, {len(preparable)}> kPreparableStatements = {{{{")
    for name, _ in preparable:
        lines.append(f"    NamedSqlStatement{{{_c_str(name)}, {name}}},")
    lines.append("}};")
    lines.append("")
    lines.append("}  // namespace neograph::program::detail::postgres_v3::schema")
    lines.append("")
    return "\n".join(lines)


def build_test_only_statements(data: Dict[str, Any]) -> List[Tuple[str, str]]:
    """Statements only tests use: rows that name their own identity ordinal.

    The product never names an ordinal: the database assigns it and the insert returns it. A test that needs a row at a
    chosen ordinal gets these statements from the separate test header, which no product target includes.
    """
    tables_by_name = {t["name"]: t for t in data["tables"]}
    prefix = data["table_prefix"]

    def _tbl(name: str) -> str:
        return f"{prefix}{name}"

    def _col_types(tbl: str) -> Dict[str, str]:
        return {c["name"]: _pg_cast(c["type"]) for c in tables_by_name[tbl]["columns"]}

    def _seq_last_value_subquery(tbl: str, id_col: str) -> str:
        tbl_sql = _tbl(tbl)
        return (
            "(SELECT s.last_value FROM pg_catalog.pg_sequences s "
            f"JOIN pg_catalog.pg_class c ON c.oid = pg_catalog.pg_get_serial_sequence('{tbl_sql}', '{id_col}')::regclass "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE s.schemaname = n.nspname AND s.sequencename = c.relname)"
        )

    def _insert_explicit_identity_sql(tbl: str) -> str:
        cols = [c["name"] for c in tables_by_name[tbl]["columns"]]
        types = _col_types(tbl)
        placeholders = ", ".join(f"${i + 1}::{types[c]}" for i, c in enumerate(cols))
        tbl_sql = _tbl(tbl)
        last_val_subq = _seq_last_value_subquery(tbl, "ordinal")
        return (
            f"WITH ins AS ("
            f"INSERT INTO {tbl_sql}({', '.join(cols)}) VALUES({placeholders}) RETURNING ordinal"
            f") SELECT 1 FROM ins WHERE pg_catalog.setval("
            f"pg_catalog.pg_get_serial_sequence('{tbl_sql}', 'ordinal'), "
            f"GREATEST(ins.ordinal, COALESCE({last_val_subq}, 0)), true"
            f") IS NULL"
        )

    return [
        ("kInsertOwnerExplicitSql", _insert_explicit_identity_sql("owner")),
        ("kInsertLineageExplicitSql", _insert_explicit_identity_sql("lineage")),
        ("kInsertRunExplicitSql", _insert_explicit_identity_sql("run")),
    ]


def render_test_header(data: Dict[str, Any], record_configuration: Optional[Dict[str, Any]] = None) -> str:
    validate_schema(data, record_configuration=record_configuration)
    lines: List[str] = [
        "// Generated from src/program/postgres_v3_schema/postgres_v3_schema.json by cmake/postgres_v3_schema.py.",
        "// Statements for tests only; no product target includes this header. Do not edit by hand.",
        "#pragma once",
        "",
        "#include <string_view>",
        "",
        "namespace neograph::program::detail::postgres_v3::schema_test {",
        "",
    ]
    for name, sql in build_test_only_statements(data):
        lines.append(f"inline constexpr std::string_view {name} = {_c_str(sql)};")
    lines.append("")
    lines.append("}  // namespace neograph::program::detail::postgres_v3::schema_test")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate PostgreSQL v3 schema header from declarative JSON")
    sub = parser.add_subparsers(dest="command", required=True)
    gen = sub.add_parser("generate")
    gen.add_argument("--schema", required=True, type=Path)
    gen.add_argument("--record-configuration", type=Path, default=None)
    gen.add_argument("--output", required=True, type=Path)
    gen.add_argument("--test-output", type=Path, default=None)
    args = parser.parse_args()

    data = json.loads(args.schema.read_text(encoding="utf-8"))
    record_cfg = (
        json.loads(args.record_configuration.read_text(encoding="utf-8"))
        if args.record_configuration is not None
        else None
    )
    outputs = [(args.output, render_header(data, record_configuration=record_cfg))]
    if args.test_output is not None:
        outputs.append((args.test_output, render_test_header(data, record_configuration=record_cfg)))
    for path, rendered in outputs:
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists() and path.read_text(encoding="utf-8") == rendered:
            continue
        path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
