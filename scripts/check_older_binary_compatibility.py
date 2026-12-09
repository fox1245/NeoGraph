#!/usr/bin/env python3
"""Verify fail-closed storage compatibility between released NeoGraph binaries and HEAD."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from typing import Any, Iterable
from urllib.parse import urlsplit, urlunsplit


REPO_ROOT = Path(__file__).resolve().parent.parent
PROBE_SOURCE = REPO_ROOT / "tests" / "compat" / "older_binary_probe.cpp"
SQLITE_SCHEMA_JSON = REPO_ROOT / "src" / "program" / "sqlite_v3_schema" / "sqlite_v3_schema.json"
POSTGRES_SCHEMA_JSON = REPO_ROOT / "src" / "program" / "postgres_v3_schema" / "postgres_v3_schema.json"

_TEMP_DB_RE = re.compile(r"^ng_compat_[a-z0-9_]{1,40}$")
_SQLITE_GUARD_ERROR_TOKENS = (
    "neograph: database requires a newer NeoGraph binary",
    "neograph_writer_generation",
)
_POSTGRES_GUARD_ERROR_TOKENS = (
    "neograph: database requires a newer NeoGraph binary",
)


@dataclass(frozen=True)
class SchemaExpectations:
    sqlite_prefix: str
    sqlite_tables: tuple[str, ...]
    postgres_write_trigger: str
    postgres_tables: tuple[str, ...]
    postgres_stream_trigger: str
    postgres_stream_guard_tables: tuple[str, ...]


@dataclass(frozen=True)
class ProbeBinary:
    label: str
    binary_path: Path
    has_postgres: bool


def load_schema_expectations(repo_root: Path = REPO_ROOT) -> SchemaExpectations:
    sq = json.loads((repo_root / "src" / "program" / "sqlite_v3_schema" / "sqlite_v3_schema.json").read_text("utf-8"))
    pg = json.loads(
        (repo_root / "src" / "program" / "postgres_v3_schema" / "postgres_v3_schema.json").read_text("utf-8")
    )
    pg_prefix = str(pg["legacy_table_prefix"])
    stream_guard_tables = (
        f"{pg_prefix}program_transition_run_heads_v2",
        f"{pg_prefix}program_run_lineage_heads_v1",
        f"{pg_prefix}program_child_relation_heads_v1",
        f"{pg_prefix}program_child_relations_v1",
    )
    return SchemaExpectations(
        sqlite_prefix=str(sq["older_binary_guard_trigger_prefix"]),
        sqlite_tables=tuple(str(t) for t in sq["legacy_v2_guarded_tables"]),
        postgres_write_trigger=str(pg["v2_write_guard_trigger"]),
        postgres_tables=tuple(str(t) for t in pg["legacy_v2_guarded_tables"]),
        postgres_stream_trigger=str(pg["v2_v3_stream_guard_trigger"]),
        postgres_stream_guard_tables=stream_guard_tables,
    )


_KV_PASSWORD_RE = re.compile(r"\bpassword\s*=\s*", re.IGNORECASE)


def _redact_kv_passwords(text: str) -> str:
    """Linear-time replacement for libpq key=value password tokens (no regex backtracking)."""
    out: list[str] = []
    pos = 0
    n = len(text)
    while pos < n:
        match = _KV_PASSWORD_RE.search(text, pos)
        if match is None:
            out.append(text[pos:])
            break
        val_start = match.end()
        out.append(text[pos:val_start])
        if val_start >= n:
            pos = n
            break
        if text[val_start] == "'":
            i = val_start + 1
            closed = False
            while i < n:
                ch = text[i]
                if ch == "\\":
                    i += 2
                    continue
                if ch == "'":
                    closed = True
                    i += 1
                    break
                i += 1
            if closed:
                out.append("[REDACTED]")
                pos = i
                continue
        j = val_start
        while j < n and not text[j].isspace():
            j += 1
        if j > val_start:
            out.append("[REDACTED]")
        pos = j
    return "".join(out)


def redact_conninfo(text: str) -> str:
    """Scrub credentials from PostgreSQL URIs or libpq key=value strings."""
    redacted = re.sub(
        r"(postgres(?:ql)?://[^:\s/@]*:)([^@\s/]+)(@)",
        r"\1[REDACTED]\3",
        text,
        flags=re.IGNORECASE,
    )
    return _redact_kv_passwords(redacted)


def rewrite_postgres_dbname(conninfo: str, db_name: str) -> str:
    """Return a PostgreSQL connection string targeting db_name without logging secrets."""
    if not _TEMP_DB_RE.match(db_name):
        raise ValueError(f"Unsafe temporary database identifier: {db_name!r}")
    stripped = conninfo.strip()
    if stripped.lower().startswith(("postgresql://", "postgres://")):
        parts = urlsplit(stripped)
        return urlunsplit((parts.scheme, parts.netloc, f"/{db_name}", parts.query, parts.fragment))
    replaced, count = re.subn(
        r"\bdbname\s*=\s*(?:'[^']*'|\S+)",
        f"dbname={db_name}",
        stripped,
        count=1,
        flags=re.IGNORECASE,
    )
    if count:
        return replaced
    return f"{stripped} dbname={db_name}".strip()


def validate_guard_error(backend: str, error_text: str) -> None:
    """Ensure a refused older-binary write returned a genuine writer-generation guard error."""
    lower = error_text.lower()
    tokens = _SQLITE_GUARD_ERROR_TOKENS if backend == "sqlite" else _POSTGRES_GUARD_ERROR_TOKENS
    if not any(tok.lower() in lower for tok in tokens):
        raise RuntimeError(
            f"Expected older-binary guard error on {backend}, got unexpected refusal: {redact_conninfo(error_text)!r}"
        )


def verify_sqlite_trigger_inventory(
    triggers: Iterable[tuple[str, str]],
    tables: tuple[str, ...],
    prefix: str,
) -> list[str]:
    """Verify every guarded SQLite table keeps all 3 ins/upd/del guard triggers."""
    by_table: dict[str, set[str]] = {}
    matched: list[str] = []
    for trig_name, tbl_name in triggers:
        if not trig_name.startswith(prefix):
            continue
        by_table.setdefault(tbl_name, set()).add(trig_name)
        matched.append(f"{tbl_name}.{trig_name}")

    missing: list[str] = []
    for tbl in tables:
        existing = by_table.get(tbl, set())
        for suffix in ("ins", "upd", "del"):
            expected = f"{prefix}{tbl}_{suffix}"
            if expected not in existing:
                missing.append(f"{tbl}.{expected}")
    if missing:
        raise RuntimeError(f"Missing SQLite older-binary guard triggers: {missing[:10]} (total missing={len(missing)})")
    return sorted(matched)


def verify_postgres_trigger_inventory(
    triggers: Iterable[dict[str, str]],
    write_trigger: str,
    write_tables: tuple[str, ...],
    stream_trigger: str,
    stream_tables: tuple[str, ...],
) -> list[str]:
    """Verify every guarded PostgreSQL table keeps enabled ('O') guard triggers."""
    expected_pairs: list[tuple[str, str]] = [
        (tbl, write_trigger) for tbl in write_tables
    ] + [
        (tbl, stream_trigger) for tbl in stream_tables
    ]
    expected_set = set(expected_pairs)

    state: dict[tuple[str, str], str] = {}
    matched: list[str] = []
    for row in triggers:
        tbl = row["table"]
        name = row["name"]
        enabled = row["enabled"]
        state[(tbl, name)] = enabled
        if (tbl, name) in expected_set:
            matched.append(f"{tbl}.{name}:{enabled}")

    bad: list[str] = []
    for tbl, req in expected_pairs:
        enabled = state.get((tbl, req))
        if enabled != "O":
            bad.append(f"{tbl}.{req}={enabled!r}")
    if bad:
        raise RuntimeError(f"Missing or disabled PostgreSQL guard triggers: {bad[:10]} (total bad={len(bad)})")
    return sorted(matched)


def verify_trigger_inventory(
    backend: str,
    triggers: Iterable[Any],
    expectations: SchemaExpectations,
) -> list[str]:
    if backend == "sqlite":
        return verify_sqlite_trigger_inventory(triggers, expectations.sqlite_tables, expectations.sqlite_prefix)
    if backend == "postgres":
        return verify_postgres_trigger_inventory(
            triggers,
            expectations.postgres_write_trigger,
            expectations.postgres_tables,
            expectations.postgres_stream_trigger,
            expectations.postgres_stream_guard_tables,
        )
    raise ValueError(f"Unsupported backend: {backend!r}")


def parse_probe_json(stdout: str, stderr: str, returncode: int, allow_error_json: bool = False) -> dict[str, Any]:
    lines = [line.strip() for line in stdout.splitlines() if line.strip()]
    if not lines:
        raise RuntimeError(
            f"Compat probe exited {returncode} without JSON output; stderr={redact_conninfo(stderr)!r}"
        )
    try:
        payload = json.loads(lines[-1])
    except json.JSONDecodeError as exc:
        raise RuntimeError(
            f"Compat probe emitted invalid JSON ({exc}); stdout={redact_conninfo(lines[-1])!r}, "
            f"stderr={redact_conninfo(stderr)!r}"
        ) from exc
    if not isinstance(payload, dict):
        raise RuntimeError(f"Expected JSON object from probe, got {type(payload).__name__}")
    ok = bool(payload.get("ok"))
    if ok and returncode != 0:
        raise RuntimeError(f"Probe returned ok=true with non-zero exit {returncode}")
    if not ok and not allow_error_json:
        err = redact_conninfo(str(payload.get("error", "<missing error>")))
        raise RuntimeError(f"Probe command failed unexpectedly (rc={returncode}): {err}")
    return payload


def evaluate_matrix_summary(summary: dict[str, Any], require_postgres: bool) -> None:
    """Validate final compatibility matrix report invariants."""
    sqlite_results = summary.get("sqlite", {})
    postgres_results = summary.get("postgres", {})
    if not sqlite_results:
        raise RuntimeError("Compatibility matrix executed zero SQLite tag runs")
    if require_postgres and not postgres_results:
        raise RuntimeError("--require-postgres set, but zero PostgreSQL tag runs succeeded")

    if "tags" in summary:
        declared_tags = summary.get("tags")
        if not isinstance(declared_tags, list) or not declared_tags:
            raise RuntimeError(f"Compatibility matrix declared invalid tags list: {declared_tags!r}")
        for tag in declared_tags:
            if tag not in sqlite_results:
                raise RuntimeError(f"Missing SQLite matrix result for declared tag {tag}")
            if require_postgres and tag_supports_postgres(tag) and tag not in postgres_results:
                raise RuntimeError(f"Missing PostgreSQL matrix result for declared tag {tag}")

    full_cases = (
        "a_fresh_v3_refuses_old",
        "b_mixed_v2_v3_refuses_old",
        "c_old_reads_observed",
        "d_reencode_resumable_idempotent",
        "e_triggers_survive_open",
        "f_graph_only_positive",
    )
    pre_0_13_cases = (
        "a_fresh_v3_refuses_old",
        "c_old_reads_observed",
        "e_triggers_survive_open",
        "f_graph_only_positive",
        "pre_0_13_upgrade_refused",
    )
    has_full_sqlite_upgrade_tag = False
    for backend_name, entries in (("sqlite", sqlite_results), ("postgres", postgres_results)):
        for tag, cases in entries.items():
            full_upgrade = tag_supports_legacy_v2_upgrade(tag)
            if not full_upgrade:
                if backend_name == "postgres":
                    raise RuntimeError(
                        f"PostgreSQL matrix run unexpectedly recorded for pre-0.13.0 tag {tag}"
                    )
                req_cases = pre_0_13_cases
            else:
                if backend_name == "sqlite":
                    has_full_sqlite_upgrade_tag = True
                req_cases = full_cases
            for key in req_cases:
                case = cases.get(key)
                if not isinstance(case, dict) or not case.get("passed"):
                    raise RuntimeError(f"Matrix failure on {backend_name} tag {tag} case {key}: {case!r}")

            c_obs = cases["c_old_reads_observed"]
            fresh_obs = c_obs.get("fresh_v3_read_by_old")
            if not isinstance(fresh_obs, dict) or fresh_obs.get("found") is not False:
                raise RuntimeError(f"Invalid fresh v3 read observation on {backend_name} {tag}: {c_obs!r}")
            if full_upgrade:
                mix_v3_obs = c_obs.get("mixed_v3_new_run_read_by_old")
                mix_v2_obs = c_obs.get("mixed_upgraded_v2_run_read_by_old")
                if not isinstance(mix_v3_obs, dict) or mix_v3_obs.get("found") is not False:
                    raise RuntimeError(f"Invalid mixed v3 read observation on {backend_name} {tag}: {c_obs!r}")
                if (
                    not isinstance(mix_v2_obs, dict)
                    or mix_v2_obs.get("found") is not True
                    or mix_v2_obs.get("stale_read") is not True
                ):
                    raise RuntimeError(f"Invalid mixed v2 stale read observation on {backend_name} {tag}: {c_obs!r}")
            elif c_obs.get("mixed_upgrade_supported") is not False:
                raise RuntimeError(f"Expected mixed_upgrade_supported=false on pre-0.13 {backend_name} {tag}: {c_obs!r}")

    if not has_full_sqlite_upgrade_tag:
        raise RuntimeError(
            "Compatibility matrix requires at least one SQLite tag supporting legacy v2 upgrade (>= 0.13.0)"
        )


_SEMVER_TAG_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:[-+][0-9A-Za-z.-]+)?$")


def _parse_tag_tuple(tag: str) -> tuple[int, int, int]:
    match = _SEMVER_TAG_RE.match(tag.strip())
    if not match:
        raise ValueError(f"Unsupported non-semver release tag: {tag!r}")
    return (int(match.group(1)), int(match.group(2)), int(match.group(3)))


def tag_supports_postgres(tag: str) -> bool:
    return _parse_tag_tuple(tag) >= (0, 13, 0)


def tag_supports_legacy_v2_upgrade(tag: str) -> bool:
    # v0.13.0 bumped ProgramResult and ProgramEvent storage schemas from v1 to v2 without v1 fallback.
    return _parse_tag_tuple(tag) >= (0, 13, 0)


def _sqlite_inspect_triggers(db_path: Path, expectations: SchemaExpectations) -> tuple[list[str], int]:
    conn = sqlite3.connect(str(db_path))
    try:
        rows = conn.execute("SELECT name, tbl_name FROM main.sqlite_master WHERE type = 'trigger'").fetchall()
        matched = verify_sqlite_trigger_inventory(
            ((str(r[0]), str(r[1])) for r in rows),
            expectations.sqlite_tables,
            expectations.sqlite_prefix,
        )
        head_exists = conn.execute(
            "SELECT COUNT(*) FROM main.sqlite_master WHERE type='table' AND name='program_transition_run_heads_v2'"
        ).fetchone()[0]
        if head_exists:
            head_rows = int(conn.execute("SELECT COUNT(*) FROM main.program_transition_run_heads_v2").fetchone()[0])
        else:
            head_rows = -1
        return matched, head_rows
    finally:
        conn.close()


def _read_json_or_none(path: Path) -> dict[str, Any] | None:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    return data if isinstance(data, dict) else None


def _render_probe_wrapper_cmakelists(source_dir: Path, *, is_new: bool, has_postgres: bool) -> str:
    targets = ["neograph::sqlite", "neograph::program_sqlite"]
    if has_postgres:
        targets.extend(["neograph::postgres", "neograph::program_postgres", "PostgreSQL::PostgreSQL"])
    # Link neograph::program before sqlite/postgres runtime targets are resolved by CMake DAG.
    targets.append("neograph::program")
    targets_block = "\n    ".join(targets)
    probe_cpp = PROBE_SOURCE.as_posix()
    src_posix = source_dir.resolve().as_posix()
    pg_find = "find_package(PostgreSQL REQUIRED)\n" if has_postgres else ""
    return f"""cmake_minimum_required(VERSION 3.20)
project(neograph_compat_probe LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

{pg_find}add_subdirectory("{src_posix}" neograph_subbuild EXCLUDE_FROM_ALL)

add_executable(older_binary_probe "{probe_cpp}")
target_compile_definitions(older_binary_probe PRIVATE
    NEOGRAPH_COMPAT_PROBE_ROLE_NEW={1 if is_new else 0}
    NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES={1 if has_postgres else 0}
)
target_link_libraries(older_binary_probe PRIVATE
    {targets_block}
)
"""


def _write_probe_wrapper_cmakelists(wrapper_dir: Path, source_dir: Path, is_new: bool, has_postgres: bool) -> str:
    cmake_text = _render_probe_wrapper_cmakelists(source_dir, is_new=is_new, has_postgres=has_postgres)
    (wrapper_dir / "CMakeLists.txt").write_text(cmake_text, encoding="utf-8")
    return cmake_text


def build_probe_binary(
    *,
    label: str,
    source_dir: Path,
    probe_dir: Path,
    is_new: bool,
    has_postgres: bool,
    jobs: int,
    warm_deps: Path | None,
    reuse_builds: bool,
) -> ProbeBinary:
    build_dir = probe_dir / "build"
    exe = build_dir / ("older_binary_probe.exe" if os.name == "nt" else "older_binary_probe")
    wrapper_cm = probe_dir / "CMakeLists.txt"
    config_stamp_path = probe_dir / ".neograph_compat_config_stamp.json"
    build_stamp_path = probe_dir / ".neograph_compat_build_stamp.json"

    wrapper_text = _render_probe_wrapper_cmakelists(source_dir, is_new=is_new, has_postgres=has_postgres)
    cmake_args = [
        "cmake",
        "-S",
        str(probe_dir),
        "-B",
        str(build_dir),
        "-DCMAKE_BUILD_TYPE=Release",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DNEOGRAPH_BUILD_PROGRAM=ON",
        "-DNEOGRAPH_BUILD_SQLITE=ON",
        f"-DNEOGRAPH_BUILD_POSTGRES={'ON' if has_postgres else 'OFF'}",
        "-DNEOGRAPH_BUILD_ASYNC=OFF",
        "-DNEOGRAPH_BUILD_LLM=OFF",
        "-DNEOGRAPH_BUILD_MCP=OFF",
        "-DNEOGRAPH_BUILD_MCP_CLIENT=OFF",
        "-DNEOGRAPH_BUILD_MCP_SERVER=OFF",
        "-DNEOGRAPH_BUILD_MCP_HTTP_SERVER=OFF",
        "-DNEOGRAPH_BUILD_A2A=OFF",
        "-DNEOGRAPH_BUILD_ACP=OFF",
        "-DNEOGRAPH_BUILD_ACP_HTTP_SERVER=OFF",
        "-DNEOGRAPH_BUILD_QUICKJS_CONTROL=OFF",
        "-DNEOGRAPH_BUILD_GRPC=OFF",
        "-DNEOGRAPH_BUILD_PYBIND=OFF",
        "-DNEOGRAPH_BUILD_TESTS=OFF",
        "-DNEOGRAPH_BUILD_EXAMPLES=OFF",
        "-DNEOGRAPH_BUILD_BENCHMARKS=OFF",
    ]
    if shutil.which("ninja"):
        cmake_args.extend(["-G", "Ninja"])
    resolved_warm_deps = warm_deps.resolve() if (is_new and warm_deps is not None) else None
    if resolved_warm_deps is not None:
        cmake_args.extend([
            f"-DFETCHCONTENT_BASE_DIR={resolved_warm_deps}",
            "-DFETCHCONTENT_UPDATES_DISCONNECTED=ON",
        ])

    config_stamp = {
        "label": label,
        "source_dir": source_dir.resolve().as_posix(),
        "is_new": is_new,
        "has_postgres": has_postgres,
        "warm_deps": resolved_warm_deps.as_posix() if resolved_warm_deps is not None else None,
        "wrapper_cmakelists_sha256": hashlib.sha256(wrapper_text.encode("utf-8")).hexdigest(),
        "cmake_args": cmake_args,
        "tag_source_stamp": None if is_new else _read_json_or_none(source_dir / ".neograph_compat_tag_stamp.json"),
    }
    build_stamp = {
        **config_stamp,
        "probe_source_sha256": hashlib.sha256(PROBE_SOURCE.read_bytes()).hexdigest(),
    }

    cache_ready = (
        reuse_builds
        and (build_dir / "CMakeCache.txt").is_file()
        and wrapper_cm.is_file()
        and wrapper_cm.read_text(encoding="utf-8") == wrapper_text
        and _read_json_or_none(config_stamp_path) == config_stamp
    )
    if cache_ready and not is_new and exe.is_file() and _read_json_or_none(build_stamp_path) == build_stamp:
        return ProbeBinary(label=label, binary_path=exe, has_postgres=has_postgres)

    need_configure = not cache_ready
    if need_configure:
        build_stamp_path.unlink(missing_ok=True)
        config_stamp_path.unlink(missing_ok=True)
        if build_dir.exists():
            shutil.rmtree(build_dir)
        probe_dir.mkdir(parents=True, exist_ok=True)
        _write_probe_wrapper_cmakelists(probe_dir, source_dir, is_new=is_new, has_postgres=has_postgres)

        proc = subprocess.run(cmake_args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if proc.returncode != 0:
            raise RuntimeError(f"CMake configure failed for {label}:\n{proc.stdout[-4000:]}")
        config_stamp_path.write_text(json.dumps(config_stamp, sort_keys=True) + "\n", encoding="utf-8")
    elif _read_json_or_none(build_stamp_path) != build_stamp:
        build_stamp_path.unlink(missing_ok=True)
        shutil.rmtree(build_dir / "CMakeFiles" / "older_binary_probe.dir", ignore_errors=True)
        exe.unlink(missing_ok=True)

    build_cmd = ["cmake", "--build", str(build_dir), "--target", "older_binary_probe", "--parallel", str(jobs)]
    bproc = subprocess.run(build_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if bproc.returncode != 0:
        raise RuntimeError(f"Build failed for {label}:\n{bproc.stdout[-4000:]}")

    if not exe.is_file():
        raise RuntimeError(f"Expected probe binary missing after build: {exe}")
    build_stamp_path.write_text(json.dumps(build_stamp, sort_keys=True) + "\n", encoding="utf-8")
    return ProbeBinary(label=label, binary_path=exe, has_postgres=has_postgres)


def _resolve_tag_commit(current_root: Path, tag: str) -> str:
    proc = subprocess.run(
        ["git", "-C", str(current_root), "rev-parse", f"{tag}^{{commit}}"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=True,
    )
    return proc.stdout.strip()


def _is_tag_source_reusable(current_root: Path, tag: str, dst_dir: Path) -> bool:
    if not (dst_dir / "CMakeLists.txt").is_file():
        return False
    stamp = _read_json_or_none(dst_dir / ".neograph_compat_tag_stamp.json")
    if stamp is None:
        return False
    return stamp == {"tag": tag, "commit": _resolve_tag_commit(current_root, tag)}


def extract_tag_source(current_root: Path, tag: str, dst_dir: Path) -> None:
    commit = _resolve_tag_commit(current_root, tag)
    if dst_dir.exists():
        shutil.rmtree(dst_dir)
    dst_dir.mkdir(parents=True, exist_ok=True)
    arch = subprocess.run(
        ["git", "-C", str(current_root), "archive", "--format=tar", tag],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    )
    subprocess.run(
        ["tar", "-xf", "-", "-C", str(dst_dir)],
        input=arch.stdout,
        stderr=subprocess.PIPE,
        check=True,
    )
    (dst_dir / ".neograph_compat_tag_stamp.json").write_text(
        json.dumps({"tag": tag, "commit": commit}, sort_keys=True) + "\n",
        encoding="utf-8",
    )


def _invoke_probe(
    probe: ProbeBinary,
    args: list[str],
    *,
    pg_url: str | None = None,
    allow_error_json: bool = False,
) -> dict[str, Any]:
    env = os.environ.copy()
    if pg_url is not None:
        env["NEOGRAPH_COMPAT_PG_URL"] = pg_url
    proc = subprocess.run(
        [str(probe.binary_path), *args],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return parse_probe_json(proc.stdout, proc.stderr, proc.returncode, allow_error_json=allow_error_json)


def _inspect_backend_triggers(
    backend: str,
    target: str,
    expectations: SchemaExpectations,
    head_probe: ProbeBinary,
    pg_url: str | None = None,
) -> tuple[list[str], int]:
    if backend == "sqlite":
        return _sqlite_inspect_triggers(Path(target), expectations)
    res = _invoke_probe(head_probe, ["pg-inspect-triggers", "env:NEOGRAPH_COMPAT_PG_URL"], pg_url=pg_url)
    matched = verify_postgres_trigger_inventory(
        res["triggers"],
        expectations.postgres_write_trigger,
        expectations.postgres_tables,
        expectations.postgres_stream_trigger,
        expectations.postgres_stream_guard_tables,
    )
    return matched, int(res["legacy_head_rows"])


def _run_matrix_cases(
    *,
    backend: str,
    tag: str,
    old_probe: ProbeBinary,
    new_probe: ProbeBinary,
    expectations: SchemaExpectations,
    target_factory: Any,
) -> dict[str, Any]:
    results: dict[str, Any] = {}

    def expect_refused_write(db_ctx: tuple[str, str | None], cmd_args: list[str]) -> str:
        target_arg, pg_url = db_ctx
        res = _invoke_probe(old_probe, [cmd_args[0], backend, target_arg, *cmd_args[1:]], pg_url=pg_url, allow_error_json=True)
        if res.get("ok"):
            raise RuntimeError(f"Older binary {tag} unexpectedly succeeded on {backend} {cmd_args}: {res!r}")
        err = redact_conninfo(str(res.get("error", "")))
        validate_guard_error(backend, err)
        return err

    # Case (a), (c.i), (e.fresh), (f): Fresh v3 DB written by NEW
    with target_factory("fresh") as db_ctx:
        target_arg, pg_url = db_ctx
        p1 = _invoke_probe(new_probe, ["publish-start", backend, target_arg, "owner-a", "run-v3"], pg_url=pg_url)
        if p1["result"] != "Published":
            raise RuntimeError(f"NEW publish-start on fresh DB returned {p1!r}")
        trig_before, rows_before = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)
        if rows_before != 0:
            raise RuntimeError(f"Expected 0 legacy head rows on fresh v3 DB, got {rows_before}")

        _invoke_probe(old_probe, ["open-only", backend, target_arg], pg_url=pg_url)
        err_same = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-v3"])
        err_new = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-old-fresh"])

        trig_after, rows_after = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)
        if rows_after != 0:
            raise RuntimeError(f"Older binary {tag} wrote {rows_after} legacy head rows after refusal!")
        if trig_before != trig_after:
            raise RuntimeError(f"Trigger set changed after {tag} open/refusal on fresh DB")

        old_read_v3 = _invoke_probe(old_probe, ["load-run", backend, target_arg, "owner-a", "run-v3"], pg_url=pg_url)
        if old_read_v3.get("found"):
            raise RuntimeError(f"Unexpectedly found v3-only run from {tag}: {old_read_v3!r}")
        new_read_v3 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-v3"], pg_url=pg_url)
        new_read_ghost = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-old-fresh"], pg_url=pg_url)
        if not new_read_v3.get("found") or new_read_ghost.get("found"):
            raise RuntimeError(f"Post-refusal NEW state mismatch: v3={new_read_v3!r}, ghost={new_read_ghost!r}")

        results["a_fresh_v3_refuses_old"] = {
            "passed": True,
            "same_run_error": err_same,
            "fresh_run_error": err_new,
            "legacy_head_rows_after": rows_after,
        }

        # Case (f): standalone graph-only Core CheckpointStore on the same v3 DB must succeed
        cp_old = _invoke_probe(
            old_probe,
            ["checkpoint-roundtrip", backend, target_arg, "graph-only-thread-1", f"cp-{tag}-1", "1"],
            pg_url=pg_url,
        )
        cp_new = _invoke_probe(
            new_probe,
            ["checkpoint-load", backend, target_arg, "graph-only-thread-1", f"cp-{tag}-1"],
            pg_url=pg_url,
        )
        if (
            not cp_new.get("found")
            or cp_new.get("step") != 1
            or cp_old.get("id") != cp_new.get("id")
            or cp_new.get("value") != cp_old.get("value")
        ):
            raise RuntimeError(f"Graph-only checkpoint mismatch: old={cp_old!r}, new={cp_new!r}")
        err_after_cp = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-after-cp"])
        trig_after_cp, _ = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)
        if trig_after_cp != trig_after:
            raise RuntimeError(f"Triggers drifted after graph-only checkpoint roundtrip on {tag}")
        results["f_graph_only_positive"] = {
            "passed": True,
            "checkpoint_id": cp_new["id"],
            "program_write_still_refused": err_after_cp,
        }

    if not tag_supports_legacy_v2_upgrade(tag):
        results["legacy_v2_upgrade_supported"] = False
        results["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": bool(old_read_v3.get("found"))},
            "mixed_upgrade_supported": False,
            "reason": "pre-0.13.0 uses ProgramResult/ProgramEvent schema v1 (dropped in v0.13.0)",
        }
        results["e_triggers_survive_open"] = {
            "passed": True,
            "trigger_count": len(trig_after),
            "fresh_verified": True,
            "fresh_and_mixed_verified": False,
        }

        with target_factory("pre013_fin") as db_ctx:
            target_arg, pg_url = db_ctx
            fin_res = _invoke_probe(
                old_probe, ["publish-finish", backend, target_arg, "owner-a", "run-v2-fin"], pg_url=pg_url
            )
            if fin_res.get("result") != "Published":
                raise RuntimeError(f"OLD failed seeding pre013_fin DB: {fin_res!r}")
            open_err_res = _invoke_probe(
                new_probe, ["open-only", backend, target_arg], pg_url=pg_url, allow_error_json=True
            )
            if open_err_res.get("ok"):
                raise RuntimeError(f"NEW unexpectedly opened pre-0.13.0 terminal DB {tag}: {open_err_res!r}")
            err_fin = redact_conninfo(str(open_err_res.get("error", "")))
            if "Stored ProgramResult schema version is unsupported" not in err_fin:
                raise RuntimeError(f"Unexpected error opening pre-0.13.0 terminal DB {tag}: {err_fin!r}")

        with target_factory("pre013_open") as db_ctx:
            target_arg, pg_url = db_ctx
            start_res = _invoke_probe(
                old_probe, ["publish-start", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url
            )
            if start_res.get("result") != "Published":
                raise RuntimeError(f"OLD failed seeding pre013_open DB: {start_res!r}")
            reenc_err_res = _invoke_probe(
                new_probe,
                ["reencode", backend, target_arg, "owner-a", "0"],
                pg_url=pg_url,
                allow_error_json=True,
            )
            if reenc_err_res.get("ok"):
                raise RuntimeError(f"NEW unexpectedly re-encoded pre-0.13.0 open DB {tag}: {reenc_err_res!r}")
            err_open = redact_conninfo(str(reenc_err_res.get("error", "")))
            if "Stored ProgramEvent schema unsupported" not in err_open:
                raise RuntimeError(f"Unexpected error re-encoding pre-0.13.0 open DB {tag}: {err_open!r}")

        results["pre_0_13_upgrade_refused"] = {
            "passed": True,
            "terminal_open_error": err_fin,
            "open_run_reencode_error": err_open,
        }
        return results

    results["legacy_v2_upgrade_supported"] = True

    # Case (b), (c.ii), (e.mixed): Legacy v2 DB created by OLD, opened/upgraded by NEW, then OLD reopens
    with target_factory("mixed") as db_ctx:
        target_arg, pg_url = db_ctx
        v2_start = _invoke_probe(old_probe, ["publish-start", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url)
        v2_fin = _invoke_probe(old_probe, ["publish-finish", backend, target_arg, "owner-a", "run-v2-fin"], pg_url=pg_url)
        if v2_start["result"] != "Published" or v2_fin["result"] != "Published":
            raise RuntimeError(f"OLD failed seeding v2 DB: start={v2_start!r}, fin={v2_fin!r}")

        new_open_load = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url)
        if not new_open_load.get("found") or new_open_load["journal_head"] != v2_start["journal_head"]:
            raise RuntimeError(f"NEW failed reading pre-upgrade open run: {new_open_load!r}")
        trig_before, _ = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)

        new_v2_step = _invoke_probe(new_probe, ["publish-step", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url)
        new_v3_mixed = _invoke_probe(new_probe, ["publish-start", backend, target_arg, "owner-a", "run-v3-mixed"], pg_url=pg_url)
        if new_v2_step["result"] != "Published" or new_v3_mixed["result"] != "Published":
            raise RuntimeError(f"NEW failed advancing mixed DB: step={new_v2_step!r}, mixed={new_v3_mixed!r}")

        _invoke_probe(old_probe, ["open-only", backend, target_arg], pg_url=pg_url)
        err_mixed_v3 = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-v3-mixed"])
        err_mixed_new = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-old-after"])
        err_mixed_step = expect_refused_write(db_ctx, ["publish-step", "owner-a", "run-v2-open"])

        trig_after, _ = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)
        if trig_before != trig_after:
            raise RuntimeError(f"Trigger set changed after {tag} open/refusal on mixed DB")

        old_read_v2_open = _invoke_probe(old_probe, ["load-run", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url)
        old_read_v3_mixed = _invoke_probe(old_probe, ["load-run", backend, target_arg, "owner-a", "run-v3-mixed"], pg_url=pg_url)
        new_check_v2_open = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-v2-open"], pg_url=pg_url)
        new_check_v2_fin = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-v2-fin"], pg_url=pg_url)
        new_check_v3_mixed = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-v3-mixed"], pg_url=pg_url)
        if (
            not new_check_v2_open.get("found")
            or new_check_v2_open["journal_head"] != new_v2_step["journal_head"]
            or not new_check_v2_fin.get("found")
            or not new_check_v3_mixed.get("found")
        ):
            raise RuntimeError("NEW mixed DB state verification failed after OLD write attempts")
        if old_read_v3_mixed.get("found"):
            raise RuntimeError(f"OLD {tag} unexpectedly observed mixed-DB v3-only run: {old_read_v3_mixed!r}")
        if not old_read_v2_open.get("found"):
            raise RuntimeError(f"OLD {tag} failed to observe upgraded mixed-DB v2 run: {old_read_v2_open!r}")
        if old_read_v2_open.get("journal_head") == new_check_v2_open.get("journal_head"):
            raise RuntimeError(
                f"OLD {tag} journal_head unexpectedly matched NEW after v3 step on mixed DB: {old_read_v2_open!r}"
            )
        if old_read_v2_open.get("event_sequence") == new_check_v2_open.get("event_sequence"):
            raise RuntimeError(
                f"OLD {tag} event_sequence unexpectedly matched NEW after v3 step on mixed DB: {old_read_v2_open!r}"
            )

        results["b_mixed_v2_v3_refuses_old"] = {
            "passed": True,
            "v3_run_error": err_mixed_v3,
            "new_run_error": err_mixed_new,
            "existing_v2_step_error": err_mixed_step,
        }
        results["c_old_reads_observed"] = {
            "passed": True,
            "fresh_v3_read_by_old": {"found": bool(old_read_v3.get("found"))},
            "mixed_v3_new_run_read_by_old": {"found": bool(old_read_v3_mixed.get("found"))},
            "mixed_upgraded_v2_run_read_by_old": {
                "found": bool(old_read_v2_open.get("found")),
                "old_event_sequence": old_read_v2_open.get("event_sequence"),
                "new_event_sequence": new_check_v2_open.get("event_sequence"),
                "stale_read": old_read_v2_open.get("journal_head") != new_check_v2_open.get("journal_head"),
            },
        }
        results["e_triggers_survive_open"] = {
            "passed": True,
            "trigger_count": len(trig_after),
            "fresh_verified": True,
            "fresh_and_mixed_verified": True,
        }

    # Case (d): Chunked/interrupted reencode_finished_legacy_sync resume & idempotence
    with target_factory("reencode") as db_ctx:
        target_arg, pg_url = db_ctx
        fin1 = _invoke_probe(old_probe, ["publish-finish", backend, target_arg, "owner-a", "run-fin-1"], pg_url=pg_url)
        fin2 = _invoke_probe(old_probe, ["publish-finish", backend, target_arg, "owner-a", "run-fin-2"], pg_url=pg_url)
        if fin1.get("result") != "Published" or fin2.get("result") != "Published":
            raise RuntimeError(f"Unexpected OLD seed result for Case (d): fin1={fin1!r}, fin2={fin2!r}")

        b1 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-1"], pg_url=pg_url)
        b2 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-2"], pg_url=pg_url)
        if not b1.get("found") or not b2.get("found"):
            raise RuntimeError(f"Expected seeded finished runs in Case (d): b1={b1!r}, b2={b2!r}")

        r1 = _invoke_probe(new_probe, ["reencode", backend, target_arg, "owner-a", "1"], pg_url=pg_url)
        if r1["status"] != "PartialProgress" or int(r1["reencoded_runs"]) != 1 or int(r1["remaining_units"]) < 1:
            raise RuntimeError(f"Expected PartialProgress after max_units=1 reencode, got {r1!r}")

        m1 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-1"], pg_url=pg_url)
        m2 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-2"], pg_url=pg_url)
        if m1 != b1 or m2 != b2:
            raise RuntimeError(f"Mid-reencode reads changed payload: b1={b1!r}, m1={m1!r}, b2={b2!r}, m2={m2!r}")

        r2 = _invoke_probe(new_probe, ["reencode", backend, target_arg, "owner-a", "0"], pg_url=pg_url)
        if r2["status"] != "Completed" or int(r2["remaining_units"]) != 0:
            raise RuntimeError(f"Expected Completed on resumed reencode, got {r2!r}")

        r3 = _invoke_probe(new_probe, ["reencode", backend, target_arg, "owner-a", "0"], pg_url=pg_url)
        if r3["status"] != "NothingToReencode" or int(r3["reencoded_runs"]) != 0 or int(r3["remaining_units"]) != 0:
            raise RuntimeError(f"Expected idempotent NothingToReencode on 3rd pass, got {r3!r}")

        a1 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-1"], pg_url=pg_url)
        a2 = _invoke_probe(new_probe, ["load-run", backend, target_arg, "owner-a", "run-fin-2"], pg_url=pg_url)
        if a1 != b1 or a2 != b2:
            raise RuntimeError(f"Post-reencode reads changed payload: b1={b1!r}, a1={a1!r}, b2={b2!r}, a2={a2!r}")

        err_after_reencode = expect_refused_write(db_ctx, ["publish-start", "owner-a", "run-after-reencode"])
        _, head_rows_after = _inspect_backend_triggers(backend, target_arg, expectations, new_probe, pg_url=pg_url)
        if head_rows_after != 0:
            raise RuntimeError(
                f"Expected 0 remaining legacy head rows after full reencode on {backend} {tag}, got {head_rows_after}"
            )
        results["d_reencode_resumable_idempotent"] = {
            "passed": True,
            "step1_partial": r1,
            "step2_resumed": r2,
            "step3_idempotent": r3,
            "old_write_refused_after_reencode": err_after_reencode,
            "legacy_head_rows_after": head_rows_after,
        }

    return results


class _SqliteTargetCtx:
    def __init__(self, base_dir: Path, name: str) -> None:
        self.path = base_dir / f"{name}.sqlite"

    def __enter__(self) -> tuple[str, None]:
        return str(self.path), None

    def __exit__(self, *_: Any) -> None:
        return None


def _format_temp_db_name(db_prefix: str, suffix_hex: str) -> str:
    clean = re.sub(r"[^a-z0-9]+", "_", db_prefix.lower()).strip("_") or "db"
    max_clean = 40 - 1 - len(suffix_hex)
    if len(clean) > max_clean:
        digest8 = hashlib.sha256(clean.encode("utf-8")).hexdigest()[:8]
        head_len = max(1, max_clean - 9)
        clean = f"{clean[:head_len].rstrip('_')}_{digest8}".lstrip("_")
    db_name = f"ng_compat_{clean}_{suffix_hex}"
    if not _TEMP_DB_RE.match(db_name):
        raise ValueError(f"Generated invalid temp db name: {db_name!r}")
    return db_name


class _PostgresTempDbCtx:
    def __init__(self, admin_url: str, head_probe: ProbeBinary, db_prefix: str) -> None:
        self.admin_url = admin_url
        self.head_probe = head_probe
        self.db_name = _format_temp_db_name(db_prefix, secrets.token_hex(4))
        self.target_url = rewrite_postgres_dbname(admin_url, self.db_name)

    def __enter__(self) -> tuple[str, str]:
        _invoke_probe(self.head_probe, ["pg-create-db", "env:NEOGRAPH_COMPAT_PG_URL", self.db_name], pg_url=self.admin_url)
        return "env:NEOGRAPH_COMPAT_PG_URL", self.target_url

    def __exit__(self, exc_type: Any, exc_val: Any, exc_tb: Any) -> None:
        try:
            _invoke_probe(self.head_probe, ["pg-drop-db", "env:NEOGRAPH_COMPAT_PG_URL", self.db_name], pg_url=self.admin_url)
        except Exception as drop_err:
            if exc_type is not None:
                print(
                    f"warning: failed to drop temp PostgreSQL database {self.db_name}: "
                    f"{redact_conninfo(str(drop_err))}",
                    file=sys.stderr,
                )
                return None
            raise


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--current-root", type=Path, default=REPO_ROOT)
    parser.add_argument("--tags", nargs="+", default=["v0.12.0", "v0.13.0", "v0.16.0"])
    parser.add_argument("--work-dir", type=Path, default=None)
    parser.add_argument("--warm-deps", type=Path, default=None)
    parser.add_argument("--postgres-url", default=None)
    parser.add_argument("--require-postgres", action="store_true")
    parser.add_argument("--jobs", type=int, default=max(1, os.cpu_count() or 4))
    parser.add_argument("--report", type=Path, default=None)
    parser.add_argument("--reuse-builds", action="store_true")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    pg_url = args.postgres_url or os.environ.get("NEOGRAPH_TEST_POSTGRES_URL")
    if args.require_postgres and not pg_url:
        raise SystemExit("--require-postgres requires --postgres-url or NEOGRAPH_TEST_POSTGRES_URL")

    current_root = args.current_root.resolve()
    expectations = load_schema_expectations(current_root)

    temp_ctx = None
    if args.work_dir is None:
        temp_ctx = tempfile.TemporaryDirectory(prefix="neograph-compat-gate-")
        work_dir = Path(temp_ctx.name)
    else:
        work_dir = args.work_dir.resolve()
        work_dir.mkdir(parents=True, exist_ok=True)

    try:
        has_pg_any = bool(pg_url)
        head_probe = build_probe_binary(
            label="HEAD",
            source_dir=current_root,
            probe_dir=work_dir / "probes" / "HEAD",
            is_new=True,
            has_postgres=has_pg_any,
            jobs=args.jobs,
            warm_deps=args.warm_deps.resolve() if args.warm_deps else None,
            reuse_builds=args.reuse_builds,
        )

        summary: dict[str, Any] = {
            "tags": list(args.tags),
            "sqlite": {},
            "postgres": {},
        }

        for tag in args.tags:
            src_dir = work_dir / "src" / tag
            if not (args.reuse_builds and _is_tag_source_reusable(current_root, tag, src_dir)):
                extract_tag_source(current_root, tag, src_dir)
            tag_pg = bool(pg_url) and tag_supports_postgres(tag)
            old_probe = build_probe_binary(
                label=tag,
                source_dir=src_dir,
                probe_dir=work_dir / "probes" / tag,
                is_new=False,
                has_postgres=tag_pg,
                jobs=args.jobs,
                warm_deps=None,
                reuse_builds=args.reuse_builds,
            )

            sq_dir = work_dir / "runs" / "sqlite" / tag
            shutil.rmtree(sq_dir, ignore_errors=True)
            sq_dir.mkdir(parents=True, exist_ok=True)
            summary["sqlite"][tag] = _run_matrix_cases(
                backend="sqlite",
                tag=tag,
                old_probe=old_probe,
                new_probe=head_probe,
                expectations=expectations,
                target_factory=lambda name, d=sq_dir: _SqliteTargetCtx(d, name),
            )

            if tag_pg and pg_url:
                safe_tag = re.sub(r"[^a-z0-9]+", "_", tag.lower()).strip("_")
                summary["postgres"][tag] = _run_matrix_cases(
                    backend="postgres",
                    tag=tag,
                    old_probe=old_probe,
                    new_probe=head_probe,
                    expectations=expectations,
                    target_factory=lambda name, t=safe_tag: _PostgresTempDbCtx(
                        pg_url, head_probe, f"{t}_{name}"
                    ),
                )

        evaluate_matrix_summary(summary, require_postgres=args.require_postgres)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")

        print(
            f"older-binary compatibility gate PASS: sqlite tags={sorted(summary['sqlite'].keys())}, "
            f"postgres tags={sorted(summary['postgres'].keys())}"
        )
        return 0
    finally:
        if temp_ctx is not None:
            temp_ctx.cleanup()


if __name__ == "__main__":
    sys.exit(main())
