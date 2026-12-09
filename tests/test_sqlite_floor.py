#!/usr/bin/env python3
"""Tests CMake SQLite >= 3.35.0 floor enforcement and optional wheel SQLite build script."""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "cmake" / "sqlite-amalgamation.json"
BUILD_SCRIPT = ROOT / "cmake" / "build-wheel-sqlite.sh"
SQLITE_CMAKE = ROOT / "cmake" / "NeoGraphSQLite.cmake"


def _declared_sqlite_floor() -> str:
    cmake_text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r'set\(\s*NEOGRAPH_SQLITE_MIN_VERSION\s+"([^"]+)"\s*\)', cmake_text)
    if not match:
        raise AssertionError("NEOGRAPH_SQLITE_MIN_VERSION is missing from CMakeLists.txt")
    return match.group(1)


class SqliteFloorCMakeTests(unittest.TestCase):
    def test_configure_rejects_older_sqlite_and_names_both_versions(self) -> None:
        cmake_bin = shutil.which("cmake")
        if not cmake_bin:
            self.skipTest("cmake is not installed")

        floor = _declared_sqlite_floor()
        self.assertGreaterEqual(tuple(int(p) for p in floor.split(".")[:2]), (3, 35))
        manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
        self.assertGreaterEqual(tuple(int(p) for p in manifest["version"].split(".")[:2]), (3, 35))

        with tempfile.TemporaryDirectory(prefix="ng-sqlite-old-") as tmp:
            tmp_path = pathlib.Path(tmp)
            stub_inc = tmp_path / "include"
            stub_lib = tmp_path / "lib"
            probe_src = tmp_path / "probe"
            build_dir = tmp_path / "build"
            stub_inc.mkdir()
            stub_lib.mkdir()
            probe_src.mkdir()
            (stub_inc / "sqlite3.h").write_text(
                '#define SQLITE_VERSION "3.34.1"\n#define SQLITE_VERSION_NUMBER 3034001\n',
                encoding="utf-8",
            )
            lib_name = (
                "sqlite3.lib"
                if sys.platform == "win32"
                else ("libsqlite3.dylib" if sys.platform == "darwin" else "libsqlite3.so")
            )
            fake_lib = stub_lib / lib_name
            fake_lib.write_bytes(b"")

            if SQLITE_CMAKE.is_file():
                probe_cmake = (
                    "cmake_minimum_required(VERSION 3.20)\n"
                    "project(sqlite_floor_reject C)\n"
                    "set(NEOGRAPH_BUILD_SQLITE ON)\n"
                    "set(NEOGRAPH_WASM_HOST OFF)\n"
                    f'set(NEOGRAPH_SQLITE_MIN_VERSION "{floor}")\n'
                    f'include("{SQLITE_CMAKE.as_posix()}")\n'
                )
            else:
                probe_cmake = (
                    "cmake_minimum_required(VERSION 3.20)\n"
                    "project(sqlite_floor_reject C)\n"
                    f'find_package(SQLite3 "{floor}" REQUIRED)\n'
                )
            (probe_src / "CMakeLists.txt").write_text(probe_cmake, encoding="utf-8")

            proc = subprocess.run(
                [
                    cmake_bin,
                    "-S",
                    str(probe_src),
                    "-B",
                    str(build_dir),
                    f"-DSQLite3_INCLUDE_DIR={stub_inc}",
                    f"-DSQLite3_LIBRARY={fake_lib}",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            combined = proc.stdout + "\n" + proc.stderr
            self.assertNotEqual(proc.returncode, 0, combined)
            self.assertIn("3.34.1", combined)
            self.assertIn(floor, combined)

    def test_wheel_sqlite_script_builds_and_satisfies_cmake_when_archive_supplied(self) -> None:
        if sys.platform != "linux":
            self.skipTest("cmake/build-wheel-sqlite.sh builds a Linux ELF shared library")
        archive = os.environ.get("NEOGRAPH_SQLITE_ARCHIVE")
        if not archive:
            self.skipTest("Set NEOGRAPH_SQLITE_ARCHIVE to test cmake/build-wheel-sqlite.sh offline")

        cmake_bin = shutil.which("cmake")
        if not cmake_bin:
            self.skipTest("cmake is not installed")

        with tempfile.TemporaryDirectory(prefix="ng-wheel-sqlite-") as tmp:
            tmp_path = pathlib.Path(tmp)
            prefix = tmp_path / "prefix"
            build_dir = tmp_path / "build"
            subprocess.run(
                ["bash", str(BUILD_SCRIPT), str(prefix), "--archive", archive],
                check=True,
            )
            self.assertTrue((prefix / "lib" / "libsqlite3.so.0").is_file())
            self.assertTrue((prefix / "include" / "sqlite3.h").is_file())

            probe_src = tmp_path / "probe_cmake"
            probe_src.mkdir()
            (probe_src / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(sqlite_floor_probe C)\n"
                "find_package(SQLite3 3.35.0 REQUIRED)\n"
                'message(STATUS "FOUND_SQLITE3_VERSION=${SQLite3_VERSION}")\n'
                'message(STATUS "FOUND_SQLITE3_LIBRARY=${SQLite3_LIBRARIES}")\n',
                encoding="utf-8",
            )
            proc = subprocess.run(
                [
                    cmake_bin,
                    "-S",
                    str(probe_src),
                    "-B",
                    str(build_dir),
                    f"-DCMAKE_PREFIX_PATH={prefix}",
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
            self.assertIn(f"FOUND_SQLITE3_VERSION={manifest['version']}", proc.stdout)
            self.assertIn(str(prefix / "lib"), proc.stdout)


if __name__ == "__main__":
    unittest.main()
