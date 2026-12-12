#!/usr/bin/env python3
"""Classify changed files to skip heavy native/wheel/interop CI on doc or packaging-metadata-only changes.

Fails closed (returns true for all suites) whenever git inspection, TOML parsing,
or diff classification is ambiguous or encounters an error.
"""

from __future__ import annotations

import argparse
import copy
import json
import subprocess
import sys
from pathlib import Path

try:
    import tomllib  # Python 3.11+
except ModuleNotFoundError:  # pragma: no cover - fallback for older local Python
    try:
        import tomli as tomllib  # type: ignore[no-redef]
    except ModuleNotFoundError:
        tomllib = None  # type: ignore[assignment]


ROOT = Path(__file__).resolve().parents[1]

# Only `[project]` keys that never affect CMake configuration, compilation, dependencies,
# console scripts, entry points, Python version bounds, or wheel contents.
NON_BUILD_PROJECT_KEYS = frozenset(
    {
        "authors",
        "classifiers",
        "description",
        "keywords",
        "maintainers",
        "readme",
        "urls",
    }
)

DOC_ASSET_EXACT = frozenset(
    {
        ".clang-format",
        ".editorconfig",
        ".gitattributes",
        ".gitignore",
        "Doxyfile",
        "LICENSE",
        "THIRD_PARTY_LICENSES",
    }
)

DOC_ASSET_SUFFIXES = (".md", ".svg", ".png", ".gif", ".tex")
NON_CODE_EXACT = frozenset({"tests/live/report.json"})
NON_CODE_PREFIXES = (
    "docs/",
    "skills/",
)
WHEEL_INPUT_EXACT = frozenset(
    {
        "bindings/python/CMakeLists.txt",
        "scripts/verify_ci.py",
        "scripts/embed_grpc_bundle.py",
        "bindings/python/tests/test_smoke.py",
        "bindings/python/tests/test_grpc_client.py",
        "bindings/python/tests/test_native_plugin.py",
    }
)
WHEEL_INPUT_PREFIXES = (
    "cmake/",
    "deps/",
    "proto/",
    "bindings/python/src/",
    "bindings/python/neograph_engine/",
)
NATIVE_ARCHIVE_EXACT = frozenset({"scripts/verify_ci.py"})
NATIVE_ARCHIVE_PREFIXES = ("cmake/", "deps/")
PROTOCOL_INPUT_EXACT = frozenset(
    {
        "CMakeLists.txt",
        "bindings/python/CMakeLists.txt",
        "bindings/python/tests/interop/conftest.py",
        "bindings/python/tests/interop/interop_support.py",
        "bindings/python/tests/server_ports.py",
        "tests/CMakeLists.txt",
        "tests/fixtures/a2a_probe_server.cpp",
        "tests/fixtures/acp_probe_agent.cpp",
        "scripts/ci_apt_install.sh",
    }
)
PROTOCOL_INPUT_PREFIXES = (
    "src/a2a/",
    "include/neograph/a2a/",
    "src/acp/",
    "include/neograph/acp/",
    "src/mcp/",
    "include/neograph/mcp/",
    "src/program/",
    "include/neograph/program/",
    "src/async/",
    "include/neograph/async/",
    "src/core/",
    "include/neograph/graph/",
    "bindings/python/src/",
    "bindings/python/neograph_engine/",
    "bindings/python/tests/interop/a2a_suite/",
    "bindings/python/tests/interop/acp_suite/",
    "bindings/python/tests/test_protocol",
    "cmake/",
    "deps/",
)


def _normalize(path: str) -> str:
    cleaned = path.replace("\\", "/").strip()
    while cleaned.startswith("./"):
        cleaned = cleaned[2:]
    return cleaned


def is_doc_or_asset(path: str) -> bool:
    norm = _normalize(path)
    if norm in DOC_ASSET_EXACT or norm in NON_CODE_EXACT:
        return True
    if norm.startswith("THIRD_PARTY_LICENSES."):
        return True
    if norm.startswith(NON_CODE_PREFIXES):
        return True
    return norm.endswith(DOC_ASSET_SUFFIXES)


def is_protocol_input(path: str) -> bool:
    if path in PROTOCOL_INPUT_EXACT or path.startswith(PROTOCOL_INPUT_PREFIXES):
        return True
    if path.startswith("include/neograph/") and path.endswith(".h"):
        return "/" not in path[len("include/neograph/") :]
    return False


def is_pyproject_metadata_only(
    base_text: str | None, head_text: str | None
) -> bool:
    """Return True iff both TOML documents parse and differ solely in NON_BUILD_PROJECT_KEYS."""
    if tomllib is None or base_text is None or head_text is None:
        return False
    try:
        base_doc = tomllib.loads(base_text)
        head_doc = tomllib.loads(head_text)
    except Exception:
        return False

    if not isinstance(base_doc, dict) or not isinstance(head_doc, dict):
        return False

    base_norm = copy.deepcopy(base_doc)
    head_norm = copy.deepcopy(head_doc)

    for doc in (base_norm, head_norm):
        project = doc.get("project")
        if not isinstance(project, dict):
            return False
        for key in NON_BUILD_PROJECT_KEYS:
            project.pop(key, None)

    return base_norm == head_norm


def classify_diff(
    changed_files: list[str],
    base_pyproject_text: str | None = None,
    head_pyproject_text: str | None = None,
) -> dict[str, object]:
    """Return booleans `run_native`, `run_wheels`, `run_protocol`, `run_native_archive` plus `reason`."""
    files = [_normalize(p) for p in changed_files if _normalize(p)]
    if not files:
        return {
            "run_native": True,
            "run_wheels": True,
            "run_protocol": True,
            "run_native_archive": True,
            "reason": "no changed files reported (fail closed)",
        }

    run_native = False
    run_wheels = False
    run_protocol = False
    run_native_archive = False
    reasons: list[str] = []

    for path in files:
        if path == "pyproject.toml":
            if is_pyproject_metadata_only(base_pyproject_text, head_pyproject_text):
                reasons.append("pyproject.toml metadata-only")
                continue
            run_native = True
            run_wheels = True
            run_protocol = True
            run_native_archive = True
            reasons.append("pyproject.toml build/version/deps changed")
            continue

        if is_doc_or_asset(path):
            reasons.append(f"doc/asset:{path}")
            continue

        if path == "scripts/check_ci_relevance.py":
            run_native = True
            run_wheels = True
            run_protocol = True
            run_native_archive = True
            reasons.append("ci relevance gate changed")
            continue

        if path.startswith(".github/workflows/") or path.startswith(".github/actions/"):
            if path in {
                ".github/workflows/ci.yml",
                ".github/workflows/install-consumable.yml",
            } or path.startswith(".github/actions/"):
                run_native = True
                reasons.append(f"native-ci:{path}")
            elif path == ".github/workflows/wheels.yml":
                run_wheels = True
                run_native_archive = True
                reasons.append(f"wheels-ci:{path}")
            elif path == ".github/workflows/protocol-interop.yml":
                run_protocol = True
                reasons.append(f"protocol-ci:{path}")
            else:
                reasons.append(f"other-workflow:{path}")
            continue

        run_native = True
        if is_protocol_input(path):
            run_protocol = True
        if path in WHEEL_INPUT_EXACT or path.startswith(WHEEL_INPUT_PREFIXES):
            run_wheels = True
        if path.startswith(NATIVE_ARCHIVE_PREFIXES) or path in NATIVE_ARCHIVE_EXACT:
            run_native_archive = True
        reasons.append(f"code:{path}")

    summary = ", ".join(reasons[:6])
    if len(reasons) > 6:
        summary += f", +{len(reasons) - 6} more"
    return {
        "run_native": run_native,
        "run_wheels": run_wheels,
        "run_protocol": run_protocol,
        "run_native_archive": run_native_archive,
        "reason": summary,
    }


def _git(repo_root: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=repo_root,
        capture_output=True,
        text=True,
    )


def _read_git_file(repo_root: Path, rev: str, rel_path: str) -> str | None:
    res = _git(repo_root, "show", f"{rev}:{rel_path}")
    if res.returncode != 0:
        return None
    return res.stdout


def classify_git_range(repo_root: Path, base: str, head: str) -> dict[str, object]:
    diff = _git(repo_root, "diff", "--name-only", base, head)
    if diff.returncode != 0:
        return {
            "run_native": True,
            "run_wheels": True,
            "run_protocol": True,
            "run_native_archive": True,
            "reason": f"git diff failed ({diff.returncode}); fail closed",
        }
    changed = [line.strip() for line in diff.stdout.splitlines() if line.strip()]
    base_py = None
    head_py = None
    if "pyproject.toml" in {_normalize(p) for p in changed}:
        base_py = _read_git_file(repo_root, base, "pyproject.toml")
        head_py = _read_git_file(repo_root, head, "pyproject.toml")
    return classify_diff(changed, base_py, head_py)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=ROOT)
    parser.add_argument("--base", required=True, help="Base git ref/SHA")
    parser.add_argument("--head", default="HEAD", help="Head git ref/SHA")
    parser.add_argument("--github-output", type=Path, default=None)
    args = parser.parse_args(argv)

    result = classify_git_range(args.repo, args.base, args.head)
    lines = [
        f"run_native={'true' if result['run_native'] else 'false'}",
        f"run_wheels={'true' if result['run_wheels'] else 'false'}",
        f"run_protocol={'true' if result['run_protocol'] else 'false'}",
        f"run_native_archive={'true' if result['run_native_archive'] else 'false'}",
        f"reason={str(result['reason']).splitlines()[0]}",
    ]
    if args.github_output is not None:
        with args.github_output.open("a", encoding="utf-8") as handle:
            for line in lines:
                handle.write(line + "\n")
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
