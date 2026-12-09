#!/usr/bin/env python3
"""Unit tests for cmake/verify_vendored_zstd.py on temporary copies (standard library only)."""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from typing import Any, Callable, Dict, Mapping, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "cmake" / "verify_vendored_zstd.py"
VENDOR_DIR = ROOT / "deps" / "zstd"
GPG_BIN = shutil.which("gpg")


def _load_verifier_module() -> Any:
    spec = importlib.util.spec_from_file_location("verify_vendored_zstd", SCRIPT)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


VERIFIER = _load_verifier_module()


class VerifyVendoredZstdOfflineTests(unittest.TestCase):
    maxDiff = None

    def _copy_vendor(self, tmp_dir: str) -> Path:
        dest = Path(tmp_dir) / "zstd"
        shutil.copytree(VENDOR_DIR, dest)
        return dest

    def _run(self, vendor_dir: Path, extra: Sequence[str] = ()) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--vendor-dir", str(vendor_dir), *extra],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )

    def _edit_pin(self, vendor_dir: Path, mutator: Callable[[Any], None]) -> None:
        pin_path = vendor_dir / "pin.json"
        data = json.loads(pin_path.read_text(encoding="utf-8"))
        mutator(data)
        pin_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    def _assert_fails_with(self, proc: subprocess.CompletedProcess, needle: str) -> None:
        self.assertEqual(proc.returncode, 1, msg=f"stdout={proc.stdout!r} stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout, "")
        lines = [line for line in proc.stderr.splitlines() if line]
        self.assertGreaterEqual(len(lines), 1)
        self.assertTrue(
            any(needle in line for line in lines),
            msg=f"expected {needle!r} in findings {lines!r}",
        )

    def test_untouched_copy_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            proc = self._run(copy_dir)
            self.assertEqual(proc.returncode, 0, msg=proc.stderr)
            self.assertEqual(proc.stderr, "")
            stdout_lines = proc.stdout.splitlines()
            self.assertEqual(len(stdout_lines), 1)
            expected_files = len(
                json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))["files"]
            )
            self.assertIn(f"verified {expected_files} files", stdout_lines[0])

    def test_changed_byte_in_vendored_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            target = copy_dir / "lib" / "common" / "bits.h"
            raw = bytearray(target.read_bytes())
            raw[0] ^= 0x01
            target.write_bytes(bytes(raw))
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/common/bits.h: SHA-256 mismatch")

    def test_missing_vendored_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "lib" / "decompress" / "zstd_ddict.c").unlink()
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/decompress/zstd_ddict.c: missing vendored file")

    def test_extra_file_under_lib_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            extra = copy_dir / "lib" / "common" / "extra_unpinned.h"
            extra.write_text("/* extra */\n", encoding="utf-8")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/common/extra_unpinned.h: unpinned file under lib")

    def test_extra_file_in_vendor_root_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "EXTRA.txt").write_text("unpinned\n", encoding="utf-8")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "EXTRA.txt: unpinned file")

    def test_extra_file_in_new_directory_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            extra_dir = copy_dir / "extra_dir"
            extra_dir.mkdir()
            (extra_dir / "extra.c").write_text("/* extra */\n", encoding="utf-8")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "extra_dir: unexpected directory")
            self._assert_fails_with(proc, "extra_dir/extra.c: unpinned file")

    def test_empty_directory_in_vendor_tree_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "empty_dir").mkdir()
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "empty_dir: unexpected directory")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "lib" / "empty_subdir").mkdir()
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/empty_subdir: unexpected directory under lib")

    def test_symlink_in_vendor_root_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "extra_link").symlink_to(copy_dir / "COPYING")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "extra_link: unexpected symlink")

    def test_pin_with_another_digest_for_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            other_digest = hashlib.sha256(b"different content").hexdigest()

            def mutate(doc: Any) -> None:
                doc["files"][0]["sha256"] = other_digest

            self._edit_pin(copy_dir, mutate)
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "COPYING: SHA-256 mismatch")

    def test_malformed_pin_cases_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "pin.json").write_text("{not valid json\n", encoding="utf-8")
            self._assert_fails_with(self._run(copy_dir), "pin.json: malformed JSON")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "pin.json").write_text("[]\n", encoding="utf-8")
            self._assert_fails_with(self._run(copy_dir), "top-level value must be a JSON object")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.pop("signing_key_fingerprint"))
            self._assert_fails_with(self._run(copy_dir), "missing required field 'signing_key_fingerprint'")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.__setitem__("extra_field", 1))
            self._assert_fails_with(self._run(copy_dir), "unexpected field 'extra_field'")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.__setitem__("archive_sha256", "not-a-digest"))
            self._assert_fails_with(self._run(copy_dir), "invalid archive_sha256")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d["files"].append(dict(d["files"][0])))
            self._assert_fails_with(self._run(copy_dir), "duplicate file path")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            raw_pin = (copy_dir / "pin.json").read_text(encoding="utf-8")
            dup_pin = raw_pin.replace('"version":', '"version": "1.5.7", "version":', 1)
            (copy_dir / "pin.json").write_text(dup_pin, encoding="utf-8")
            self._assert_fails_with(self._run(copy_dir), "duplicate JSON key 'version'")

    def test_provenance_field_mismatch_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [
                "Release: 9.9.9" if line.startswith("Release: ") else line
                for line in lines
            ]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(self._run(copy_dir), "NEOGRAPH_PROVENANCE: field 'Release'")

    def test_replaced_key_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            key_rel = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))[
                "signing_key_file"
            ]
            (copy_dir / key_rel).write_text("replaced public key content\n", encoding="utf-8")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, f"{key_rel}: SHA-256 mismatch")

    def test_missing_key_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            key_rel = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))[
                "signing_key_file"
            ]
            (copy_dir / key_rel).unlink()
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, f"{key_rel}: missing signing key file")

    def test_signing_key_sha256_pin_and_provenance_checks_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.pop("signing_key_sha256"))
            self._assert_fails_with(
                self._run(copy_dir), "missing required field 'signing_key_sha256'"
            )

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.__setitem__("signing_key_sha256", "not-a-digest"))
            self._assert_fails_with(self._run(copy_dir), "invalid signing_key_sha256")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            other_sha = hashlib.sha256(b"other key").hexdigest()
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [
                f"Signing key SHA-256: {other_sha}"
                if line.startswith("Signing key SHA-256: ")
                else line
                for line in lines
            ]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(
                self._run(copy_dir), "NEOGRAPH_PROVENANCE: field 'Signing key SHA-256'"
            )

    def test_provenance_missing_required_field_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [line for line in lines if not line.startswith("Signature: ")]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(
                self._run(copy_dir), "NEOGRAPH_PROVENANCE: missing header field 'Signature'"
            )

    def test_vendored_or_key_file_reached_through_symlink_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            outside_common = Path(tmp) / "outside_common"
            shutil.move(str(copy_dir / "lib" / "common"), str(outside_common))
            (copy_dir / "lib" / "common").symlink_to(outside_common, target_is_directory=True)
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/common/bits.h: missing vendored file")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            key_rel = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))[
                "signing_key_file"
            ]
            outside_key = Path(tmp) / "outside_key.asc"
            shutil.move(str(copy_dir / key_rel), str(outside_key))
            (copy_dir / key_rel).symlink_to(outside_key)
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, f"{key_rel}: missing signing key file")

    def test_signing_key_file_with_directory_or_parent_step_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            key_rel = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))[
                "signing_key_file"
            ]
            subdir = copy_dir / "keys"
            subdir.mkdir()
            shutil.move(str(copy_dir / key_rel), str(subdir / "signing.asc"))
            self._edit_pin(copy_dir, lambda d: d.__setitem__("signing_key_file", "keys/signing.asc"))
            self._assert_fails_with(self._run(copy_dir), "pin.json: invalid signing_key_file")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            key_rel = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))[
                "signing_key_file"
            ]
            shutil.move(str(copy_dir / key_rel), str(Path(tmp) / "outside.asc"))
            self._edit_pin(copy_dir, lambda d: d.__setitem__("signing_key_file", "../outside.asc"))
            self._assert_fails_with(self._run(copy_dir), "pin.json: invalid signing_key_file")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.__setitem__("signing_key_file", ".."))
            self._assert_fails_with(self._run(copy_dir), "pin.json: invalid signing_key_file")

    def test_non_https_archive_url_in_pin_fails(self) -> None:
        for bad_url in (
            "http://example.invalid/zstd.tar.gz",
            "ftp://example.invalid/zstd.tar.gz",
            "https://",
        ):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                self._edit_pin(copy_dir, lambda d, u=bad_url: d.__setitem__("archive_url", u))
                prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
                lines = prov_path.read_text(encoding="utf-8").splitlines()
                updated = [
                    f"Archive: {bad_url}" if line.startswith("Archive: ") else line
                    for line in lines
                ]
                prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
                self._assert_fails_with(self._run(copy_dir), "pin.json: invalid archive_url")

    def test_archive_size_pin_and_provenance_checks_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(copy_dir, lambda d: d.pop("archive_size"))
            self._assert_fails_with(self._run(copy_dir), "missing required field 'archive_size'")

        for bad_size in (0, -1, True, "100"):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                self._edit_pin(copy_dir, lambda d, s=bad_size: d.__setitem__("archive_size", s))
                self._assert_fails_with(self._run(copy_dir), "invalid archive_size")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [
                "Archive size: 12345" if line.startswith("Archive size: ") else line
                for line in lines
            ]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(
                self._run(copy_dir), "NEOGRAPH_PROVENANCE: field 'Archive size'"
            )

    def test_symlink_under_lib_in_vendor_tree_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "lib" / "extra_link.h").symlink_to(copy_dir / "lib" / "zstd.h")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/extra_link.h: unexpected symlink under lib")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "lib" / "common" / "extra_link.h").symlink_to(
                copy_dir / "lib" / "zstd.h"
            )
            proc = self._run(copy_dir)
            self._assert_fails_with(
                proc, "lib/common/extra_link.h: unexpected symlink under lib"
            )

    @unittest.skipUnless(hasattr(os, "mkfifo"), "requires os.mkfifo")
    def test_non_regular_entry_in_vendor_tree_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            os.mkfifo(copy_dir / "extra.fifo")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "extra.fifo: unexpected non-regular file")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            os.mkfifo(copy_dir / "lib" / "extra.fifo")
            proc = self._run(copy_dir)
            self._assert_fails_with(proc, "lib/extra.fifo: unexpected non-regular file under lib")

    def test_symlink_vendor_dir_in_offline_mode_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            vendor_link = Path(tmp) / "zstd-link"
            vendor_link.symlink_to(copy_dir, target_is_directory=True)
            proc = self._run(vendor_link)
            self._assert_fails_with(
                proc, f"{vendor_link}: vendor directory missing or not a directory"
            )

    def test_malformed_version_in_pin_fails(self) -> None:
        for bad_version in (
            "",
            "1.2",
            ".".join(("1", "2", "3", "4")),  # four components
            "1..2",
            "v1.2.3",
            "1.2.3-rc1",
            "01.2.3",
            "1.02.3",
            "1.2.03",
            123,
        ):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                self._edit_pin(copy_dir, lambda d, v=bad_version: d.__setitem__("version", v))
                if isinstance(bad_version, str) and bad_version:
                    prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
                    lines = prov_path.read_text(encoding="utf-8").splitlines()
                    updated = [
                        f"Release: {bad_version}" if line.startswith("Release: ") else line
                        for line in lines
                    ]
                    prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
                self._assert_fails_with(self._run(copy_dir), "pin.json: invalid version")

    def test_non_https_signature_url_in_pin_fails(self) -> None:
        for bad_url in (
            "http://example.invalid/zstd.tar.gz.sig",
            "ftp://example.invalid/zstd.tar.gz.sig",
            "https://",
            "https://example.invalid/zstd .tar.gz.sig",
            123,
        ):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                self._edit_pin(copy_dir, lambda d, u=bad_url: d.__setitem__("signature_url", u))
                if isinstance(bad_url, str) and bad_url:
                    prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
                    lines = prov_path.read_text(encoding="utf-8").splitlines()
                    updated = [
                        f"Signature: {bad_url}" if line.startswith("Signature: ") else line
                        for line in lines
                    ]
                    prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
                self._assert_fails_with(self._run(copy_dir), "pin.json: invalid signature_url")

    def test_malformed_or_short_signing_key_fingerprint_in_pin_fails(self) -> None:
        for bad_fpr in (
            "ABCDEF0123456789",
            "A" * 39,
            "A" * 41,
            "a" * 40,
            "G" + "A" * 39,
            123,
        ):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                self._edit_pin(
                    copy_dir,
                    lambda d, fpr=bad_fpr: d.__setitem__("signing_key_fingerprint", fpr),
                )
                if isinstance(bad_fpr, str) and bad_fpr:
                    prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
                    lines = prov_path.read_text(encoding="utf-8").splitlines()
                    updated = [
                        f"Signing key fingerprint: {bad_fpr}"
                        if line.startswith("Signing key fingerprint: ")
                        else line
                        for line in lines
                    ]
                    prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
                self._assert_fails_with(
                    self._run(copy_dir), "pin.json: invalid signing_key_fingerprint"
                )

    def test_uppercase_hex_in_pin_sha256_fields_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            upper_archive_sha = json.loads(
                (copy_dir / "pin.json").read_text(encoding="utf-8")
            )["archive_sha256"].upper()
            self._edit_pin(
                copy_dir, lambda d: d.__setitem__("archive_sha256", upper_archive_sha)
            )
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [
                f"Archive SHA-256: {upper_archive_sha}"
                if line.startswith("Archive SHA-256: ")
                else line
                for line in lines
            ]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(self._run(copy_dir), "pin.json: invalid archive_sha256")

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            upper_key_sha = json.loads(
                (copy_dir / "pin.json").read_text(encoding="utf-8")
            )["signing_key_sha256"].upper()
            self._edit_pin(
                copy_dir, lambda d: d.__setitem__("signing_key_sha256", upper_key_sha)
            )
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = [
                f"Signing key SHA-256: {upper_key_sha}"
                if line.startswith("Signing key SHA-256: ")
                else line
                for line in lines
            ]
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(
                self._run(copy_dir), "pin.json: invalid signing_key_sha256"
            )

        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)

            def upper_first_file_sha(doc: Any) -> None:
                doc["files"][0]["sha256"] = doc["files"][0]["sha256"].upper()

            self._edit_pin(copy_dir, upper_first_file_sha)
            self._assert_fails_with(
                self._run(copy_dir), "pin.json: files[0] invalid sha256"
            )

    def test_empty_files_list_in_pin_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            pin_data = json.loads((copy_dir / "pin.json").read_text(encoding="utf-8"))
            keep = {"pin.json", "NEOGRAPH_PROVENANCE", pin_data["signing_key_file"]}
            for child in copy_dir.iterdir():
                if child.name not in keep:
                    if child.is_dir():
                        shutil.rmtree(child)
                    else:
                        child.unlink()
            self._edit_pin(copy_dir, lambda d: d.__setitem__("files", []))
            self._assert_fails_with(
                self._run(copy_dir), "pin.json: 'files' must be a non-empty list"
            )

    def test_unsafe_or_traversing_file_path_in_pin_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            outside_file = Path(tmp) / "outside.h"
            outside_bytes = b"/* outside */\n"
            outside_file.write_bytes(outside_bytes)
            outside_sha = hashlib.sha256(outside_bytes).hexdigest()
            self._edit_pin(
                copy_dir,
                lambda d: d["files"].append({"path": "../outside.h", "sha256": outside_sha}),
            )
            self._assert_fails_with(self._run(copy_dir), "invalid path '../outside.h'")

        for bad_path in (
            "./COPYING",
            "lib//zstd.h",
            "/outside.h",
            "lib\\zstd.h",
            "lib/",
            "",
        ):
            with tempfile.TemporaryDirectory() as tmp:
                copy_dir = self._copy_vendor(tmp)
                sample_sha = hashlib.sha256(b"sample\n").hexdigest()
                self._edit_pin(
                    copy_dir,
                    lambda d, p=bad_path, s=sample_sha: d["files"].append(
                        {"path": p, "sha256": s}
                    ),
                )
                self._assert_fails_with(self._run(copy_dir), "invalid path")

    def test_extra_key_in_pin_file_entry_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            self._edit_pin(
                copy_dir, lambda d: d["files"][0].__setitem__("extra_key", "unexpected")
            )
            self._assert_fails_with(
                self._run(copy_dir), "pin.json: files[0] unexpected field 'extra_key'"
            )

    def test_missing_provenance_file_in_offline_mode_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            (copy_dir / "NEOGRAPH_PROVENANCE").unlink()
            self._assert_fails_with(
                self._run(copy_dir), "NEOGRAPH_PROVENANCE: missing or not a regular file"
            )

    def test_duplicate_provenance_header_field_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            copy_dir = self._copy_vendor(tmp)
            prov_path = copy_dir / "NEOGRAPH_PROVENANCE"
            lines = prov_path.read_text(encoding="utf-8").splitlines()
            updated = []
            for line in lines:
                updated.append(line)
                if line.startswith("Release: "):
                    updated.append(line)
            prov_path.write_text("\n".join(updated) + "\n", encoding="utf-8")
            self._assert_fails_with(
                self._run(copy_dir), "duplicate header field 'Release'"
            )


SYNTHETIC_FILES: Dict[str, bytes] = {
    "COPYING": b"Synthetic GPLv2 licence text\n",
    "LICENSE": b"Synthetic BSD licence text\n",
    "lib/common/bits.h": b"/* synthetic bits header */\n",
    "lib/zstd.h": b"/* synthetic zstd header */\n",
}


def _make_test_gpg_homedir() -> str:
    base_dir: Optional[str] = None
    if len(tempfile.gettempdir()) > 60 and os.path.isdir("/tmp") and os.access("/tmp", os.W_OK):
        base_dir = "/tmp"
    gpg_home = tempfile.mkdtemp(prefix="zgpgt-", dir=base_dir)
    os.chmod(gpg_home, 0o700)
    return gpg_home


def _cleanup_test_gpg_homedir(gpg_home: str) -> None:
    gpgconf_bin = VERIFIER._resolve_gpgconf_bin(GPG_BIN)
    if gpgconf_bin is not None:
        gpgconf_home = VERIFIER._format_gpg_path(gpgconf_bin, gpg_home)
        env = dict(os.environ)
        env["GNUPGHOME"] = gpgconf_home
        env["LC_ALL"] = "C"
        try:
            subprocess.run(
                [gpgconf_bin, "--homedir", gpgconf_home, "--kill", "all"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                env=env,
                check=False,
            )
        except OSError:
            pass
    shutil.rmtree(gpg_home, ignore_errors=True)


def _generate_throwaway_key(
    gpg_bin: str,
    gpg_home: str,
    name: str,
    email: str,
) -> Tuple[str, str]:
    gpg_home_arg = VERIFIER._format_gpg_path(gpg_bin, gpg_home)
    env = dict(os.environ)
    env["GNUPGHOME"] = gpg_home_arg
    env["LC_ALL"] = "C"

    eddsa_spec = (
        "%no-protection\n"
        "Key-Type: EDDSA\n"
        "Key-Curve: ed25519\n"
        "Key-Usage: sign\n"
        f"Name-Real: {name}\n"
        f"Name-Email: {email}\n"
        "Expire-Date: 0\n"
        "%commit\n"
    )
    rsa_spec = (
        "%no-protection\n"
        "Key-Type: RSA\n"
        "Key-Length: 2048\n"
        "Key-Usage: sign\n"
        f"Name-Real: {name}\n"
        f"Name-Email: {email}\n"
        "Expire-Date: 0\n"
        "%commit\n"
    )

    param_path = Path(gpg_home) / f"params-{name}.txt"
    param_arg = VERIFIER._format_gpg_path(gpg_bin, param_path)
    gen_proc: Optional[subprocess.CompletedProcess[str]] = None
    for spec in (eddsa_spec, rsa_spec):
        param_path.write_text(spec, encoding="utf-8")
        gen_proc = subprocess.run(
            [
                gpg_bin,
                "--homedir",
                gpg_home_arg,
                "--batch",
                "--no-tty",
                "--status-fd",
                "1",
                "--generate-key",
                param_arg,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            check=False,
        )
        if gen_proc.returncode == 0:
            break

    assert gen_proc is not None
    if gen_proc.returncode != 0:
        raise RuntimeError(f"gpg key generation failed: {gen_proc.stderr}")

    fingerprint: Optional[str] = None
    for line in gen_proc.stdout.splitlines():
        if line.startswith("[GNUPG:] "):
            tokens = line[len("[GNUPG:] ") :].split()
            if len(tokens) >= 3 and tokens[0] == "KEY_CREATED":
                fingerprint = tokens[2].upper()

    if fingerprint is None:
        raise RuntimeError(f"KEY_CREATED missing from gpg status output: {gen_proc.stdout}")

    export_proc = subprocess.run(
        [
            gpg_bin,
            "--homedir",
            gpg_home_arg,
            "--batch",
            "--no-tty",
            "--armor",
            "--export",
            fingerprint,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        env=env,
        check=True,
    )
    return fingerprint, export_proc.stdout


def _detach_sign_file(
    gpg_bin: str,
    gpg_home: str,
    signer_fpr: str,
    data_path: Path,
    sig_path: Path,
) -> None:
    gpg_home_arg = VERIFIER._format_gpg_path(gpg_bin, gpg_home)
    env = dict(os.environ)
    env["GNUPGHOME"] = gpg_home_arg
    env["LC_ALL"] = "C"
    subprocess.run(
        [
            gpg_bin,
            "--homedir",
            gpg_home_arg,
            "--batch",
            "--no-tty",
            "--yes",
            "--local-user",
            signer_fpr,
            "--detach-sign",
            "--output",
            VERIFIER._format_gpg_path(gpg_bin, sig_path),
            VERIFIER._format_gpg_path(gpg_bin, data_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        check=True,
    )


def _build_tar_gz(
    archive_path: Path,
    entries: Sequence[Tuple[str, Optional[bytes], bytes]],
) -> None:
    with tarfile.open(archive_path, mode="w:gz", format=tarfile.PAX_FORMAT) as tf:
        for name, payload, mtype in entries:
            info = tarfile.TarInfo(name=name)
            info.type = mtype
            info.mtime = 1700000000
            if payload is None:
                info.size = 0
                info.mode = 0o755
                tf.addfile(info)
            else:
                info.size = len(payload)
                info.mode = 0o644
                tf.addfile(info, io.BytesIO(payload))


def _write_synthetic_vendor_dir(
    vendor_dir: Path,
    files: Mapping[str, bytes],
    archive_sha256: str,
    archive_size: int,
    key_text: str,
    key_fingerprint: str,
) -> None:
    vendor_dir.mkdir(parents=True, exist_ok=True)
    file_entries = []
    for rel_path in sorted(files.keys()):
        payload = files[rel_path]
        dest = vendor_dir / rel_path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(payload)
        file_entries.append(
            {
                "path": rel_path,
                "sha256": hashlib.sha256(payload).hexdigest(),
            }
        )

    key_filename = "release-signing-key.asc"
    key_bytes = key_text.encode("utf-8")
    (vendor_dir / key_filename).write_bytes(key_bytes)
    signing_key_sha256 = hashlib.sha256(key_bytes).hexdigest()

    archive_url = "https://example.invalid/zstd-synthetic.tar.gz"
    sig_url = "https://example.invalid/zstd-synthetic.tar.gz.sig"
    version = "0.1.0"
    pin_doc = {
        "version": version,
        "archive_url": archive_url,
        "archive_sha256": archive_sha256,
        "archive_size": archive_size,
        "signature_url": sig_url,
        "signing_key_file": key_filename,
        "signing_key_fingerprint": key_fingerprint,
        "signing_key_sha256": signing_key_sha256,
        "files": file_entries,
    }
    (vendor_dir / "pin.json").write_text(json.dumps(pin_doc, indent=2) + "\n", encoding="utf-8")
    provenance_text = (
        "Synthetic Provenance\n\n"
        f"Release: {version}\n"
        f"Archive: {archive_url}\n"
        f"Archive SHA-256: {archive_sha256}\n"
        f"Archive size: {archive_size}\n"
        f"Signature: {sig_url}\n"
        f"Signing key fingerprint: {key_fingerprint}\n"
        f"Signing key SHA-256: {signing_key_sha256}\n"
    )
    (vendor_dir / "NEOGRAPH_PROVENANCE").write_text(provenance_text, encoding="utf-8")


class VerifyVendoredZstdArchiveCliTests(unittest.TestCase):
    maxDiff = None

    def test_archive_and_signature_require_each_other(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            archive = tmp_path / "pkg.tar.gz"
            sig = tmp_path / "pkg.tar.gz.sig"
            archive.write_bytes(b"placeholder")
            sig.write_bytes(b"placeholder")

            only_archive = subprocess.run(
                [sys.executable, str(SCRIPT), "--archive", str(archive)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertEqual(only_archive.returncode, 2)

            only_sig = subprocess.run(
                [sys.executable, str(SCRIPT), "--signature", str(sig)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertEqual(only_sig.returncode, 2)

    def test_missing_gpg_program_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            archive_path = tmp_path / "synthetic.tar.gz"
            entries = [
                ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
            ]
            _build_tar_gz(archive_path, entries)
            archive_raw = archive_path.read_bytes()
            archive_sha = hashlib.sha256(archive_raw).hexdigest()

            sig_path = tmp_path / "synthetic.tar.gz.sig"
            sig_path.write_bytes(b"detached-signature-bytes")

            vendor_dir = tmp_path / "vendor"
            _write_synthetic_vendor_dir(
                vendor_dir=vendor_dir,
                files=SYNTHETIC_FILES,
                archive_sha256=archive_sha,
                archive_size=len(archive_raw),
                key_text="public-key-placeholder\n",
                key_fingerprint="A" * 40,
            )

            empty_bin = tmp_path / "empty-bin"
            empty_bin.mkdir()
            env = dict(os.environ)
            env["PATH"] = str(empty_bin)

            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--vendor-dir",
                    str(vendor_dir),
                    "--archive",
                    str(archive_path),
                    "--signature",
                    str(sig_path),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc.returncode, 1, msg=f"stdout={proc.stdout!r} stderr={proc.stderr!r}")
            self.assertEqual(proc.stdout, "")
            self.assertIn("gpg: program not found on PATH", proc.stderr)


@unittest.skipIf(GPG_BIN is None, "gpg is not installed on PATH")
class VerifyVendoredZstdArchiveTests(unittest.TestCase):
    maxDiff = None
    _gpg_home: str = ""
    pinned_fpr: str = ""
    pinned_pub_asc: str = ""
    other_fpr: str = ""
    other_pub_asc: str = ""

    @classmethod
    def setUpClass(cls) -> None:
        assert GPG_BIN is not None
        cls._gpg_home = _make_test_gpg_homedir()
        try:
            cls.pinned_fpr, cls.pinned_pub_asc = _generate_throwaway_key(
                GPG_BIN, cls._gpg_home, "SignerOne", "one@example.invalid"
            )
            cls.other_fpr, cls.other_pub_asc = _generate_throwaway_key(
                GPG_BIN, cls._gpg_home, "SignerTwo", "two@example.invalid"
            )
        except Exception:
            _cleanup_test_gpg_homedir(cls._gpg_home)
            raise

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._gpg_home:
            _cleanup_test_gpg_homedir(cls._gpg_home)

    def _make_signed_fixture(self, tmp_dir: str) -> Tuple[Path, Path, Path]:
        assert GPG_BIN is not None
        tmp_path = Path(tmp_dir)
        archive_path = tmp_path / "synthetic-0.1.0.tar.gz"
        pax_payload = b"52 comment=0123456789abcdef0123456789abcdef01234567\n"
        entries = [
            ("pax_global_header", pax_payload, tarfile.XGLTYPE),
            ("synthetic-0.1.0", None, tarfile.DIRTYPE),
            *[
                (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                for rel, payload in sorted(SYNTHETIC_FILES.items())
            ],
            ("synthetic-0.1.0/programs/cli.c", b"int main(void) { return 0; }\n", tarfile.REGTYPE),
        ]
        _build_tar_gz(archive_path, entries)
        archive_raw = archive_path.read_bytes()
        archive_sha = hashlib.sha256(archive_raw).hexdigest()

        sig_path = tmp_path / "synthetic-0.1.0.tar.gz.sig"
        _detach_sign_file(GPG_BIN, self._gpg_home, self.pinned_fpr, archive_path, sig_path)

        vendor_dir = tmp_path / "vendor"
        _write_synthetic_vendor_dir(
            vendor_dir=vendor_dir,
            files=SYNTHETIC_FILES,
            archive_sha256=archive_sha,
            archive_size=len(archive_raw),
            key_text=self.pinned_pub_asc,
            key_fingerprint=self.pinned_fpr,
        )
        return vendor_dir, archive_path, sig_path

    def _run_archive(
        self,
        vendor_dir: Path,
        archive_path: Path,
        sig_path: Path,
        env: Optional[Dict[str, str]] = None,
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--vendor-dir",
                str(vendor_dir),
                "--archive",
                str(archive_path),
                "--signature",
                str(sig_path),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
            check=False,
        )

    def _edit_pin(self, vendor_dir: Path, mutator: Callable[[Any], None]) -> None:
        pin_path = vendor_dir / "pin.json"
        data = json.loads(pin_path.read_text(encoding="utf-8"))
        mutator(data)
        pin_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    def _assert_fails_with(self, proc: subprocess.CompletedProcess[str], needle: str) -> None:
        self.assertEqual(proc.returncode, 1, msg=f"stdout={proc.stdout!r} stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout, "")
        lines = [line for line in proc.stderr.splitlines() if line]
        self.assertGreaterEqual(len(lines), 1)
        self.assertTrue(
            any(needle in line for line in lines),
            msg=f"expected {needle!r} in findings {lines!r}",
        )

    def test_good_signature_with_pinned_key_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self.assertEqual(proc.returncode, 0, msg=proc.stderr)
            self.assertEqual(proc.stderr, "")
            stdout_lines = proc.stdout.splitlines()
            self.assertEqual(len(stdout_lines), 1)
            self.assertIn("verified 4 files (signed archive)", stdout_lines[0])

    def test_key_file_with_another_fingerprint_fails(self) -> None:
        assert GPG_BIN is not None
        other_key_sha = hashlib.sha256(self.other_pub_asc.encode("utf-8")).hexdigest()
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "release-signing-key.asc").write_bytes(
                self.other_pub_asc.encode("utf-8")
            )
            self._edit_pin(vendor_dir, lambda d: d.__setitem__("signing_key_sha256", other_key_sha))
            caller_env = dict(os.environ)
            caller_env["GNUPGHOME"] = VERIFIER._format_gpg_path(GPG_BIN, self._gpg_home)
            proc = self._run_archive(vendor_dir, archive_path, sig_path, env=caller_env)
            self._assert_fails_with(proc, "does not match pinned")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "release-signing-key.asc").write_bytes(
                self.other_pub_asc.encode("utf-8")
            )
            self._edit_pin(vendor_dir, lambda d: d.__setitem__("signing_key_sha256", other_key_sha))
            _detach_sign_file(GPG_BIN, self._gpg_home, self.other_fpr, archive_path, sig_path)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "signing key fingerprint")
            self._assert_fails_with(proc, "valid signature fingerprint")

    def test_replaced_key_file_is_rejected_before_gpg_runs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "release-signing-key.asc").write_text(
                "not valid openpgp key\n", encoding="utf-8"
            )
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "release-signing-key.asc: SHA-256 mismatch")
            self.assertNotIn("gpg failed to import", proc.stderr)

    def test_missing_key_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "release-signing-key.asc").unlink()
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "release-signing-key.asc: missing signing key file")

    def test_signature_over_other_bytes_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, _ = self._make_signed_fixture(tmp)
            other_data = Path(tmp) / "other.bin"
            other_data.write_bytes(b"unrelated payload bytes\n")
            wrong_sig = Path(tmp) / "wrong.sig"
            _detach_sign_file(GPG_BIN, self._gpg_home, self.pinned_fpr, other_data, wrong_sig)
            proc = self._run_archive(vendor_dir, archive_path, wrong_sig)
            self._assert_fails_with(proc, "signature verification failed")

    def test_archive_with_another_digest_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            altered_archive = Path(tmp) / "altered.tar.gz"
            entries = [
                ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
                ("synthetic-0.1.0/README.txt", b"changed archive bytes\n", tarfile.REGTYPE),
            ]
            _build_tar_gz(altered_archive, entries)
            altered_size = altered_archive.stat().st_size
            self._edit_pin(vendor_dir, lambda d: d.__setitem__("archive_size", altered_size))
            altered_sig = Path(tmp) / "altered.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, altered_archive, altered_sig
            )
            proc = self._run_archive(vendor_dir, altered_archive, altered_sig)
            self._assert_fails_with(proc, "archive SHA-256 mismatch")

    def test_archive_of_wrong_size_is_refused_before_reading(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            archive_path.write_bytes(archive_path.read_bytes() + b"\x00")
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "archive size mismatch")

            def fail_if_read(_path: Path) -> bytes:
                raise AssertionError("archive content must not be read on size mismatch")

            _, findings = VERIFIER.check_archive(
                vendor_dir, archive_path, sig_path, read_archive=fail_if_read
            )
            self.assertTrue(any("archive size mismatch" in f for f in findings))

    def test_archive_is_read_once_for_digest_signature_and_members(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            altered_archive = Path(tmp) / "second-read.tar.gz"
            altered_files = dict(SYNTHETIC_FILES)
            altered_files["lib/zstd.h"] = b"/* second read tampered header */\n"
            _build_tar_gz(
                altered_archive,
                [
                    ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                    *[
                        (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                        for rel, payload in sorted(altered_files.items())
                    ],
                ],
            )
            second_bytes = altered_archive.read_bytes()

            first_pass_reads = 0

            def valid_first_then_corrupted(path: Path) -> bytes:
                nonlocal first_pass_reads
                first_pass_reads += 1
                if first_pass_reads == 1:
                    data = path.read_bytes()
                    path.write_bytes(second_bytes)
                    return data
                return second_bytes

            pin, findings = VERIFIER.check_archive(
                vendor_dir, archive_path, sig_path, read_archive=valid_first_then_corrupted
            )
            self.assertEqual(first_pass_reads, 1)
            self.assertIsNotNone(pin)
            self.assertEqual(findings, [])

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            tampered_archive = Path(tmp) / "tampered-first-read.tar.gz"
            tampered_files = dict(SYNTHETIC_FILES)
            tampered_files["lib/zstd.h"] = b"/* tampered first read */\n"
            _build_tar_gz(
                tampered_archive,
                [
                    ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                    *[
                        (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                        for rel, payload in sorted(tampered_files.items())
                    ],
                ],
            )
            tampered_bytes = tampered_archive.read_bytes()

            second_pass_reads = 0

            def tampered_first_then_valid(path: Path) -> bytes:
                nonlocal second_pass_reads
                second_pass_reads += 1
                if second_pass_reads == 1:
                    return tampered_bytes
                return path.read_bytes()

            _, findings = VERIFIER.check_archive(
                vendor_dir, archive_path, sig_path, read_archive=tampered_first_then_valid
            )
            self.assertEqual(second_pass_reads, 1)
            self.assertTrue(
                any("archive SHA-256 mismatch" in f for f in findings),
                msg=f"findings={findings!r}",
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"findings={findings!r}",
            )
            self.assertTrue(
                any(
                    "lib/zstd.h: vendored file differs from archive member" in f
                    for f in findings
                ),
                msg=f"findings={findings!r}",
            )

    def test_vendored_file_differing_from_archive_member_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            modified = b"/* modified local header */\n"
            (vendor_dir / "lib" / "zstd.h").write_bytes(modified)
            modified_sha = hashlib.sha256(modified).hexdigest()

            def update_file_sha(doc: Any) -> None:
                for entry in doc["files"]:
                    if entry["path"] == "lib/zstd.h":
                        entry["sha256"] = modified_sha

            self._edit_pin(vendor_dir, update_file_sha)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(
                proc, "lib/zstd.h: vendored file differs from archive member"
            )

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "lib" / "zstd.h").write_bytes(b"/* tampered without pin edit */\n")
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(
                proc, "lib/zstd.h: vendored file differs from archive member"
            )

    def test_archive_member_outside_single_top_directory_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            two_top_archive = Path(tmp) / "two-top.tar.gz"
            entries = [
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
                ("second-top/extra.txt", b"extra\n", tarfile.REGTYPE),
            ]
            _build_tar_gz(two_top_archive, entries)
            two_top_raw = two_top_archive.read_bytes()
            two_top_sha = hashlib.sha256(two_top_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(archive_sha256=two_top_sha, archive_size=len(two_top_raw)),
            )
            two_top_sig = Path(tmp) / "two-top.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, two_top_archive, two_top_sig
            )
            proc = self._run_archive(vendor_dir, two_top_archive, two_top_sig)
            self._assert_fails_with(proc, "multiple top directories")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            root_file_archive = Path(tmp) / "root-file.tar.gz"
            entries = [
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
                ("stray.txt", b"stray\n", tarfile.REGTYPE),
            ]
            _build_tar_gz(root_file_archive, entries)
            root_file_raw = root_file_archive.read_bytes()
            root_file_sha = hashlib.sha256(root_file_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(
                    archive_sha256=root_file_sha, archive_size=len(root_file_raw)
                ),
            )
            root_file_sig = Path(tmp) / "root-file.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, root_file_archive, root_file_sig
            )
            proc = self._run_archive(vendor_dir, root_file_archive, root_file_sig)
            self._assert_fails_with(proc, "is not under a top directory")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            traversal_archive = Path(tmp) / "traversal.tar.gz"
            entries = [
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
                ("synthetic-0.1.0/../escape.txt", b"escape\n", tarfile.REGTYPE),
            ]
            _build_tar_gz(traversal_archive, entries)
            traversal_raw = traversal_archive.read_bytes()
            traversal_sha = hashlib.sha256(traversal_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(
                    archive_sha256=traversal_sha, archive_size=len(traversal_raw)
                ),
            )
            traversal_sig = Path(tmp) / "traversal.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, traversal_archive, traversal_sig
            )
            proc = self._run_archive(vendor_dir, traversal_archive, traversal_sig)
            self._assert_fails_with(proc, "unsafe member path")

    def test_extra_file_under_lib_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "lib" / "common" / "extra_unpinned.h").write_text(
                "/* extra */\n", encoding="utf-8"
            )
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "lib/common/extra_unpinned.h: unpinned file under lib")

    def test_extra_entries_outside_lib_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "EXTRA.txt").write_text("unpinned\n", encoding="utf-8")
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "EXTRA.txt: unpinned file")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "empty_dir").mkdir()
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "empty_dir: unexpected directory")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "extra_link").symlink_to(vendor_dir / "COPYING")
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "extra_link: unexpected symlink")

    def test_vendored_or_key_file_reached_through_symlink_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            outside_common = Path(tmp) / "outside_common"
            shutil.move(str(vendor_dir / "lib" / "common"), str(outside_common))
            (vendor_dir / "lib" / "common").symlink_to(outside_common, target_is_directory=True)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "lib/common/bits.h: missing vendored file")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            outside_key = Path(tmp) / "outside_key.asc"
            shutil.move(str(vendor_dir / "release-signing-key.asc"), str(outside_key))
            (vendor_dir / "release-signing-key.asc").symlink_to(outside_key)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "release-signing-key.asc: missing signing key file")

    def test_missing_signature_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            sig_path.unlink()
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, f"{sig_path}: missing signature file")

    def test_key_file_containing_private_key_fails(self) -> None:
        assert GPG_BIN is not None
        gpg_home_arg = VERIFIER._format_gpg_path(GPG_BIN, self._gpg_home)
        env = dict(os.environ)
        env["GNUPGHOME"] = gpg_home_arg
        env["LC_ALL"] = "C"
        export_sec = subprocess.run(
            [
                GPG_BIN,
                "--homedir",
                gpg_home_arg,
                "--batch",
                "--no-tty",
                "--armor",
                "--export-secret-keys",
                self.pinned_fpr,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            check=True,
        )
        self.assertIn("PRIVATE KEY BLOCK", export_sec.stdout)
        sec_key_bytes = export_sec.stdout.encode("utf-8")
        sec_key_sha = hashlib.sha256(sec_key_bytes).hexdigest()

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "release-signing-key.asc").write_bytes(sec_key_bytes)
            self._edit_pin(
                vendor_dir, lambda d: d.__setitem__("signing_key_sha256", sec_key_sha)
            )
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(
                proc, "release-signing-key.asc: signing key file must not contain a private key"
            )

    def test_duplicate_non_directory_archive_member_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            dup_archive = Path(tmp) / "dup-member.tar.gz"
            entries = [
                ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                ],
                (
                    "synthetic-0.1.0/lib/zstd.h",
                    SYNTHETIC_FILES["lib/zstd.h"],
                    tarfile.REGTYPE,
                ),
            ]
            _build_tar_gz(dup_archive, entries)
            dup_raw = dup_archive.read_bytes()
            dup_sha = hashlib.sha256(dup_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(archive_sha256=dup_sha, archive_size=len(dup_raw)),
            )
            dup_sig = Path(tmp) / "dup-member.tar.gz.sig"
            _detach_sign_file(GPG_BIN, self._gpg_home, self.pinned_fpr, dup_archive, dup_sig)
            proc = self._run_archive(vendor_dir, dup_archive, dup_sig)
            self._assert_fails_with(
                proc, "duplicate archive member 'synthetic-0.1.0/lib/zstd.h'"
            )

    def test_pinned_archive_member_as_symbolic_or_hard_link_fails(self) -> None:
        assert GPG_BIN is not None
        linked_files = dict(SYNTHETIC_FILES)
        linked_files["LICENSE"] = linked_files["COPYING"]

        for link_type, link_target in (
            (tarfile.SYMTYPE, "COPYING"),
            (tarfile.LNKTYPE, "synthetic-0.1.0/COPYING"),
        ):
            with tempfile.TemporaryDirectory() as tmp:
                tmp_path = Path(tmp)
                link_archive = tmp_path / "linked-member.tar.gz"
                with tarfile.open(link_archive, mode="w:gz", format=tarfile.PAX_FORMAT) as tf:
                    root_info = tarfile.TarInfo(name="synthetic-0.1.0")
                    root_info.type = tarfile.DIRTYPE
                    root_info.mtime = 1700000000
                    root_info.mode = 0o755
                    tf.addfile(root_info)

                    for rel, payload in sorted(linked_files.items()):
                        member_name = f"synthetic-0.1.0/{rel}"
                        info = tarfile.TarInfo(name=member_name)
                        info.mtime = 1700000000
                        if rel == "LICENSE":
                            info.type = link_type
                            info.linkname = link_target
                            info.size = 0
                            info.mode = 0o777 if link_type == tarfile.SYMTYPE else 0o644
                            tf.addfile(info)
                        else:
                            info.type = tarfile.REGTYPE
                            info.size = len(payload)
                            info.mode = 0o644
                            tf.addfile(info, io.BytesIO(payload))

                archive_raw = link_archive.read_bytes()
                archive_sha = hashlib.sha256(archive_raw).hexdigest()
                sig_path = tmp_path / "linked-member.tar.gz.sig"
                _detach_sign_file(GPG_BIN, self._gpg_home, self.pinned_fpr, link_archive, sig_path)

                vendor_dir = tmp_path / "vendor"
                _write_synthetic_vendor_dir(
                    vendor_dir=vendor_dir,
                    files=linked_files,
                    archive_sha256=archive_sha,
                    archive_size=len(archive_raw),
                    key_text=self.pinned_pub_asc,
                    key_fingerprint=self.pinned_fpr,
                )

                proc = self._run_archive(vendor_dir, link_archive, sig_path)
                self._assert_fails_with(
                    proc,
                    "LICENSE: archive member 'synthetic-0.1.0/LICENSE' is not a regular file",
                )

    def test_empty_archive_with_no_entries_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            empty_archive = Path(tmp) / "empty-entries.tar.gz"
            pax_payload = b"52 comment=0123456789abcdef0123456789abcdef01234567\n"
            _build_tar_gz(
                empty_archive,
                [("pax_global_header", pax_payload, tarfile.XGLTYPE)],
            )
            empty_raw = empty_archive.read_bytes()
            empty_sha = hashlib.sha256(empty_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(archive_sha256=empty_sha, archive_size=len(empty_raw)),
            )
            empty_sig = Path(tmp) / "empty-entries.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, empty_archive, empty_sig
            )
            proc = self._run_archive(vendor_dir, empty_archive, empty_sig)
            self._assert_fails_with(proc, "empty-entries.tar.gz: unreadable tar archive")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, _ = self._make_signed_fixture(tmp)
            zero_archive = Path(tmp) / "zero-blocks.tar.gz"
            _build_tar_gz(zero_archive, [])
            zero_raw = zero_archive.read_bytes()
            zero_sha = hashlib.sha256(zero_raw).hexdigest()
            self._edit_pin(
                vendor_dir,
                lambda d: d.update(archive_sha256=zero_sha, archive_size=len(zero_raw)),
            )
            zero_sig = Path(tmp) / "zero-blocks.tar.gz.sig"
            _detach_sign_file(GPG_BIN, self._gpg_home, self.pinned_fpr, zero_archive, zero_sig)
            proc = self._run_archive(vendor_dir, zero_archive, zero_sig)
            self.assertEqual(
                proc.returncode, 1, msg=f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
            )

    def test_missing_or_non_regular_archive_path_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            archive_path.unlink()
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, f"{archive_path}: missing archive file")

        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, _, sig_path = self._make_signed_fixture(tmp)
            archive_dir = Path(tmp) / "archive-as-dir"
            archive_dir.mkdir()
            proc = self._run_archive(vendor_dir, archive_dir, sig_path)
            self._assert_fails_with(proc, f"{archive_dir}: missing archive file")

        if hasattr(os, "mkfifo"):
            with tempfile.TemporaryDirectory() as tmp:
                vendor_dir, _, sig_path = self._make_signed_fixture(tmp)
                archive_fifo = Path(tmp) / "archive.fifo"
                os.mkfifo(archive_fifo)
                proc = self._run_archive(vendor_dir, archive_fifo, sig_path)
                self._assert_fails_with(proc, f"{archive_fifo}: missing archive file")

    def test_missing_pinned_vendored_file_in_archive_mode_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            (vendor_dir / "lib" / "zstd.h").unlink()
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "lib/zstd.h: missing vendored file")

    def test_vendored_file_digest_mismatch_with_pin_in_archive_mode_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            other_digest = hashlib.sha256(b"different pinned digest\n").hexdigest()

            def mutate_file_sha(doc: Any) -> None:
                for entry in doc["files"]:
                    if entry["path"] == "lib/zstd.h":
                        entry["sha256"] = other_digest

            self._edit_pin(vendor_dir, mutate_file_sha)
            proc = self._run_archive(vendor_dir, archive_path, sig_path)
            self._assert_fails_with(proc, "lib/zstd.h: SHA-256 mismatch")

    def test_archive_omitting_pinned_file_fails(self) -> None:
        assert GPG_BIN is not None
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            incomplete_archive = tmp_path / "incomplete-0.1.0.tar.gz"
            entries = [
                ("synthetic-0.1.0", None, tarfile.DIRTYPE),
                *[
                    (f"synthetic-0.1.0/{rel}", payload, tarfile.REGTYPE)
                    for rel, payload in sorted(SYNTHETIC_FILES.items())
                    if rel != "lib/zstd.h"
                ],
            ]
            _build_tar_gz(incomplete_archive, entries)
            archive_raw = incomplete_archive.read_bytes()
            archive_sha = hashlib.sha256(archive_raw).hexdigest()
            sig_path = tmp_path / "incomplete-0.1.0.tar.gz.sig"
            _detach_sign_file(
                GPG_BIN, self._gpg_home, self.pinned_fpr, incomplete_archive, sig_path
            )

            vendor_dir = tmp_path / "vendor"
            _write_synthetic_vendor_dir(
                vendor_dir=vendor_dir,
                files=SYNTHETIC_FILES,
                archive_sha256=archive_sha,
                archive_size=len(archive_raw),
                key_text=self.pinned_pub_asc,
                key_fingerprint=self.pinned_fpr,
            )
            proc = self._run_archive(vendor_dir, incomplete_archive, sig_path)
            self._assert_fails_with(
                proc, "lib/zstd.h: missing from archive under synthetic-0.1.0/"
            )

    def test_signing_key_file_with_additional_public_key_fails(self) -> None:
        assert GPG_BIN is not None
        gpg_home_arg = VERIFIER._format_gpg_path(GPG_BIN, self._gpg_home)
        env = dict(os.environ)
        env["GNUPGHOME"] = gpg_home_arg
        env["LC_ALL"] = "C"

        for fpr_pair in (
            (self.pinned_fpr, self.other_fpr),
            (self.other_fpr, self.pinned_fpr),
        ):
            export_bundle = subprocess.run(
                [
                    GPG_BIN,
                    "--homedir",
                    gpg_home_arg,
                    "--batch",
                    "--no-tty",
                    "--armor",
                    "--export",
                    *fpr_pair,
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
                check=True,
            )
            bundle_bytes = export_bundle.stdout.encode("utf-8")
            bundle_sha = hashlib.sha256(bundle_bytes).hexdigest()

            with tempfile.TemporaryDirectory() as tmp:
                vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
                (vendor_dir / "release-signing-key.asc").write_bytes(bundle_bytes)
                self._edit_pin(
                    vendor_dir, lambda d, s=bundle_sha: d.__setitem__("signing_key_sha256", s)
                )
                proc = self._run_archive(vendor_dir, archive_path, sig_path)
                self._assert_fails_with(
                    proc, "release-signing-key.asc: signing key fingerprint"
                )

    def test_symlink_vendor_dir_in_archive_mode_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            vendor_dir, archive_path, sig_path = self._make_signed_fixture(tmp)
            vendor_link = Path(tmp) / "vendor-link"
            vendor_link.symlink_to(vendor_dir, target_is_directory=True)
            proc = self._run_archive(vendor_link, archive_path, sig_path)
            self._assert_fails_with(
                proc, f"{vendor_link}: vendor directory missing or not a directory"
            )


class VerifyGpgStatusLinesTests(unittest.TestCase):
    maxDiff = None
    PINNED_FPR = "ABCD1234567890ABCDEF1234567890ABCDEF1234"

    def _good_status(
        self,
        signing_fpr: str = PINNED_FPR,
        primary_fpr: Optional[str] = None,
    ) -> str:
        resolved_primary = signing_fpr if primary_fpr is None else primary_fpr
        key_id = signing_fpr[-16:]
        return (
            "[GNUPG:] NEWSIG\n"
            f"[GNUPG:] KEY_CONSIDERED {resolved_primary} 0\n"
            f"[GNUPG:] GOODSIG {key_id} Synthetic Signer <signer@example.invalid>\n"
            f"[GNUPG:] VALIDSIG {signing_fpr} 2026-01-01 1700000000 0 4 0 22 8 00 {resolved_primary}\n"
        )

    def test_valid_status_lines_with_zero_exit_code_pass(self) -> None:
        findings = VERIFIER.check_gpg_verify_status(
            self._good_status(), 0, self.PINNED_FPR, "release.sig"
        )
        self.assertEqual(findings, [])

    def test_fingerprint_differing_only_in_leading_characters_is_refused(self) -> None:
        near_fpr = "0000" + self.PINNED_FPR[4:]
        findings = VERIFIER.check_gpg_verify_status(
            self._good_status(signing_fpr=near_fpr), 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("does not match pinned" in f for f in findings),
            msg=f"findings={findings!r}",
        )

        subkey_fpr = "1111222233334444555566667777888899990000"
        subkey_findings = VERIFIER.check_gpg_verify_status(
            self._good_status(signing_fpr=subkey_fpr, primary_fpr=near_fpr),
            0,
            self.PINNED_FPR,
            "release.sig",
        )
        self.assertTrue(
            any("does not match pinned" in f for f in subkey_findings),
            msg=f"findings={subkey_findings!r}",
        )

        short_validsig = (
            f"[GNUPG:] GOODSIG {self.PINNED_FPR[-16:]} Synthetic Signer\n"
            f"[GNUPG:] VALIDSIG {near_fpr} 2026-01-01 1700000000 0 4 0 22 8 00\n"
        )
        short_findings = VERIFIER.check_gpg_verify_status(
            short_validsig, 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("does not match pinned" in f for f in short_findings),
            msg=f"findings={short_findings!r}",
        )

    def test_expired_key_line_beside_good_signature_is_refused(self) -> None:
        for extra_line in (
            f"[GNUPG:] EXPKEYSIG {self.PINNED_FPR[-16:]} Synthetic Signer\n",
            "[GNUPG:] KEYEXPIRED 1700000000\n",
        ):
            findings = VERIFIER.check_gpg_verify_status(
                self._good_status() + extra_line, 0, self.PINNED_FPR, "release.sig"
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"extra_line={extra_line!r} findings={findings!r}",
            )

    def test_revoked_key_line_beside_good_signature_is_refused(self) -> None:
        for extra_line in (
            f"[GNUPG:] REVKEYSIG {self.PINNED_FPR[-16:]} Synthetic Signer\n",
            "[GNUPG:] KEYREVOKED\n",
        ):
            findings = VERIFIER.check_gpg_verify_status(
                self._good_status() + extra_line, 0, self.PINNED_FPR, "release.sig"
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"extra_line={extra_line!r} findings={findings!r}",
            )

    def test_bad_signature_line_beside_good_signature_is_refused(self) -> None:
        status = self._good_status() + "[GNUPG:] BADSIG DEADBEEFDEADBEEF Other Signer\n"
        findings = VERIFIER.check_gpg_verify_status(
            status, 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("signature verification failed" in f for f in findings),
            msg=f"findings={findings!r}",
        )

    def test_good_signature_without_valid_signature_is_refused(self) -> None:
        status = f"[GNUPG:] GOODSIG {self.PINNED_FPR[-16:]} Synthetic Signer\n"
        findings = VERIFIER.check_gpg_verify_status(
            status, 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("signature verification failed" in f for f in findings),
            msg=f"findings={findings!r}",
        )

    def test_two_valid_signature_lines_are_refused(self) -> None:
        second_validsig = (
            f"[GNUPG:] VALIDSIG {self.PINNED_FPR} 2026-01-01 1700000000 0 4 0 22 8 00 "
            f"{self.PINNED_FPR}\n"
        )
        for extra_line in (second_validsig, "[GNUPG:] VALIDSIG\n"):
            findings = VERIFIER.check_gpg_verify_status(
                self._good_status() + extra_line, 0, self.PINNED_FPR, "release.sig"
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"extra_line={extra_line!r} findings={findings!r}",
            )

    def test_nonzero_exit_code_with_good_lines_is_refused(self) -> None:
        for exit_code in (1, 2):
            findings = VERIFIER.check_gpg_verify_status(
                self._good_status(), exit_code, self.PINNED_FPR, "release.sig"
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"exit_code={exit_code} findings={findings!r}",
            )

    def test_expired_signature_line_beside_good_signature_is_refused(self) -> None:
        status = (
            self._good_status()
            + f"[GNUPG:] EXPSIG {self.PINNED_FPR[-16:]} Synthetic Signer <signer@example.invalid>\n"
        )
        findings = VERIFIER.check_gpg_verify_status(
            status, 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("signature verification failed" in f for f in findings),
            msg=f"findings={findings!r}",
        )

    def test_valid_signature_without_good_signature_is_refused(self) -> None:
        status = (
            "[GNUPG:] NEWSIG\n"
            f"[GNUPG:] KEY_CONSIDERED {self.PINNED_FPR} 0\n"
            f"[GNUPG:] VALIDSIG {self.PINNED_FPR} 2026-01-01 1700000000 0 4 0 22 8 00 {self.PINNED_FPR}\n"
        )
        findings = VERIFIER.check_gpg_verify_status(
            status, 0, self.PINNED_FPR, "release.sig"
        )
        self.assertTrue(
            any("signature verification failed" in f for f in findings),
            msg=f"findings={findings!r}",
        )

    def test_malformed_subkey_fingerprint_in_valid_signature_is_refused(self) -> None:
        for bad_subkey_fpr in (
            self.PINNED_FPR[-16:],
            "A" * 39,
            "ZZZZ" + "0" * 36,
        ):
            status = (
                "[GNUPG:] NEWSIG\n"
                f"[GNUPG:] KEY_CONSIDERED {self.PINNED_FPR} 0\n"
                f"[GNUPG:] GOODSIG {self.PINNED_FPR[-16:]} Synthetic Signer <signer@example.invalid>\n"
                f"[GNUPG:] VALIDSIG {bad_subkey_fpr} 2026-01-01 1700000000 0 4 0 22 8 00 {self.PINNED_FPR}\n"
            )
            findings = VERIFIER.check_gpg_verify_status(
                status, 0, self.PINNED_FPR, "release.sig"
            )
            self.assertTrue(
                any("signature verification failed" in f for f in findings),
                msg=f"bad_subkey_fpr={bad_subkey_fpr!r} findings={findings!r}",
            )


if __name__ == "__main__":
    unittest.main()
