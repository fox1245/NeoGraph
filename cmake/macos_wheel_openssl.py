#!/usr/bin/env python3
"""Derive and verify a single shared OpenSSL prefix for macOS wheels via otool -L."""

from __future__ import annotations

import argparse
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys
from typing import Callable, Iterable


_DISALLOWED_PREFIXES = ("@rpath/", "@loader_path/", "@executable_path/", "/usr/lib/", "/System/")
_ANY_SSL_RE = re.compile(r"^libssl(?:\.\d+)*\.dylib$")
_ANY_CRYPTO_RE = re.compile(r"^libcrypto(?:\.\d+)*\.dylib$")
_VERSIONED_SSL_RE = re.compile(r"^libssl\.(\d+)\.dylib$")
_VERSIONED_CRYPTO_RE = re.compile(r"^libcrypto\.(\d+)\.dylib$")
_WHEEL_SSL_RE = re.compile(r"^libssl(?:\.(\d{1,4}(?:\.\d{1,4})*))?(?:\.[0-9a-fA-F]{6,})?\.dylib$")
_WHEEL_CRYPTO_RE = re.compile(r"^libcrypto(?:\.(\d{1,4}(?:\.\d{1,4})*))?(?:\.[0-9a-fA-F]{6,})?\.dylib$")


_COMPAT_MARKER = "(compatibility version"


def _extract_install_name(line: str) -> str | None:
    stripped = line.strip()
    if not stripped or stripped.endswith(":"):
        return None
    # Strip otool's trailing metadata while preserving spaces in prefix directories.
    search_from = 0
    while True:
        idx = stripped.find(_COMPAT_MARKER, search_from)
        if idx < 0:
            return stripped
        after_idx = idx + len(_COMPAT_MARKER)
        has_leading_ws = idx > 0 and stripped[idx - 1].isspace()
        has_word_boundary = (
            after_idx == len(stripped)
            or not (stripped[after_idx].isalnum() or stripped[after_idx] == "_")
        )
        if has_leading_ws and has_word_boundary:
            return stripped[:idx].strip()
        search_from = idx + len(_COMPAT_MARKER)


def _validate_homebrew_dylib_path(
    dylib_path: str, pattern: re.Pattern[str], label: str
) -> tuple[str, str]:
    if dylib_path.startswith(_DISALLOWED_PREFIXES) or not dylib_path.startswith("/"):
        raise RuntimeError(f"{label} must use an absolute non-system install name, got {dylib_path!r}")
    parsed = PurePosixPath(dylib_path)
    if ".." in parsed.parts:
        raise RuntimeError(f"{label} must not contain '..' segments: {dylib_path!r}")
    match = pattern.match(parsed.name)
    if match is None:
        raise RuntimeError(f"{label} must name a versioned dylib, got {dylib_path!r}")
    if parsed.parent.name != "lib" or str(parsed.parent.parent) in ("", "/"):
        raise RuntimeError(f"{label} is not inside a <prefix>/lib directory: {dylib_path!r}")
    return str(parsed.parent.parent), match.group(1)


def _run_otool(binary: Path) -> str:
    proc = subprocess.run(
        ["otool", "-L", str(binary)],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return proc.stdout


def parse_otool_openssl_links(otool_output: str) -> tuple[list[str], list[str]]:
    """Extract sorted unique libssl and libcrypto load-command paths from otool -L output."""
    ssl_paths: set[str] = set()
    crypto_paths: set[str] = set()
    for line in otool_output.splitlines():
        dep = _extract_install_name(line)
        if not dep:
            continue
        name = PurePosixPath(dep).name
        if _ANY_SSL_RE.match(name):
            ssl_paths.add(dep)
        elif _ANY_CRYPTO_RE.match(name):
            crypto_paths.add(dep)
    return sorted(ssl_paths), sorted(crypto_paths)


def derive_openssl_prefix_from_libpq(
    libpq_otool_output: str,
    path_resolver: Callable[[str], str] = os.path.realpath,
    require_header: bool = False,
) -> tuple[str, str]:
    """Derive the OpenSSL prefix and major version required by libpq."""
    ssl_paths, crypto_paths = parse_otool_openssl_links(libpq_otool_output)
    if len(ssl_paths) != 1:
        raise RuntimeError(f"Expected exactly one libssl load command in libpq, found {ssl_paths!r}")
    if len(crypto_paths) > 1:
        raise RuntimeError(f"Expected at most one libcrypto load command in libpq, found {crypto_paths!r}")

    prefix, ssl_major = _validate_homebrew_dylib_path(ssl_paths[0], _VERSIONED_SSL_RE, "libpq libssl")
    if crypto_paths:
        crypto_prefix, crypto_major = _validate_homebrew_dylib_path(
            crypto_paths[0], _VERSIONED_CRYPTO_RE, "libpq libcrypto"
        )
        if crypto_major != ssl_major or path_resolver(crypto_prefix) != path_resolver(prefix):
            raise RuntimeError(
                f"libpq libssl ({ssl_paths[0]}) and libcrypto ({crypto_paths[0]}) disagree on OpenSSL prefix/major"
            )

    if require_header:
        header = Path(prefix) / "include" / "openssl" / "ssl.h"
        if not header.is_file():
            raise RuntimeError(f"Derived OpenSSL prefix lacks headers: {header}")
        for stem in ("libssl", "libcrypto"):
            lib_file = Path(prefix) / "lib" / f"{stem}.{ssl_major}.dylib"
            if not lib_file.exists():
                raise RuntimeError(f"Derived OpenSSL prefix lacks {lib_file}")
    return prefix, ssl_major


def verify_matching_openssl(
    libpq_otool_output: str,
    curl_otool_output: str,
    path_resolver: Callable[[str], str] = os.path.realpath,
) -> str:
    """Verify libcurl links the exact same OpenSSL libraries and major version as libpq."""
    pq_prefix, pq_major = derive_openssl_prefix_from_libpq(
        libpq_otool_output, path_resolver=path_resolver, require_header=False
    )
    pq_ssl_paths, pq_crypto_paths = parse_otool_openssl_links(libpq_otool_output)
    curl_ssl_paths, curl_crypto_paths = parse_otool_openssl_links(curl_otool_output)

    if len(curl_ssl_paths) != 1:
        raise RuntimeError(f"Expected exactly one libssl load command in libcurl, found {curl_ssl_paths!r}")
    if len(curl_crypto_paths) != 1:
        raise RuntimeError(f"Expected exactly one libcrypto load command in libcurl, found {curl_crypto_paths!r}")

    curl_ssl_prefix, curl_ssl_major = _validate_homebrew_dylib_path(
        curl_ssl_paths[0], _VERSIONED_SSL_RE, "libcurl libssl"
    )
    curl_crypto_prefix, curl_crypto_major = _validate_homebrew_dylib_path(
        curl_crypto_paths[0], _VERSIONED_CRYPTO_RE, "libcurl libcrypto"
    )
    if curl_ssl_major != pq_major or curl_crypto_major != pq_major:
        raise RuntimeError(
            f"OpenSSL major mismatch: libpq links OpenSSL {pq_major} ({pq_ssl_paths[0]}), "
            f"libcurl links libssl.{curl_ssl_major}/libcrypto.{curl_crypto_major} "
            f"({curl_ssl_paths[0]}, {curl_crypto_paths[0]})"
        )
    if path_resolver(curl_ssl_paths[0]) != path_resolver(pq_ssl_paths[0]):
        raise RuntimeError(
            f"libcurl libssl ({curl_ssl_paths[0]}) does not resolve to libpq libssl ({pq_ssl_paths[0]})"
        )
    if pq_crypto_paths:
        if path_resolver(curl_crypto_paths[0]) != path_resolver(pq_crypto_paths[0]):
            raise RuntimeError(
                f"libcurl libcrypto ({curl_crypto_paths[0]}) does not resolve to libpq libcrypto ({pq_crypto_paths[0]})"
            )
    elif path_resolver(curl_ssl_prefix) != path_resolver(pq_prefix) or path_resolver(curl_crypto_prefix) != path_resolver(pq_prefix):
        raise RuntimeError(
            f"libcurl OpenSSL prefixes ({curl_ssl_prefix}, {curl_crypto_prefix}) do not match libpq ({pq_prefix})"
        )
    return pq_major


def check_repaired_wheel_openssl_dylibs(entry_paths: Iterable[str]) -> None:
    """Fail if a repaired wheel contains multiple OpenSSL versions or mismatched libssl/libcrypto."""
    ssl_paths: set[str] = set()
    crypto_paths: set[str] = set()
    ssl_versions: set[str] = set()
    crypto_versions: set[str] = set()

    for raw in entry_paths:
        rel_path = raw.replace("\\", "/")
        name = PurePosixPath(rel_path).name
        ssl_match = _WHEEL_SSL_RE.match(name)
        if ssl_match:
            ssl_paths.add(rel_path)
            if ssl_match.group(1):
                ssl_versions.add(ssl_match.group(1))
            continue
        crypto_match = _WHEEL_CRYPTO_RE.match(name)
        if crypto_match:
            crypto_paths.add(rel_path)
            if crypto_match.group(1):
                crypto_versions.add(crypto_match.group(1))
            continue
        if name.endswith(".dylib") and name.startswith(("libssl.", "libssl-", "libcrypto.", "libcrypto-")):
            raise RuntimeError(f"Unrecognized OpenSSL dylib naming in repaired wheel: {rel_path!r}")

    if len(ssl_paths) > 1 or len(crypto_paths) > 1:
        raise RuntimeError(
            f"Repaired wheel contains multiple OpenSSL dylib copies: libssl={sorted(ssl_paths)}, "
            f"libcrypto={sorted(crypto_paths)}"
        )
    if bool(ssl_paths) != bool(crypto_paths):
        raise RuntimeError(
            f"Repaired wheel contains unmatched OpenSSL library half: libssl={sorted(ssl_paths)}, "
            f"libcrypto={sorted(crypto_paths)}"
        )
    if ssl_paths and (not ssl_versions or ssl_versions != crypto_versions):
        raise RuntimeError(
            f"Repaired wheel mixes mismatched or unversioned OpenSSL dylibs: "
            f"libssl={sorted(ssl_paths)}, libcrypto={sorted(crypto_paths)}"
        )


def main(argv: list[str] | None = None) -> int:
    """CLI entry point for macOS wheel build scripts."""
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    p_resolve = sub.add_parser("resolve-libpq", help="Print the OpenSSL prefix linked by libpq")
    p_resolve.add_argument("libpq", type=Path)

    p_verify = sub.add_parser("verify-match", help="Verify libcurl and libpq link the same OpenSSL")
    p_verify.add_argument("libpq", type=Path)
    p_verify.add_argument("libcurl", type=Path)

    args = parser.parse_args(argv)
    if args.command == "resolve-libpq":
        prefix, _ = derive_openssl_prefix_from_libpq(_run_otool(args.libpq), require_header=True)
        print(prefix)
        return 0

    major = verify_matching_openssl(_run_otool(args.libpq), _run_otool(args.libcurl))
    print(f"Verified libcurl and libpq link matching OpenSSL {major}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
