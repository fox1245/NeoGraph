#!/usr/bin/env bash
set -euo pipefail

# LLVM 20.1.8 has stable C++20 stop-token support. Keep its headers and runtime
# together; the wheel repair checks every copied dylib against the deployment
# target rather than retagging a newer-runtime dependency.
brew install llvm@20 libpq sqlite libnghttp2

: "${CXX:?The macOS build must select llvm@20 clang++}"
: "${CXXFLAGS:?The macOS build must select the matching libc++ headers}"
: "${LDFLAGS:?The macOS build must select the matching libc++ runtime}"
: "${MACOSX_DEPLOYMENT_TARGET:?The macOS build must set MACOSX_DEPLOYMENT_TARGET (the wheel floor)}"

# Probe the actual selected standard library, not just the compiler version.
# Use the same flags as CMake's wheel/native-archive builds, including arm64.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/stop-token.cpp" <<'CPP'
#include <exception>
#include <stop_token>
#include <thread>

#if !defined(_LIBCPP_VERSION) || _LIBCPP_VERSION < 200000 || _LIBCPP_VERSION >= 210000
#error "The macOS release build requires LLVM 20 libc++ headers"
#endif
#if !defined(__cpp_lib_jthread) || __cpp_lib_jthread < 201911L
#error "The selected libc++ does not provide stable C++20 stop-token support"
#endif

int main() {
    std::stop_source source;
    std::stop_token token = source.get_token();
    int callbacks = 0;
    std::stop_callback callback(token, [&] { ++callbacks; });
    if (!token.stop_possible() || token.stop_requested()) return 1;
    if (!source.request_stop() || !token.stop_requested() || callbacks != 1) return 2;
    if (source.request_stop() || callbacks != 1) return 3;
    std::jthread thread([](std::stop_token worker_token) {
        if (!worker_token.stop_possible()) std::terminate();
    });
    thread.join();
    return 0;
}
CPP
read -r -a cxx_flags <<< "$CXXFLAGS"
read -r -a link_flags <<< "$LDFLAGS"
"$CXX" --version
"$CXX" -std=c++20 -arch arm64 -mmacosx-version-min="$MACOSX_DEPLOYMENT_TARGET" \
    "${cxx_flags[@]}" "$work/stop-token.cpp" "${link_flags[@]}" \
    -o "$work/stop-token"
# A successful new-header probe against Apple's old dylib is not sufficient.
python3 - "$work/stop-token" <<'PY'
import subprocess
import sys

links = subprocess.check_output(["otool", "-L", sys.argv[1]], text=True)
print(links, end="")
runtimes = [line.strip().split()[0] for line in links.splitlines()[1:]
            if "libc++.1.dylib" in line]
if len(runtimes) != 1 or runtimes[0].startswith(("/usr/lib/", "/System/")):
    raise SystemExit("The stop-token probe must link Homebrew LLVM's libc++ runtime")
PY
"$work/stop-token"
echo "LLVM 20 libc++ stop-token compile, link and execution probe passed (arm64, macOS ${MACOSX_DEPLOYMENT_TARGET} target)"

# The published binaries bundle the curl of cmake/wheel-curl.sh, built here against
# Homebrew's OpenSSL and nghttp2, rather than Homebrew's curl formula, which pulls in
# libraries NeoGraph does not use (content-encoding decoders, SSH, QUIC, Kerberos).
source "$(dirname "${BASH_SOURCE[0]}")/wheel-curl.sh"
prefix=${NEOGRAPH_WHEEL_DEPS:-$HOME/neograph-wheel-deps}
# Derive OpenSSL from the installed libpq bottle instead of hardcoding a formula
# version, so curl and libpq never pull two OpenSSL major versions into the wheel.
script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
libpq_dylib="$(brew --prefix libpq)/lib/libpq.dylib"
openssl_prefix="$(python3 "$script_dir/macos_wheel_openssl.py" resolve-libpq "$libpq_dylib")"
echo "Derived OpenSSL prefix from libpq ($libpq_dylib): $openssl_prefix"
mkdir -p "$prefix"
if [ -e "$prefix/openssl" ] && [ ! -L "$prefix/openssl" ]; then
    echo "ERROR: $prefix/openssl exists and is not a symlink" >&2
    exit 1
fi
ln -sfn "$openssl_prefix" "$prefix/openssl"
curl_work=$(mktemp -d)
trap 'rm -rf "$work" "$curl_work"' EXIT
curl --fail --location \
    "https://curl.se/download/curl-${wheel_curl_version}.tar.xz" \
    --output "$curl_work/curl.tar.xz"
printf '%s  %s\n' "$wheel_curl_sha256" "$curl_work/curl.tar.xz" | shasum -a 256 --check --strict
tar -xf "$curl_work/curl.tar.xz" -C "$curl_work"
(
    cd "$curl_work/curl-${wheel_curl_version}"
    # curl is C: Apple clang with the release deployment target, not the LLVM 20
    # C++ runtime flags of the NeoGraph build.
    env -u CXX -u CXXFLAGS -u LDFLAGS CC=clang CFLAGS="-arch arm64 -mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET" \
        PKG_CONFIG_PATH="$openssl_prefix/lib/pkgconfig:$(brew --prefix libnghttp2)/lib/pkgconfig" \
        ./configure --prefix="$prefix" --libdir="$prefix/lib" \
        --with-openssl="$openssl_prefix" \
        "${wheel_curl_configure_args[@]/--with-nghttp2/--with-nghttp2=$(brew --prefix libnghttp2)}"
    make -j3
    make install
)
"$prefix/bin/curl-config" --version
wheel_curl_check_features "$prefix"
python3 "$script_dir/macos_wheel_openssl.py" verify-match "$libpq_dylib" "$prefix/lib/libcurl.dylib"
