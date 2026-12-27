# Third-party licenses

NeoGraph is [MIT-licensed](LICENSE). Third-party components keep their own
licenses. [THIRD_PARTY_LICENSES](THIRD_PARTY_LICENSES) contains the license
texts and attributions for the components below; ship it with this index
and `LICENSE` when redistributing the engine or Python wheels.

## Source and compiled components

| Component | Source or upstream license | License | Distribution / use |
|---|---|---|---|
| SchemaProvider | [SDK LICENSE](https://github.com/fox1245/SchemaProvider/blob/main/LICENSE) | MIT, Copyright (c) 2026 fox1245 | SDK implementation linked into NeoGraph |
| neojson | [Upstream LICENSE](https://github.com/fox1245/neojson/blob/main/LICENSE) | MIT, Copyright (c) 2026 fox1245 | JSON DOM implementation linked into NeoGraph |
| neomcp | [Upstream LICENSE](https://github.com/fox1245/neomcp/blob/v0.4.0/LICENSE), [NOTICE](https://github.com/fox1245/neomcp/blob/v0.4.0/NOTICE) | MIT, Copyright (c) 2026 fox1245 (includes MCP specification & ext-tasks derived schemas under MIT / Apache 2.0) | MCP protocol implementation wired into `neograph::mcp*` targets |
| RE2 | [Upstream LICENSE](https://github.com/google/re2/blob/2025-11-05/LICENSE) | BSD 3-Clause | Linear-time regular expression matcher linked via `neomcp::schema` |
| Abseil C++ | [Upstream LICENSE](https://github.com/abseil/abseil-cpp/blob/20260817.0/LICENSE) | Apache 2.0 | Base C++ libraries reached by RE2 via `neomcp::schema` |
| yyjson | [`deps/yyjson/LICENSE`](deps/yyjson/LICENSE) | MIT | Vendored C implementation used by SchemaProvider (`YYJSON_ROOT`) and canonical-JSON test oracle |
| standalone Asio | [`COPYING`](deps/asio/COPYING), [`LICENSE_1_0.txt`](deps/asio/LICENSE_1_0.txt) | Boost Software License 1.0 | Vendored headers for the engine and SDK coroutine / network runtime |
| cpp-httplib | [Upstream LICENSE](https://github.com/yhirose/cpp-httplib/blob/master/LICENSE); `deps/httplib.h` | MIT | Vendored headers for NeoGraph HTTP transports; both upstream and vendored-header copyright notices are retained |
| moodycamel::ConcurrentQueue | [`deps/concurrentqueue.h`](deps/concurrentqueue.h) | BSD 2-Clause, also offered under Boost 1.0 | Vendored queue; BSD notice reproduced in the full notices |
| WAMR 2.4.6 | [Runtime license](deps/wamr/LICENSE) | Apache-2.0 WITH LLVM-exception | Optional WASM node interpreter |
| QuickJS | [`deps/quickjs/LICENSE`](deps/quickjs/LICENSE), source-file headers | MIT | Vendored engine for the optional JavaScript Program control runtime; includes per-file attributions |
| Unicode data | [Unicode License V3](https://www.unicode.org/license.txt) | Unicode-3.0 | Generated Unicode tables in QuickJS |
| Zstandard (zstd) | [`deps/zstd/LICENSE`](deps/zstd/LICENSE); `deps/zstd/lib/dictBuilder/divsufsort.c` | BSD 3-Clause, also offered under GPL 2.0 (`divsufsort` MIT) | Vendored C library for optional Program binary record compression (BSD selected; dictionary builder linked only by tests); notices reproduced in Section 23 of the full notices |
| pybind11 | [Upstream LICENSE](https://github.com/pybind/pybind11/blob/v3.1.0/LICENSE) | BSD 3-Clause | Header code compiled into the Python extension; release Python build dependency pinned to 3.1.0, matching the direct-CMake fallback; selected headers in rebuilt artifacts must be verified |
| SHA-Intrinsics adaptation | [Pinned source notice](https://github.com/noloader/SHA-Intrinsics/blob/d03795497f3e4576083fc2cd8fe0b924f24d0bb2/sha256-x86.c) | Public domain | SHA intrinsic register layout in `src/core/sha256.cpp`; attribution to Jeffrey Walton, Intel and Sean Gulley / miTLS |
| cppdotenv | [`deps/cppdotenv/LICENSE`](deps/cppdotenv/LICENSE) | MIT | Vendored example `.env` reader |
| Clay | License at the end of [`deps/clay.h`](deps/clay.h) | zlib | Vendored optional example UI and `deps/clay_renderer_raylib.c` glue |
| raylib | [Upstream LICENSE](https://github.com/raysan5/raylib/blob/5.5/LICENSE) | zlib | Fetched for the optional Clay example, not a wheel build dependency |

The pybind11 3.1.0 license was checked against the primary tagged upstream
text. The previously inspected Linux candidates did not expose their selected
header version; the release pin is not proof of those past builds. Qualify
the final rebuilt wheels using their actual selected header distribution.

## External libraries and repaired wheels

Source builds resolve these libraries from the build environment. Wheel
repair tools can copy their shared libraries, and additional transitive
libraries, into the wheel. A library installed through the operating system,
vcpkg or Homebrew can therefore become a bundled wheel component. Dynamic
linking alone does not determine whether it is distributed.

| Component | Upstream license | License | Use |
|---|---|---|---|
| curl / libcurl | [curl 8.22.0 COPYING](https://github.com/curl/curl/blob/curl-8_22_0/COPYING) | curl license | SchemaProvider HTTP transport, neograph::mcp Streamable HTTP client, and optional NeoGraph HTTP/2 pool |
| nghttp2 | [COPYING](https://github.com/nghttp2/nghttp2/blob/master/COPYING) | MIT | HTTP/2 support in libcurl |
| OpenSSL 3 | [LICENSE.txt](https://github.com/openssl/openssl/blob/openssl-3.5/LICENSE.txt) | Apache 2.0 | SDK cryptography, TLS in libcurl and NeoGraph transports |
| PostgreSQL / libpq | [COPYRIGHT](https://github.com/postgres/postgres/blob/REL_17_STABLE/COPYRIGHT) | PostgreSQL license | `neograph::postgres` checkpoint storage |
| SQLite | [Public-domain dedication](https://www.sqlite.org/copyright.html) | Public domain | `neograph::sqlite` checkpoint storage and durable Program state |
| zlib | [LICENSE](https://github.com/madler/zlib/blob/v1.3.1/LICENSE) | zlib | Compression support selected by external library builds |

The Linux wheel configuration builds curl 8.22.0 with OpenSSL, system
nghttp2 and zlib, and builds SQLite 3.54.1 from the pinned upstream
amalgamation (`cmake/sqlite-amalgamation.json`). Windows resolves dependencies through vcpkg; macOS uses
Homebrew. Package versions and transitive libraries vary across those
platforms. The tables identify the declared components, not a complete
inventory of every repaired wheel. Keep the actual artifact's dependency
inventory with the release and include the license notices for any additional
libraries it contains.

## Platform-resolved transitive libraries

The full notices also reproduce package copyright metadata for the following
libraries observed in a Linux qualification build. These entries apply when
a distribution contains the library. They do not assert that every wheel
contains it, or that another platform uses the same package version.

| Component | Upstream | Library license / included notices |
|---|---|---|
| MIT Kerberos (`krb5`, `k5crypto`, `krb5support`, GSSAPI) | [MIT Kerberos](https://web.mit.edu/kerberos/) | BSD-style and per-file permissive notices |
| Cyrus SASL | [Cyrus SASL](https://www.cyrusimap.org/sasl/) | BSD-style with Carnegie Mellon attribution and per-file notices |
| OpenLDAP (`ldap`, `lber`) | [OpenLDAP](https://www.openldap.org/) | OpenLDAP Public License 2.8 and per-file notices |
| GnuTLS | [GnuTLS](https://www.gnutls.org/) | LGPL 2.1-or-later library; transitive dependencies have separate terms |
| libidn2 | [GNU Libidn](https://www.gnu.org/software/libidn/) | LGPL 3-or-later or GPL 2-or-later library; Unicode data notice |
| libssh | [libssh](https://www.libssh.org/) | LGPL 2.1-or-later with OpenSSL exception; some files LGPL 2.1 or permissive |
| Nettle / Hogweed | [Nettle](https://www.lysator.liu.se/~nisse/nettle/) | LGPL 3-or-later or GPL 2-or-later; per-file permissive notices |
| libtasn1 | [GNU Libtasn1](https://www.gnu.org/software/libtasn1/) | LGPL 2.1-or-later library |
| p11-kit | [p11-kit](https://p11-glue.github.io/p11-glue/p11-kit.html) | BSD 3-Clause, ISC and per-file notices |
| keyutils | [keyutils](https://git.kernel.org/pub/scm/linux/kernel/git/dhowells/keyutils.git/) | LGPL 2-or-later library |
| libffi | [libffi](https://github.com/libffi/libffi) | MIT / Expat library and per-file notices |

Section 19 of the full notices records the inspected Ubuntu package versions
and preserves their file-specific copyright and license declarations.
Package source metadata also describes tools, tests and documentation;
those declarations retain their original file scope and do not relicense
unrelated NeoGraph code. Use the applicable notices from the exact package
when a different build supplies these libraries.

## Artifact-observed AlmaLinux library closure

The inspected Linux release-candidate wheels contain the following AlmaLinux
RPM library versions on both x86_64 and aarch64. Section 21 of the full
notices supplements the Ubuntu material with legal documents from matching
AlmaLinux source RPMs, checked against repository primary-metadata SHA-256
values. It also retains applicable downstream file notices. The hosted build log of run 37459723655 shows `openssl 3.5.8-1.el9_8`,
`libpq 13.23-3.el9_8`, `libnghttp2 1.43.0-6.el9_8.2` and `sqlite 3.34.1-11.el9_8`,
consistent with this table; the other rows were already installed in the build image,
so their versions are not in the log. Since 0.14.1 the `manylinux_2_34` images are
pinned by digest in `pyproject.toml` (the images that built 0.14.0); packages that
`before-all` installs with `dnf` still come from the current AlmaLinux 9
repositories. libcurl (`cmake/wheel-curl.sh`) has always been built from source by
`before-all`, and current Linux wheel builds also build SQLite 3.54.1 from the pinned
upstream amalgamation (`cmake/sqlite-amalgamation.json`, via
`cmake/build-wheel-sqlite.sh`) instead of installing `sqlite-devel`. The table below records the historical AlmaLinux RPM baseline (including `sqlite-libs 3.34.1-11.el9_8` from 0.14.x/0.15.1); the source-built SQLite 3.54.1 input sits immediately below it. The table does not describe the macOS or Windows closure
(see the two sections below).

| Observed binary RPM | Matching AlmaLinux source RPM | Library scope / notices |
|---|---|---|
| `cyrus-sasl-lib 2.1.27-22.el9` | [cyrus-sasl-2.1.27-22.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/cyrus-sasl-2.1.27-22.el9.src.rpm) | `libsasl2`; CMU permission/acknowledgment and library-file notices, including RSA MD5 |
| `keyutils-libs 1.6.3-1.el9` | [keyutils-1.6.3-1.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/keyutils-1.6.3-1.el9.src.rpm) | `keyutils.c`/`.h`: LGPL 2-or-later; LGPL 2.1 selected under the later-version grant, retaining original attribution and full source license |
| `krb5-libs 1.21.1-10.el9_8` | [krb5-1.21.1-10.el9_8.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/krb5-1.21.1-10.el9_8.src.rpm) | Kerberos/GSSAPI libraries; complete upstream `NOTICE` and downstream SELinux support-file BSD notice |
| `libcom_err 1.46.5-8.el9` | [e2fsprogs-1.46.5-8.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/e2fsprogs-1.46.5-8.el9.src.rpm) | `lib/et` error-description library: MIT-style SIPB permission; `com_right.c` BSD 3-Clause. The package's GPL utilities are not this library |
| `libevent 2.1.13-1.el9_8` | [libevent-2.1.13-1.el9_8.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/libevent-2.1.13-1.el9_8.src.rpm) | Full `LICENSE`, BSD/ISC/library-file attributions; platform-conditional source notices retain their original scopes |
| `libnghttp2 1.43.0-6.el9_8.2` | [nghttp2-1.43.0-6.el9_8.2.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/nghttp2-1.43.0-6.el9_8.2.src.rpm) | MIT; full `COPYING` and downstream 2023 rate-limit source notices |
| `libpq 13.23-3.el9_8` | [libpq-13.23-3.el9_8.src.rpm](https://repo.almalinux.org/vault/9.8/AppStream/Source/Packages/libpq-13.23-3.el9_8.src.rpm) | PostgreSQL 13.23 client library; full `COPYRIGHT`, conditional port/common permissions and downstream Damien Miller `timingsafe_bcmp` notice |
| `libselinux 3.6-3.el9` | [libselinux-3.6-3.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/libselinux-3.6-3.el9.src.rpm) | Public-domain library `LICENSE`; the package replaces upstream SHA-1 with WaterJuice/Tom St Denis public-domain SHA-256 code |
| `libxcrypt 4.4.18-3.el9` | [libxcrypt-4.4.18-3.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/libxcrypt-4.4.18-3.el9.src.rpm) | `libcrypt`: overall LGPL 2.1-or-later; full `LICENSING`, `COPYING.LIB` and BSD/public-domain library-file notices |
| `openldap 2.6.8-4.el9` | [openldap-2.6.8-4.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/openldap-2.6.8-4.el9.src.rpm) | `ldap`/`lber` and library support code; full `COPYRIGHT`, OpenLDAP Public License 2.8 and file-specific 2.0.1/permissive notices |
| `openssl-libs 3.5.8-2.el9_8` | [openssl-3.5.8-2.el9_8.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/openssl-3.5.8-2.el9_8.src.rpm) | SSL/Crypto: full Apache 2.0 `LICENSE.txt`; the inspected source tarball/SRPM has no upstream `NOTICE`/`NOTICE.txt` |
| `pcre2 10.40-6.el9` | [pcre2-10.40-6.el9.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/pcre2-10.40-6.el9.src.rpm) | Full PCRE2 BSD `LICENCE`, JIT attribution and generated Unicode **14.0.0** table-header/data notices |
| `sqlite-libs 3.34.1-11.el9_8` (0.14.0–0.15.1 historical RPM; replaced by source-built SQLite 3.54.1 below) | [sqlite-3.34.1-11.el9_8.src.rpm](https://repo.almalinux.org/vault/9.8/BaseOS/Source/Packages/sqlite-3.34.1-11.el9_8.src.rpm) | SQLite 3.34.1 core amalgamation's public-domain dedication |

### Source-built Linux wheel SQLite

| Source component | Pinned upstream archive | License / notices |
|---|---|---|
| `sqlite 3.54.1` (`cmake/sqlite-amalgamation.json`, built by `cmake/build-wheel-sqlite.sh`) | [sqlite-amalgamation-3540100.zip](https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip) | SQLite 3.54.1 core amalgamation public-domain dedication (`THIRD_PARTY_LICENSES` Sections 13 and 21) |

PCRE2's `src/pcre2_ucd.c` and the inspected binary identify Unicode 14.0.0.
Section 21 preserves the actual [Unicode 14.0.0 data attribution](https://www.unicode.org/Public/14.0.0/ucd/ReadMe.txt)
and the historical Unicode Data Files and Software permission notice as
published in [Unicode's ICU 70.1 legal document](https://github.com/unicode-org/icu/blob/release-70-1/icu4c/LICENSE),
without changing its copyright year. This is not an assertion that an ICU
library is bundled, or that QuickJS uses Unicode 14.0.0. Section 7 separately
retains the current Unicode License V3.

The inspected Linux wheels do **not** bundle libpsl/Public Suffix List data,
GnuTLS, libidn2, libssh, Nettle/Hogweed, libtasn1, p11-kit or libffi.
Their previously retained notices remain conditional, not evidence that those
components are present. System zlib, glibc, libstdc++ and libgcc are loader
prerequisites in these Linux wheels, not repaired wheel payload libraries.

Source RPM links and legal notices are not a source-delivery compliance
claim. The LGPL libraries still require the applicable complete patched
source/build/repair delivery and a demonstrated replacement or relinking
arrangement. For libxcrypt's GOST files, the complete BSD 2-Clause permission
was recovered from [Alexey Degtyarev's original project at a historical commit](https://github.com/adegtyarev/streebog/blob/62e2120042fae0bb19381a8acb1b8dc425b761f7/LICENSE).
Section 21 retains that verbatim grant, the matching original copyright,
libxcrypt's `LICENSING` declaration and the adapted files' own notices.
The original implementation was compared with the matching libxcrypt source;
this does not substitute for the complete patched library/source delivery.

Matching library-only preferred source and recipient instructions are included
in [the source asset](deps/redistribution/neograph-0.13.0-linux-lgpl-library-only-source.tar.gz)
and in the sdist at that same path. Its SHA-256 is
`13fb825d7aa46b35c49d2f4dd511298dbc530a30d88dfa27e5fcef0663e6b0c3`.
Extract `RECIPIENT-INSTRUCTIONS.txt` for the native build, patched-library
replacement and LGPL 2.1 modification/reverse-engineering rights. The archive
contains actual library inputs, not the unrelated unknown-grant upstream tests.
Its old-cohort repair mapping must be checked against each final release wheel;
the release must also attach this exact source asset beside its Linux binaries.
NeoGraph 0.16.0 ships this asset unchanged: its name and digest are those
published with 0.13.0. The Linux wheel gate replaces the bundled libraries
from it and runs the installed-wheel tests, and the bundled LGPL libraries
of the 0.16.0 wheels are compared with the 0.15.1 wheels before publication.
For the x86_64 CPython 3.12 wheel built from the pinned image before switching Linux SQLite from system `sqlite-libs` (`3.34.1-11.el9_8`) to source-built SQLite `3.54.1`, all nineteen bundled libraries, including the LGPL `keyutils-libs` and `libxcrypt`, were byte-identical to the 0.15.1 wheel's; the source-built SQLite change replaces only `libsqlite3.so.0` (public domain) and leaves the bundled LGPL `keyutils-libs` and `libxcrypt` libraries and source archive unchanged.
The CPython 3.12 macOS 14 arm64 and Windows AMD64 wheels were compared the
same way: all twenty-two dylibs in `neograph_engine/.dylibs` and all ten DLLs
in `neograph_engine.libs` are byte-identical to the 0.15.1 wheels', so what this
file says of the macOS and Windows closures for 0.15.1 still holds.

## LLVM 20.1.8 macOS runtime notices

The macOS route selects LLVM 20.1.8 **runtime dylibs** for the macOS floor (15.0 from the release after 0.16.0, 14.0 before).
Using a compiler alone would not imply distributing its runtime libraries;
copying these dylibs does. Section 22 reproduces each exact runtime-project
license in full, including the LLVM exceptions and legacy NCSA/MIT notices.

| Runtime | Matching upstream legal document | License / scope |
|---|---|---|
| libc++ 20.1.8 | [libcxx/LICENSE.TXT](https://github.com/llvm/llvm-project/blob/llvmorg-20.1.8/libcxx/LICENSE.TXT), [CREDITS.TXT](https://github.com/llvm/llvm-project/blob/llvmorg-20.1.8/libcxx/CREDITS.TXT) | Apache 2.0 with LLVM exceptions; preserved legacy NCSA/MIT notices and contributor attribution |
| libc++abi 20.1.8 | [libcxxabi/LICENSE.TXT](https://github.com/llvm/llvm-project/blob/llvmorg-20.1.8/libcxxabi/LICENSE.TXT), [CREDITS.TXT](https://github.com/llvm/llvm-project/blob/llvmorg-20.1.8/libcxxabi/CREDITS.TXT) | Apache 2.0 with LLVM exceptions; preserved legacy NCSA/MIT notices and contributor attribution |
| libunwind 20.1.8 | [libunwind/LICENSE.TXT](https://github.com/llvm/llvm-project/blob/llvmorg-20.1.8/libunwind/LICENSE.TXT) | Apache 2.0 with LLVM exceptions; preserved legacy NCSA/MIT notices |

The inspected macOS wheel of run 37459723655 copied `libunwind`, `libc++` and
`libc++abi` from Homebrew `llvm@20` 20.1.8, as selected. Before publication, verify
the runtime versions, copied dylibs, all other transitive components and
applicable file-specific notices in each final macOS and Windows artifact. Regenerated
Linux artifacts and the sdist must also contain the corrected notices.
Notice presence alone is not qualification or a license-compliance opinion.

## Artifact-observed macOS closure (Homebrew)

From the release after 0.16.0, the macOS wheel and the macOS portable archive no
longer link Homebrew's curl formula. `cmake/build-wheel-macos.sh` builds the curl release
pinned in `cmake/wheel-curl.sh` (the one the Linux wheel builds) against Homebrew's
`openssl@3` and `libnghttp2`, without Brotli, zstd, libssh2, libpsl, IDN, LDAP or
GSSAPI. The macOS wheels build on macOS 15 with a macOS 15.0 floor. The macOS 15 arm64
wheel built by the hosted Wheels run 42336528667 was inspected: `neograph_engine/.dylibs`
holds the libraries below. `libcurl.4.dylib` links `libssl.3` and `libcrypto.3`
(`openssl@3`); Homebrew's `libpq` on that runner links `libssl.4` and `libcrypto.4`
(Homebrew `openssl`, OpenSSL 4), so both OpenSSL 3 and OpenSSL 4 are copied. Homebrew
formula versions float with the runner image, so a later build can differ and must be
inspected again.

| Component / observed version | Matching upstream legal document | License / scope |
|---|---|---|
| curl 8.22.0 (source-built, `cmake/wheel-curl.sh`) | Section 9 of the full notices | curl license; the exact 8.22.0 notice text was not re-verified |
| OpenSSL 3.5.9 (`openssl@3`, linked by curl) | Section 11 of the full notices | Apache 2.0; copied as `libssl.3` and `libcrypto.3`; the exact 3.5.9 notice text was not re-verified |
| OpenSSL 4.1.0 (Homebrew `openssl`, linked by `libpq`) | Section 11 of the full notices | Apache 2.0; copied as `libssl.4` and `libcrypto.4`; the exact 4.1.0 notice text was not re-verified |
| nghttp2 1.71.0 (`libnghttp2`) | Section 10 of the full notices | MIT |
| MIT Kerberos 1.22.2 (`krb5`) | Sections 19 and 21 of the full notices (other versions) | BSD-style and per-file notices; Homebrew's `libpq` links Homebrew's `krb5` for GSSAPI, which was copied (`libkrb5`, `libgssapi_krb5`, `libk5crypto`, `libkrb5support`, `libcom_err`) |
| libpq 18.6 | Section 12 of the full notices | PostgreSQL license; the exact 18.6 copyright text was not re-verified |
| SQLite 3.54.1 | Section 13 of the full notices | public domain |
| LLVM 20.1.8 runtimes (`llvm@20`) | Section 22 of the full notices | libc++, libc++abi, libunwind: see the LLVM section above |

Releases up to and including 0.16.0 linked Homebrew's curl formula; their macOS
wheels also bundled Brotli 1.2.0, nghttp3 1.18.0, ngtcp2 1.25.0, libpsl 0.23.3
(with the Public Suffix List data), libssh2 1.11.1 and Zstandard 1.5.7, as observed
in the Wheels run 37459723655 for commit `79c21e1`. Section 20 of the full notices
keeps the legal texts of that closure for those releases. Do not include system
libraries in a bundled inventory merely because they appear in package metadata.

Before publication, inspect each repaired wheel and portable archive on all
four platform rows, including static incorporation (the macOS wheel of run
40192544754, the Windows wheel of run 37459723655 and the Linux wheels have been
inspected; the portable archives have not). Record actual versions,
formula/port/package revisions, source checksums, patches and copied libraries;
retain matching notices for any version not represented here.

The libpsl 0.23.3 in the macOS wheels of releases 0.13.1 through 0.16.0
carries the Public Suffix List (MPL 2.0) as built-in data. The list digest
that the bundled library reports (SHA-1
`ecd73e513368ee32a1d0c8b3efac6c838fa02540`) equals the SHA-1 of the unmodified
`list/public_suffix_list.dat` in the
[libpsl 0.23.3 release archive](https://github.com/rockdaboot/libpsl/releases/download/0.23.3/libpsl-0.23.3.tar.gz)
(SHA-256 `93941f85a1e7bd593fa94f299233cb5dfc91cd144fd9a78a6ceb75001c5b03be`),
which is the Source Code Form of that data (MPL 2.0 section 3.2). Later wheels
build curl without libpsl; before a publication, confirm that no macOS wheel
contains `libpsl`.
The pinned public source above is not proof that an uninspected binary uses it.

## Artifact-observed Windows closure (vcpkg)

The Windows AMD64 wheels built by the same hosted run were inspected: the version
resources of every DLL in `neograph_engine.libs`, identical across CPython 3.10-3.14
(CPython 3.9 adds only delvewheel's load-order file). The ports come from a vcpkg
checkout at the manifest's `builtin-baseline`
(`5f1f266e969f8f5663e8ccca6249193c48531326`).

| DLL (observed version) | Component | License / notices |
|---|---|---|
| `libssl`, `libcrypto` 3.6.5 | OpenSSL | Apache 2.0; Section 11 of the full notices; the exact 3.6.5 text was not re-verified |
| `libcurl` 8.22.0 | curl | Section 9 of the full notices; the exact 8.22.0 text was not re-verified |
| `libpq` 18.4 | PostgreSQL client library | PostgreSQL license; Section 12 of the full notices |
| `nghttp2` 1.70.0 | nghttp2 | MIT; Section 10 of the full notices |
| `sqlite3` 3.53.4 | SQLite | public domain; Section 13 of the full notices |
| `z` 1.3.2 | zlib | zlib license; see the zlib notice in the full notices |
| `msvcp140`, `msvcp140_1`, `msvcp140_atomic_wait` 14.51.36260.0 | Microsoft Visual C++ runtime (Microsoft Visual Studio, Microsoft Corporation) | Distributable Code terms of the Visual Studio license used for the build; redistributed unmodified, see below |

Microsoft's published list ([Visual Studio 2026 redistribution](https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution))
allows licensed Visual Studio users to distribute, with their program, the files under
`VC\redist` in unmodified form and subject to the Visual Studio license terms; it
excludes the `debug_nonredist` folders and pre-release components. The wheel build keeps
the three Microsoft DLLs unmodified: `--no-mangle` in `pyproject.toml` stops delvewheel
from renaming their imports, and each file keeps its valid Microsoft Authenticode
signature (checked with `Get-AuthenticodeSignature` on a locally built wheel; the files of
a published artifact must be checked the same way). Mangling them would edit
`msvcp140_1` and `msvcp140_atomic_wait` and strip their signatures, which an earlier build
of this release did; version 0.12.1 shipped only `msvcp140`, mangled by name but unmodified.
The license terms of the Visual Studio edition used for the build govern; this is a
description of the artifact, not a legal opinion.

The exact-version notice texts for the other ports above have not been added to the
full notices; this table records what the artifact contains, not a license-compliance
opinion. The vcpkg `copyright` file of each installed port is the matching legal source
for the versions above.

## Redistribution requirements

Preserve the copyright notices, permission notices and disclaimers in the
full notices and upstream sources. BSD-licensed binary distributions must
reproduce their notices in accompanying materials. Include the Apache 2.0
license and any applicable upstream `NOTICE` attributions when distributing
OpenSSL 3; mark modified source files as required by that license. The curl
and BSD licenses restrict use of upstream names for promotion or endorsement.
The zlib licenses require altered source versions to be marked and prohibit
misrepresenting their origin. Consult the complete license texts for the
conditions that apply to each component.

Distributing LGPL libraries also requires the source and linking arrangements
specified by the applicable LGPL version. Provide matching library source,
package patches and build material through a permitted distribution method.
Allow replacement or relinking of the LGPL portions and reverse engineering
for debugging their modifications as required by the license. A notice alone
does not satisfy those conditions. The full notices include LGPL 2.0, 2.1,
3.0 and GPL 2.0 / 3.0; LGPL 3.0 incorporates GPL 3.0 terms.

The public Ubuntu source-package pages below provide the original source,
package patches/build rules and `.dsc` checksums for Section 19's recorded
versions. They are matching-package source locations, not a claim that
release-matrix artifacts contain these Ubuntu binaries or that NeoGraph has
completed a license-compliant source distribution.

| Section 19 component | Matching public package source |
|---|---|
| GnuTLS | [gnutls28 3.8.3-1.1ubuntu3.6](https://launchpad.net/ubuntu/+source/gnutls28/3.8.3-1.1ubuntu3.6) |
| libidn2 | [2.3.7-2build1.1](https://launchpad.net/ubuntu/+source/libidn2/2.3.7-2build1.1) |
| libssh | [0.10.6-2ubuntu0.5](https://launchpad.net/ubuntu/+source/libssh/0.10.6-2ubuntu0.5) |
| Nettle / Hogweed | [nettle 3.9.1-2.2build1.1](https://launchpad.net/ubuntu/+source/nettle/3.9.1-2.2build1.1) |
| libtasn1 | [libtasn1-6 4.19.0-3ubuntu0.24.04.2](https://launchpad.net/ubuntu/+source/libtasn1-6/4.19.0-3ubuntu0.24.04.2) |
| keyutils | [1.6.3-3build1](https://launchpad.net/ubuntu/+source/keyutils/1.6.3-3build1) |

For any bundled LGPL library, CI artifact inspection must establish the
applicable version and license alternative, the matching patched source/build
material, and whether users can actually replace the shared library or relink
the combined work. A renamed repair-tool library is not by itself proof of a
suitable shared-library mechanism. Static linkage can require application
object files or Corresponding Application Code and relinking instructions;
LGPL 3.0 can also require Installation Information. Do not prohibit reverse
engineering for debugging library modifications. Fulfill the applicable
source delivery conditions, not merely point to an upstream home page.
If a GPL-only component (for example an XZ package script) is distributed,
provide its complete corresponding source, modifications and build/install
scripts through a method allowed by the applicable GPL. Those file-scoped
terms do not turn liblzma's 0BSD license or zstd's selected BSD alternative
into GPL-only terms. Source availability and relinking remain publication
gates until the actual artifacts and the distribution arrangements are verified.

GoogleTest is fetched for test builds and is not selected by the wheel build.
Optional gRPC / Protobuf integrations are also disabled in that configuration.
Distributions that include those components must include their upstream
licenses and any notices required by their transitive dependencies.
