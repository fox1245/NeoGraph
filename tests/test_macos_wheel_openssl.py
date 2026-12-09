#!/usr/bin/env python3
"""Unit tests for cmake/macos_wheel_openssl.py."""

import io
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "cmake"))

import macos_wheel_openssl as mwo  # noqa: E402


class MacOSWheelOpenSSLTest(unittest.TestCase):
    """Covers libpq OpenSSL derivation, curl match verification, and repaired-wheel checks."""

    def test_derives_openssl_4_from_homebrew_opt_and_cellar(self) -> None:
        opt_out = """\
/opt/homebrew/opt/libpq/lib/libpq.dylib:
\t/opt/homebrew/opt/libpq/lib/libpq.5.dylib (compatibility version 5.0.0, current version 5.17.0)
\t/opt/homebrew/opt/openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/opt/homebrew/opt/openssl/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1351.0.0)
"""
        prefix, major = mwo.derive_openssl_prefix_from_libpq(opt_out, path_resolver=lambda p: p)
        self.assertEqual(prefix, "/opt/homebrew/opt/openssl")
        self.assertEqual(major, "4")

        cellar_out = """\
/opt/homebrew/Cellar/libpq/17.0/lib/libpq.5.dylib:
\t/opt/homebrew/Cellar/openssl@3/3.5.9/lib/libssl.3.dylib (compatibility version 3.0.0, current version 3.5.9)
\t/opt/homebrew/Cellar/openssl@3/3.5.9/lib/libcrypto.3.dylib (compatibility version 3.0.0, current version 3.5.9)
"""
        prefix3, major3 = mwo.derive_openssl_prefix_from_libpq(cellar_out, path_resolver=lambda p: p)
        self.assertEqual(prefix3, "/opt/homebrew/Cellar/openssl@3/3.5.9")
        self.assertEqual(major3, "3")

    def test_handles_spaces_in_prefix_and_symlink_resolution(self) -> None:
        libpq_out = """\
/tmp/My Prefix/lib/libpq.dylib:
\t/opt/homebrew/opt/openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/opt/homebrew/opt/openssl/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)
"""
        curl_out = """\
/tmp/wheel deps/lib/libcurl.dylib:
\t/opt/homebrew/Cellar/openssl@4/4.1.0/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/opt/homebrew/Cellar/openssl@4/4.1.0/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)
"""
        symlink_map = {
            "/opt/homebrew/opt/openssl": "/opt/homebrew/Cellar/openssl@4/4.1.0",
            "/opt/homebrew/opt/openssl/lib/libssl.4.dylib": "/opt/homebrew/Cellar/openssl@4/4.1.0/lib/libssl.4.dylib",
            "/opt/homebrew/opt/openssl/lib/libcrypto.4.dylib": "/opt/homebrew/Cellar/openssl@4/4.1.0/lib/libcrypto.4.dylib",
        }
        resolver = lambda p: symlink_map.get(p, p)
        self.assertEqual(mwo.verify_matching_openssl(libpq_out, curl_out, path_resolver=resolver), "4")

        spaced_out = """\
/tmp/spaced dir/lib/libpq.dylib:
\t/tmp/Custom OpenSSL 4/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
"""
        sp_prefix, sp_major = mwo.derive_openssl_prefix_from_libpq(spaced_out, path_resolver=lambda p: p)
        self.assertEqual(sp_prefix, "/tmp/Custom OpenSSL 4")
        self.assertEqual(sp_major, "4")

    @unittest.skipIf(os.name == "nt", "requires POSIX temp paths matching macOS otool -L output")
    def test_require_header_verifies_files_on_disk(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp) / "openssl4"
            (root / "include" / "openssl").mkdir(parents=True)
            (root / "lib").mkdir(parents=True)
            otool = f"/tmp/libpq.dylib:\n\t{root}/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n"
            with self.assertRaisesRegex(RuntimeError, "lacks headers"):
                mwo.derive_openssl_prefix_from_libpq(otool, require_header=True)
            (root / "include" / "openssl" / "ssl.h").write_text("/* header */\n", encoding="utf-8")
            (root / "lib" / "libssl.4.dylib").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, r"lacks .*libcrypto\.4\.dylib"):
                mwo.derive_openssl_prefix_from_libpq(otool, require_header=True)
            (root / "lib" / "libcrypto.4.dylib").write_text("", encoding="utf-8")
            prefix, major = mwo.derive_openssl_prefix_from_libpq(otool, require_header=True)
            self.assertEqual(prefix, str(root))
            self.assertEqual(major, "4")

    def test_rejects_bad_libpq_load_commands(self) -> None:
        bad_cases = [
            "/tmp/libpq.dylib:\n\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n",
            "/tmp/libpq.dylib:\n\t@rpath/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n",
            "/tmp/libpq.dylib:\n\t@loader_path/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n",
            "/tmp/libpq.dylib:\n\t/usr/lib/libssl.48.dylib (compatibility version 48.0.0, current version 48.0.0)\n",
            "/tmp/libpq.dylib:\n\t/System/Library/Frameworks/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n",
            (
                "/tmp/libpq.dylib:\n"
                "\t/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib (compatibility version 3.0.0, current version 3.0.0)\n"
                "\t/opt/homebrew/opt/openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n"
            ),
            (
                "/tmp/libpq.dylib:\n"
                "\t/opt/homebrew/opt/openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.0.0)\n"
                "\t/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib (compatibility version 3.0.0, current version 3.0.0)\n"
            ),
        ]
        for otool in bad_cases:
            with self.subTest(otool=otool):
                with self.assertRaises(RuntimeError):
                    mwo.derive_openssl_prefix_from_libpq(otool, path_resolver=lambda p: p)

    def test_verify_matching_openssl_fails_when_libpq_and_curl_disagree(self) -> None:
        libpq_out = """\
/opt/homebrew/opt/libpq/lib/libpq.dylib:
\t/opt/homebrew/opt/openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/opt/homebrew/opt/openssl/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)
"""
        curl_out = """\
/tmp/deps/lib/libcurl.dylib:
\t/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib (compatibility version 3.0.0, current version 3.5.9)
\t/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib (compatibility version 3.0.0, current version 3.5.9)
"""
        with self.assertRaisesRegex(RuntimeError, "OpenSSL major mismatch"):
            mwo.verify_matching_openssl(libpq_out, curl_out, path_resolver=lambda p: p)

        other_prefix_curl = """\
/tmp/deps/lib/libcurl.dylib:
\t/tmp/other-openssl/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)
\t/tmp/other-openssl/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)
"""
        with self.assertRaisesRegex(RuntimeError, "does not resolve to libpq"):
            mwo.verify_matching_openssl(libpq_out, other_prefix_curl, path_resolver=lambda p: p)

        with self.assertRaisesRegex(RuntimeError, "Expected exactly one libssl load command in libcurl"):
            mwo.verify_matching_openssl(libpq_out, "/tmp/deps/lib/libcurl.dylib:\n", path_resolver=lambda p: p)

    def test_repaired_wheel_check_rejects_duplicate_or_mismatched_openssl(self) -> None:
        mwo.check_repaired_wheel_openssl_dylibs(
            [
                "neograph_engine/_neograph.cpython-312-darwin.so",
                "neograph_engine/.dylibs/libpq.5.dylib",
                "neograph_engine/.dylibs/libcurl.4.dylib",
                "neograph_engine/.dylibs/libssl.4.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ]
        )
        mwo.check_repaired_wheel_openssl_dylibs(
            [
                "neograph_engine/.dylibs/libssl.3.dylib",
                "neograph_engine/.dylibs/libcrypto.3.dylib",
            ]
        )
        mwo.check_repaired_wheel_openssl_dylibs(
            [
                "neograph_engine/.dylibs/libssl.4.a1b2c3d4.dylib",
                "neograph_engine/.dylibs/libcrypto.4.a1b2c3d4.dylib",
            ]
        )
        mwo.check_repaired_wheel_openssl_dylibs(
            [
                "neograph_engine/.dylibs/libssl.4.A1B2C3D4.dylib",
                "neograph_engine/.dylibs/libcrypto.4.A1B2C3D4.dylib",
            ]
        )
        bad_wheels = [
            [
                "neograph_engine/.dylibs/libssl.3.dylib",
                "neograph_engine/.dylibs/libssl.4.dylib",
                "neograph_engine/.dylibs/libcrypto.3.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.4.dylib",
                "neograph_engine/.dylibs/libssl.4.a1b2c3d4.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.4.dylib",
                "neograph_engine/extra/libssl.4.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.4.dylib",
                "neograph_engine/.dylibs/libcrypto.3.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.dylib",
                "neograph_engine/.dylibs/libcrypto.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.1.1.dylib",
                "neograph_engine/.dylibs/libcrypto.4.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl.3.12345.dylib",
                "neograph_engine/.dylibs/libcrypto.3.dylib",
            ],
            [
                "neograph_engine/.dylibs/libssl-3.dylib",
                "neograph_engine/.dylibs/libcrypto-3.dylib",
            ],
        ]
        for entries in bad_wheels:
            with self.subTest(entries=entries):
                with self.assertRaises(RuntimeError):
                    mwo.check_repaired_wheel_openssl_dylibs(entries)

    @unittest.skipIf(os.name == "nt", "requires POSIX temp paths matching macOS otool -L output")
    def test_cli_main_and_otool_error_propagation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp) / "openssl4"
            (root / "include" / "openssl").mkdir(parents=True)
            (root / "lib").mkdir(parents=True)
            (root / "include" / "openssl" / "ssl.h").write_text("/* header */\n", encoding="utf-8")
            (root / "lib" / "libssl.4.dylib").write_text("", encoding="utf-8")
            (root / "lib" / "libcrypto.4.dylib").write_text("", encoding="utf-8")
            pq_out = (
                "/tmp/libpq.dylib:\n"
                f"\t{root}/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)\n"
                f"\t{root}/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)\n"
            )
            curl_out = (
                "/tmp/libcurl.dylib:\n"
                f"\t{root}/lib/libssl.4.dylib (compatibility version 4.0.0, current version 4.1.0)\n"
                f"\t{root}/lib/libcrypto.4.dylib (compatibility version 4.0.0, current version 4.1.0)\n"
            )
            stdout = io.StringIO()
            with mock.patch.object(mwo, "_run_otool", return_value=pq_out), redirect_stdout(stdout):
                rc = mwo.main(["resolve-libpq", "/tmp/libpq.dylib"])
            self.assertEqual(rc, 0)
            self.assertEqual(stdout.getvalue().strip(), str(root))

            stdout = io.StringIO()
            with mock.patch.object(mwo, "_run_otool", side_effect=[pq_out, curl_out]), redirect_stdout(stdout):
                rc = mwo.main(["verify-match", "/tmp/libpq.dylib", "/tmp/libcurl.dylib"])
            self.assertEqual(rc, 0)
            self.assertIn("matching OpenSSL 4", stdout.getvalue())

        with mock.patch("subprocess.run", side_effect=subprocess.CalledProcessError(1, ["otool", "-L"])):
            with self.assertRaises(subprocess.CalledProcessError):
                mwo._run_otool(pathlib.Path("/tmp/missing.dylib"))

    def test_extract_install_name_linear_and_rejects_dotdot_segments(self) -> None:
        self.assertEqual(
            mwo._extract_install_name(
                "\t/opt/homebrew/My Libs (compatibility versions)/libssl.4.dylib "
                "(compatibility version 4.0.0, current version 4.1.0)"
            ),
            "/opt/homebrew/My Libs (compatibility versions)/libssl.4.dylib",
        )
        start = time.monotonic()
        self.assertEqual(mwo._extract_install_name("a" + " " * 20000 + "b"), "a" + " " * 20000 + "b")
        self.assertLess(time.monotonic() - start, 0.5)

        otool_dotdot = (
            "/tmp/libpq.dylib:\n"
            "\t/opt/homebrew/opt/openssl/../evil/lib/libssl.4.dylib "
            "(compatibility version 4.0.0, current version 4.1.0)\n"
        )
        with self.assertRaisesRegex(RuntimeError, r"\.\."):
            mwo.derive_openssl_prefix_from_libpq(otool_dotdot, path_resolver=lambda p: p)


if __name__ == "__main__":
    unittest.main()
