#!/usr/bin/env bash
set -euo pipefail

# Build a shared libsqlite3 from the pinned upstream amalgamation declared in
# cmake/sqlite-amalgamation.json so manylinux_2_34 wheels meet NeoGraph's
# SQLite >= 3.35.0 floor (AlmaLinux 9 ships 3.34.1, which lacks RETURNING).

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
prefix="/opt/neograph-wheel-deps"
manifest="${script_dir}/sqlite-amalgamation.json"
archive=""
saw_prefix=0

while (($# > 0)); do
    case "$1" in
        --prefix)
            if (($# < 2)); then
                echo "Missing value for --prefix" >&2
                exit 2
            fi
            prefix="$2"
            saw_prefix=1
            shift 2
            ;;
        --manifest)
            if (($# < 2)); then
                echo "Missing value for --manifest" >&2
                exit 2
            fi
            manifest="$2"
            shift 2
            ;;
        --archive)
            if (($# < 2)); then
                echo "Missing value for --archive" >&2
                exit 2
            fi
            archive="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [prefix] [--prefix <dir>] [--manifest <json>] [--archive <zip_or_dir>]"
            exit 0
            ;;
        -*)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
        *)
            if ((saw_prefix != 0)); then
                echo "Unexpected positional argument: $1" >&2
                exit 2
            fi
            prefix="$1"
            saw_prefix=1
            shift
            ;;
    esac
done

python_bin=$(command -v python3 || command -v python || true)
if [[ -z "${python_bin}" ]]; then
    echo "python3 or python is required to read cmake/sqlite-amalgamation.json" >&2
    exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

meta_file="${work}/meta.txt"
src_dir="${work}/src"
mkdir -p "${src_dir}"

"${python_bin}" - "${manifest}" "${archive}" "${src_dir}" "${meta_file}" <<'PY'
import hashlib
import json
import pathlib
import re
import shutil
import subprocess
import sys
import zipfile

manifest_path = pathlib.Path(sys.argv[1])
archive_arg = sys.argv[2]
src_dir = pathlib.Path(sys.argv[3])
meta_file = pathlib.Path(sys.argv[4])

data = json.loads(manifest_path.read_text(encoding="utf-8"))
version = data["version"]
url = data["url"]
expected_sha3 = data["sha3_256"].lower()
if not re.fullmatch(r"[0-9a-f]{64}", expected_sha3):
    raise SystemExit(f"Invalid sha3_256 in {manifest_path}: {expected_sha3!r}")

common_defs = list(data.get("compile_definitions", {}).get("common", []))
thread_defs = list(data.get("compile_definitions", {}).get("multi_thread", []))
all_defs = common_defs + thread_defs

required_files = ("sqlite3.c", "sqlite3.h", "sqlite3ext.h")

if archive_arg:
    candidate = pathlib.Path(archive_arg)
    if candidate.is_dir():
        for name in required_files:
            file_path = candidate / name
            if not file_path.is_file():
                raise SystemExit(f"Missing {name} inside source directory {candidate}")
            shutil.copy2(file_path, src_dir / name)
        archive_zip = None
    elif candidate.is_file():
        archive_zip = candidate
    else:
        raise SystemExit(f"--archive path does not exist: {candidate}")
else:
    archive_zip = src_dir.parent / "sqlite-amalgamation.zip"
    if not url.startswith("https://"):
        raise SystemExit(f"Refusing non-HTTPS SQLite download URL: {url!r}")
    subprocess.run(
        [
            "curl",
            "--fail",
            "--silent",
            "--show-error",
            "--location",
            "--proto",
            "=https",
            "--proto-redir",
            "=https",
            "--tlsv1.2",
            "--retry",
            "3",
            "--retry-delay",
            "2",
            "--max-time",
            "120",
            "--output",
            str(archive_zip),
            url,
        ],
        check=True,
    )

if archive_zip is not None:
    digest = hashlib.sha3_256(archive_zip.read_bytes()).hexdigest().lower()
    if digest != expected_sha3:
        raise SystemExit(
            f"SHA3-256 mismatch for {archive_zip}: got {digest}, expected {expected_sha3}"
        )
    extracted = set()
    with zipfile.ZipFile(archive_zip) as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            member_path = pathlib.PurePosixPath(info.filename)
            if member_path.is_absolute() or ".." in member_path.parts:
                raise SystemExit(f"Unsafe zip member path: {info.filename!r}")
            # Reject symlinks encoded in POSIX external attributes.
            if (info.external_attr >> 16) & 0o170000 == 0o120000:
                raise SystemExit(f"Refusing symlink member in zip: {info.filename!r}")
            name = member_path.name
            if name in required_files:
                if name in extracted:
                    raise SystemExit(f"Duplicate {name} in {archive_zip}")
                with zf.open(info) as src, (src_dir / name).open("wb") as dst:
                    shutil.copyfileobj(src, dst)
                extracted.add(name)
    missing = [name for name in required_files if name not in extracted]
    if missing:
        raise SystemExit(f"Missing files in {archive_zip}: {missing}")

meta_lines = [version] + all_defs
meta_file.write_text("\n".join(meta_lines) + "\n", encoding="utf-8")
PY

mapfile -t meta_lines < "${meta_file}"
sqlite_version="${meta_lines[0]}"
defs=()
for def in "${meta_lines[@]:1}"; do
    [[ -n "${def}" ]] && defs+=("-D${def}")
done

cc_bin="${CC:-gcc}"
mkdir -p "${prefix}/include" "${prefix}/lib/pkgconfig"
prefix=$(cd "${prefix}" && pwd)

"${cc_bin}" -O2 -fPIC -shared \
    -Wl,-soname,libsqlite3.so.0 \
    "${defs[@]}" \
    "${src_dir}/sqlite3.c" \
    -lpthread -ldl -lm \
    -o "${prefix}/lib/libsqlite3.so.0"

ln -sf libsqlite3.so.0 "${prefix}/lib/libsqlite3.so"
install -m 0644 "${src_dir}/sqlite3.h" "${src_dir}/sqlite3ext.h" "${prefix}/include/"

cat > "${prefix}/lib/pkgconfig/sqlite3.pc" <<EOF
prefix=${prefix}
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: SQLite
Description: SQL database engine
Version: ${sqlite_version}
Libs: -L\${libdir} -lsqlite3
Libs.private: -lpthread -ldl -lm
Cflags: -I\${includedir}
EOF

cat > "${work}/probe.c" <<'CPP'
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc < 2) return 10;
    const char* expected = argv[1];
    const char* actual = sqlite3_libversion();
    int number = sqlite3_libversion_number();
    if (strcmp(actual, expected) != 0 || number < 3035000) {
        fprintf(stderr, "Unexpected SQLite version: %s (%d), expected %s (>= 3035000)\n",
                actual, number, expected);
        return 11;
    }

    sqlite3* db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_open failed: %s\n", db ? sqlite3_errmsg(db) : "oom");
        if (db) sqlite3_close(db);
        return 12;
    }
    if (sqlite3_exec(db, "CREATE TABLE kv (k TEXT PRIMARY KEY, v INTEGER NOT NULL);", NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_exec(db, "INSERT INTO kv(k, v) VALUES('x', 42);", NULL, NULL, NULL) != SQLITE_OK) {
        fprintf(stderr, "setup failed: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 13;
    }
    const char* sql =
        "INSERT INTO kv(k, v) VALUES('x', 99) "
        "ON CONFLICT(k) DO UPDATE SET v = kv.v WHERE 0 "
        "RETURNING v;";
    sqlite3_stmt* stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        fprintf(stderr, "RETURNING prepare failed: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 14;
    }
    int step_rc = sqlite3_step(stmt);
    if (step_rc != SQLITE_DONE && step_rc != SQLITE_ROW) {
        fprintf(stderr, "RETURNING step failed (%d): %s\n", step_rc, sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return 15;
    }
    int finalize_rc = sqlite3_finalize(stmt);
    if (finalize_rc != SQLITE_OK) {
        fprintf(stderr, "RETURNING finalize failed (%d): %s\n", finalize_rc, sqlite3_errmsg(db));
        sqlite3_close(db);
        return 16;
    }
    if (sqlite3_close(db) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_close failed: %s\n", sqlite3_errmsg(db));
        return 17;
    }
    printf("Built pinned libsqlite3 %s (%d, RETURNING verified)\n", actual, number);
    return 0;
}
CPP

"${cc_bin}" -O2 -I"${prefix}/include" "${work}/probe.c" \
    -L"${prefix}/lib" -Wl,-rpath,"${prefix}/lib" -lsqlite3 -lpthread -ldl -lm \
    -o "${work}/probe"
"${work}/probe" "${sqlite_version}"
