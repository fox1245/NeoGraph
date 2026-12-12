#!/usr/bin/env python3
"""Unit tests for scripts/check_ci_relevance.py."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS_DIR = ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import check_ci_relevance  # noqa: E402


BASE_PYPROJECT = textwrap.dedent(
    """
    [build-system]
    requires = ["scikit-build-core>=1.0", "pybind11==3.1.0", "ninja>=1.10"]
    build-backend = "scikit_build_core.build"

    [project]
    name = "neograph-engine"
    version = "0.16.0"
    description = "C++ graph agent engine with Python bindings"
    readme = "README.md"
    requires-python = ">=3.9"
    authors = [{ name = "fox1245", email = "old@example.com" }]
    keywords = ["agent", "graph"]
    dependencies = ["certifi>=2026.10.19", "pydantic>=2.0"]
    """
).strip() + "\n"


class CiRelevanceTest(unittest.TestCase):
    def test_doc_and_diagram_assets_skip_all_heavy_suites(self) -> None:
        result = check_ci_relevance.classify_diff(
            [
                "README.md",
                "README.ko.md",
                "Doxyfile",
                "docs/doxygen-mainpage.md",
                "docs/images/architecture-map-1.svg",
                "docs/images/architecture-map.tex",
                "skills/langgraph-to-neograph-migration/SKILL.md",
                "tests/live/report.json",
                ".github/workflows/docs.yml",
            ]
        )
        self.assertFalse(result["run_native"])
        self.assertFalse(result["run_wheels"])
        self.assertFalse(result["run_protocol"])
        self.assertFalse(result["run_native_archive"])

    @unittest.skipIf(check_ci_relevance.tomllib is None, "tomllib/tomli required")
    def test_pyproject_metadata_only_skips_heavy_suites(self) -> None:
        head_py = BASE_PYPROJECT.replace("old@example.com", "new@users.noreply.github.com")
        head_py = head_py.replace(
            'description = "C++ graph agent engine with Python bindings"',
            'description = "Updated description"',
        )
        result = check_ci_relevance.classify_diff(
            ["pyproject.toml", "README.md"],
            base_pyproject_text=BASE_PYPROJECT,
            head_pyproject_text=head_py,
        )
        self.assertFalse(result["run_native"])
        self.assertFalse(result["run_wheels"])
        self.assertFalse(result["run_protocol"])
        self.assertFalse(result["run_native_archive"])

    @unittest.skipIf(check_ci_relevance.tomllib is None, "tomllib/tomli required")
    def test_pyproject_version_bump_triggers_all_suites(self) -> None:
        head_py = BASE_PYPROJECT.replace('version = "0.16.0"', 'version = "0.17.0"')
        result = check_ci_relevance.classify_diff(
            ["pyproject.toml"],
            base_pyproject_text=BASE_PYPROJECT,
            head_pyproject_text=head_py,
        )
        self.assertTrue(result["run_native"])
        self.assertTrue(result["run_wheels"])
        self.assertTrue(result["run_protocol"])
        self.assertTrue(result["run_native_archive"])

    @unittest.skipIf(check_ci_relevance.tomllib is None, "tomllib/tomli required")
    def test_pyproject_dependency_or_tool_change_triggers_all_suites(self) -> None:
        head_py = BASE_PYPROJECT + "\n[tool.scikit-build]\nminimum-version = \"0.10\"\n"
        result = check_ci_relevance.classify_diff(
            ["pyproject.toml"],
            base_pyproject_text=BASE_PYPROJECT,
            head_pyproject_text=head_py,
        )
        self.assertTrue(result["run_native"])
        self.assertTrue(result["run_wheels"])
        self.assertTrue(result["run_protocol"])
        self.assertTrue(result["run_native_archive"])

    def test_malformed_or_missing_pyproject_fails_closed(self) -> None:
        for bad_head in (None, "[project\nbroken = "):
            result = check_ci_relevance.classify_diff(
                ["pyproject.toml"],
                base_pyproject_text=BASE_PYPROJECT,
                head_pyproject_text=bad_head,
            )
            self.assertTrue(result["run_native"])
            self.assertTrue(result["run_wheels"])
            self.assertTrue(result["run_protocol"])
            self.assertTrue(result["run_native_archive"])

    def test_empty_file_list_fails_closed(self) -> None:
        result = check_ci_relevance.classify_diff([])
        self.assertTrue(result["run_native"])
        self.assertTrue(result["run_wheels"])
        self.assertTrue(result["run_protocol"])
        self.assertTrue(result["run_native_archive"])

    def test_cpp_and_cmake_changes_route_accurately(self) -> None:
        llm_only = check_ci_relevance.classify_diff(["src/llm/client.cpp", "README.md"])
        self.assertTrue(llm_only["run_native"])
        self.assertFalse(llm_only["run_wheels"])
        self.assertFalse(llm_only["run_protocol"])
        self.assertFalse(llm_only["run_native_archive"])

        obs_hdr = check_ci_relevance.classify_diff(["include/neograph/observability/tracer.h"])
        self.assertTrue(obs_hdr["run_native"])
        self.assertFalse(obs_hdr["run_wheels"])
        self.assertFalse(obs_hdr["run_protocol"])
        self.assertFalse(obs_hdr["run_native_archive"])

        bench_compare = check_ci_relevance.classify_diff(["benchmarks/compare/driver.py"])
        self.assertTrue(bench_compare["run_native"])
        self.assertFalse(bench_compare["run_wheels"])
        self.assertFalse(bench_compare["run_protocol"])
        self.assertFalse(bench_compare["run_native_archive"])

        bench_record = check_ci_relevance.classify_diff(["benchmarks/records/CURRENT"])
        self.assertTrue(bench_record["run_native"])
        self.assertFalse(bench_record["run_wheels"])
        self.assertFalse(bench_record["run_protocol"])
        self.assertFalse(bench_record["run_native_archive"])

        bench_stress = check_ci_relevance.classify_diff(["benchmarks/stress/bench_sustained_concurrent.cpp"])
        self.assertTrue(bench_stress["run_native"])
        self.assertFalse(bench_stress["run_wheels"])
        self.assertFalse(bench_stress["run_protocol"])
        self.assertFalse(bench_stress["run_native_archive"])

        bench_code = check_ci_relevance.classify_diff(["benchmarks/ci_ab_gates.json"])
        self.assertTrue(bench_code["run_native"])
        self.assertFalse(bench_code["run_wheels"])
        self.assertFalse(bench_code["run_protocol"])
        self.assertFalse(bench_code["run_native_archive"])

        mcp_header = check_ci_relevance.classify_diff(["include/neograph/mcp/client.h"])
        self.assertTrue(mcp_header["run_native"])
        self.assertFalse(mcp_header["run_wheels"])
        self.assertTrue(mcp_header["run_protocol"])
        self.assertFalse(mcp_header["run_native_archive"])

        program_src = check_ci_relevance.classify_diff(["src/program/journal.cpp"])
        self.assertTrue(program_src["run_native"])
        self.assertFalse(program_src["run_wheels"])
        self.assertTrue(program_src["run_protocol"])
        self.assertFalse(program_src["run_native_archive"])

        a2a_probe = check_ci_relevance.classify_diff(["tests/fixtures/a2a_probe_server.cpp"])
        self.assertTrue(a2a_probe["run_native"])
        self.assertFalse(a2a_probe["run_wheels"])
        self.assertTrue(a2a_probe["run_protocol"])
        self.assertFalse(a2a_probe["run_native_archive"])

        top_header = check_ci_relevance.classify_diff(["include/neograph/types.h"])
        self.assertTrue(top_header["run_native"])
        self.assertFalse(top_header["run_wheels"])
        self.assertTrue(top_header["run_protocol"])
        self.assertFalse(top_header["run_native_archive"])

        a2a_src = check_ci_relevance.classify_diff(["src/a2a/server.cpp"])
        self.assertTrue(a2a_src["run_native"])
        self.assertFalse(a2a_src["run_wheels"])
        self.assertTrue(a2a_src["run_protocol"])
        self.assertFalse(a2a_src["run_native_archive"])

        py_smoke_test = check_ci_relevance.classify_diff(["bindings/python/tests/test_smoke.py"])
        self.assertTrue(py_smoke_test["run_native"])
        self.assertTrue(py_smoke_test["run_wheels"])
        self.assertFalse(py_smoke_test["run_protocol"])
        self.assertFalse(py_smoke_test["run_native_archive"])

        py_other_test = check_ci_relevance.classify_diff(["bindings/python/tests/test_state_view.py"])
        self.assertTrue(py_other_test["run_native"])
        self.assertFalse(py_other_test["run_wheels"])
        self.assertFalse(py_other_test["run_protocol"])
        self.assertFalse(py_other_test["run_native_archive"])

        proto_bundle = check_ci_relevance.classify_diff(["proto/neograph.grpc-bundle.json"])
        self.assertTrue(proto_bundle["run_native"])
        self.assertTrue(proto_bundle["run_wheels"])
        self.assertFalse(proto_bundle["run_protocol"])
        self.assertFalse(proto_bundle["run_native_archive"])

        py_proto_test = check_ci_relevance.classify_diff(["bindings/python/tests/test_protocol_sdk_e2e.py"])
        self.assertTrue(py_proto_test["run_native"])
        self.assertFalse(py_proto_test["run_wheels"])
        self.assertTrue(py_proto_test["run_protocol"])
        self.assertFalse(py_proto_test["run_native_archive"])

        py_binding_src = check_ci_relevance.classify_diff(["bindings/python/src/bind_grpc.cpp"])
        self.assertTrue(py_binding_src["run_native"])
        self.assertTrue(py_binding_src["run_wheels"])
        self.assertTrue(py_binding_src["run_protocol"])
        self.assertFalse(py_binding_src["run_native_archive"])

        root_cmake = check_ci_relevance.classify_diff(["CMakeLists.txt"])
        self.assertTrue(root_cmake["run_native"])
        self.assertFalse(root_cmake["run_wheels"])
        self.assertTrue(root_cmake["run_protocol"])
        self.assertFalse(root_cmake["run_native_archive"])

        cmake_change = check_ci_relevance.classify_diff(["cmake/test-macos-wheel-relocation.py"])
        self.assertTrue(cmake_change["run_native"])
        self.assertTrue(cmake_change["run_wheels"])
        self.assertTrue(cmake_change["run_protocol"])
        self.assertTrue(cmake_change["run_native_archive"])

        deps_change = check_ci_relevance.classify_diff(["deps/asio/include/asio.hpp"])
        self.assertTrue(deps_change["run_native"])
        self.assertTrue(deps_change["run_wheels"])
        self.assertTrue(deps_change["run_protocol"])
        self.assertTrue(deps_change["run_native_archive"])

        verify_ci_change = check_ci_relevance.classify_diff(["scripts/verify_ci.py"])
        self.assertTrue(verify_ci_change["run_native"])
        self.assertTrue(verify_ci_change["run_wheels"])
        self.assertFalse(verify_ci_change["run_protocol"])
        self.assertTrue(verify_ci_change["run_native_archive"])

        py_readme = check_ci_relevance.classify_diff(["bindings/python/examples/README.md"])
        self.assertFalse(py_readme["run_native"])
        self.assertFalse(py_readme["run_wheels"])
        self.assertFalse(py_readme["run_protocol"])
        self.assertFalse(py_readme["run_native_archive"])

    def test_git_range_end_to_end_and_missing_ref_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            subprocess.run(
                ["git", "config", "user.name", "t"], cwd=repo, check=True
            )
            subprocess.run(
                ["git", "config", "user.email", "t@example.invalid"],
                cwd=repo,
                check=True,
            )
            subprocess.run(
                ["git", "config", "commit.gpgsign", "false"], cwd=repo, check=True
            )
            (repo / "pyproject.toml").write_text(BASE_PYPROJECT, encoding="utf-8")
            (repo / "README.md").write_text("# Hi\n", encoding="utf-8")
            subprocess.run(["git", "add", "-A"], cwd=repo, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "base"], cwd=repo, check=True)

            if check_ci_relevance.tomllib is not None:
                (repo / "pyproject.toml").write_text(
                    BASE_PYPROJECT.replace(
                        "old@example.com", "new@users.noreply.github.com"
                    ),
                    encoding="utf-8",
                )
                (repo / "README.md").write_text("# Hello\n", encoding="utf-8")
                subprocess.run(["git", "add", "-A"], cwd=repo, check=True)
                subprocess.run(["git", "commit", "-q", "-m", "meta"], cwd=repo, check=True)

                res = check_ci_relevance.classify_git_range(repo, "HEAD~1", "HEAD")
                self.assertFalse(res["run_native"])
                self.assertFalse(res["run_wheels"])
                self.assertFalse(res["run_protocol"])
                self.assertFalse(res["run_native_archive"])

            bad = check_ci_relevance.classify_git_range(repo, "nonexistent-ref", "HEAD")
            self.assertTrue(bad["run_native"])
            self.assertTrue(bad["run_wheels"])
            self.assertTrue(bad["run_protocol"])
            self.assertTrue(bad["run_native_archive"])


if __name__ == "__main__":
    unittest.main()
