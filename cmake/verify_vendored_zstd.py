#!/usr/bin/env python3
"""Verify the vendored Zstandard (zstd) directory against deps/zstd/pin.json.

Offline mode (default) checks the pin schema, the SHA-256 digest of the release
signing key file and of every pinned file, the exact directory tree under
deps/zstd, and agreement between pin.json and the labelled header fields of
deps/zstd/NEOGRAPH_PROVENANCE.

Archive mode (--archive <tar.gz> --signature <sig>) checks the SHA-256 digest of
the release signing key file before using it, checks the archive byte size
before reading the archive once into memory, and uses those bytes to check the
archive SHA-256, to verify the detached signature with gpg on standard input in
a temporary keyring containing only the vendored release signing key, to check
the valid-signature fingerprint reported on gpg's status stream against
pin.json, and to read and compare the archive members in memory, alongside the
exact directory tree check under deps/zstd.

Exit status is 0 with one summary line on stdout when clean, 1 with one finding
per line on stderr when any check fails, and 2 on command-line usage errors.
Standard library only (gpg invoked only in archive mode).
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zlib
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Set, Tuple, Union

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_VENDOR_DIR = ROOT / "deps" / "zstd"
PIN_FILENAME = "pin.json"
PROVENANCE_FILENAME = "NEOGRAPH_PROVENANCE"

HEX_LOWER = frozenset("0123456789abcdef")
HEX_UPPER = frozenset("0123456789ABCDEF")
ASCII_DIGITS = frozenset("0123456789")

PIN_REQUIRED_KEYS = frozenset(
    (
        "version",
        "archive_url",
        "archive_sha256",
        "archive_size",
        "signature_url",
        "signing_key_file",
        "signing_key_fingerprint",
        "signing_key_sha256",
        "files",
    )
)
FILE_ENTRY_KEYS = frozenset(("path", "sha256"))
GPG_STATUS_PREFIX = "[GNUPG:] "
GPG_BAD_VERIFY_KEYWORDS = frozenset(
    (
        "BADSIG",
        "ERRSIG",
        "EXPSIG",
        "EXPKEYSIG",
        "KEYEXPIRED",
        "REVKEYSIG",
        "KEYREVOKED",
        "BADARMOR",
        "NODATA",
        "NO_PUBKEY",
        "FAILURE",
    )
)


def _one_line(text: str) -> str:
    return " ".join(text.splitlines()).strip()


def _is_lower_hex(value: Any, length: int) -> bool:
    return isinstance(value, str) and len(value) == length and all(ch in HEX_LOWER for ch in value)


def _is_positive_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


def _is_fingerprint(value: Any) -> bool:
    return isinstance(value, str) and len(value) in (40, 64) and all(ch in HEX_UPPER for ch in value)


def _is_version(value: Any) -> bool:
    if not isinstance(value, str) or not value:
        return False
    parts = value.split(".")
    if len(parts) != 3:
        return False
    for part in parts:
        if not part or not all(ch in ASCII_DIGITS for ch in part):
            return False
        if len(part) > 1 and part[0] == "0":
            return False
    return True


def _is_https_url(value: Any) -> bool:
    if not isinstance(value, str) or not value.startswith("https://"):
        return False
    if len(value) <= len("https://"):
        return False
    return not any(ch.isspace() for ch in value)


def _is_safe_rel_path(value: Any) -> bool:
    if not isinstance(value, str) or not value:
        return False
    if "\\" in value or value.startswith("/") or value.endswith("/"):
        return False
    parts = value.split("/")
    return all(part not in ("", ".", "..") for part in parts)


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while True:
            chunk = handle.read(65536)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def _has_symlink_component(base: Path, rel_path: str) -> bool:
    current = base
    for part in rel_path.split("/"):
        current = current / part
        if current.is_symlink():
            return True
    return False


def load_pin(pin_path: Path) -> Tuple[Optional[Dict[str, Any]], List[str]]:
    findings: List[str] = []
    if pin_path.is_symlink() or not pin_path.is_file():
        return None, [f"{PIN_FILENAME}: missing or not a regular file"]

    duplicate_keys: List[str] = []

    def _no_duplicate_keys(pairs: Sequence[Tuple[str, Any]]) -> Dict[str, Any]:
        obj: Dict[str, Any] = {}
        for key, val in pairs:
            if key in obj:
                duplicate_keys.append(key)
            obj[key] = val
        return obj

    try:
        raw_text = pin_path.read_text(encoding="utf-8")
        parsed = json.loads(raw_text, object_pairs_hook=_no_duplicate_keys)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError, RecursionError) as exc:
        return None, [f"{PIN_FILENAME}: malformed JSON ({exc})"]

    for dup in duplicate_keys:
        findings.append(f"{PIN_FILENAME}: duplicate JSON key {dup!r}")

    if not isinstance(parsed, dict):
        findings.append(f"{PIN_FILENAME}: top-level value must be a JSON object")
        return None, findings

    missing = sorted(PIN_REQUIRED_KEYS - set(parsed.keys()))
    extra = sorted(set(parsed.keys()) - PIN_REQUIRED_KEYS)
    for key in missing:
        findings.append(f"{PIN_FILENAME}: missing required field {key!r}")
    for key in extra:
        findings.append(f"{PIN_FILENAME}: unexpected field {key!r}")

    if "version" in parsed and not _is_version(parsed["version"]):
        findings.append(f"{PIN_FILENAME}: invalid version {parsed['version']!r}")
    if "archive_url" in parsed and not _is_https_url(parsed["archive_url"]):
        findings.append(f"{PIN_FILENAME}: invalid archive_url {parsed['archive_url']!r}")
    if "archive_sha256" in parsed and not _is_lower_hex(parsed["archive_sha256"], 64):
        findings.append(f"{PIN_FILENAME}: invalid archive_sha256 {parsed['archive_sha256']!r}")
    if "archive_size" in parsed and not _is_positive_int(parsed["archive_size"]):
        findings.append(f"{PIN_FILENAME}: invalid archive_size {parsed['archive_size']!r}")
    if "signature_url" in parsed and not _is_https_url(parsed["signature_url"]):
        findings.append(f"{PIN_FILENAME}: invalid signature_url {parsed['signature_url']!r}")
    if "signing_key_file" in parsed:
        key_file = parsed["signing_key_file"]
        if not _is_safe_rel_path(key_file) or "/" in key_file:
            findings.append(f"{PIN_FILENAME}: invalid signing_key_file {key_file!r}")
    if "signing_key_fingerprint" in parsed and not _is_fingerprint(parsed["signing_key_fingerprint"]):
        findings.append(
            f"{PIN_FILENAME}: invalid signing_key_fingerprint {parsed['signing_key_fingerprint']!r}"
        )
    if "signing_key_sha256" in parsed and not _is_lower_hex(parsed["signing_key_sha256"], 64):
        findings.append(
            f"{PIN_FILENAME}: invalid signing_key_sha256 {parsed['signing_key_sha256']!r}"
        )

    if "files" in parsed:
        files_val = parsed["files"]
        if not isinstance(files_val, list) or len(files_val) == 0:
            findings.append(f"{PIN_FILENAME}: 'files' must be a non-empty list")
        else:
            seen_paths: Set[str] = set()
            for idx, entry in enumerate(files_val):
                if not isinstance(entry, dict):
                    findings.append(f"{PIN_FILENAME}: files[{idx}] must be an object")
                    continue
                entry_missing = sorted(FILE_ENTRY_KEYS - set(entry.keys()))
                entry_extra = sorted(set(entry.keys()) - FILE_ENTRY_KEYS)
                for key in entry_missing:
                    findings.append(f"{PIN_FILENAME}: files[{idx}] missing field {key!r}")
                for key in entry_extra:
                    findings.append(f"{PIN_FILENAME}: files[{idx}] unexpected field {key!r}")
                if entry_missing or entry_extra:
                    continue
                rel_path = entry["path"]
                sha256 = entry["sha256"]
                if not _is_safe_rel_path(rel_path):
                    findings.append(f"{PIN_FILENAME}: files[{idx}] invalid path {rel_path!r}")
                elif rel_path in seen_paths:
                    findings.append(f"{PIN_FILENAME}: duplicate file path {rel_path!r}")
                else:
                    seen_paths.add(rel_path)
                if not _is_lower_hex(sha256, 64):
                    findings.append(f"{PIN_FILENAME}: files[{idx}] invalid sha256 {sha256!r}")

    if findings:
        return None, findings
    return parsed, []


def parse_provenance_fields(provenance_path: Path) -> Tuple[Optional[Dict[str, str]], List[str]]:
    if provenance_path.is_symlink() or not provenance_path.is_file():
        return None, [f"{PROVENANCE_FILENAME}: missing or not a regular file"]
    try:
        lines = provenance_path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError) as exc:
        return None, [f"{PROVENANCE_FILENAME}: unreadable ({exc})"]

    if len(lines) < 3 or not lines[0].strip() or lines[1].strip() != "":
        return None, [f"{PROVENANCE_FILENAME}: expected title line, blank line, and labelled header fields"]

    fields: Dict[str, str] = {}
    findings: List[str] = []
    idx = 2
    while idx < len(lines) and lines[idx] != "":
        line = lines[idx]
        if ":" not in line:
            findings.append(f"{PROVENANCE_FILENAME}:{idx + 1}: malformed header line (missing ':')")
        else:
            raw_label, raw_value = line.split(":", 1)
            label = raw_label.strip()
            value = raw_value.strip()
            if not label or not value:
                findings.append(f"{PROVENANCE_FILENAME}:{idx + 1}: empty label or value")
            elif label in fields:
                findings.append(f"{PROVENANCE_FILENAME}:{idx + 1}: duplicate header field {label!r}")
            else:
                fields[label] = value
        idx += 1

    if not fields and not findings:
        findings.append(f"{PROVENANCE_FILENAME}: empty header field block")
    if findings:
        return None, findings
    return fields, []


def check_provenance(vendor_dir: Path, pin: Dict[str, Any]) -> List[str]:
    fields, findings = parse_provenance_fields(vendor_dir / PROVENANCE_FILENAME)
    if findings or fields is None:
        return findings

    expected_pairs = (
        ("Release", pin["version"]),
        ("Archive", pin["archive_url"]),
        ("Archive SHA-256", pin["archive_sha256"]),
        ("Archive size", str(pin["archive_size"])),
        ("Signature", pin["signature_url"]),
        ("Signing key fingerprint", pin["signing_key_fingerprint"]),
        ("Signing key SHA-256", pin["signing_key_sha256"]),
    )
    for label, expected in expected_pairs:
        actual = fields.get(label)
        if actual is None:
            findings.append(f"{PROVENANCE_FILENAME}: missing header field {label!r}")
        elif actual != expected:
            findings.append(
                f"{PROVENANCE_FILENAME}: field {label!r} is {actual!r}, expected {expected!r}"
            )
    return findings


def _check_signing_key_file(vendor_dir: Path, pin: Dict[str, Any]) -> Tuple[Path, bool, List[str]]:
    key_rel = pin["signing_key_file"]
    key_path = vendor_dir / key_rel
    if _has_symlink_component(vendor_dir, key_rel) or not key_path.is_file():
        return key_path, False, [f"{key_rel}: missing signing key file"]
    try:
        actual_sha = _sha256_file(key_path)
    except OSError as exc:
        return key_path, False, [f"{key_rel}: unreadable ({_one_line(str(exc))})"]
    expected_sha = pin["signing_key_sha256"]
    if actual_sha != expected_sha:
        return (
            key_path,
            False,
            [f"{key_rel}: SHA-256 mismatch (expected {expected_sha}, got {actual_sha})"],
        )
    return key_path, True, []


def check_offline(vendor_dir: Path) -> Tuple[Optional[Dict[str, Any]], List[str]]:
    if not vendor_dir.exists() or vendor_dir.is_symlink() or not vendor_dir.is_dir():
        return None, [f"{vendor_dir}: vendor directory missing or not a directory"]

    pin, pin_findings = load_pin(vendor_dir / PIN_FILENAME)
    if pin_findings or pin is None:
        return None, pin_findings

    _, _, key_findings = _check_signing_key_file(vendor_dir, pin)
    findings: List[str] = list(key_findings)

    for entry in pin["files"]:
        rel_path = entry["path"]
        expected_sha = entry["sha256"]
        file_path = vendor_dir / rel_path
        if _has_symlink_component(vendor_dir, rel_path) or not file_path.is_file():
            findings.append(f"{rel_path}: missing vendored file")
            continue
        try:
            actual_sha = _sha256_file(file_path)
        except OSError as exc:
            findings.append(f"{rel_path}: unreadable ({exc})")
            continue
        if actual_sha != expected_sha:
            findings.append(
                f"{rel_path}: SHA-256 mismatch (expected {expected_sha}, got {actual_sha})"
            )

    findings.extend(_check_vendor_tree(vendor_dir, pin))
    findings.extend(check_provenance(vendor_dir, pin))
    return pin, findings


def _check_vendor_tree(vendor_dir: Path, pin: Dict[str, Any]) -> List[str]:
    allowed_files: Set[str] = {
        PIN_FILENAME,
        PROVENANCE_FILENAME,
        pin["signing_key_file"],
        *(entry["path"] for entry in pin["files"]),
    }
    allowed_dirs: Set[str] = set()
    for rel_file in allowed_files:
        parts = rel_file.split("/")
        for depth in range(1, len(parts)):
            allowed_dirs.add("/".join(parts[:depth]))

    findings: List[str] = []

    def _walk(current: Path) -> None:
        try:
            with os.scandir(current) as scan_it:
                entries = sorted(scan_it, key=lambda item: item.name)
        except OSError as exc:
            rel = current.relative_to(vendor_dir).as_posix()
            findings.append(f"{rel}: unreadable directory ({_one_line(str(exc))})")
            return

        for entry in entries:
            entry_path = current / entry.name
            rel = entry_path.relative_to(vendor_dir).as_posix()
            under_lib = rel == "lib" or rel.startswith("lib/")
            suffix = " under lib" if under_lib else ""
            try:
                is_symlink = entry.is_symlink()
                is_dir = not is_symlink and entry.is_dir(follow_symlinks=False)
                is_reg = not is_symlink and not is_dir and entry.is_file(follow_symlinks=False)
            except OSError as exc:
                findings.append(f"{rel}: unreadable entry ({_one_line(str(exc))})")
                continue

            if is_symlink:
                findings.append(f"{rel}: unexpected symlink{suffix}")
            elif is_dir:
                if rel not in allowed_dirs:
                    findings.append(f"{rel}: unexpected directory{suffix}")
                _walk(entry_path)
            elif is_reg:
                if rel not in allowed_files:
                    findings.append(f"{rel}: unpinned file{suffix}")
            else:
                findings.append(f"{rel}: unexpected non-regular file{suffix}")

    _walk(vendor_dir)
    return findings


def _make_gpg_homedir() -> str:
    base_dir: Optional[str] = None
    if len(tempfile.gettempdir()) > 60 and os.path.isdir("/tmp") and os.access("/tmp", os.W_OK):
        base_dir = "/tmp"
    gpg_home = tempfile.mkdtemp(prefix="zgpg-", dir=base_dir)
    os.chmod(gpg_home, 0o700)
    return gpg_home


def _resolve_gpgconf_bin(gpg_bin: Optional[str] = None) -> Optional[str]:
    if gpg_bin:
        parent = Path(gpg_bin).resolve().parent
        for candidate_name in ("gpgconf.exe", "gpgconf"):
            candidate = parent / candidate_name
            if candidate.is_file():
                return str(candidate)
    return shutil.which("gpgconf")


def _format_gpg_path(gpg_bin: Optional[str], path: Union[str, Path]) -> str:
    raw = str(path)
    if os.name != "nt" or not gpg_bin:
        return raw
    cygpath = Path(gpg_bin).resolve().parent / "cygpath.exe"
    if not cygpath.is_file():
        return raw
    try:
        conv = subprocess.run(
            [str(cygpath), "-u", raw],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        converted = conv.stdout.strip()
        if conv.returncode == 0 and converted:
            return converted
    except OSError:
        pass
    normalized = raw.replace("\\", "/")
    if len(normalized) >= 2 and normalized[1] == ":" and normalized[0].isalpha():
        return f"/{normalized[0].lower()}{normalized[2:]}"
    return raw


def _parse_gpg_status_lines(output: str) -> List[Tuple[str, List[str]]]:
    parsed: List[Tuple[str, List[str]]] = []
    for line in output.splitlines():
        if not line.startswith(GPG_STATUS_PREFIX):
            continue
        tokens = line[len(GPG_STATUS_PREFIX) :].split()
        if tokens:
            parsed.append((tokens[0], tokens[1:]))
    return parsed


def check_gpg_verify_status(
    status_output: str,
    returncode: int,
    expected_fingerprint: str,
    signature_label: str = "signature",
) -> List[str]:
    verify_status = _parse_gpg_status_lines(status_output)
    goodsig_lines = [args for kw, args in verify_status if kw == "GOODSIG"]
    has_bad = any(kw in GPG_BAD_VERIFY_KEYWORDS for kw, _ in verify_status)
    validsigs = [args for kw, args in verify_status if kw == "VALIDSIG"]

    if (
        returncode != 0
        or has_bad
        or len(goodsig_lines) != 1
        or not goodsig_lines[0]
        or len(validsigs) != 1
        or not validsigs[0]
    ):
        return [f"{signature_label}: signature verification failed"]

    validsig_args = validsigs[0]
    signing_fpr = validsig_args[0].upper()
    primary_fpr = validsig_args[9].upper() if len(validsig_args) >= 10 else signing_fpr
    if not _is_fingerprint(signing_fpr) or not _is_fingerprint(primary_fpr):
        return [f"{signature_label}: signature verification failed"]
    if primary_fpr != expected_fingerprint:
        return [
            f"{signature_label}: valid signature fingerprint {primary_fpr} "
            f"does not match pinned {expected_fingerprint}"
        ]
    return []


def _verify_gpg_signature(
    gpg_bin: str,
    key_path: Path,
    key_label: str,
    expected_fingerprint: str,
    archive_bytes: bytes,
    signature_path: Path,
) -> List[str]:
    findings: List[str] = []
    gpgconf_bin = _resolve_gpgconf_bin(gpg_bin)
    resolved_key = _format_gpg_path(gpg_bin, key_path.resolve())
    resolved_sig = _format_gpg_path(gpg_bin, signature_path.resolve())

    gpg_home = _make_gpg_homedir()
    gpg_home_arg = _format_gpg_path(gpg_bin, gpg_home)
    env = dict(os.environ)
    env["GNUPGHOME"] = gpg_home_arg
    env["LC_ALL"] = "C"
    try:
        try:
            import_proc = subprocess.run(
                [
                    gpg_bin,
                    "--homedir",
                    gpg_home_arg,
                    "--batch",
                    "--no-tty",
                    "--status-fd",
                    "1",
                    "--import",
                    resolved_key,
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
                check=False,
            )
        except OSError as exc:
            return [f"gpg: failed to execute ({_one_line(str(exc))})"]

        import_status = _parse_gpg_status_lines(import_proc.stdout)
        imported_fprs: List[str] = []
        secret_imported = False
        for keyword, args in import_status:
            if keyword == "SECKEY_IMPORTED":
                secret_imported = True
            elif keyword == "IMPORT_OK" and len(args) >= 2:
                try:
                    reason = int(args[0])
                except ValueError:
                    reason = 0
                if reason & 16:
                    secret_imported = True
                imported_fprs.append(args[1].upper())

        if secret_imported:
            findings.append(f"{key_label}: signing key file must not contain a private key")
            return findings

        if import_proc.returncode != 0 or not imported_fprs:
            findings.append(f"{key_label}: gpg failed to import signing key")
            return findings

        unique_imported = sorted(set(imported_fprs))
        if unique_imported != [expected_fingerprint]:
            findings.append(
                f"{key_label}: signing key fingerprint {', '.join(unique_imported)} "
                f"does not match pinned {expected_fingerprint}"
            )

        try:
            verify_proc = subprocess.run(
                [
                    gpg_bin,
                    "--homedir",
                    gpg_home_arg,
                    "--batch",
                    "--no-tty",
                    "--status-fd",
                    "1",
                    "--verify",
                    resolved_sig,
                    "-",
                ],
                input=archive_bytes,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
                check=False,
            )
        except OSError as exc:
            return [f"gpg: failed to execute ({_one_line(str(exc))})"]

        verify_stdout = verify_proc.stdout.decode("utf-8", errors="replace")
        findings.extend(
            check_gpg_verify_status(
                status_output=verify_stdout,
                returncode=verify_proc.returncode,
                expected_fingerprint=expected_fingerprint,
                signature_label=signature_path.name,
            )
        )
    finally:
        if gpgconf_bin is not None:
            gpgconf_home = _format_gpg_path(gpgconf_bin, gpg_home)
            gpgconf_env = dict(os.environ)
            gpgconf_env["GNUPGHOME"] = gpgconf_home
            gpgconf_env["LC_ALL"] = "C"
            try:
                subprocess.run(
                    [gpgconf_bin, "--homedir", gpgconf_home, "--kill", "all"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    env=gpgconf_env,
                    check=False,
                )
            except OSError:
                pass
        shutil.rmtree(gpg_home, ignore_errors=True)

    return findings


def _verify_archive_members(
    archive_bytes: bytes,
    archive_label: str,
    vendor_dir: Path,
    pin: Dict[str, Any],
) -> List[str]:
    findings: List[str] = []

    try:
        tf = tarfile.open(fileobj=io.BytesIO(archive_bytes), mode="r:*")
    except (tarfile.TarError, OSError, EOFError, zlib.error) as exc:
        return [f"{archive_label}: unreadable tar archive ({_one_line(str(exc))})"]

    with tf:
        try:
            members = tf.getmembers()
        except (tarfile.TarError, OSError, EOFError, zlib.error) as exc:
            return [f"{archive_label}: corrupted tar archive ({_one_line(str(exc))})"]

        top_dirs: Set[str] = set()
        members_by_path: Dict[str, tarfile.TarInfo] = {}
        structure_bad = False

        for member in members:
            if member.type in (tarfile.XGLTYPE, tarfile.XHDTYPE):
                continue
            raw_name = member.name
            norm_name = raw_name[:-1] if (member.isdir() and raw_name.endswith("/")) else raw_name
            if not _is_safe_rel_path(norm_name):
                findings.append(f"{archive_label}: unsafe member path {raw_name!r}")
                structure_bad = True
                continue
            parts = norm_name.split("/")
            top_dirs.add(parts[0])
            if len(parts) == 1 and not member.isdir():
                findings.append(
                    f"{archive_label}: member {raw_name!r} is not under a top directory"
                )
                structure_bad = True
                continue
            if norm_name in members_by_path:
                if not (member.isdir() and members_by_path[norm_name].isdir()):
                    findings.append(f"{archive_label}: duplicate archive member {norm_name!r}")
                    structure_bad = True
            else:
                members_by_path[norm_name] = member

        if not top_dirs:
            findings.append(f"{archive_label}: archive contains no entries")
            return findings
        if len(top_dirs) > 1:
            names = ", ".join(sorted(top_dirs))
            findings.append(f"{archive_label}: archive has multiple top directories ({names})")
            return findings
        if structure_bad:
            return findings

        top_dir = next(iter(top_dirs))
        for entry in pin["files"]:
            rel_path = entry["path"]
            expected_sha = entry["sha256"]
            local_path = vendor_dir / rel_path
            local_bytes: Optional[bytes] = None
            if _has_symlink_component(vendor_dir, rel_path) or not local_path.is_file():
                findings.append(f"{rel_path}: missing vendored file")
            else:
                try:
                    local_bytes = local_path.read_bytes()
                except OSError as exc:
                    findings.append(f"{rel_path}: unreadable ({_one_line(str(exc))})")
                else:
                    actual_sha = hashlib.sha256(local_bytes).hexdigest()
                    if actual_sha != expected_sha:
                        findings.append(
                            f"{rel_path}: SHA-256 mismatch (expected {expected_sha}, got {actual_sha})"
                        )

            archive_member_name = f"{top_dir}/{rel_path}"
            member = members_by_path.get(archive_member_name)
            if member is None:
                findings.append(f"{rel_path}: missing from archive under {top_dir}/")
                continue
            if not member.isfile():
                findings.append(
                    f"{rel_path}: archive member {archive_member_name!r} is not a regular file"
                )
                continue
            if local_bytes is None:
                continue
            try:
                extracted = tf.extractfile(member)
                if extracted is None:
                    findings.append(
                        f"{rel_path}: unable to read archive member {archive_member_name!r}"
                    )
                    continue
                with extracted:
                    member_bytes = extracted.read()
            except (tarfile.TarError, OSError, EOFError, zlib.error) as exc:
                findings.append(
                    f"{rel_path}: error reading archive member {archive_member_name!r} "
                    f"({_one_line(str(exc))})"
                )
                continue

            if local_bytes != member_bytes:
                findings.append(
                    f"{rel_path}: vendored file differs from archive member {archive_member_name}"
                )

    return findings


def _read_archive_bytes(path: Path) -> bytes:
    return path.read_bytes()


def check_archive(
    vendor_dir: Path,
    archive_path: Path,
    signature_path: Path,
    read_archive: Callable[[Path], bytes] = _read_archive_bytes,
) -> Tuple[Optional[Dict[str, Any]], List[str]]:
    if not vendor_dir.exists() or vendor_dir.is_symlink() or not vendor_dir.is_dir():
        return None, [f"{vendor_dir}: vendor directory missing or not a directory"]

    pin, pin_findings = load_pin(vendor_dir / PIN_FILENAME)
    if pin_findings or pin is None:
        return None, pin_findings

    key_path, key_ok, key_findings = _check_signing_key_file(vendor_dir, pin)
    findings: List[str] = list(key_findings)

    expected_archive_size = pin["archive_size"]
    archive_bytes: Optional[bytes] = None
    try:
        archive_stat = archive_path.stat()
    except OSError:
        archive_stat = None

    if archive_stat is None or not stat.S_ISREG(archive_stat.st_mode):
        findings.append(f"{archive_path}: missing archive file")
    elif archive_stat.st_size != expected_archive_size:
        findings.append(
            f"{archive_path.name}: archive size mismatch "
            f"(expected {expected_archive_size}, got {archive_stat.st_size})"
        )
    else:
        try:
            archive_bytes = read_archive(archive_path)
        except OSError as exc:
            findings.append(f"{archive_path.name}: unreadable archive ({_one_line(str(exc))})")
        else:
            actual_archive_sha = hashlib.sha256(archive_bytes).hexdigest()
            expected_archive_sha = pin["archive_sha256"]
            if actual_archive_sha != expected_archive_sha:
                findings.append(
                    f"{archive_path.name}: archive SHA-256 mismatch "
                    f"(expected {expected_archive_sha}, got {actual_archive_sha})"
                )

    sig_exists = signature_path.is_file()
    if not sig_exists:
        findings.append(f"{signature_path}: missing signature file")

    gpg_bin = shutil.which("gpg")
    if gpg_bin is None:
        findings.append("gpg: program not found on PATH")

    if archive_bytes is not None and key_ok and sig_exists and gpg_bin is not None:
        findings.extend(
            _verify_gpg_signature(
                gpg_bin=gpg_bin,
                key_path=key_path,
                key_label=pin["signing_key_file"],
                expected_fingerprint=pin["signing_key_fingerprint"],
                archive_bytes=archive_bytes,
                signature_path=signature_path,
            )
        )

    if archive_bytes is not None:
        findings.extend(_verify_archive_members(archive_bytes, archive_path.name, vendor_dir, pin))

    findings.extend(_check_vendor_tree(vendor_dir, pin))
    return pin, findings


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify the vendored zstd tree against deps/zstd/pin.json."
    )
    location = parser.add_mutually_exclusive_group()
    location.add_argument(
        "--vendor-dir",
        type=Path,
        default=None,
        help="path to deps/zstd (default: <repo>/deps/zstd)",
    )
    location.add_argument(
        "--root",
        type=Path,
        default=None,
        help="repository root containing deps/zstd",
    )
    parser.add_argument(
        "--archive",
        type=Path,
        default=None,
        help="path to release archive (.tar.gz) for archive verification",
    )
    parser.add_argument(
        "--signature",
        type=Path,
        default=None,
        help="path to detached signature (.sig) for archive verification",
    )
    args = parser.parse_args(argv)

    if (args.archive is None) != (args.signature is None):
        parser.error("--archive and --signature must be provided together")

    if args.vendor_dir is not None:
        vendor_dir = args.vendor_dir
    elif args.root is not None:
        vendor_dir = args.root / "deps" / "zstd"
    else:
        vendor_dir = DEFAULT_VENDOR_DIR

    if args.archive is not None and args.signature is not None:
        pin, findings = check_archive(vendor_dir, args.archive, args.signature)
        mode_label = "signed archive"
    else:
        pin, findings = check_offline(vendor_dir)
        mode_label = "offline"

    if findings or pin is None:
        for finding in findings:
            print(finding, file=sys.stderr)
        return 1

    print(f"vendored zstd {pin['version']}: verified {len(pin['files'])} files ({mode_label})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
