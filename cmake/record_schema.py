#!/usr/bin/env python3
"""Check the Format v3 record schema data, generate its C++ tables, and check stored records against it.

The data lives in one directory (src/program/record_schema/). Its schema.json names every other file: the format
registry, the codec registry, the named structs, the dictionary manifest, the declared configuration defaults, one
field table per record format and storage_schema_version, the
development freeze, and the released freezes. Every file it names lies inside that directory once symbolic links are
resolved, and every JSON Schema a table names or refers to lies inside the JSON Schema directory, so the build's
dependency lists cover them. A released freeze holds the normalized form of its release; each of its tables may also
hold the json_schema member that table had, and that table then keeps a json_schema member. No walk recurses, so data
of any nesting depth the JSON parser accepts is checked, and a file nested deeper than that gives a finding as well
(R0 for a data file).

Commands:
  generate --schema-dir DIR --json-schema-dir DIR --output FILE [--accessor NAME]
      Checks the data (rules R0-R13 and R17-R35), compares it with the development freeze (R14) and with every
      released freeze (R15), checks that every index, count, code, id and version fits its field of the generated
      C++ tables (R16) and that every configuration value fits the 64-bit signed range (R28), and only then writes
      the C++ tables to FILE, creating its directory. The generated function that returns the tables is NAME
      (default schema_data, the one record_v3_schema.h declares).
  check-records --schema-dir DIR --columns FILE --db FILE [--db FILE ...]
      Checks the data (rules R0-R12 and R17-R35), then walks every stored record of the listed SQLite columns against
      the field table of its own format and storage_schema_version, by declared types only. A record names its format
      and its version under the names its format's tables give the format field and the version field (R29). Prints one JSON
      object on stdout:
      {"records": {"<format>/v<version>": count}, "findings": [...]}.

Exit codes:
  0  clean
  1  a data or record finding; each finding is one line on stderr, starting "record schema: <rule id> <file>:"
     for the data and "<db file name>:<table>.<column> rowid <n>:" for a stored record
  2  a usage error (argparse)

Standard library only; Python 3.8 or newer.
"""

from __future__ import annotations

import argparse
import json
import os
import sqlite3
import sys
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Set, Tuple

# The vocabulary of the data (the specification's section 3.2), mapped to the C++ enumerators of record_v3_schema.h.
SIMPLE_TYPE_KINDS: Dict[str, str] = {
    "format": "FieldKind::Format",
    "version": "FieldKind::Version",
    "self": "FieldKind::SelfId",
    "bool": "FieldKind::Bool",
    "text": "FieldKind::Text",
    "token": "FieldKind::Token",
    "digest": "FieldKind::Digest",
    "json": "FieldKind::Json",
}
ENVELOPE_TYPES: Tuple[str, ...] = ("format", "version", "self")
INTEGER_TYPE_KINDS: Dict[str, str] = {"uint": "FieldKind::UInt", "int": "FieldKind::Int"}
INTEGER_WIDTHS: Tuple[int, ...] = (32, 64)
TARGET_TYPE_KINDS: Dict[str, str] = {
    "link": "FieldKind::Link",
    "embedded": "FieldKind::Embedded",
    "embedded-text": "FieldKind::EmbeddedText",
}
EMPTY_MEANS_NONE_TYPES: Tuple[str, ...] = ("token", "digest", "link")
# The type forms that carry a whole record in the transaction, so a table may use them only where the record it belongs
# to needs every one of them present (R31, R32).
EMBEDDED_TYPE_KINDS: Tuple[str, ...] = ("embedded", "embedded-text")

PRESENCE_ENUM: Dict[str, str] = {
    "required": "Presence::Required",
    "nullable": "Presence::Nullable",
    "absent-unless-set": "Presence::AbsentUnlessSet",
    "empty-means-none": "Presence::EmptyMeansNone",
}
STREAM_KIND_ENUM: Dict[str, str] = {
    "run": "StreamKind::Run",
    "relation": "StreamKind::Relation",
    "lineage": "StreamKind::Lineage",
    "core-thread": "StreamKind::CoreThread",
}
SCOPE_ENUM: Dict[str, str] = {"run": "RecordScope::Run", "program": "RecordScope::Program"}
SELF_ID_ENUM: Dict[str, str] = {
    "absent": "SelfIdInHash::Absent",
    "empty-string": "SelfIdInHash::EmptyString",
    "none": "SelfIdInHash::NoOwnId",
}
HASH_RULE_ENUM: Dict[str, str] = {"text": "HashRule::Text", "shallow": "HashRule::Shallow"}
CODEC_ENUM: Dict[str, str] = {"none": "DeclaredCodec::None", "streamed-zstd": "DeclaredCodec::StreamedZstd"}

# JSON types of a table field (section 3.5); None matches any schema type set.
TABLE_JSON_TYPES: Dict[str, Optional[Set[str]]] = {
    "format": {"string"},
    "text": {"string"},
    "token": {"string"},
    "digest": {"string"},
    "self": {"string"},
    "link": {"string"},
    "embedded-text": {"string"},
    "version": {"integer"},
    "uint": {"integer"},
    "int": {"integer"},
    "bool": {"boolean"},
    "struct": {"object"},
    "embedded": {"object"},
    "list": {"array"},
    "json": None,
}

# The members each object of the data declares: member -> the rule a missing member breaks. A member outside both
# maps is refused by the rule given beside them.
SCHEMA_MEMBERS: Dict[str, str] = {
    "field_table_version": "R0",
    "formats": "R0",
    "codecs": "R0",
    "structs": "R0",
    "tables": "R0",
    "dictionaries": "R0",
    "configuration": "R0",
    "freeze": "R0",
    "released_freezes": "R0",
}
SCHEMA_FILE_KEYS: Tuple[str, ...] = ("formats", "codecs", "structs", "dictionaries", "configuration", "freeze")
FORMATS_DOC_MEMBERS: Dict[str, str] = {"stream_kinds": "R3", "formats": "R1"}
STREAM_KIND_MEMBERS: Dict[str, str] = {"code": "R3", "name": "R3"}
FORMAT_MEMBERS: Dict[str, str] = {
    "code": "R1",
    "format": "R1",
    "preamble": "R2",
    "domain": "R2",
    "scope": "R3",
    "owning_stream": "R3",
    "reference_only": "R3",
    "own_id": "R2",
    "transaction_root": "R31",
}
FORMAT_OPTIONAL_MEMBERS: Dict[str, str] = {"content_domain": "R2"}
CODECS_DOC_MEMBERS: Dict[str, str] = {
    "container_versions": "R4",
    "write_container_version": "R4",
    "codecs": "R4",
}
CODEC_MEMBERS: Dict[str, str] = {"id": "R4", "name": "R4", "construction": "R4"}
STRUCTS_DOC_MEMBERS: Dict[str, str] = {"structs": "R5"}
STRUCT_MEMBERS: Dict[str, str] = {"name": "R5", "fields": "R5"}
TABLE_MEMBERS: Dict[str, str] = {"format": "R6", "storage_schema_version": "R6", "hash": "R11", "fields": "R6"}
TABLE_OPTIONAL_MEMBERS: Dict[str, str] = {"json_schema": "R13"}
HASH_MEMBERS: Dict[str, str] = {"omit": "R11", "self_id": "R11"}
# A table carries the domain its own ids are hashed under when its format's registry entry declares none (or overrides
# it under R30), and an optional hash rule ("text" default or "shallow").
HASH_OPTIONAL_MEMBERS: Dict[str, str] = {"domain": "R11", "rule": "R11"}
FIELD_OPTIONAL_MEMBERS: Dict[str, str] = {"requires": "R8"}
DICTIONARIES_DOC_MEMBERS: Dict[str, str] = {"dictionaries": "R17"}
DICTIONARY_MEMBERS: Dict[str, str] = {
    "id": "R17",
    "sha256": "R17",
    "byte_length": "R17",
    "field_table_versions": "R17",
    "corpus_command": "R17",
    "trainer": "R17",
}
TRAINER_MEMBERS: Dict[str, str] = {
    "capacity": "R17",
    "level": "R17",
    "d": "R17",
    "f": "R17",
    "steps": "R17",
    "accel": "R17",
    "k": "R17",
}
CONFIGURATION_DOC_MEMBERS: Dict[str, str] = {"settings": "R20"}
CONFIGURATION_SETTING_MEMBERS: Dict[str, str] = {"name": "R20"}
CONFIGURATION_SETTING_OPTIONAL_MEMBERS: Dict[str, str] = {
    "default": "R20",
    "default_from": "R20",
    "min": "R20",
    "allowed": "R20",
}
# The settings a store may read, in the order the generated C++ declares them. Each entry gives the setting's kind --
# "number" (an integer), "optional" (an integer that may be unset) or "source" (a value from a named product
# constant) -- and, for a source, the name of that constant. A setting the data does not name is missing (R26), and a
# name outside this list is not a setting a store can rely on (R26).
CONFIGURATION_SETTINGS: Dict[str, Tuple[str, Optional[str]]] = {
    "compression_level": ("number", None),
    "restart_frame_k": ("number", None),
    "window_log": ("number", None),
    "context_cache_budget_bytes": ("optional", None),
    "group_commit_batch_cap": ("number", None),
    "postgres_writer_connections": ("number", None),
    "write_format": ("number", None),
    "write_codec": ("number", None),
    "decoder_max_body_bytes": ("source", "canonical_json_max_bytes"),
    "decoder_max_depth": ("source", "canonical_json_max_depth"),
    "decoder_max_restart_frame_k": ("number", None),
    "history_chunk_entries": ("number", None),
    "kept_scopes_budget_bytes": ("number", None),
    "shared_blob_threshold_bytes": ("number", None),
    "shared_blob_cache_budget_bytes": ("number", None),
}
# The limits the generator takes from a product constant instead of the data, mapped to the C++ constant it reads.
CONFIGURATION_SOURCES: Dict[str, str] = {
    "canonical_json_max_bytes": "::neograph::detail::MAX_JSON_BYTES",
    "canonical_json_max_depth": "::neograph::detail::MAX_JSON_DEPTH",
}

# The normalized form (section 3.3) and the members of it a released freeze is compared on.
NORMALIZED_LABEL = "development"
RELEASED_LIST_MEMBERS: Tuple[str, ...] = ("container_versions", "codecs", "stream_kinds", "formats", "structs",
                                          "dictionaries", "tables")

# The widths of the generated C++ tables (record_v3_schema.h): every index and count is a std::uint16_t, and kNoIndex,
# the largest std::uint16_t, means "no index", so a stored index stays below it. Codes, ids and versions are
# std::uint32_t. The generated file asserts that kNoIndex still equals INDEX_LIMIT.
INDEX_LIMIT = (1 << 16) - 1
UINT32_LIMIT = (1 << 32) - 1
UINT64_LIMIT = (1 << 64) - 1
# The range of the std::int64_t configuration members the generated C++ declares.
INT64_MIN = -(1 << 63)
INT64_MAX = (1 << 63) - 1
# The function record_v3_schema.h declares for the generated tables; generate --accessor names another one, for a
# second table set compiled beside them.
DEFAULT_ACCESSOR = "schema_data"


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_pos_int(value: Any) -> bool:
    return _is_int(value) and value > 0


def _is_nonneg_int(value: Any) -> bool:
    return _is_int(value) and value >= 0


def _is_int64(value: Any) -> bool:
    return _is_int(value) and INT64_MIN <= value <= INT64_MAX


def _is_nonempty_str(value: Any) -> bool:
    return isinstance(value, str) and len(value) > 0


def _is_printable_ascii(text: str) -> bool:
    return all(0x20 <= ord(ch) <= 0x7E for ch in text)


def _is_sha256_identity(value: Any) -> bool:
    if not isinstance(value, str) or len(value) != 71 or not value.startswith("sha256:"):
        return False
    return all(ch in "0123456789abcdef" for ch in value[7:])


def _is_sha256_hex(value: Any) -> bool:
    return isinstance(value, str) and len(value) == 64 and all(ch in "0123456789abcdef" for ch in value)


def _is_valid_token(value: Any) -> bool:
    if not isinstance(value, str) or len(value) == 0:
        return False
    try:
        encoded = value.encode("utf-8")
    except UnicodeEncodeError:
        return False
    if any(byte < 0x20 or byte == 0x7F for byte in encoded):
        return False
    if value[0] == " " or value[-1] == " ":
        return False
    return True


def _member(path: str, key: str) -> str:
    return f"{path}.{key}" if path else key


def _element(path: str, index: int) -> str:
    return f"{path}[{index}]"


def _show(value: Any) -> str:
    """json.dumps of a parsed JSON value (same text), written without recursion, so any nesting the parser accepted
    can be shown."""
    parts: List[str] = []
    # Each item is (True, text to write) or (False, a value to write).
    pending: List[Tuple[bool, Any]] = [(False, value)]
    while pending:
        is_text, item = pending.pop()
        if is_text:
            parts.append(item)
        elif isinstance(item, dict):
            pieces: List[Tuple[bool, Any]] = [(True, "{")]
            for index, (key, member) in enumerate(item.items()):
                pieces.append((True, (", " if index else "") + json.dumps(key) + ": "))
                pieces.append((False, member))
            pieces.append((True, "}"))
            pending.extend(reversed(pieces))
        elif isinstance(item, list):
            pieces = [(True, "[")]
            for index, member in enumerate(item):
                if index:
                    pieces.append((True, ", "))
                pieces.append((False, member))
            pieces.append((True, "]"))
            pending.extend(reversed(pieces))
        else:
            parts.append(json.dumps(item))
    return "".join(parts)


def _same(a: Any, b: Any) -> bool:
    """Equal as parsed JSON values: 1, 1.0 and true are three different values."""
    return first_difference(a, b) is None


class _DuplicateMember(ValueError):
    pass


def _strict_object(pairs: List[Tuple[str, Any]]) -> Dict[str, Any]:
    obj: Dict[str, Any] = {}
    for key, value in pairs:
        if key in obj:
            raise _DuplicateMember(f"duplicate member {key!r}")
        obj[key] = value
    return obj


def _refuse_constant(name: str) -> Any:
    raise ValueError(f"{name} is not a JSON number")


def parse_json_text(text: str) -> Any:
    """json.loads that refuses a duplicate object member and the non-JSON constants NaN and Infinity.

    A text nested deeper than the interpreter's JSON parser accepts raises ValueError as well, so every caller reports
    it as a finding."""
    try:
        return json.loads(text, object_pairs_hook=_strict_object, parse_constant=_refuse_constant)
    except RecursionError as exc:
        raise ValueError(f"the JSON text is nested deeper than the parser accepts ({exc})") from None


def _names_a_file_inside(directory: Path, rel_path: str) -> bool:
    """True when directory/rel_path, with every symbolic link resolved, lies inside the directory, itself resolved."""
    try:
        root = Path(os.path.abspath(directory)).resolve()
        target = (root / rel_path).resolve()
    except (OSError, ValueError):
        return False
    return root in target.parents


class _Findings:
    def __init__(self) -> None:
        self.lines: List[str] = []

    def add(self, rule: str, file_name: str, path: str, message: str) -> None:
        where = f"{path}: " if path else ""
        self.lines.append(f"record schema: {rule} {file_name}: {where}{message}")


def _check_members(
    obj: Dict[str, Any],
    declared: Dict[str, str],
    optional: Dict[str, str],
    undeclared_rule: str,
    file_name: str,
    path: str,
    out: _Findings,
) -> None:
    for key, rule in declared.items():
        if key not in obj:
            out.add(rule, file_name, _member(path, key), "missing")
    for key in sorted(obj.keys()):
        if key not in declared and key not in optional:
            out.add(undeclared_rule, file_name, _member(path, key), "undeclared member")


def _load_json_file(base_dir: Path, rel_path: str, out: _Findings) -> Any:
    try:
        text = (base_dir / rel_path).read_text(encoding="utf-8")
        return parse_json_text(text)
    except (OSError, UnicodeDecodeError, ValueError) as exc:
        out.add("R0", rel_path, "", str(exc))
        return None


def _load_object_file(base_dir: Path, rel_path: str, out: _Findings) -> Optional[Dict[str, Any]]:
    obj = _load_json_file(base_dir, rel_path, out)
    if obj is not None and not isinstance(obj, dict):
        out.add("R0", rel_path, "", "the file is not a JSON object")
        return None
    return obj


def load_schema(schema_dir: Any) -> Tuple[Dict[str, Any], List[str]]:
    """Loads schema.json and every file it names. Returns the loaded files and the R0 findings."""
    base_dir = Path(schema_dir)
    out = _Findings()
    loaded: Dict[str, Any] = {
        "schema": None,
        "formats": None,
        "codecs": None,
        "structs": None,
        "dictionaries": None,
        "configuration": None,
        "tables": [],
        "freeze": None,
        "released": [],
    }

    schema_obj = _load_object_file(base_dir, "schema.json", out)
    loaded["schema"] = schema_obj
    if schema_obj is None:
        return loaded, out.lines
    _check_members(schema_obj, SCHEMA_MEMBERS, {}, "R0", "schema.json", "", out)

    for key in SCHEMA_FILE_KEYS:
        rel = schema_obj.get(key)
        if key not in schema_obj:
            continue
        if not _is_nonempty_str(rel):
            out.add("R0", "schema.json", key, f"{_show(rel)} is not a file name")
            continue
        if not _names_a_file_inside(base_dir, rel):
            out.add("R0", "schema.json", key, f"{_show(rel)} names a file outside the schema directory")
            continue
        loaded[key] = _load_object_file(base_dir, rel, out)

    for key, target in (("tables", "tables"), ("released_freezes", "released")):
        if key not in schema_obj:
            continue
        names = schema_obj.get(key)
        if not isinstance(names, list):
            out.add("R0", "schema.json", key, f"{_show(names)} is not a list of file names")
            continue
        for index, rel in enumerate(names):
            if not _is_nonempty_str(rel):
                out.add("R0", "schema.json", _element(key, index), f"{_show(rel)} is not a file name")
                loaded[target].append(None)
                continue
            if not _names_a_file_inside(base_dir, rel):
                out.add("R0", "schema.json", _element(key, index), f"{_show(rel)} names a file outside the schema directory")
                loaded[target].append(None)
                continue
            loaded[target].append(_load_object_file(base_dir, rel, out))

    return loaded, out.lines


def _schema_file_name(loaded: Dict[str, Any], key: str) -> str:
    schema = loaded.get("schema")
    name = schema.get(key) if isinstance(schema, dict) else None
    return name if _is_nonempty_str(name) else key


def _table_file_names(loaded: Dict[str, Any]) -> List[str]:
    schema = loaded.get("schema")
    names = schema.get("tables") if isinstance(schema, dict) else None
    if not isinstance(names, list):
        return []
    return [name if _is_nonempty_str(name) else _element("tables", i) for i, name in enumerate(names)]


def _check_ascii_tree(value: Any, file_name: str, path: str, out: _Findings) -> None:
    """R12 over every string and member name, depth-first in document order, without recursion."""
    # Each item is (value, its path, the member name that leads to it or None).
    pending: List[Tuple[Any, str, Optional[str]]] = [(value, path, None)]
    while pending:
        value, path, key = pending.pop()
        if key is not None:
            if not _is_printable_ascii(key):
                out.add("R12", file_name, path, f"the member name {_show(key)} is not printable ASCII")
        if isinstance(value, str):
            if not _is_printable_ascii(value):
                out.add("R12", file_name, path or "the file", f"{_show(value)} is not printable ASCII")
        elif isinstance(value, list):
            pending.extend((value[index], _element(path, index), None) for index in reversed(range(len(value))))
        elif isinstance(value, dict):
            pending.extend((value[key], _member(path, key), key) for key in reversed(list(value.keys())))


class _Context:
    """What the field checks need to know about the registries."""

    def __init__(self) -> None:
        self.formats_by_name: Dict[str, Dict[str, Any]] = {}
        self.declared_stream_kinds: Set[str] = set()
        self.structs_by_name: Dict[str, Dict[str, Any]] = {}


def _check_type(
    type_spec: Any,
    file_name: str,
    path: str,
    field_name: str,
    ctx: _Context,
    out: _Findings,
) -> Optional[str]:
    """R7. Returns the type's kind (its string, or the key of its object form) when the form is known.

    A list's element type is checked in a loop, not by recursion, so a type of any nesting depth gives findings."""
    kind, element = _check_type_form(type_spec, file_name, path, field_name, ctx, out, False)
    while element is not None:
        element = _check_type_form(element[0], file_name, element[1], field_name, ctx, out, True)[1]
    return kind


def _check_type_form(
    type_spec: Any,
    file_name: str,
    path: str,
    field_name: str,
    ctx: _Context,
    out: _Findings,
    in_list: bool,
) -> Tuple[Optional[str], Optional[Tuple[Any, str]]]:
    """R7 on one type form. Returns its kind and, for a list, its element type with that type's path."""
    if isinstance(type_spec, str):
        if type_spec not in SIMPLE_TYPE_KINDS:
            out.add("R7", file_name, path, f"unknown type {_show(type_spec)} on {field_name}")
            return None, None
        if in_list and type_spec in ENVELOPE_TYPES:
            out.add("R7", file_name, path, f"the envelope type {type_spec} is a list element on {field_name}")
        return type_spec, None

    if not isinstance(type_spec, dict) or len(type_spec) != 1:
        out.add("R7", file_name, path, f"{_show(type_spec)} is not a type on {field_name}")
        return None, None

    key, value = next(iter(type_spec.items()))
    sub_path = _member(path, key)
    if key in INTEGER_TYPE_KINDS:
        if not _is_int(value) or value not in INTEGER_WIDTHS:
            out.add("R7", file_name, sub_path, f"the integer width {_show(value)} is not 32 or 64 on {field_name}")
        return key, None

    if key in TARGET_TYPE_KINDS:
        if not isinstance(value, list) or len(value) == 0:
            out.add("R7", file_name, sub_path, f"the target list {_show(value)} is not a non-empty list on {field_name}")
            return key, None
        for index, target in enumerate(value):
            target_path = _element(sub_path, index)
            entry = ctx.formats_by_name.get(target) if isinstance(target, str) else None
            if entry is None:
                out.add("R7", file_name, target_path, f"the target {_show(target)} is not a registered format on {field_name}")
            elif entry.get("own_id") is not True:
                out.add("R7", file_name, target_path, f"the target {target} has no own id on {field_name}")
        return key, None

    if key == "struct":
        if not isinstance(value, str) or value not in ctx.structs_by_name:
            out.add("R7", file_name, sub_path, f"{_show(value)} is not a declared struct on {field_name}")
        return key, None

    if key == "list":
        return key, (value, sub_path)

    out.add("R7", file_name, sub_path, f"unknown type form {_show(key)} on {field_name}")
    return None, None


def _check_field_list(
    fields: Any,
    file_name: str,
    path: str,
    is_table: bool,
    table_own_id: Optional[bool],
    ctx: _Context,
    out: _Findings,
) -> Dict[str, Dict[str, Any]]:
    """R5/R6 (names), R7 (types), R8 (presence, requires), R9 (envelope), R10 (empty-means-none)."""
    list_rule = "R6" if is_table else "R5"
    owner = "table" if is_table else "struct"
    fields_by_name: Dict[str, Dict[str, Any]] = {}
    if not isinstance(fields, list):
        out.add(list_rule, file_name, path, f"{_show(fields)} is not a list of fields")
        return fields_by_name

    for index, field in enumerate(fields):
        field_path = _element(path, index)
        if not isinstance(field, dict):
            out.add(list_rule, file_name, field_path, f"{_show(field)} is not a field object")
            continue
        _check_members(field, {"name": list_rule, "type": "R7", "presence": "R8"}, FIELD_OPTIONAL_MEMBERS,
                       list_rule, file_name, field_path, out)
        name = field.get("name")
        if "name" not in field:
            continue
        if not _is_nonempty_str(name):
            out.add(list_rule, file_name, _member(field_path, "name"), f"{_show(name)} is not a field name")
        elif name in fields_by_name:
            out.add(list_rule, file_name, _member(field_path, "name"), f"the field name {name} appears twice in the {owner}")
        else:
            fields_by_name[name] = field

    envelope_positions: Dict[str, List[int]] = {kind: [] for kind in ENVELOPE_TYPES}
    for index, field in enumerate(fields):
        if not isinstance(field, dict):
            continue
        field_path = _element(path, index)
        name = field.get("name")
        label = name if _is_nonempty_str(name) else field_path
        presence = field.get("presence")

        kind = None
        if "type" in field:
            kind = _check_type(field.get("type"), file_name, _member(field_path, "type"), label, ctx, out)

        if "presence" in field and (not isinstance(presence, str) or presence not in PRESENCE_ENUM):
            out.add("R8", file_name, _member(field_path, "presence"), f"{_show(presence)} is not a presence on {label}")

        if "requires" in field:
            sibling = field.get("requires")
            requires_path = _member(field_path, "requires")
            if not _is_nonempty_str(sibling):
                out.add("R8", file_name, requires_path, f"{_show(sibling)} is not a field name on {label}")
            elif sibling == name:
                out.add("R8", file_name, requires_path, f"{label} requires itself")
            elif sibling not in fields_by_name:
                out.add("R8", file_name, requires_path, f"{label} requires {sibling}, which is not a field of the {owner}")
            elif fields_by_name[sibling].get("presence") != "absent-unless-set":
                out.add("R8", file_name, requires_path,
                        f"{label} requires {sibling}, whose presence is not absent-unless-set")

        if kind in ENVELOPE_TYPES:
            envelope_positions[kind].append(index)
            if not is_table:
                out.add("R9", file_name, _member(field_path, "type"), f"a struct has the envelope type {kind} on {label}")
            elif presence != "required" or "requires" in field:
                out.add("R9", file_name, field_path, f"the envelope field {label} is not plainly required")

        if presence == "empty-means-none" and kind is not None and kind not in EMPTY_MEANS_NONE_TYPES:
            out.add("R10", file_name, _member(field_path, "presence"), f"empty-means-none on {label} of type {kind}")

    if is_table:
        for kind in ("format", "version"):
            count = len(envelope_positions[kind])
            if count != 1:
                out.add("R9", file_name, path, f"the table has {count} fields of type {kind}, not exactly one")
        if table_own_id is not None:
            expected = 1 if table_own_id else 0
            count = len(envelope_positions["self"])
            if count != expected:
                out.add("R9", file_name, path,
                        f"the table has {count} fields of type self, and its format's own_id is {_show(table_own_id)}")

    return fields_by_name


def _referenced_structs(type_spec: Any) -> List[str]:
    """The struct a type names, directly or as the element of lists nested to any depth."""
    while isinstance(type_spec, dict) and len(type_spec) == 1:
        key, value = next(iter(type_spec.items()))
        if key == "struct" and isinstance(value, str):
            return [value]
        if key != "list":
            break
        type_spec = value
    return []


def _check_struct_cycles(structs_file: str, struct_list: List[Any], ctx: _Context, out: _Findings) -> None:
    """R5: no struct contains itself through any path of struct and list types."""
    uses: Dict[str, List[Tuple[str, str]]] = {}
    for st in ctx.structs_by_name.values():
        edges: List[Tuple[str, str]] = []
        fields = st.get("fields")
        if isinstance(fields, list):
            for field in fields:
                if isinstance(field, dict) and _is_nonempty_str(field.get("name")):
                    for used in _referenced_structs(field.get("type")):
                        edges.append((field["name"], used))
        uses[st["name"]] = edges

    for index, st in enumerate(struct_list):
        if not isinstance(st, dict) or not _is_nonempty_str(st.get("name")):
            continue
        if ctx.structs_by_name.get(st["name"]) is not st:
            continue
        start = st["name"]
        # Depth-first over the "uses" edges, keeping the member path that reached each struct.
        stack: List[Tuple[str, str]] = [(used, f"{start}.{member}") for member, used in reversed(uses[start])]
        visited: Set[str] = set()
        while stack:
            current, through = stack.pop()
            if current == start:
                out.add("R5", structs_file, _element("structs", index), f"the struct {start} contains itself through {through}")
                break
            if current in visited or current not in uses:
                continue
            visited.add(current)
            for member, used in reversed(uses[current]):
                stack.append((used, f"{through}.{member}"))


def _check_formats(formats_file: str, formats_doc: Dict[str, Any], ctx: _Context, out: _Findings) -> None:
    """R1, R2, R3, R31."""
    _check_members(formats_doc, FORMATS_DOC_MEMBERS, {}, "R1", formats_file, "", out)

    stream_kinds = formats_doc.get("stream_kinds")
    if "stream_kinds" in formats_doc and not isinstance(stream_kinds, list):
        out.add("R3", formats_file, "stream_kinds", f"{_show(stream_kinds)} is not a list")
    elif isinstance(stream_kinds, list):
        seen_codes: Set[int] = set()
        for index, sk in enumerate(stream_kinds):
            path = _element("stream_kinds", index)
            if not isinstance(sk, dict):
                out.add("R3", formats_file, path, f"{_show(sk)} is not a stream kind object")
                continue
            _check_members(sk, STREAM_KIND_MEMBERS, {}, "R3", formats_file, path, out)
            code = sk.get("code")
            if "code" in sk:
                if not _is_pos_int(code):
                    out.add("R3", formats_file, _member(path, "code"), f"{_show(code)} is not a positive integer")
                elif code in seen_codes:
                    out.add("R3", formats_file, _member(path, "code"), f"the stream kind code {code} appears twice")
                else:
                    seen_codes.add(code)
            name = sk.get("name")
            if "name" in sk:
                if not isinstance(name, str) or name not in STREAM_KIND_ENUM:
                    out.add("R3", formats_file, _member(path, "name"),
                            f"{_show(name)} is not one of {', '.join(STREAM_KIND_ENUM)}")
                elif name in ctx.declared_stream_kinds:
                    out.add("R3", formats_file, _member(path, "name"), f"the stream kind {name} appears twice")
                else:
                    ctx.declared_stream_kinds.add(name)

    fmt_list = formats_doc.get("formats")
    if "formats" in formats_doc and not isinstance(fmt_list, list):
        out.add("R1", formats_file, "formats", f"{_show(fmt_list)} is not a list")
        return
    if not isinstance(fmt_list, list):
        return
    seen_codes = set()
    for index, entry in enumerate(fmt_list):
        path = _element("formats", index)
        if not isinstance(entry, dict):
            out.add("R1", formats_file, path, f"{_show(entry)} is not a format object")
            continue
        _check_members(entry, FORMAT_MEMBERS, FORMAT_OPTIONAL_MEMBERS, "R1", formats_file, path, out)
        code = entry.get("code")
        if "code" in entry:
            if not _is_pos_int(code):
                out.add("R1", formats_file, _member(path, "code"), f"{_show(code)} is not a positive integer")
            elif code in seen_codes:
                out.add("R1", formats_file, _member(path, "code"), f"the format code {code} appears twice")
            else:
                seen_codes.add(code)
        name = entry.get("format")
        label = name if _is_nonempty_str(name) else path
        if "format" in entry:
            if not _is_nonempty_str(name):
                out.add("R1", formats_file, _member(path, "format"), f"{_show(name)} is not a format name")
            elif name in ctx.formats_by_name:
                out.add("R1", formats_file, _member(path, "format"), f"the format {name} appears twice")
            else:
                ctx.formats_by_name[name] = entry

        own_id = entry.get("own_id")
        if "own_id" in entry and not isinstance(own_id, bool):
            out.add("R2", formats_file, _member(path, "own_id"), f"{_show(own_id)} is not a bool on {label}")
        elif isinstance(own_id, bool):
            # With an own id the preamble is a non-empty string, and so is the domain unless it is null: a null domain
            # leaves the domain to each of the format's tables (R30).
            for key, may_be_null in (("preamble", False), ("domain", True)):
                if key not in entry:
                    continue
                value = entry.get(key)
                if own_id and not (_is_nonempty_str(value) or (may_be_null and value is None)):
                    expected = "a non-empty string or null" if may_be_null else "a non-empty string"
                    out.add("R2", formats_file, _member(path, key),
                            f"{_show(value)} is not {expected}, and {label} has an own id")
                elif not own_id and value is not None:
                    out.add("R2", formats_file, _member(path, key), f"{_show(value)} is not null, and {label} has no own id")
            if "content_domain" in entry:
                content_domain = entry.get("content_domain")
                if not own_id:
                    out.add("R2", formats_file, _member(path, "content_domain"),
                            f"{label} has no own id, so it declares no content_domain")
                elif not _is_nonempty_str(content_domain):
                    out.add("R2", formats_file, _member(path, "content_domain"),
                            f"{_show(content_domain)} is not a non-empty string on {label}")

        scope = entry.get("scope")
        if "scope" in entry and (not isinstance(scope, str) or scope not in SCOPE_ENUM):
            out.add("R3", formats_file, _member(path, "scope"), f"{_show(scope)} is not one of {', '.join(SCOPE_ENUM)} on {label}")
        owning_stream = entry.get("owning_stream")
        if "owning_stream" in entry and (not isinstance(owning_stream, str)
                                         or owning_stream not in ctx.declared_stream_kinds):
            out.add("R3", formats_file, _member(path, "owning_stream"),
                    f"{_show(owning_stream)} is not a declared stream kind on {label}")
        reference_only = entry.get("reference_only")
        if "reference_only" in entry and not isinstance(reference_only, bool):
            out.add("R3", formats_file, _member(path, "reference_only"), f"{_show(reference_only)} is not a bool on {label}")
        transaction_root = entry.get("transaction_root")
        if "transaction_root" in entry and not isinstance(transaction_root, bool):
            out.add("R31", formats_file, _member(path, "transaction_root"),
                    f"{_show(transaction_root)} is not a bool on {label}")


def _check_codecs(codecs_file: str, codecs_doc: Dict[str, Any], out: _Findings) -> None:
    """R4."""
    _check_members(codecs_doc, CODECS_DOC_MEMBERS, {}, "R4", codecs_file, "", out)
    versions = codecs_doc.get("container_versions")
    seen: Set[int] = set()
    if "container_versions" in codecs_doc:
        if not isinstance(versions, list) or len(versions) == 0:
            out.add("R4", codecs_file, "container_versions", f"{_show(versions)} is not a non-empty list")
        else:
            for index, version in enumerate(versions):
                path = _element("container_versions", index)
                if not _is_pos_int(version):
                    out.add("R4", codecs_file, path, f"{_show(version)} is not a positive integer")
                elif version in seen:
                    out.add("R4", codecs_file, path, f"the container version {version} appears twice")
                else:
                    seen.add(version)

    if "write_container_version" in codecs_doc:
        write_version = codecs_doc["write_container_version"]
        if not _is_int(write_version):
            out.add("R4", codecs_file, "write_container_version", f"{_show(write_version)} is not an integer")
        elif isinstance(versions, list) and write_version not in seen:
            out.add("R4", codecs_file, "write_container_version",
                    f"{_show(write_version)} is not an element of container_versions")

    codec_list = codecs_doc.get("codecs")
    if "codecs" in codecs_doc and not isinstance(codec_list, list):
        out.add("R4", codecs_file, "codecs", f"{_show(codec_list)} is not a list")
        return
    if not isinstance(codec_list, list):
        return
    seen_ids: Set[int] = set()
    for index, entry in enumerate(codec_list):
        path = _element("codecs", index)
        if not isinstance(entry, dict):
            out.add("R4", codecs_file, path, f"{_show(entry)} is not a codec object")
            continue
        _check_members(entry, CODEC_MEMBERS, {}, "R4", codecs_file, path, out)
        codec_id = entry.get("id")
        if "id" in entry:
            if not _is_nonneg_int(codec_id):
                out.add("R4", codecs_file, _member(path, "id"), f"{_show(codec_id)} is not a non-negative integer")
            elif codec_id in seen_ids:
                out.add("R4", codecs_file, _member(path, "id"), f"the codec id {codec_id} appears twice")
            else:
                seen_ids.add(codec_id)
        name = entry.get("name")
        if "name" in entry and not _is_nonempty_str(name):
            out.add("R4", codecs_file, _member(path, "name"), f"{_show(name)} is not a codec name")
        construction = entry.get("construction")
        if "construction" in entry and (not isinstance(construction, str) or construction not in CODEC_ENUM):
            out.add("R4", codecs_file, _member(path, "construction"),
                    f"{_show(construction)} is not one of {', '.join(CODEC_ENUM)}")


def _check_dictionaries(dictionaries_file: str, dictionaries_doc: Dict[str, Any], out: _Findings) -> None:
    """R17 (members), R18 (types and ranges) and R19 (duplicate ids)."""
    _check_members(dictionaries_doc, DICTIONARIES_DOC_MEMBERS, {}, "R17", dictionaries_file, "", out)
    entries = dictionaries_doc.get("dictionaries")
    if "dictionaries" in dictionaries_doc and not isinstance(entries, list):
        out.add("R18", dictionaries_file, "dictionaries", f"{_show(entries)} is not a list of dictionaries")
        return
    if not isinstance(entries, list):
        return

    seen_ids: Set[int] = set()
    for index, entry in enumerate(entries):
        path = _element("dictionaries", index)
        if not isinstance(entry, dict):
            out.add("R18", dictionaries_file, path, f"{_show(entry)} is not a dictionary object")
            continue
        _check_members(entry, DICTIONARY_MEMBERS, {}, "R17", dictionaries_file, path, out)

        entry_id = entry.get("id")
        if "id" in entry:
            if not _is_pos_int(entry_id) or entry_id > UINT32_LIMIT:
                out.add("R18", dictionaries_file, _member(path, "id"),
                        f"{_show(entry_id)} is not a positive integer that fits in {UINT32_LIMIT}")
            elif entry_id in seen_ids:
                out.add("R19", dictionaries_file, _member(path, "id"),
                        f"the dictionary id {entry_id} appears twice")
            else:
                seen_ids.add(entry_id)

        sha256 = entry.get("sha256")
        if "sha256" in entry and not _is_sha256_hex(sha256):
            out.add("R18", dictionaries_file, _member(path, "sha256"),
                    f"{_show(sha256)} is not 64 lower-case hexadecimal digits")

        byte_length = entry.get("byte_length")
        if "byte_length" in entry and not (_is_pos_int(byte_length) and byte_length <= UINT64_LIMIT):
            out.add("R18", dictionaries_file, _member(path, "byte_length"),
                    f"{_show(byte_length)} is not a positive integer that fits in {UINT64_LIMIT}")

        versions = entry.get("field_table_versions")
        if "field_table_versions" in entry:
            versions_path = _member(path, "field_table_versions")
            if not isinstance(versions, list) or len(versions) == 0:
                out.add("R18", dictionaries_file, versions_path, f"{_show(versions)} is not a non-empty list")
            else:
                for position, version in enumerate(versions):
                    if not _is_pos_int(version):
                        out.add("R18", dictionaries_file, _element(versions_path, position),
                                f"{_show(version)} is not a positive integer")

        command = entry.get("corpus_command")
        if "corpus_command" in entry:
            command_path = _member(path, "corpus_command")
            if not isinstance(command, list) or len(command) == 0:
                out.add("R18", dictionaries_file, command_path, f"{_show(command)} is not a non-empty list")
            else:
                for position, argument in enumerate(command):
                    if not _is_nonempty_str(argument):
                        out.add("R18", dictionaries_file, _element(command_path, position),
                                f"{_show(argument)} is not a non-empty string")

        trainer = entry.get("trainer")
        if "trainer" in entry:
            trainer_path = _member(path, "trainer")
            if not isinstance(trainer, dict):
                out.add("R18", dictionaries_file, trainer_path, f"{_show(trainer)} is not an object")
            else:
                _check_members(trainer, TRAINER_MEMBERS, {}, "R17", dictionaries_file, trainer_path, out)
                for key in TRAINER_MEMBERS:
                    if key in trainer and not _is_int(trainer[key]):
                        out.add("R18", dictionaries_file, _member(trainer_path, key),
                                f"{_show(trainer[key])} is not an integer")


def _check_configuration(
    configuration_file: str, configuration_doc: Dict[str, Any], codec_ids: Set[int], out: _Findings
) -> None:
    """R20 (members), R21 (types), R22 (a default outside min or allowed), R23 (default or default_from),
    R24 (source names), R25 (duplicate names), R26 (the closed set of setting names), R27 (members that fit the
    setting's kind), R28 (integers that fit the 64-bit signed range), R33 (the write codec names declared codec
    ids) and R34 (the default restart frame size is not above the default of the largest one a reader accepts).
    codec_ids are the ids the loaded codec registry declares."""
    _check_members(configuration_doc, CONFIGURATION_DOC_MEMBERS, {}, "R20", configuration_file, "", out)
    entries = configuration_doc.get("settings")
    if "settings" in configuration_doc and not isinstance(entries, list):
        out.add("R21", configuration_file, "settings", f"{_show(entries)} is not a list of settings")
        return
    if not isinstance(entries, list):
        return

    seen_names: Set[str] = set()
    for index, entry in enumerate(entries):
        path = _element("settings", index)
        if not isinstance(entry, dict):
            out.add("R21", configuration_file, path, f"{_show(entry)} is not a setting object")
            continue
        _check_members(entry, CONFIGURATION_SETTING_MEMBERS, CONFIGURATION_SETTING_OPTIONAL_MEMBERS,
                       "R20", configuration_file, path, out)

        name = entry.get("name")
        label = name if _is_nonempty_str(name) else path
        if "name" in entry:
            if not _is_nonempty_str(name):
                out.add("R21", configuration_file, _member(path, "name"), f"{_show(name)} is not a setting name")
            elif name in seen_names:
                out.add("R25", configuration_file, _member(path, "name"), f"the setting name {name} appears twice")
            else:
                seen_names.add(name)
                if name not in CONFIGURATION_SETTINGS:
                    out.add("R26", configuration_file, _member(path, "name"),
                            f"{_show(name)} is not a declared setting")

        has_default = "default" in entry
        has_source = "default_from" in entry
        if has_default and has_source:
            out.add("R23", configuration_file, path, f"{label} has both default and default_from")
        elif not has_default and not has_source:
            out.add("R23", configuration_file, path, f"{label} has neither default nor default_from")

        default = entry.get("default")
        if has_default and default is not None and not _is_int(default):
            out.add("R21", configuration_file, _member(path, "default"),
                    f"{_show(default)} is not an integer or null on {label}")

        minimum = entry.get("min")
        if "min" in entry and not _is_int(minimum):
            out.add("R21", configuration_file, _member(path, "min"), f"{_show(minimum)} is not an integer on {label}")

        allowed = entry.get("allowed")
        allowed_ok = False
        if "allowed" in entry:
            if not isinstance(allowed, list) or len(allowed) == 0:
                out.add("R21", configuration_file, _member(path, "allowed"),
                        f"{_show(allowed)} is not a non-empty list on {label}")
            elif any(not _is_int(value) for value in allowed):
                out.add("R21", configuration_file, _member(path, "allowed"),
                        f"{_show(allowed)} is not a list of integers on {label}")
            else:
                allowed_ok = True

        source = entry.get("default_from")
        if "default_from" in entry:
            if not _is_nonempty_str(source):
                out.add("R21", configuration_file, _member(path, "default_from"),
                        f"{_show(source)} is not a source name on {label}")
            elif source not in CONFIGURATION_SOURCES:
                out.add("R24", configuration_file, _member(path, "default_from"),
                        f"{_show(source)} is not a declared source on {label}")

        declared = CONFIGURATION_SETTINGS.get(name) if _is_nonempty_str(name) else None
        if declared is not None:
            kind, declared_source = declared
            if kind == "source":
                if has_default and not has_source:
                    out.add("R27", configuration_file, _member(path, "default"),
                            f"{label} takes its value from the source {declared_source}, not a default")
                if (has_source and _is_nonempty_str(source) and source in CONFIGURATION_SOURCES
                        and source != declared_source):
                    out.add("R27", configuration_file, _member(path, "default_from"),
                            f"{source} is not the source of {label}, which reads {declared_source}")
                for member in ("min", "allowed"):
                    if member in entry:
                        out.add("R27", configuration_file, _member(path, member),
                                f"{label} takes its value from the source {declared_source}, "
                                f"not a declared {member}")
            else:
                if kind == "number" and has_default and default is None:
                    out.add("R27", configuration_file, _member(path, "default"),
                            f"null is not an integer on {label}")
                if has_source:
                    declared_value = "a number" if kind == "number" else "an integer or null"
                    out.add("R27", configuration_file, _member(path, "default_from"),
                            f"{label} takes {declared_value}, not a source")

        # R33: the write codec names the ids a store may write with, so it must declare allowed and a default, and
        # every one of those values must be a codec id the loaded registry declares. R26 requires the setting itself.
        if name == "write_codec":
            if "allowed" not in entry:
                out.add("R33", configuration_file, _member(path, "allowed"), "missing")
            if "default" not in entry:
                out.add("R33", configuration_file, _member(path, "default"), "missing")
            elif default is None:
                out.add("R33", configuration_file, _member(path, "default"),
                        f"null is not a codec id on {label}")
            if isinstance(allowed, list):
                for position, value in enumerate(allowed):
                    if _is_int(value) and value not in codec_ids:
                        out.add("R33", configuration_file, _element(_member(path, "allowed"), position),
                                f"{_show(value)} is not a declared codec id on {label}")
            if _is_int(default) and default not in codec_ids:
                out.add("R33", configuration_file, _member(path, "default"),
                        f"{_show(default)} is not a declared codec id on {label}")

        if _is_int(default) and not _is_int64(default):
            out.add("R28", configuration_file, _member(path, "default"),
                    f"{default} does not fit in the 64-bit signed range on {label}")
        if _is_int(minimum) and not _is_int64(minimum):
            out.add("R28", configuration_file, _member(path, "min"),
                    f"{minimum} does not fit in the 64-bit signed range on {label}")
        if allowed_ok and not all(_is_int64(value) for value in allowed):
            out.add("R28", configuration_file, _member(path, "allowed"),
                    f"{_show(allowed)} does not fit in the 64-bit signed range on {label}")

        if _is_int(default):
            if _is_int(minimum) and default < minimum:
                out.add("R22", configuration_file, _member(path, "default"),
                        f"{default} is below the minimum {minimum} on {label}")
            if allowed_ok and default not in allowed:
                out.add("R22", configuration_file, _member(path, "default"),
                        f"{default} is not one of {_sorted_names(allowed)} on {label}")

    for required in CONFIGURATION_SETTINGS:
        if required not in seen_names:
            out.add("R26", configuration_file, "settings", f"the setting {required} is missing")

    # R34: a store writes frames of the restart frame size it declares, and a reader refuses a profile that declares more
    # than the largest size it accepts, so the default of the first may not be above the default of the second.
    by_name: Dict[str, Tuple[int, Dict[str, Any]]] = {}
    for index, entry in enumerate(entries):
        if isinstance(entry, dict) and _is_nonempty_str(entry.get("name")) and entry["name"] not in by_name:
            by_name[entry["name"]] = (index, entry)
    if "restart_frame_k" in by_name and "decoder_max_restart_frame_k" in by_name:
        k_index, k_entry = by_name["restart_frame_k"]
        max_index, max_entry = by_name["decoder_max_restart_frame_k"]
        k_default = k_entry.get("default")
        max_default = max_entry.get("default")
        if _is_int(k_default) and _is_int(max_default) and k_default > max_default:
            out.add("R34", configuration_file, _member(_element("settings", k_index), "default"),
                    f"{k_default} is above the default {max_default} of decoder_max_restart_frame_k "
                    f"(settings[{max_index}])")


def _check_structs(structs_file: str, structs_doc: Dict[str, Any], ctx: _Context, out: _Findings) -> None:
    """R5 and the field rules of every struct."""
    _check_members(structs_doc, STRUCTS_DOC_MEMBERS, {}, "R5", structs_file, "", out)
    struct_list = structs_doc.get("structs")
    if "structs" in structs_doc and not isinstance(struct_list, list):
        out.add("R5", structs_file, "structs", f"{_show(struct_list)} is not a list")
        return
    if not isinstance(struct_list, list):
        return
    for index, st in enumerate(struct_list):
        path = _element("structs", index)
        if not isinstance(st, dict):
            out.add("R5", structs_file, path, f"{_show(st)} is not a struct object")
            continue
        _check_members(st, STRUCT_MEMBERS, {}, "R5", structs_file, path, out)
        name = st.get("name")
        if "name" not in st:
            continue
        if not _is_nonempty_str(name):
            out.add("R5", structs_file, _member(path, "name"), f"{_show(name)} is not a struct name")
        elif name in ctx.structs_by_name:
            out.add("R5", structs_file, _member(path, "name"), f"the struct name {name} appears twice")
        else:
            ctx.structs_by_name[name] = st

    for index, st in enumerate(struct_list):
        if isinstance(st, dict) and "fields" in st:
            _check_field_list(st.get("fields"), structs_file, _member(_element("structs", index), "fields"),
                              False, None, ctx, out)
    _check_struct_cycles(structs_file, struct_list, ctx, out)


# A JSON Schema node to resolve: (node, the document it is in, the $refs followed to reach it, the document's name).
_SchemaNode = Tuple[Any, Dict[str, Any], Tuple[Tuple[str, str], ...], str]


def _resolve_schema_types(
    node: Any,
    root_doc: Dict[str, Any],
    json_schema_dir: Path,
    seen_refs: Tuple[Tuple[str, str], ...],
    doc_name: str,
    report: Any,
) -> Optional[Set[str]]:
    """Section 3.5's schema side. Returns the type set, or None for any type.

    $ref chains and oneOf/anyOf alternatives are followed depth-first with an explicit stack, not by recursion: the
    result is the union of the type sets reached, or None as soon as one alternative admits any type."""
    union: Set[str] = set()
    pending: List[_SchemaNode] = [(node, root_doc, seen_refs, doc_name)]
    while pending:
        node, root_doc, seen_refs, doc_name = pending.pop()
        step = _schema_node_types(node, root_doc, json_schema_dir, seen_refs, doc_name, report)
        if step is None:
            return None
        if isinstance(step, set):
            union |= step
        else:
            pending.extend(reversed(step))
    return union


def _schema_node_types(
    node: Any,
    root_doc: Dict[str, Any],
    json_schema_dir: Path,
    seen_refs: Tuple[Tuple[str, str], ...],
    doc_name: str,
    report: Any,
) -> Any:
    """One node of section 3.5's schema side: its type set, None for any type, or the list of nodes it stands for
    (the target of its $ref, or its alternatives)."""
    if not isinstance(node, dict):
        return None

    if "$ref" in node:
        ref = node["$ref"]
        if not isinstance(ref, str):
            report(f"the $ref {_show(ref)} is not a string")
            return set()
        key = (doc_name, ref)
        if key in seen_refs:
            report(f"the $ref {ref} refers back to itself")
            return set()
        seen_refs = seen_refs + (key,)
        if ref.startswith("#/"):
            target: Any = root_doc
            for part in ref[2:].split("/"):
                part = part.replace("~1", "/").replace("~0", "~")
                if not isinstance(target, dict) or part not in target:
                    report(f"the $ref {ref} does not resolve in {doc_name}")
                    return set()
                target = target[part]
            return [(target, root_doc, seen_refs, doc_name)]
        if not _names_a_file_inside(json_schema_dir, ref):
            report(f"the $ref {ref} names a file outside the JSON Schema directory")
            return set()
        try:
            ref_doc = parse_json_text((json_schema_dir / ref).read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, ValueError) as exc:
            report(f"the $ref {ref} cannot be loaded: {exc}")
            return set()
        if not isinstance(ref_doc, dict):
            report(f"the $ref {ref} is not a JSON object")
            return set()
        return [(ref_doc, ref_doc, seen_refs, ref)]

    if "type" in node:
        declared = node["type"]
        if isinstance(declared, str):
            return {declared}
        if isinstance(declared, list) and all(isinstance(x, str) for x in declared):
            return set(declared)
        report(f"the schema type {_show(declared)} is not a type name or a list of them")
        return set()

    if "const" in node:
        return {_json_value_type(node["const"])}

    if "enum" in node and isinstance(node["enum"], list):
        return {_json_value_type(v) for v in node["enum"]}

    for combinator in ("oneOf", "anyOf"):
        if combinator in node and isinstance(node[combinator], list):
            return [(alternative, root_doc, seen_refs, doc_name) for alternative in node[combinator]]

    return None


def _json_value_type(value: Any) -> str:
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    return "object"


def _sorted_names(names: Iterable[Any]) -> str:
    return "[" + ", ".join(sorted(str(n) for n in names)) + "]"


def _check_json_schema_agreement(
    table: Dict[str, Any], table_file: str, json_schema_dir: Path, out: _Findings
) -> None:
    """R13."""
    if "json_schema" not in table:
        return
    schema_name = table.get("json_schema")
    if not _is_nonempty_str(schema_name):
        out.add("R13", table_file, "json_schema", f"{_show(schema_name)} is not a file name")
        return
    if not _names_a_file_inside(json_schema_dir, schema_name):
        out.add("R13", table_file, "json_schema", f"{_show(schema_name)} names a file outside the JSON Schema directory")
        return
    try:
        schema_doc = parse_json_text((json_schema_dir / schema_name).read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, ValueError) as exc:
        out.add("R13", table_file, "json_schema", f"{schema_name} cannot be loaded from the JSON Schema directory: {exc}")
        return
    if not isinstance(schema_doc, dict) or not isinstance(schema_doc.get("properties"), dict):
        out.add("R13", table_file, "json_schema", f"{schema_name} has no properties object")
        return
    properties = schema_doc["properties"]

    fields = table.get("fields")
    if not isinstance(fields, list):
        return
    named = [(i, f) for i, f in enumerate(fields) if isinstance(f, dict) and _is_nonempty_str(f.get("name"))]
    table_names = {f["name"] for _, f in named}
    schema_names = set(properties.keys())
    if table_names != schema_names:
        out.add("R13", table_file, "fields",
                f"the field names differ from the properties of {schema_name}: "
                f"only in the table {_sorted_names(table_names - schema_names)}, "
                f"only in the schema {_sorted_names(schema_names - table_names)}")

    required_raw = schema_doc.get("required", [])
    if not isinstance(required_raw, list) or not all(isinstance(r, str) for r in required_raw):
        out.add("R13", table_file, "json_schema", f"the required list of {schema_name} is not a list of names")
    else:
        schema_required = set(required_raw)
        table_required = {f["name"] for _, f in named
                          if f.get("presence") != "absent-unless-set" and "requires" not in f}
        if table_required != schema_required:
            out.add("R13", table_file, "fields",
                    f"the required fields differ from the required list of {schema_name}: "
                    f"only in the table {_sorted_names(table_required - schema_required)}, "
                    f"only in the schema {_sorted_names(schema_required - table_required)}")

    for index, field in named:
        name = field["name"]
        if name not in properties:
            continue
        field_type = field.get("type")
        if isinstance(field_type, str):
            kind = field_type
        elif isinstance(field_type, dict) and len(field_type) == 1:
            kind = next(iter(field_type.keys()))
        else:
            continue
        if kind not in TABLE_JSON_TYPES:
            continue
        type_path = _member(_element("fields", index), "type")

        def report(message: str, type_path: str = type_path, name: str = name) -> None:
            out.add("R13", table_file, type_path, f"{message} (property {name} of {schema_name})")

        schema_types = _resolve_schema_types(properties[name], schema_doc, json_schema_dir, (), schema_name, report)
        table_types = TABLE_JSON_TYPES[kind]
        if table_types is None:
            continue
        expected = set(table_types)
        if field.get("presence") == "nullable":
            expected.add("null")
        if schema_types != expected:
            shown = "any" if schema_types is None else _sorted_names(schema_types)
            out.add("R13", table_file, type_path,
                    f"{name} has the JSON types {_sorted_names(expected)}, and {schema_name} declares {shown}")


def _envelope_field_names(fields: Any) -> List[Tuple[str, int, str]]:
    """The (type, position, name) of each field of the list whose type is an envelope type and whose name is a name."""
    found: List[Tuple[str, int, str]] = []
    if not isinstance(fields, list):
        return found
    for index, field in enumerate(fields):
        if not isinstance(field, dict):
            continue
        kind = field.get("type")
        name = field.get("name")
        if isinstance(kind, str) and kind in ENVELOPE_TYPES and _is_nonempty_str(name):
            found.append((kind, index, name))
    return found


def _check_envelope_names(
    formats_file: str,
    formats_doc: Any,
    table_files: List[str],
    tables: List[Any],
    ctx: _Context,
    out: _Findings,
) -> None:
    """R29: every table's format field has the one name of the first table's; within a format, every table's version
    field and every table's self field have the name of the format's first table's; every registered format has a
    table. A record names its envelope members under these names, so the codec and the record walk read them from
    the tables."""
    format_reference: Optional[Tuple[str, str]] = None
    # format -> envelope type -> (name, file of the first table that gave it)
    references: Dict[str, Dict[str, Tuple[str, str]]] = {}
    tabled: Set[str] = set()
    for table_file, table in zip(table_files, tables):
        if not isinstance(table, dict):
            continue
        fmt = table.get("format")
        registered = isinstance(fmt, str) and fmt in ctx.formats_by_name
        if registered:
            tabled.add(fmt)
        for kind, index, name in _envelope_field_names(table.get("fields")):
            path = _member(_element("fields", index), "name")
            if kind == "format":
                if format_reference is None:
                    format_reference = (name, table_file)
                elif name != format_reference[0]:
                    out.add("R29", table_file, path, f"the format field is named {name}, and {format_reference[1]} "
                                                     f"names it {format_reference[0]}")
                continue
            if not registered:
                continue
            reference = references.setdefault(fmt, {}).get(kind)
            if reference is None:
                references[fmt][kind] = (name, table_file)
            elif name != reference[0]:
                out.add("R29", table_file, path,
                        f"the {kind} field of {fmt} is named {name}, and {reference[1]} names it {reference[0]}")

    fmt_list = formats_doc.get("formats") if isinstance(formats_doc, dict) else None
    if not isinstance(fmt_list, list):
        return
    for index, entry in enumerate(fmt_list):
        name = entry.get("format") if isinstance(entry, dict) else None
        if not isinstance(name, str) or ctx.formats_by_name.get(name) is not entry:
            continue
        if name not in tabled:
            out.add("R29", formats_file, _element("formats", index), f"the format {name} has no table")


def envelope_members(loaded: Dict[str, Any]) -> Tuple[str, Dict[str, Tuple[str, str]]]:
    """The envelope member names R29 makes one per table set and per format, over data that check_data accepted: the
    name of every table's format field, and for each format with a table the names of its tables' version field and
    self field (the self field's name is empty for a format without an own id)."""
    format_member = ""
    by_format: Dict[str, Tuple[str, str]] = {}
    for table in loaded["tables"]:
        names = {kind: "" for kind in ENVELOPE_TYPES}
        for kind, _, name in _envelope_field_names(table["fields"]):
            names[kind] = name
        if not format_member:
            format_member = names["format"]
        by_format.setdefault(table["format"], (names["version"], names["self"]))
    return format_member, by_format


def _check_table_domain(
    table_file: str, hash_obj: Dict[str, Any], fmt: str, fmt_entry: Dict[str, Any], out: _Findings
) -> None:
    """R30: a table's own ids are hashed under one domain. A format with an own id whose registry entry declares a
    domain gives it to tables that declare none, while a table may override it via hash.domain; a format with an own id
    whose registry domain is null leaves it to its tables, and every one of them declares one in hash.domain; a format
    without an own id has no domain, so none of its tables declares one. A registry entry that R2 refuses is left to
    R2."""
    own_id = fmt_entry.get("own_id")
    registry_domain = fmt_entry.get("domain")
    declared = "domain" in hash_obj
    if own_id is False:
        if declared:
            out.add("R30", table_file, "hash.domain", f"{fmt} has no own id, so its tables declare no domain")
    elif own_id is True and "domain" in fmt_entry and registry_domain is None:
        if not declared:
            out.add("R30", table_file, "hash.domain", f"missing, and {fmt} declares no domain in the format registry")


def _resolved_domain(fmt_entry: Dict[str, Any], hash_obj: Dict[str, Any]) -> Optional[str]:
    """The domain a table's own ids are hashed under: the table's own when declared, else its format's registry domain;
    empty for a format without an own id. None when the data gives no valid domain, which check_data reports
    (R2, R11, R30)."""
    registry_domain = fmt_entry.get("domain")
    declared = "domain" in hash_obj
    if fmt_entry.get("own_id") is not True:
        return "" if "domain" in fmt_entry and registry_domain is None and not declared else None
    if "domain" not in fmt_entry or not (registry_domain is None or _is_nonempty_str(registry_domain)):
        return None
    if declared:
        return hash_obj["domain"] if _is_nonempty_str(hash_obj.get("domain")) else None
    if _is_nonempty_str(registry_domain):
        return registry_domain
    return None


def _embedded_reaches(
    type_spec: Any,
    field_name: Any,
    structs_on_the_way: Tuple[str, ...],
    ctx: _Context,
    kinds: Tuple[str, ...] = EMBEDDED_TYPE_KINDS,
) -> List[Tuple[Tuple[str, ...], Any, str]]:
    """Every embedded target a type reaches at any depth through list elements and the fields of the structs it names,
    as (the structs on the way, the field that declares the target, the target format). A struct already on the way is
    not entered again, so a cycle R5 refuses still ends."""
    found: List[Tuple[Tuple[str, ...], Any, str]] = []
    pending: List[Tuple[Any, Any, Tuple[str, ...]]] = [(type_spec, field_name, structs_on_the_way)]
    while pending:
        spec, leaf, via = pending.pop()
        if not isinstance(spec, dict) or len(spec) != 1:
            continue
        key, value = next(iter(spec.items()))
        if key in kinds:
            if isinstance(value, list):
                found.extend((via, leaf, target) for target in value if isinstance(target, str))
        elif key == "list":
            pending.append((value, leaf, via))
        elif key == "struct" and isinstance(value, str) and value not in via:
            struct = ctx.structs_by_name.get(value)
            if struct is not None and isinstance(struct.get("fields"), list):
                pending.extend((field.get("type"), field.get("name"), via + (value,))
                               for field in reversed(struct["fields"]) if isinstance(field, dict))
    return found


def _check_content_domains(
    formats_file: str,
    formats_doc: Any,
    table_files: List[str],
    tables: List[Any],
    out: _Findings,
) -> None:
    """R2: no format's content_domain equals any id domain (from the format registry or any table's hash.domain), no two
    formats share a content_domain, and no two formats share an id domain (the tables of one format share its domain)."""
    fmt_list = formats_doc.get("formats") if isinstance(formats_doc, dict) else None
    if not isinstance(fmt_list, list):
        return
    id_domains: Dict[str, str] = {}
    id_domain_owner: Dict[str, str] = {}

    def note_id_domain(domain: str, owner_format: str, where_file: str, where_path: str, label: str) -> None:
        owner = id_domain_owner.setdefault(domain, owner_format)
        if owner != owner_format:
            out.add("R2", where_file, where_path, f"{_show(domain)} is the id domain of {owner} and of {owner_format}")
        id_domains.setdefault(domain, label)

    for index, entry in enumerate(fmt_list):
        if not isinstance(entry, dict) or entry.get("own_id") is not True:
            continue
        domain = entry.get("domain")
        if _is_nonempty_str(domain):
            label = entry["format"] if _is_nonempty_str(entry.get("format")) else _element("formats", index)
            note_id_domain(domain, label, formats_file, _member(_element("formats", index), "domain"),
                           f"the id domain of {label}")
    for table_file, table in zip(table_files, tables):
        if not isinstance(table, dict):
            continue
        hash_obj = table.get("hash")
        if isinstance(hash_obj, dict) and _is_nonempty_str(hash_obj.get("domain")):
            table_format = table.get("format") if _is_nonempty_str(table.get("format")) else table_file
            note_id_domain(hash_obj["domain"], table_format, table_file, "hash.domain",
                           f"the id domain of {table_file}")
    content_domain_owner: Dict[str, str] = {}
    for index, entry in enumerate(fmt_list):
        if not isinstance(entry, dict) or entry.get("own_id") is not True:
            continue
        content_domain = entry.get("content_domain")
        if not _is_nonempty_str(content_domain):
            continue
        path = _member(_element("formats", index), "content_domain")
        if content_domain in id_domains:
            out.add("R2", formats_file, path,
                    f"{_show(content_domain)} equals {id_domains[content_domain]}")
        label = entry["format"] if _is_nonempty_str(entry.get("format")) else _element("formats", index)
        owner = content_domain_owner.setdefault(content_domain, label)
        if owner != label:
            out.add("R2", formats_file, path,
                    f"{_show(content_domain)} is the content_domain of {owner} and of {label}")


def _check_shallow_tables(table_files: List[str], tables: List[Any], ctx: _Context, out: _Findings) -> None:
    """R35: a table whose hash rule is shallow belongs to an own-id format, reaches at least one embedded field at some
    struct or list depth, and any target format that could be asked for a content digest whose tables omit any member
    from their own-id hash declares a separate content_domain."""
    tables_by_format: Dict[str, List[Tuple[str, Dict[str, Any]]]] = {}
    shallow_streams: Set[str] = set()
    for table_file, table in zip(table_files, tables):
        if isinstance(table, dict) and isinstance(table.get("format"), str):
            tables_by_format.setdefault(table["format"], []).append((table_file, table))
            hash_obj = table.get("hash")
            if isinstance(hash_obj, dict) and hash_obj.get("rule") == "shallow":
                fmt_entry = ctx.formats_by_name.get(table["format"])
                if fmt_entry is not None and fmt_entry.get("own_id") is True:
                    stream = fmt_entry.get("owning_stream")
                    if _is_nonempty_str(stream):
                        shallow_streams.add(stream)

    for table_file, table in zip(table_files, tables):
        if not isinstance(table, dict):
            continue
        fmt = table.get("format")
        fmt_entry = ctx.formats_by_name.get(fmt) if isinstance(fmt, str) else None
        if fmt_entry is None:
            continue
        hash_obj = table.get("hash")
        is_shallow = isinstance(hash_obj, dict) and hash_obj.get("rule") == "shallow"
        if is_shallow:
            own_id = fmt_entry.get("own_id")
            if own_id is False:
                out.add("R35", table_file, "hash.rule",
                        f"{fmt} has no own id, so its tables declare no shallow hash rule")
                continue
            if own_id is not True:
                continue

        fields = table.get("fields")
        if is_shallow:
            shallow_reaches: List[Tuple[int, Any, Tuple[str, ...], Any, str]] = []
            if isinstance(fields, list):
                for index, field in enumerate(fields):
                    if not isinstance(field, dict):
                        continue
                    shallow_reaches.extend((index, field.get("name"), via, leaf, target)
                                           for via, leaf, target in _embedded_reaches(
                                               field.get("type"), field.get("name"), (), ctx, ("embedded",)))
            if not shallow_reaches:
                out.add("R35", table_file, "hash.rule",
                        "the shallow table reaches no embedded field at any struct or list depth")
                continue

        all_reaches: List[Tuple[int, Any, Tuple[str, ...], Any, str]] = []
        if isinstance(fields, list):
            for index, field in enumerate(fields):
                if not isinstance(field, dict):
                    continue
                all_reaches.extend((index, field.get("name"), via, leaf, target)
                                   for via, leaf, target in _embedded_reaches(
                                       field.get("type"), field.get("name"), (), ctx))

        parent_stream = fmt_entry.get("owning_stream")
        for index, name, via, leaf, target in all_reaches:
            target_entry = ctx.formats_by_name.get(target)
            if target_entry is None or target_entry.get("own_id") is not True:
                continue
            if _is_nonempty_str(target_entry.get("content_domain")):
                continue
            target_stream = target_entry.get("owning_stream")
            asked = (
                is_shallow
                or (_is_nonempty_str(target_stream) and target_stream in shallow_streams)
                or (target_entry.get("reference_only") is True
                    and _is_nonempty_str(parent_stream)
                    and parent_stream in shallow_streams)
            )
            if not asked:
                continue
            for target_table_file, target_table in tables_by_format.get(target, ()):
                target_hash = target_table.get("hash")
                omitted = target_hash.get("omit") if isinstance(target_hash, dict) else None
                if isinstance(omitted, list) and len(omitted) > 0:
                    label = name if isinstance(name, str) else _show(name)
                    if via:
                        subject = (f"the field {label}, which reaches the struct {' -> '.join(via)}, "
                                   f"whose field {_show(leaf)}")
                    else:
                        subject = f"the field {label}"
                    out.add("R35", table_file, _element("fields", index),
                            f"{subject} embeds {target}, whose table {target_table_file} omits {_show(omitted)} "
                            f"from its hash, and {target} declares no content_domain")
                    break


def _check_embedded_reach(table_files: List[str], tables: List[Any], ctx: _Context, out: _Findings) -> None:
    """R32's second half first: the formats that have a table declaring an embedded field at any depth, which a
    cross-stream embed of the format may not reach; then R31 and R32 over every field a table reaches at any depth.

    R31: a field whose embedded target list names a format that is not reference_only appears only in a table of a
    format whose registry entry declares transaction_root true. R32: a field whose embedded target's owning stream is
    not its own table's format streams may target only a format no table of which, at any version, declares an embedded
    field at any depth. A finding names the table's own field, the path by which it reaches the embedded field, and the
    target. A registry entry R3 or R31 refuses, and a target R7 refuses, are left to those rules."""
    embedded_formats: Set[Any] = set()
    reaches_by_table: List[List[Tuple[int, Any, Tuple[str, ...], Any, str]]] = []
    for table in tables:
        reaches: List[Tuple[int, Any, Tuple[str, ...], Any, str]] = []
        fields = table.get("fields") if isinstance(table, dict) else None
        if isinstance(fields, list):
            for index, field in enumerate(fields):
                if not isinstance(field, dict):
                    continue
                reaches.extend((index, field.get("name"), via, leaf, target)
                               for via, leaf, target in _embedded_reaches(field.get("type"), field.get("name"), (), ctx))
        reaches_by_table.append(reaches)
        fmt = table.get("format") if isinstance(table, dict) else None
        if reaches and isinstance(fmt, str):
            embedded_formats.add(fmt)

    for table_file, table, reaches in zip(table_files, tables, reaches_by_table):
        if not isinstance(table, dict):
            continue
        fmt = table.get("format")
        fmt_entry = ctx.formats_by_name.get(fmt) if isinstance(fmt, str) else None
        if fmt_entry is None:
            continue
        root = fmt_entry.get("transaction_root")
        stream = fmt_entry.get("owning_stream")
        for index, name, via, leaf, target in reaches:
            target_entry = ctx.formats_by_name.get(target)
            if target_entry is None:
                continue
            reference_only = target_entry.get("reference_only")
            target_stream = target_entry.get("owning_stream")
            label = name if isinstance(name, str) else _show(name)
            if via:
                subject = f"the field {label}, which reaches the struct {' -> '.join(via)}, whose field {_show(leaf)}"
            else:
                subject = f"the field {label}"
            path = _element("fields", index)
            if isinstance(reference_only, bool) and not reference_only and isinstance(root, bool) and not root:
                out.add("R31", table_file, path,
                        f"{subject} embeds {target}, which is not reference_only, and {fmt} is not a transaction root")
            if (_is_nonempty_str(stream) and _is_nonempty_str(target_stream) and target_stream != stream
                    and target in embedded_formats):
                out.add("R32", table_file, path,
                        f"{subject} embeds {target}, whose owning stream {target_stream} is not {fmt}'s {stream}, "
                        f"and a table of {target} embeds a record at some depth")


def check_data(loaded: Dict[str, Any], json_schema_dir: Any) -> List[str]:
    """R1-R13, R29-R32, R35 over loaded data that load_schema accepted. A json_schema_dir of None skips R13."""
    out = _Findings()
    schema = loaded.get("schema")
    if not isinstance(schema, dict):
        return out.lines
    formats_file = _schema_file_name(loaded, "formats")
    codecs_file = _schema_file_name(loaded, "codecs")
    structs_file = _schema_file_name(loaded, "structs")
    dictionaries_file = _schema_file_name(loaded, "dictionaries")
    configuration_file = _schema_file_name(loaded, "configuration")
    table_files = _table_file_names(loaded)
    tables = loaded.get("tables") or []

    _check_ascii_tree(schema, "schema.json", "", out)
    for file_name, doc in ((formats_file, loaded.get("formats")), (codecs_file, loaded.get("codecs")),
                           (structs_file, loaded.get("structs")),
                           (dictionaries_file, loaded.get("dictionaries")),
                           (configuration_file, loaded.get("configuration"))):
        if isinstance(doc, dict):
            _check_ascii_tree(doc, file_name, "", out)
    for file_name, doc in zip(table_files, tables):
        if isinstance(doc, dict):
            _check_ascii_tree(doc, file_name, "", out)

    if "field_table_version" in schema and not _is_pos_int(schema.get("field_table_version")):
        out.add("R6", "schema.json", "field_table_version",
                f"{_show(schema.get('field_table_version'))} is not a positive integer")

    ctx = _Context()
    if isinstance(loaded.get("formats"), dict):
        _check_formats(formats_file, loaded["formats"], ctx, out)
    if isinstance(loaded.get("codecs"), dict):
        _check_codecs(codecs_file, loaded["codecs"], out)
    if isinstance(loaded.get("structs"), dict):
        _check_structs(structs_file, loaded["structs"], ctx, out)
    if isinstance(loaded.get("dictionaries"), dict):
        _check_dictionaries(dictionaries_file, loaded["dictionaries"], out)
    # R33 reads the codec ids from the registry that was loaded; a registry R4 refuses contributes only the ids it
    # declares as non-negative integers.
    codec_ids: Set[int] = set()
    codecs_doc = loaded.get("codecs")
    if isinstance(codecs_doc, dict) and isinstance(codecs_doc.get("codecs"), list):
        codec_ids = {entry["id"] for entry in codecs_doc["codecs"]
                     if isinstance(entry, dict) and _is_nonneg_int(entry.get("id"))}
    if isinstance(loaded.get("configuration"), dict):
        _check_configuration(configuration_file, loaded["configuration"], codec_ids, out)

    seen_tables: Dict[Tuple[str, int], str] = {}
    for table_file, table in zip(table_files, tables):
        if not isinstance(table, dict):
            continue
        _check_members(table, TABLE_MEMBERS, TABLE_OPTIONAL_MEMBERS, "R6", table_file, "", out)
        fmt = table.get("format")
        version = table.get("storage_schema_version")
        fmt_entry = ctx.formats_by_name.get(fmt) if isinstance(fmt, str) else None
        if "format" in table and fmt_entry is None:
            out.add("R6", table_file, "format", f"{_show(fmt)} is not a registered format")
        if "storage_schema_version" in table and not _is_pos_int(version):
            out.add("R6", table_file, "storage_schema_version", f"{_show(version)} is not a positive integer")
        if fmt_entry is not None and _is_pos_int(version):
            key = (fmt, version)
            if key in seen_tables:
                out.add("R6", table_file, "storage_schema_version",
                        f"{fmt} v{version} already has a table, {seen_tables[key]}")
            else:
                seen_tables[key] = table_file

        own_id = fmt_entry.get("own_id") if fmt_entry is not None else None
        fields_by_name: Dict[str, Dict[str, Any]] = {}
        if "fields" in table:
            fields_by_name = _check_field_list(table.get("fields"), table_file, "fields", True,
                                               own_id if isinstance(own_id, bool) else None, ctx, out)

        hash_obj = table.get("hash")
        if "hash" in table and not isinstance(hash_obj, dict):
            out.add("R11", table_file, "hash", f"{_show(hash_obj)} is not an object")
        elif isinstance(hash_obj, dict):
            _check_members(hash_obj, HASH_MEMBERS, HASH_OPTIONAL_MEMBERS, "R11", table_file, "hash", out)
            if "domain" in hash_obj and not _is_nonempty_str(hash_obj.get("domain")):
                out.add("R11", table_file, "hash.domain", f"{_show(hash_obj.get('domain'))} is not a non-empty string")
            if fmt_entry is not None:
                _check_table_domain(table_file, hash_obj, fmt, fmt_entry, out)
            if "rule" in hash_obj:
                rule = hash_obj.get("rule")
                if not isinstance(rule, str) or rule not in HASH_RULE_ENUM:
                    out.add("R11", table_file, "hash.rule", f"{_show(rule)} is not one of {', '.join(HASH_RULE_ENUM)}")
            self_id = hash_obj.get("self_id")
            if "self_id" in hash_obj:
                if not isinstance(self_id, str) or self_id not in SELF_ID_ENUM:
                    out.add("R11", table_file, "hash.self_id", f"{_show(self_id)} is not one of {', '.join(SELF_ID_ENUM)}")
                elif isinstance(own_id, bool) and (self_id == "none") != (not own_id):
                    out.add("R11", table_file, "hash.self_id",
                            f"{self_id} does not agree with the own_id {_show(own_id)} of {fmt}")
            omit = hash_obj.get("omit")
            if "omit" in hash_obj and not isinstance(omit, list):
                out.add("R11", table_file, "hash.omit", f"{_show(omit)} is not a list")
            elif isinstance(omit, list) and isinstance(table.get("fields"), list):
                for index, name in enumerate(omit):
                    path = _element("hash.omit", index)
                    if not isinstance(name, str) or name not in fields_by_name:
                        out.add("R11", table_file, path, f"{_show(name)} is not a field of the table")
                    elif fields_by_name[name].get("type") == "self":
                        out.add("R11", table_file, path, f"{name} is the table's own id")

        if json_schema_dir is not None:
            _check_json_schema_agreement(table, table_file, Path(json_schema_dir), out)

    _check_embedded_reach(table_files, tables, ctx, out)
    _check_content_domains(formats_file, loaded.get("formats"), table_files, tables, out)
    _check_shallow_tables(table_files, tables, ctx, out)
    _check_envelope_names(formats_file, loaded.get("formats"), table_files, tables, ctx, out)
    return out.lines


def normalized(loaded: Dict[str, Any]) -> Dict[str, Any]:
    """Section 3.3: the object the development freeze holds.

    The declared configuration defaults are deliberately absent: a changed default changes no stored byte, so it
    changes no freeze."""
    schema = loaded["schema"]
    codecs = loaded["codecs"]
    formats = loaded["formats"]
    structs = loaded["structs"]
    dictionaries = loaded["dictionaries"]
    return {
        "freeze": NORMALIZED_LABEL,
        "field_table_version": schema["field_table_version"],
        "container_versions": codecs["container_versions"],
        "codecs": codecs["codecs"],
        "stream_kinds": formats["stream_kinds"],
        "formats": formats["formats"],
        "structs": structs["structs"],
        "dictionaries": dictionaries["dictionaries"],
        "tables": [
            {
                "format": t["format"],
                "storage_schema_version": t["storage_schema_version"],
                "hash": t["hash"],
                "fields": t["fields"],
                "json_schema": t.get("json_schema", ""),
            }
            for t in loaded["tables"]
        ],
    }


def first_difference(a: Any, b: Any, path: str = "") -> Optional[str]:
    """The first difference depth-first (object keys sorted, list elements in order), or None when equal.

    The walk keeps its own stack instead of recursing, so values of any nesting depth compare."""
    # Each item is ("pair", a, b, path) to compare; ("lengths", a, b, path) for two lists whose common elements all
    # compared equal; or ("report", text, None, path) for a member present on one side only, reached once every
    # member before it compared equal.
    pending: List[Tuple[str, Any, Any, str]] = [("pair", a, b, path)]
    while pending:
        item, a, b, path = pending.pop()
        if item == "report":
            return a
        if item == "lengths":
            if len(a) != len(b):
                return f"{path}: data length {len(a)}, freeze length {len(b)}"
            continue

        if isinstance(a, dict) and isinstance(b, dict):
            members: List[Tuple[str, Any, Any, str]] = []
            for key in sorted(set(a.keys()) | set(b.keys())):
                sub_path = _member(path, key)
                if key not in a:
                    members.append(("report", f"{sub_path}: data missing, freeze {_show(b[key])}", None, sub_path))
                    break
                if key not in b:
                    members.append(("report", f"{sub_path}: data {_show(a[key])}, freeze missing", None, sub_path))
                    break
                members.append(("pair", a[key], b[key], sub_path))
            pending.extend(reversed(members))
            continue

        if isinstance(a, list) and isinstance(b, list):
            pending.append(("lengths", a, b, path))
            pending.extend(("pair", a[index], b[index], _element(path, index))
                           for index in reversed(range(min(len(a), len(b)))))
            continue

        if type(a) is type(b) and a == b:
            continue
        return f"{path}: data {_show(a)}, freeze {_show(b)}"
    return None


def _find_by(entries: List[Any], key: str, value: Any) -> Optional[Dict[str, Any]]:
    for entry in entries:
        if isinstance(entry, dict) and key in entry and _same(entry[key], value):
            return entry
    return None


def _find_table(tables: List[Dict[str, Any]], fmt: Any, version: Any) -> Optional[Dict[str, Any]]:
    for table in tables:
        if _same(table["format"], fmt) and _same(table["storage_schema_version"], version):
            return table
    return None


def _is_prefix(released: List[Any], current: List[Any]) -> bool:
    return len(current) >= len(released) and _same(current[: len(released)], released)


def _position(entries: List[Any], entry: Any) -> int:
    return next(index for index, candidate in enumerate(entries) if candidate is entry)


def _check_one_released_freeze(
    curr: Dict[str, Any], rel_file: str, rel_obj: Dict[str, Any], out: _Findings
) -> None:
    """R15: the current normalized form only appends to a released freeze."""
    shape_ok = True
    for key in RELEASED_LIST_MEMBERS:
        value = rel_obj.get(key)
        if not isinstance(value, list):
            out.add("R15", rel_file, key, f"{_show(value)} is not a list")
            shape_ok = False
        elif key != "container_versions" and not all(isinstance(e, dict) for e in value):
            out.add("R15", rel_file, key, "an element is not an object")
            shape_ok = False
    for kind, key in (("structs", "name"), ("tables", "format"), ("tables", "storage_schema_version")):
        if isinstance(rel_obj.get(kind), list):
            for index, entry in enumerate(rel_obj[kind]):
                if isinstance(entry, dict) and (key not in entry or not isinstance(entry.get("fields"), list)):
                    out.add("R15", rel_file, _element(kind, index), f"the released entry has no {key} or no fields list")
                    shape_ok = False
    if not _is_int(rel_obj.get("field_table_version")):
        out.add("R15", rel_file, "field_table_version", f"{_show(rel_obj.get('field_table_version'))} is not an integer")
        shape_ok = False
    if not shape_ok:
        return

    for index, version in enumerate(rel_obj["container_versions"]):
        if not any(_same(version, v) for v in curr["container_versions"]):
            out.add("R15", rel_file, _element("container_versions", index), "is missing from the current list")

    for kind, key in (("codecs", "id"), ("stream_kinds", "code"), ("formats", "code")):
        for index, released in enumerate(rel_obj[kind]):
            current = _find_by(curr[kind], key, released.get(key))
            path = _element(kind, index)
            if current is None:
                out.add("R15", rel_file, path, f"is missing from the current list (no {key} {_show(released.get(key))})")
            elif not _same(current, released):
                out.add("R15", rel_file, path, "has changed")
            elif _position(curr[kind], current) != index:
                # Append-only: a released entry keeps its position, so the released list stays a prefix.
                out.add("R15", rel_file, path, f"has moved to {_element(kind, _position(curr[kind], current))}")

    for index, released in enumerate(rel_obj["structs"]):
        path = _element("structs", index)
        current = _find_by(curr["structs"], "name", released["name"])
        if current is None:
            out.add("R15", rel_file, path, f"the struct {released['name']} is missing")
        elif not _is_prefix(released["fields"], current["fields"]):
            out.add("R15", rel_file, _member(path, "fields"), "is not a prefix of the current list")

    for index, released in enumerate(rel_obj["dictionaries"]):
        path = _element("dictionaries", index)
        current = _find_by(curr["dictionaries"], "id", released.get("id"))
        if current is None:
            out.add("R15", rel_file, path, f"is missing from the current list (no id {_show(released.get('id'))})")
        elif not _same(current, released):
            out.add("R15", rel_file, path, "has changed")
        elif _position(curr["dictionaries"], current) != index:
            # Append-only: a frozen dictionary keeps its position, so the frozen list stays a prefix.
            out.add("R15", rel_file, path,
                    f"has moved to {_element('dictionaries', _position(curr['dictionaries'], current))}")

    for index, released in enumerate(rel_obj["tables"]):
        path = _element("tables", index)
        current = _find_table(curr["tables"], released["format"], released["storage_schema_version"])
        if current is None:
            out.add("R15", rel_file, path,
                    f"the table {released['format']} v{released['storage_schema_version']} is missing")
            continue
        if not _same(current["hash"], released.get("hash")):
            out.add("R15", rel_file, _member(path, "hash"), "has changed")
        if not _is_prefix(released["fields"], current["fields"]):
            out.add("R15", rel_file, _member(path, "fields"), "is not a prefix of the current list")
        if not _same(current["json_schema"], released.get("json_schema")):
            out.add("R15", rel_file, _member(path, "json_schema"), "has changed")

    # Anything that differs, the field table version included, needs a greater field table version. The freeze label
    # names the freeze file and is no part of the declared data.
    current_content = {k: v for k, v in curr.items() if k != "freeze"}
    released_content = {k: v for k, v in rel_obj.items() if k != "freeze"}
    diff = first_difference(current_content, released_content)
    current_version = curr["field_table_version"]
    released_version = rel_obj["field_table_version"]
    if diff is not None and current_version <= released_version:
        out.add("R15", rel_file, "field_table_version",
                f"{current_version} is not greater than the released {released_version}, "
                f"and the data differs from the released freeze at {diff}")


def check_freeze(loaded: Dict[str, Any]) -> List[str]:
    """R14 and R15, over data that check_data accepted."""
    out = _Findings()
    curr = normalized(loaded)
    freeze_file = loaded["schema"]["freeze"]
    diff = first_difference(curr, loaded["freeze"])
    if diff is not None:
        out.add("R14", freeze_file, "", f"the data differs at {diff}")

    for rel_file, rel_obj in zip(loaded["schema"]["released_freezes"], loaded["released"]):
        if isinstance(rel_obj, dict):
            _check_one_released_freeze(curr, rel_file, rel_obj, out)
    return out.lines


class _Layout:
    """The generated tables as numbers, with the data member each row comes from."""

    def __init__(self) -> None:
        # (kind key, int bits, struct index, element index, targets begin, targets count), origin (file, path)
        self.types: List[Tuple[str, int, Optional[int], Optional[int], int, int]] = []
        self.type_origins: List[Tuple[str, str]] = []
        # (name, type index, presence, requires position)
        self.fields: List[Tuple[str, int, str, Optional[int]]] = []
        # (name, fields begin, fields count), origin
        self.structs: List[Tuple[str, int, int]] = []
        self.struct_origins: List[Tuple[str, str]] = []
        # (format code, version, fields begin, fields count, omitted begin, omitted count, self_id, json_schema,
        # hash rule, resolved domain or None when the data gives no valid domain)
        self.tables: List[Tuple[int, int, int, int, int, int, str, str, Any, Optional[str]]] = []
        self.table_origins: List[Tuple[str, str]] = []
        self.target_codes: List[int] = []
        self.omitted: List[str] = []


def _build_layout(loaded: Dict[str, Any]) -> _Layout:
    """Section 5.2's order: every struct's fields, then every table's fields; a list's element after the list."""
    layout = _Layout()
    code_by_format = {f["format"]: f["code"] for f in loaded["formats"]["formats"]}
    format_by_name = {f["format"]: f for f in loaded["formats"]["formats"]}
    struct_index = {s["name"]: i for i, s in enumerate(loaded["structs"]["structs"])}

    def add_type(type_spec: Any, origin: Tuple[str, str]) -> int:
        """Appends the type's node and, for a list, its element's nodes after it (a loop, not recursion)."""
        first = len(layout.types)
        while True:
            index = len(layout.types)
            layout.types.append(("", 0, None, None, 0, 0))
            layout.type_origins.append(origin)
            if isinstance(type_spec, str):
                layout.types[index] = (type_spec, 0, None, None, 0, 0)
                return first
            key, value = next(iter(type_spec.items()))
            if key in INTEGER_TYPE_KINDS:
                layout.types[index] = (key, value, None, None, 0, 0)
            elif key == "struct":
                layout.types[index] = (key, 0, struct_index[value], None, 0, 0)
            elif key in TARGET_TYPE_KINDS:
                begin = len(layout.target_codes)
                layout.target_codes.extend(code_by_format[target] for target in value)
                layout.types[index] = (key, 0, None, None, begin, len(value))
            elif key == "list":
                element = index + 1  # the element's node is the next one appended
                layout.types[index] = (key, 0, None, element, 0, 0)
                type_spec, origin = value, (origin[0], _member(origin[1], "list"))
                continue
            else:
                raise ValueError(f"{origin[0]}: {origin[1]}: unsupported type {_show(type_spec)}")
            return first

    def add_fields(fields: List[Dict[str, Any]], file_name: str, path: str) -> Tuple[int, int]:
        begin = len(layout.fields)
        position = {f["name"]: i for i, f in enumerate(fields)}
        for i, field in enumerate(fields):
            field_path = _element(path, i)
            type_index = add_type(field["type"], (file_name, _member(field_path, "type")))
            requires = position[field["requires"]] if "requires" in field else None
            layout.fields.append((field["name"], type_index, field["presence"], requires))
        return begin, len(fields)

    structs_file = loaded["schema"]["structs"]
    for i, st in enumerate(loaded["structs"]["structs"]):
        path = _element("structs", i)
        begin, count = add_fields(st["fields"], structs_file, _member(path, "fields"))
        layout.structs.append((st["name"], begin, count))
        layout.struct_origins.append((structs_file, path))

    for table_file, table in zip(loaded["schema"]["tables"], loaded["tables"]):
        begin, count = add_fields(table["fields"], table_file, "fields")
        omit = table["hash"]["omit"]
        omitted_begin = len(layout.omitted) if omit else 0
        layout.omitted.extend(omit)
        layout.tables.append((code_by_format[table["format"]], table["storage_schema_version"], begin, count,
                              omitted_begin, len(omit), table["hash"]["self_id"], table.get("json_schema", ""),
                              table["hash"].get("rule", "text"),
                              _resolved_domain(format_by_name[table["format"]], table["hash"])))
        layout.table_origins.append((table_file, ""))
    return layout


def check_widths(loaded: Dict[str, Any]) -> List[str]:
    """R16, over data that check_data accepted: every value fits its field of the generated C++ tables.

    Indexes and counts are std::uint16_t, and an index stays below kNoIndex (INDEX_LIMIT), which means "no index".
    Codes, ids and versions are std::uint32_t. Reports the first entry that does not fit, per kind of value.
    """
    out = _Findings()
    layout = _build_layout(loaded)

    def first(rows: Iterable[Tuple[bool, Tuple[str, str], str]]) -> None:
        for bad, (file_name, path), message in rows:
            if bad:
                out.add("R16", file_name, path, message)
                return

    first((index >= INDEX_LIMIT, layout.type_origins[index],
           f"the type is node {index} of the generated table, and a type index must stay below {INDEX_LIMIT}")
          for index in range(len(layout.types)))
    first((index >= INDEX_LIMIT, layout.struct_origins[index],
           f"the struct is entry {index} of the generated table, and a struct index must stay below {INDEX_LIMIT}")
          for index in range(len(layout.structs)))
    first((begin > INDEX_LIMIT or count > INDEX_LIMIT,
           (layout.struct_origins[i][0], _member(layout.struct_origins[i][1], "fields")),
           f"the fields start at {begin} with {count} fields; both must fit in {INDEX_LIMIT}")
          for i, (_, begin, count) in enumerate(layout.structs))
    first((begin > INDEX_LIMIT or count > INDEX_LIMIT, (layout.table_origins[i][0], "fields"),
           f"the fields start at {begin} with {count} fields; both must fit in {INDEX_LIMIT}")
          for i, (_, _, begin, count, _, _, _, _, _, _) in enumerate(layout.tables))
    first((begin > INDEX_LIMIT or count > INDEX_LIMIT, (layout.table_origins[i][0], "hash.omit"),
           f"the omitted members start at {begin} with {count} members; both must fit in {INDEX_LIMIT}")
          for i, (_, _, _, _, begin, count, _, _, _, _) in enumerate(layout.tables))
    first((begin > INDEX_LIMIT or count > INDEX_LIMIT, layout.type_origins[i],
           f"its targets start at {begin} with {count} targets; both must fit in {INDEX_LIMIT}")
          for i, (_, _, _, _, begin, count) in enumerate(layout.types))
    # A requires position is below its list's field count, which the fields spans above keep within INDEX_LIMIT.

    schema = loaded["schema"]
    codecs = loaded["codecs"]
    formats = loaded["formats"]
    codecs_file = schema["codecs"]
    formats_file = schema["formats"]
    first([(schema["field_table_version"] > UINT32_LIMIT, ("schema.json", "field_table_version"),
            f"{schema['field_table_version']} does not fit in {UINT32_LIMIT}")])
    first((v > UINT32_LIMIT, (codecs_file, _element("container_versions", i)), f"{v} does not fit in {UINT32_LIMIT}")
          for i, v in enumerate(codecs["container_versions"]))
    first([(codecs["write_container_version"] > UINT32_LIMIT, (codecs_file, "write_container_version"),
            f"{codecs['write_container_version']} does not fit in {UINT32_LIMIT}")])
    first((c["id"] > UINT32_LIMIT, (codecs_file, _member(_element("codecs", i), "id")),
           f"{c['id']} does not fit in {UINT32_LIMIT}") for i, c in enumerate(codecs["codecs"]))
    first((s["code"] > UINT32_LIMIT, (formats_file, _member(_element("stream_kinds", i), "code")),
           f"{s['code']} does not fit in {UINT32_LIMIT}") for i, s in enumerate(formats["stream_kinds"]))
    first((f["code"] > UINT32_LIMIT, (formats_file, _member(_element("formats", i), "code")),
           f"{f['code']} does not fit in {UINT32_LIMIT}") for i, f in enumerate(formats["formats"]))
    first((t["storage_schema_version"] > UINT32_LIMIT, (name, "storage_schema_version"),
           f"{t['storage_schema_version']} does not fit in {UINT32_LIMIT}")
          for name, t in zip(schema["tables"], loaded["tables"]))
    return out.lines


def _cpp_str(text: str) -> str:
    escaped = text.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def _cpp_bool(value: bool) -> str:
    return "true" if value else "false"


def _cpp_index(value: Optional[int]) -> str:
    return "kNoIndex" if value is None else str(value)


def _cpp_int64(value: int) -> str:
    """The C++ text of a std::int64_t value; the minimum is written from the constant it fits, in parentheses."""
    return f"({INT64_MIN + 1} - 1)" if value == INT64_MIN else str(value)


def _configuration_initializer(
    loaded: Dict[str, Any]
) -> Tuple[str, str, bool, List[Tuple[str, str, List[str]]]]:
    """The initializers of SchemaData's configuration and configuration_bounds members, whether they read a product
    constant, and the arrays of allowed values the bounds span.

    The member order is CONFIGURATION_SETTINGS's, which is the order record_v3_schema.h declares. A set that names
    no configuration gives a value-initialized Configuration and ConfigurationBounds."""
    configuration = loaded.get("configuration")
    entries: Dict[str, Dict[str, Any]] = {}
    if isinstance(configuration, dict) and isinstance(configuration.get("settings"), list):
        for entry in configuration["settings"]:
            if isinstance(entry, dict) and _is_nonempty_str(entry.get("name")):
                entries[entry["name"]] = entry
    if not entries:
        return "Configuration{}", "ConfigurationBounds{}", False, []
    values: List[str] = []
    bounds: List[str] = []
    extra_arrays: List[Tuple[str, str, List[str]]] = []
    uses_source = False
    for index, name in enumerate(CONFIGURATION_SETTINGS):
        entry = entries[name]
        if "default_from" in entry:
            uses_source = True
            values.append(f"static_cast<std::int64_t>({CONFIGURATION_SOURCES[entry['default_from']]})")
        elif entry.get("default") is None:
            values.append("std::nullopt")
        else:
            values.append(_cpp_int64(entry["default"]))
        minimum = entry.get("min")
        minimum_text = "std::nullopt" if minimum is None else _cpp_int64(minimum)
        allowed = entry.get("allowed")
        if isinstance(allowed, list) and allowed:
            array_name = f"kConfigurationAllowed{index}"
            extra_arrays.append(("std::int64_t", array_name, [_cpp_int64(value) for value in allowed]))
            allowed_text = f"std::span<const std::int64_t>({array_name})"
        else:
            allowed_text = "{}"
        bounds.append(f".{name} = {{{minimum_text}, {allowed_text}}}")
    configuration_bounds = "ConfigurationBounds{" + ", ".join(bounds) + "}"
    return "Configuration{" + ", ".join(values) + "}", configuration_bounds, uses_source, extra_arrays


def render_cpp(loaded: Dict[str, Any], accessor: str = DEFAULT_ACCESSOR) -> str:
    """Section 5.2: the generated record_v3_schema_data.cpp, over data that every check accepted.

    accessor names the function that returns the tables; record_v3_schema.h declares the default one.
    """
    # Every rule of the data check runs here too, so a caller that skips it still gets nothing rendered from data it
    # refuses (R13, which needs the JSON Schema directory, is the generate command's).
    data_findings = check_data(loaded, None)
    if data_findings:
        raise ValueError("; ".join(data_findings))
    width_findings = check_widths(loaded)
    if width_findings:
        raise ValueError("; ".join(width_findings))
    layout = _build_layout(loaded)
    # Fail closed: a table whose own ids would be hashed under no valid declared domain, an invalid hash rule, a shallow
    # rule on a format without an own id, or a malformed content_domain is never rendered.
    unresolved = [table_file
                  for (table_file, _), (_, _, _, _, _, _, self_id, _, _, domain) in zip(layout.table_origins, layout.tables)
                  if domain is None or (self_id != "none" and not domain)]
    if unresolved:
        raise ValueError("no single identity domain for the tables " + ", ".join(unresolved))
    codecs_doc = loaded["codecs"]
    formats_doc = loaded["formats"]
    dictionaries_doc = loaded["dictionaries"]
    format_member, members_by_format = envelope_members(loaded)
    format_by_code = {f["code"]: f for f in formats_doc["formats"]}
    bad_content_domains = [
        f["format"] for f in formats_doc["formats"]
        if "content_domain" in f and (not f["own_id"] or not _is_nonempty_str(f["content_domain"]))
    ]
    if bad_content_domains:
        raise ValueError("invalid content_domain for the formats " + ", ".join(bad_content_domains))
    bad_rules = [
        table_file
        for (table_file, _), (code, _, _, _, _, _, self_id, _, rule, _) in zip(layout.table_origins, layout.tables)
        if not isinstance(rule, str) or rule not in HASH_RULE_ENUM
        or (rule == "shallow" and (self_id == "none" or not format_by_code[code]["own_id"]))
    ]
    if bad_rules:
        raise ValueError("invalid hash rule for the tables " + ", ".join(bad_rules))
    shallow_ctx = _Context()
    shallow_ctx.formats_by_name = {f["format"]: f for f in formats_doc["formats"]}
    shallow_ctx.structs_by_name = {s["name"]: s for s in loaded["structs"]["structs"]}
    shallow_out = _Findings()
    _check_content_domains(_schema_file_name(loaded, "formats"), formats_doc,
                           _table_file_names(loaded), loaded["tables"], shallow_out)
    _check_shallow_tables(_table_file_names(loaded), loaded["tables"], shallow_ctx, shallow_out)
    if shallow_out.lines:
        raise ValueError("; ".join(shallow_out.lines))

    def format_row(f: Dict[str, Any]) -> str:
        # A format whose registry domain is null leaves it to its tables, and its row carries an empty one.
        version_member, self_member = members_by_format[f["format"]]
        registry_domain = f["domain"] if f["own_id"] and f["domain"] is not None else ""
        content_domain = f["content_domain"] if f["own_id"] and "content_domain" in f else ""
        return (f"{{{f['code']}, {_cpp_str(f['format'])}, {_cpp_str(f['preamble'] if f['own_id'] else '')}, "
                f"{_cpp_str(registry_domain)}, {_cpp_str(content_domain)}, {SCOPE_ENUM[f['scope']]}, "
                f"{STREAM_KIND_ENUM[f['owning_stream']]}, {_cpp_bool(f['reference_only'])}, {_cpp_bool(f['own_id'])}, "
                f"{_cpp_str(version_member)}, {_cpp_str(self_member)}, {_cpp_bool(f['transaction_root'])}}}")

    def kind_enum(kind: str) -> str:
        if kind in SIMPLE_TYPE_KINDS:
            return SIMPLE_TYPE_KINDS[kind]
        if kind in INTEGER_TYPE_KINDS:
            return INTEGER_TYPE_KINDS[kind]
        if kind in TARGET_TYPE_KINDS:
            return TARGET_TYPE_KINDS[kind]
        return {"struct": "FieldKind::Struct", "list": "FieldKind::List"}[kind]

    arrays: List[Tuple[str, str, List[str]]] = [
        ("std::uint32_t", "kContainerVersions", [str(v) for v in codecs_doc["container_versions"]]),
        ("CodecEntry", "kCodecs",
         [f"{{{c['id']}, {_cpp_str(c['name'])}, {CODEC_ENUM[c['construction']]}}}" for c in codecs_doc["codecs"]]),
        ("StreamKindEntry", "kStreamKinds",
         [f"{{{s['code']}, {_cpp_str(s['name'])}, {STREAM_KIND_ENUM[s['name']]}}}" for s in formats_doc["stream_kinds"]]),
        ("FormatEntry", "kFormats", [format_row(f) for f in formats_doc["formats"]]),
        ("TypeNode", "kTypes",
         [f"{{{kind_enum(kind)}, {bits}, {_cpp_index(struct_idx)}, {_cpp_index(element)}, {tb}, {tc}}}"
          for kind, bits, struct_idx, element, tb, tc in layout.types]),
        ("FieldDecl", "kFields",
         [f"{{{_cpp_str(name)}, {type_index}, {PRESENCE_ENUM[presence]}, {_cpp_index(requires)}}}"
          for name, type_index, presence, requires in layout.fields]),
        ("StructDecl", "kStructs", [f"{{{_cpp_str(name)}, {begin}, {count}}}" for name, begin, count in layout.structs]),
        ("FieldTable", "kTables",
         [f"{{{code}, {version}, {fb}, {fc}, {ob}, {oc}, {SELF_ID_ENUM[self_id]}, {_cpp_str(json_schema)}, "
          f"{HASH_RULE_ENUM[rule]}, {_cpp_str(domain)}}}"
          for code, version, fb, fc, ob, oc, self_id, json_schema, rule, domain in layout.tables]),
        ("std::uint32_t", "kTargetCodes", [str(c) for c in layout.target_codes]),
        ("std::string_view", "kOmittedMembers", [_cpp_str(m) for m in layout.omitted]),
        ("DictionaryManifestEntry", "kDictionaries",
         [f"{{{d['id']}, {_cpp_str(d['sha256'])}, {d['byte_length']}}}" for d in dictionaries_doc["dictionaries"]]),
    ]

    configuration_initializer, configuration_bounds, uses_source, configuration_arrays = \
        _configuration_initializer(loaded)
    lines: List[str] = [
        "// Generated from the record schema data by cmake/record_schema.py. Do not edit.",
        '#include "record_v3_schema.h"',
    ]
    if uses_source:
        # The configuration member takes its default_from values from the product's own constants.
        lines.append('#include "canonical_json.h"')
    lines += [
        "",
        "namespace neograph::program::detail::record_v3 {",
        "namespace {",
        f'static_assert(kNoIndex == {INDEX_LIMIT}, "cmake/record_schema.py checks the indexes against this kNoIndex");',
    ]
    for element_type, name, rows in arrays + configuration_arrays:
        if not rows:
            continue  # an empty array is not emitted; its SchemaData member is an empty span
        body = ",\n    ".join(rows)
        lines.append(f"constexpr {element_type} {name}[] = {{\n    {body}}};")
    lines.append("}  // namespace")
    lines.append("")
    lines.append(f"const SchemaData& {accessor}() noexcept {{")
    members = ([str(loaded["schema"]["field_table_version"])]
               + [name if rows else "{}" for _, name, rows in arrays]
               + [configuration_initializer, configuration_bounds, str(codecs_doc["write_container_version"]),
                  _cpp_str(format_member)])
    lines.append(f"    static constexpr SchemaData data{{{', '.join(members)}}};")
    lines.append("    return data;")
    lines.append("}")
    lines.append("")
    lines.append("}  // namespace neograph::program::detail::record_v3")
    lines.append("")
    return "\n".join(lines)


def _cpp_identifier(text: str) -> str:
    """The --accessor argument: an ASCII identifier, so it can name a C++ function."""
    if not (text.isascii() and text.isidentifier()):
        raise argparse.ArgumentTypeError(f"{text!r} is not an ASCII identifier")
    return text


def _quote_identifier(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'


def _load_columns(columns: Any) -> Tuple[List[Tuple[str, str, str]], List[str]]:
    """The column map of section 4.1: {"columns": [{"table", "column", "format"}, ...]}."""
    errors: List[str] = []
    source = "the column map"
    if isinstance(columns, (str, Path)):
        source = str(columns)
        try:
            doc = parse_json_text(Path(columns).read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, ValueError) as exc:
            return [], [f"record check: {source}: {exc}"]
    else:
        doc = columns
    entries = doc.get("columns") if isinstance(doc, dict) else None
    if not isinstance(entries, list):
        return [], [f"record check: {source}: columns is not a list"]
    result: List[Tuple[str, str, str]] = []
    for index, entry in enumerate(entries):
        if not isinstance(entry, dict) or not all(_is_nonempty_str(entry.get(k)) for k in ("table", "column", "format")):
            errors.append(f"record check: {source}: columns[{index}] is not a {{table, column, format}} object")
            continue
        result.append((entry["table"], entry["column"], entry["format"]))
    return result, errors


def check_records(
    loaded: Dict[str, Any], columns: Any, db_paths: Sequence[Any]
) -> Tuple[Dict[str, int], List[str]]:
    """Section 4.1, over data that check_data accepted: walks every stored record by declared types only."""
    col_list, column_errors = _load_columns(columns)
    findings: List[str] = list(column_errors)
    counts: Dict[str, int] = {}
    if column_errors:
        return counts, findings

    tables_by_key: Dict[Tuple[str, int], Dict[str, Any]] = {
        (t["format"], t["storage_schema_version"]): t for t in loaded["tables"]
    }
    structs_by_name: Dict[str, Dict[str, Any]] = {s["name"]: s for s in loaded["structs"]["structs"]}
    # A record names its format under the format field's name and its version under its format's version field's
    # name (R29).
    format_member, members_by_format = envelope_members(loaded)

    def version_member(fmt: str) -> Optional[str]:
        """The name of the format's version field, or None for a format without a table."""
        members = members_by_format.get(fmt)
        return members[0] if members is not None else None

    def version_of(record: Dict[str, Any], fmt: str) -> Any:
        name = version_member(fmt)
        return record.get(name) if name is not None else None

    def add_finding(cell: str, path: str, message: str) -> None:
        findings.append(f"{cell}: {path if path else '<record>'}: {message}")

    # The walk keeps its own stack of steps instead of recursing, so a declared type and a record of any nesting depth
    # are walked. A step is ("fields", object, field list, path, table meta), ("field", object, field, path, table
    # meta) or ("value", value, type, path, table meta); steps run depth-first in member order, as a recursive walk
    # would, so the findings keep that order.
    Step = Tuple[str, Any, Any, str, Optional[Tuple[str, int]]]

    def walk_fields(obj: Dict[str, Any], fields: List[Dict[str, Any]], cell: str, path: str,
                    table_meta: Optional[Tuple[str, int]], pending: List[Step]) -> None:
        declared = {f["name"] for f in fields}
        for key in obj.keys():
            if key not in declared:
                add_finding(cell, _member(path, key), f"undeclared member {key}")
        pending.extend(("field", obj, field, path, table_meta) for field in reversed(fields))

    def walk_field(obj: Dict[str, Any], field: Dict[str, Any], cell: str, path: str,
                   table_meta: Optional[Tuple[str, int]], pending: List[Step]) -> None:
        name = field["name"]
        field_path = _member(path, name)
        present = name in obj
        if "requires" in field:
            sibling = field["requires"]
            if present != (sibling in obj):
                add_finding(cell, field_path, f"presence differs from {sibling}")
                return
            if not present:
                return

        presence = field["presence"]
        field_type = field["type"]
        value = obj.get(name)
        if presence == "required":
            if not present or (value is None and field_type != "json"):
                add_finding(cell, field_path, "required")
                return
        elif presence == "nullable":
            if not present:
                add_finding(cell, field_path, "nullable member absent")
                return
            if value is None:
                return
        elif presence == "absent-unless-set":
            if not present:
                return
            if value is None:
                add_finding(cell, field_path, "null where absent-unless-set")
                return
        elif presence == "empty-means-none":
            if not present or value is None:
                add_finding(cell, field_path, "empty-means-none member absent or null")
                return
            if value == "":
                return
        pending.append(("value", value, field_type, field_path, table_meta))

    def walk_table(obj: Dict[str, Any], table: Dict[str, Any], path: str, pending: List[Step]) -> None:
        key = f"{table['format']}/v{table['storage_schema_version']}"
        counts[key] = counts.get(key, 0) + 1
        pending.append(("fields", obj, table["fields"], path, (table["format"], table["storage_schema_version"])))

    def walk_embedded(obj: Any, targets: List[str], cell: str, path: str, pending: List[Step]) -> None:
        if not isinstance(obj, dict):
            add_finding(cell, path, "an embedded record is not an object")
            return
        fmt = obj.get(format_member)
        if not isinstance(fmt, str) or fmt not in targets:
            add_finding(cell, path, f"the format {_show(fmt)} is not a declared target")
            return
        version = version_of(obj, fmt)
        table = tables_by_key.get((fmt, version)) if _is_int(version) else None
        if table is None:
            add_finding(cell, path, f"no table for {fmt} v{version}")
            return
        walk_table(obj, table, path, pending)

    def check_value(value: Any, field_type: Any, cell: str, path: str,
                    table_meta: Optional[Tuple[str, int]], pending: List[Step]) -> None:
        if isinstance(field_type, str):
            if field_type == "format":
                if table_meta is None or not _same(value, table_meta[0]):
                    add_finding(cell, path, f"the format {_show(value)} is not the table's")
            elif field_type == "version":
                if table_meta is None or not _same(value, table_meta[1]):
                    add_finding(cell, path, f"the version {_show(value)} is not the table's")
            elif field_type in ("self", "digest"):
                if not _is_sha256_identity(value):
                    add_finding(cell, path, f"{_show(value)} is not a sha256 identity")
            elif field_type == "token":
                if not _is_valid_token(value):
                    add_finding(cell, path, f"{_show(value)} is not a token")
            elif field_type == "text":
                if not isinstance(value, str):
                    add_finding(cell, path, "not a string")
            elif field_type == "bool":
                if not isinstance(value, bool):
                    add_finding(cell, path, "not a bool")
            return

        key, spec = next(iter(field_type.items()))
        if key == "uint":
            if not _is_int(value) or value < 0 or value >= (1 << spec):
                add_finding(cell, path, f"{_show(value)} is not a uint{spec}")
        elif key == "int":
            if not _is_int(value) or value < -(1 << (spec - 1)) or value >= (1 << (spec - 1)):
                add_finding(cell, path, f"{_show(value)} is not an int{spec}")
        elif key == "link":
            if not _is_sha256_identity(value):
                add_finding(cell, path, f"{_show(value)} is not a sha256 identity")
        elif key == "struct":
            if not isinstance(value, dict):
                add_finding(cell, path, f"not an object of the struct {spec}")
            else:
                pending.append(("fields", value, structs_by_name[spec]["fields"], path, None))
        elif key == "list":
            if not isinstance(value, list):
                add_finding(cell, path, "not a list")
            else:
                pending.extend(("value", value[index], spec, _element(path, index), table_meta)
                               for index in reversed(range(len(value))))
        elif key == "embedded":
            walk_embedded(value, spec, cell, path, pending)
        elif key == "embedded-text":
            if not isinstance(value, str):
                add_finding(cell, path, "an embedded-text record is not a string")
                return
            try:
                parsed = parse_json_text(value)
            except ValueError as exc:
                add_finding(cell, path, f"an embedded-text record is not JSON: {exc}")
                return
            walk_embedded(parsed, spec, cell, path, pending)

    def walk_record(record: Dict[str, Any], table: Dict[str, Any], cell: str) -> None:
        pending: List[Step] = []
        walk_table(record, table, "", pending)
        while pending:
            step, subject, spec, path, table_meta = pending.pop()
            if step == "fields":
                walk_fields(subject, spec, cell, path, table_meta, pending)
            elif step == "field":
                walk_field(subject, spec, cell, path, table_meta, pending)
            else:
                check_value(subject, spec, cell, path, table_meta, pending)

    for db_item in db_paths:
        db_path = Path(db_item)
        uri = db_path.resolve().as_uri() + "?mode=ro&immutable=1"
        try:
            conn = sqlite3.connect(uri, uri=True)
            try:
                existing = {row[0] for row in conn.execute("SELECT name FROM sqlite_master WHERE type='table'")}
                for table_name, column, expected_format in col_list:
                    if table_name not in existing:
                        continue
                    cell_columns = {row[1] for row in conn.execute(f"PRAGMA table_info({_quote_identifier(table_name)})")}
                    if column not in cell_columns:
                        findings.append(f"{db_path.name}:{table_name}.{column}: the table has no such column")
                        continue
                    query = (f"SELECT rowid, {_quote_identifier(column)} FROM {_quote_identifier(table_name)} "
                             f"WHERE {_quote_identifier(column)} IS NOT NULL ORDER BY rowid")
                    for rowid, raw in conn.execute(query):
                        cell = f"{db_path.name}:{table_name}.{column} rowid {rowid}"
                        if isinstance(raw, (bytes, bytearray, memoryview)):
                            try:
                                text = bytes(raw).decode("utf-8")
                            except UnicodeDecodeError as exc:
                                add_finding(cell, "", f"not UTF-8: {exc}")
                                continue
                        elif isinstance(raw, str):
                            text = raw
                        else:
                            add_finding(cell, "", "the cell holds neither text nor bytes")
                            continue
                        try:
                            record = parse_json_text(text)
                        except ValueError as exc:
                            add_finding(cell, "", f"not JSON: {exc}")
                            continue
                        if not isinstance(record, dict):
                            add_finding(cell, "", "the record is not a JSON object")
                            continue
                        fmt = record.get(format_member)
                        if not _same(fmt, expected_format):
                            add_finding(cell, format_member,
                                        f"the format {_show(fmt)} is not the column's {expected_format}")
                            continue
                        version = version_of(record, fmt)
                        table = tables_by_key.get((fmt, version)) if _is_int(version) else None
                        if table is None:
                            add_finding(cell, version_member(fmt) or "", f"no table for {fmt} v{version}")
                            continue
                        walk_record(record, table, cell)
            finally:
                conn.close()
        except sqlite3.Error as exc:
            findings.append(f"{db_path.name}: cannot be read: {exc}")
            continue

    return {k: counts[k] for k in sorted(counts)}, findings


def _print_lines(lines: Iterable[str]) -> None:
    for line in lines:
        print(line, file=sys.stderr)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="record_schema.py")
    subparsers = parser.add_subparsers(dest="command", required=True)

    p_gen = subparsers.add_parser("generate")
    p_gen.add_argument("--schema-dir", required=True)
    p_gen.add_argument("--json-schema-dir", required=True)
    p_gen.add_argument("--output", required=True)
    p_gen.add_argument("--accessor", default=DEFAULT_ACCESSOR, type=_cpp_identifier)

    p_check = subparsers.add_parser("check-records")
    p_check.add_argument("--schema-dir", required=True)
    p_check.add_argument("--columns", required=True)
    p_check.add_argument("--db", required=True, action="append", nargs="+")

    args = parser.parse_args(argv)

    loaded, r0_findings = load_schema(args.schema_dir)
    if r0_findings:
        _print_lines(r0_findings)
        return 1

    if args.command == "generate":
        for step in (lambda: check_data(loaded, args.json_schema_dir), lambda: check_freeze(loaded),
                     lambda: check_widths(loaded)):
            step_findings = step()
            if step_findings:
                _print_lines(step_findings)
                return 1
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        generated = render_cpp(loaded, args.accessor).encode("utf-8")
        # An output that already holds these bytes is left untouched, so the build (which re-checks the output's
        # time after the command) recompiles and relinks nothing when the tables did not change.
        if not (out_path.is_file() and out_path.read_bytes() == generated):
            out_path.write_bytes(generated)
        return 0

    # check-records: the walk relies on the structural rules, so they run first (R13 needs the JSON Schema
    # directory, which this command does not take).
    data_findings = check_data(loaded, None)
    if data_findings:
        _print_lines(data_findings)
        return 1
    db_list = [item for group in args.db for item in group]
    records, findings = check_records(loaded, args.columns, db_list)
    print(json.dumps({"records": records, "findings": findings}, sort_keys=True))
    if findings:
        _print_lines(findings)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
