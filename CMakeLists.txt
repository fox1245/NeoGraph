cmake_minimum_required(VERSION 3.20)

# Keep the C++ package and Python distribution versions in sync.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pyproject.toml" _NG_PYPROJECT)
string(REGEX MATCH "version[ \t]*=[ \t]*\"([0-9]+\\.[0-9]+\\.[0-9]+)\""
       _NG_VER_MATCH "${_NG_PYPROJECT}")
if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR
        "NeoGraph: failed to parse version from pyproject.toml. "
        "Expected `version = \"X.Y.Z\"` in the [project] table.")
endif()
set(NEOGRAPH_VERSION "${CMAKE_MATCH_1}")
unset(_NG_PYPROJECT)
unset(_NG_VER_MATCH)
project(NeoGraph VERSION ${NEOGRAPH_VERSION} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# MSVC: treat source files as UTF-8, and lift COFF's default object section
# limit (C1128) for every target. src/program/runtime.cpp and
# tests/test_program_runtime.cpp exceed it, other template-heavy units come
# near it, and /fsanitize=address /Zi adds sections. Set for the directory,
# so the library, tests, Python wheels and installed-package builds take it.
if(MSVC)
    add_compile_options(/utf-8 /bigobj)
    if(CMAKE_GENERATOR MATCHES "^Visual Studio")
        add_compile_options(/MP)
    endif()
endif()

# Hardening complements release optimization; sanitizer builds provide their own
# instrumentation and skip these flags.
option(NEOGRAPH_ENABLE_HARDENING "Hardening flags in Release builds (canaries, FORTIFY, CFI)" ON)
option(NEOGRAPH_ENABLE_SHA256_ACCELERATION "Use runtime-gated SHA-256 CPU acceleration" ON)
option(NEOGRAPH_ENABLE_NATIVE_OPTIMIZATION
       "Use host-specific instruction tuning in optimized configurations (non-portable)"
       OFF)
option(NEOGRAPH_WARN_ON_UNOPTIMIZED_SINGLE_CONFIG
       "Warn when a single-config generator omits CMAKE_BUILD_TYPE"
       ON)
if(NEOGRAPH_WARN_ON_UNOPTIMIZED_SINGLE_CONFIG
   AND NOT CMAKE_CONFIGURATION_TYPES
   AND NOT CMAKE_BUILD_TYPE)
    message(WARNING
        "NeoGraph: CMAKE_BUILD_TYPE is empty; single-config builds will not add "
        "Release optimization flags. Use -DCMAKE_BUILD_TYPE=Release for performance.")
endif()
if(NEOGRAPH_ENABLE_NATIVE_OPTIMIZATION)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang"
       AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(
            $<$<CONFIG:Release>:-march=native>
            $<$<CONFIG:Release>:-mtune=native>
            $<$<CONFIG:RelWithDebInfo>:-march=native>
            $<$<CONFIG:RelWithDebInfo>:-mtune=native>
            $<$<CONFIG:MinSizeRel>:-march=native>
            $<$<CONFIG:MinSizeRel>:-mtune=native>
        )
        message(STATUS
                "NeoGraph native optimization: enabled "
                "(-march=native -mtune=native).")
    else()
        message(WARNING
            "NEOGRAPH_ENABLE_NATIVE_OPTIMIZATION requested, but this compiler pair "
            "does not support GNU/Clang native tuning flags; ignoring.")
    endif()
endif()
if(NEOGRAPH_ENABLE_HARDENING
   AND NOT CMAKE_CXX_FLAGS MATCHES "fsanitize="
   AND NOT MSVC)
    set(_NEOGRAPH_HARDEN_FLAGS
        # libstdc++ debug assertions: catches std::vector OOB, iterator
        # invalidation, dereferencing end(), uninitialized optional, …
        # Always on (Debug + Release). Triggers a clean abort with a
        # diagnostic instead of silently corrupting memory.
        -D_GLIBCXX_ASSERTIONS
        # Stack canary on every function with a stack-allocated buffer.
        # Catches buffer overflows that would otherwise smash the
        # return address — the canary check fires before ret.
        -fstack-protector-strong
    )
    # Control-flow integrity (CET-IBT on amd64 + Linux). Apple Silicon
    # uses arm64e PAC instead — different toolchain knob; skip the
    # flag there. Reject the flag on Windows (MSVC) and on any non-
    # x86_64 host. CMAKE_SYSTEM_PROCESSOR matches "x86_64" / "AMD64".
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND (CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
            OR CMAKE_SYSTEM_PROCESSOR STREQUAL "AMD64"))
        list(APPEND _NEOGRAPH_HARDEN_FLAGS -fcf-protection=full)
    endif()

    add_compile_options(${_NEOGRAPH_HARDEN_FLAGS})

    # _FORTIFY_SOURCE needs at least -O1 to function (the inline
    # checks rely on optimizer constant-folding). Linux glibc only —
    # Apple's libSystem and bionic don't ship the fortified peers
    # for everything we touch and the missing-symbol link errors
    # would dominate any benefit.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_compile_options(
            $<$<CONFIG:Release>:-D_FORTIFY_SOURCE=2>
            $<$<CONFIG:RelWithDebInfo>:-D_FORTIFY_SOURCE=2>
            $<$<CONFIG:MinSizeRel>:-D_FORTIFY_SOURCE=2>
        )
    endif()

    # PIE is needed for CFI to be effective; emit position-independent
    # code by default. Linker takes -pie for executables.
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    # ELF-only linker flags. macOS uses Mach-O + ld64 (different syntax),
    # Windows uses link.exe/lld-link with /DYNAMICBASE etc.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
    endif()

    message(STATUS "NeoGraph hardening: enabled "
                   "(canaries always; CFI/FORTIFY/RELRO Linux-only).")
elseif(NEOGRAPH_ENABLE_HARDENING AND CMAKE_CXX_FLAGS MATCHES "fsanitize=")
    message(STATUS "NeoGraph hardening: skipped (sanitizer build — ASan/TSan/MSan provide stronger checks).")
endif()

# ===========================================================================
# Options
# ===========================================================================
# NeoGraph's optional HTTP/HTTPS/WS client. SchemaProvider's independent transport and its
# libcurl dependency are needed to *build* core when this is OFF, but only neograph::llm links
# the transport: a program that links neograph::core alone does not load libcurl.
option(NEOGRAPH_BUILD_ASYNC    "Build neograph::async (asio::ssl HTTP/HTTPS/WS client)" ON)
option(NEOGRAPH_BUILD_PROGRAM  "Build optional neograph::program component" OFF)
option(NEOGRAPH_BUILD_ZSTD
       "Build the private vendored Zstandard library targets"
       ${NEOGRAPH_BUILD_PROGRAM})
option(NEOGRAPH_BUILD_WASM
       "Build the Emscripten WASM smoke and check executables (Emscripten only)"
       OFF)
option(NEOGRAPH_BUILD_WASM_JS
       "Build neograph_js, the JavaScript module: graphs whose model calls go through the host's fetch (Emscripten, single-thread, needs NEOGRAPH_BUILD_LLM)"
       OFF)
option(NEOGRAPH_WASM_JS_PROGRAMS
       "Add the Program API to neograph_js (needs NEOGRAPH_BUILD_PROGRAM; a JavaScript Program source also needs NEOGRAPH_BUILD_QUICKJS_CONTROL). Turn it off for a module that runs graphs only and is about half the size"
       ON)
option(NEOGRAPH_BUILD_WASM_STORE_TESTS
       "Build the Program store conformance suites and the JavaScript store checks for Node (Emscripten, single-thread, needs NEOGRAPH_BUILD_WASM and NEOGRAPH_BUILD_PROGRAM; fetches googletest)"
       OFF)
# Q0 / issue #24: keep the embedded JavaScript runtime independently opt-in
# while it is being qualified.  It is deliberately separate from the existing
# Program operation-tree component so Core-only and legacy Program consumers do
# not acquire a new dependency until the JavaScript cutover is admitted.
option(NEOGRAPH_BUILD_QUICKJS_CONTROL
       "Build the experimental embedded QuickJS control runtime"
       OFF)
option(NEOGRAPH_BUILD_WASM_NODES
       "Build optional zero-WASI WAMR sandbox for core.wasm_node and core.wasm_condition"
       OFF)
option(NEOGRAPH_BUILD_LLM      "Build neograph::llm (LLM providers)"     ON)
option(NEOGRAPH_BUILD_MCP      "Build MCP components (compatibility umbrella)" ON)
set(_neograph_mcp_component_default ${NEOGRAPH_BUILD_MCP})
option(NEOGRAPH_BUILD_MCP_CLIENT "Build neograph::mcp MCP client"
       ${_neograph_mcp_component_default})
option(NEOGRAPH_BUILD_MCP_SERVER "Build neograph::mcp_server local MCP server"
       ${_neograph_mcp_component_default})
option(NEOGRAPH_BUILD_MCP_HTTP_SERVER
       "Build opt-in neograph::mcp_http_server Streamable HTTP transport"
       OFF)
option(NEOGRAPH_BUILD_A2A      "Build neograph::a2a (Agent-to-Agent client)" ON)
option(NEOGRAPH_BUILD_ACP      "Build neograph::acp (Agent Client Protocol server)" ON)
option(NEOGRAPH_BUILD_ACP_HTTP_SERVER
       "Build opt-in, experimental neograph::acp_http_server (ACP over Streamable HTTP and WebSocket; follows a draft)"
       OFF)
option(NEOGRAPH_BUILD_UTIL     "Build neograph::util (utilities)"        ON)
option(NEOGRAPH_BUILD_POSTGRES "Build PostgresCheckpointStore (libpq)" ON)
option(NEOGRAPH_BUILD_SQLITE   "Build SqliteCheckpointStore (libsqlite3)" ON)
option(NEOGRAPH_BUILD_EXAMPLES "Build example programs"                  ON)
option(NEOGRAPH_BUILD_HARNESS_MCP_BINARY
       "Build and install the neograph-harness-mcp executable"
       OFF)
option(NEOGRAPH_BUILD_PYBIND   "Build Python bindings (pybind11)"        OFF)
# gRPC adds protobuf and its transport dependencies only when requested.
option(NEOGRAPH_BUILD_GRPC_CLIENT "Build neograph::grpc_client (schema-driven gRPC client via SchemaProvider::grpc)" ON)
option(NEOGRAPH_BUILD_GRPC     "Build neograph::grpc (gRPC GraphEngine service — needs grpc++/protoc)" OFF)
# Optional NeoGraph HTTP/2 pool. SchemaProvider's independent transport always
# requires libcurl, regardless of this option.
option(NEOGRAPH_USE_LIBCURL    "Build libcurl HTTP/2 backend (CurlH2Pool)" ON)
option(NEOGRAPH_USE_PCH
       "Use STL/GTest precompiled headers on GCC/Clang to accelerate builds"
       OFF)

# BUILD_SHARED_LIBS selects the engine linkage mode. NEOGRAPH_STATIC_BUILD
# disables DLL import/export annotations for static consumers.
if(NOT BUILD_SHARED_LIBS)
    add_compile_definitions(NEOGRAPH_STATIC_BUILD)
endif()

# All TUs that might end up linked into a shared library need PIC. Setting
# this globally is harmless on static builds and saves per-target -fPIC
# annotations on the static deps that get absorbed (neojson, etc.).
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# When the engine is built as shared libs, executables that link them
# (examples, tests, downstream agents) need to find the .so at runtime.
# `$ORIGIN`-relative RPATHs make the build-tree binaries self-contained
# (they look for libneograph_*.so beside themselves) and downstream
# installs use a sibling-relative INSTALL_RPATH so transitive neograph_*
# dependencies remain loadable from the same lib directory.
set(CMAKE_BUILD_RPATH_USE_ORIGIN TRUE)
if(UNIX AND NOT APPLE)
    set(CMAKE_BUILD_RPATH "$ORIGIN")
elseif(APPLE)
    set(CMAKE_BUILD_RPATH "@loader_path")
endif()

# ===========================================================================
# Build modes: threads and exceptions
# ===========================================================================
# A WebAssembly host (Emscripten, WASI) has no OS threads unless the build asks for them, so the core is
# single-thread there by default: no -pthread, no Threads::Threads, and ASIO_DISABLE_THREADS exported with the
# asio target. The option reaches SchemaProvider (SP_THREADS, and no libcurl transport). Asio is header-only, so
# two translation units that disagree are a one-definition violation that nothing diagnoses: the generated
# neograph/build_config.h records the setting, and a translation unit that disagrees with it does not compile.
set(NEOGRAPH_WASM_HOST OFF)
if(EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "WASI")
    set(NEOGRAPH_WASM_HOST ON)
endif()
set(_neograph_threads_default ON)
if(NEOGRAPH_WASM_HOST)
    set(_neograph_threads_default OFF)
endif()
option(NEOGRAPH_THREADS
       "Build with OS threads. OFF builds a single-thread core for a host-supplied executor (the default on WebAssembly hosts): no -pthread, ASIO_DISABLE_THREADS defined"
       ${_neograph_threads_default})
if(NEOGRAPH_THREADS)
    set(_neograph_build_threads 1)
    if(EMSCRIPTEN)
        # Every object of one Emscripten program has to be compiled with -pthread, the SDK's and the vendored C
        # sources included: Threads::Threads carries no flag there.
        add_compile_options(-pthread)
        add_link_options(-pthread)
    endif()
else()
    set(_neograph_build_threads 0)
endif()

# Components that need sockets, TLS, libcurl or system libraries a WebAssembly host does not provide, or OS threads.
# The LLM component is not among them: without SchemaProvider's libcurl transport it is built for a host that supplies
# the SDK's executor and transport (host-only), and then needs neither OpenSSL nor neograph::async.
set(_neograph_unavailable_components "")
if(NEOGRAPH_WASM_HOST)
    set(_neograph_unavailable_components
        ASYNC MCP_CLIENT MCP_HTTP_SERVER ACP_HTTP_SERVER A2A GRPC POSTGRES PYBIND)
elseif(NOT NEOGRAPH_THREADS)
    set(_neograph_unavailable_components
        ASYNC MCP_CLIENT MCP_HTTP_SERVER ACP_HTTP_SERVER A2A GRPC PYBIND)
endif()
foreach(_component IN LISTS _neograph_unavailable_components)
    if(NEOGRAPH_BUILD_${_component})
        if(NEOGRAPH_WASM_HOST)
            set(_reason "needs sockets, TLS or system libraries that a WebAssembly host does not provide")
        else()
            set(_reason "needs OS threads")
        endif()
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_${_component}=ON ${_reason}; pass -DNEOGRAPH_BUILD_${_component}=OFF. "
            "See wasm/README.md for the WebAssembly configuration.")
    endif()
endforeach()
unset(_neograph_unavailable_components)
unset(_component)
unset(_reason)

# neograph::llm talks to the SDK through its libcurl transport and neograph::async where the SDK has a transport. A
# WebAssembly or single-thread build has none, so neograph::llm is host-only there: SchemaProvider is constructed
# with the host's executor and transport, and OpenSSL is not needed (TLS belongs to the host).
if(NEOGRAPH_WASM_HOST OR NOT NEOGRAPH_THREADS)
    set(NEOGRAPH_LLM_HOST_ONLY ON)
else()
    set(NEOGRAPH_LLM_HOST_ONLY OFF)
endif()

if(NEOGRAPH_BUILD_GRPC_CLIENT AND NEOGRAPH_THREADS AND NOT NEOGRAPH_WASM_HOST)
    set(_neograph_build_grpc_client ON)
else()
    set(_neograph_build_grpc_client OFF)
endif()
if(NEOGRAPH_BUILD_GRPC AND NOT _neograph_build_grpc_client)
    message(FATAL_ERROR
        "NEOGRAPH_BUILD_GRPC=ON requires NEOGRAPH_BUILD_GRPC_CLIENT=ON with OS threads (non-WASM)")
endif()

if(NEOGRAPH_BUILD_WASM_JS)
    if(NOT EMSCRIPTEN)
        message(FATAL_ERROR "NEOGRAPH_BUILD_WASM_JS=ON requires the Emscripten toolchain")
    endif()
    if(NEOGRAPH_THREADS)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_WASM_JS=ON needs the single-thread build: the JavaScript host runs on the one JavaScript "
            "thread. Pass -DNEOGRAPH_THREADS=OFF (the default on WebAssembly).")
    endif()
    if(NOT NEOGRAPH_BUILD_LLM)
        message(FATAL_ERROR "NEOGRAPH_BUILD_WASM_JS=ON needs NEOGRAPH_BUILD_LLM=ON")
    endif()
endif()

if(NEOGRAPH_BUILD_WASM_NODES)
    if(NEOGRAPH_WASM_HOST)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_WASM_NODES=ON is not supported on a WebAssembly host (NEOGRAPH_WASM_HOST)")
    endif()
    if(NOT NEOGRAPH_BUILD_PROGRAM)
        message(FATAL_ERROR "NEOGRAPH_BUILD_WASM_NODES=ON requires NEOGRAPH_BUILD_PROGRAM=ON")
    endif()
    include(cmake/NeoGraphWamr.cmake)
endif()

# Exceptions. The engine reports failures by throwing and catching, so a build without them does not work.
# Emscripten catches nothing unless asked to: every NeoGraph target, C sources included, gets -fexceptions
# (JavaScript-based exceptions) unless the configuration already chose -fexceptions or -fwasm-exceptions.
# SchemaProvider adds the same flag, so the objects of one program agree.
string(TOUPPER "${CMAKE_BUILD_TYPE}" _neograph_build_type_upper)
if("${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_neograph_build_type_upper}}" MATCHES "-fno-exceptions")
    message(FATAL_ERROR "NeoGraph needs C++ exceptions: remove -fno-exceptions from the compiler flags")
endif()
if(NEOGRAPH_WASM_HOST)
    set(_neograph_exception_flags "")
    if(EMSCRIPTEN AND NOT "${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS}" MATCHES "-f(wasm-)?exceptions")
        set(_neograph_exception_flags -fexceptions)
        add_compile_options(-fexceptions)
        add_link_options(-fexceptions)
    endif()
    include(CheckCXXSourceCompiles)
    set(_neograph_required_flags_saved "${CMAKE_REQUIRED_FLAGS}")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} ${_neograph_exception_flags}")
    check_cxx_source_compiles("int main() { try { throw 1; } catch (int) { return 0; } return 1; }"
                              NEOGRAPH_EXCEPTIONS_AVAILABLE)
    set(CMAKE_REQUIRED_FLAGS "${_neograph_required_flags_saved}")
    unset(_neograph_required_flags_saved)
    unset(_neograph_exception_flags)
    if(NOT NEOGRAPH_EXCEPTIONS_AVAILABLE)
        message(FATAL_ERROR "NeoGraph needs C++ exceptions, and this compiler configuration does not compile a try/catch")
    endif()
endif()
unset(_neograph_build_type_upper)

# ===========================================================================
# Dependencies
# ===========================================================================
if(NEOGRAPH_THREADS)
    find_package(Threads REQUIRED)
endif()

set(DEPS_DIR ${PROJECT_SOURCE_DIR}/deps)
include(cmake/NeoGraphSchemaProvider.cmake)
include(cmake/NeoGraphNeojson.cmake)

# The record of the thread setting, reached by every public header through neograph/api.h. It is installed with
# the headers and found through the asio target, which every library that includes the public headers links.
set(NEOGRAPH_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file("${PROJECT_SOURCE_DIR}/cmake/build_config.h.in"
               "${NEOGRAPH_GENERATED_INCLUDE_DIR}/neograph/build_config.h" @ONLY)

# neograph::json is backed by neojson (cmake/NeoGraphNeojson.cmake). Vendored
# deps/yyjson remains for SchemaProvider (YYJSON_ROOT) and the test canonical-JSON
# differential oracle (`NEOGRAPH_BUILD_TESTS`).
# GNUInstallDirs early: the vendored targets below need CMAKE_INSTALL_INCLUDEDIR
# for their INSTALL_INTERFACE include paths. Including it twice is harmless.
include(GNUInstallDirs)

# Vendored deps that leak through NeoGraph's PUBLIC headers must be consumable
# from an install tree, not just from the build tree (issue #92). asio appears in
# 18 public headers (provider.h returns asio::awaitable) and
# concurrentqueue in util/request_queue.h — so a downstream project cannot even
# *compile* against an installed NeoGraph unless these ship with it and the
# exported targets point at the installed copies.
#
# They install under include/neograph/vendor/ rather than the include root, so a
# consumer's own asio or httplib is not shadowed by ours.
set(NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR ${CMAKE_INSTALL_INCLUDEDIR}/neograph/vendor)

if(NEOGRAPH_BUILD_TESTS)
    add_library(yyjson STATIC ${DEPS_DIR}/yyjson/yyjson.c)
    target_include_directories(yyjson PUBLIC
        $<BUILD_INTERFACE:${DEPS_DIR}/yyjson>)
    set_target_properties(yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(NOT MSVC)
        target_compile_options(yyjson PRIVATE -O2)
        if(EMSCRIPTEN)
            # Emscripten 3.1.x does not provide __stack_chk_guard for vendored C
            # objects; keep the WASM link portable without changing native hardening.
            target_compile_options(yyjson PRIVATE -fno-stack-protector)
        endif()
    endif()
endif()

# cpp-httplib (header-only) — used by llm and mcp (PRIVATE)
add_library(httplib INTERFACE)
add_library(neomcp_httplib ALIAS httplib)
if(NEOGRAPH_THREADS)
    target_link_libraries(httplib INTERFACE Threads::Threads)
endif()
target_include_directories(httplib INTERFACE
    $<BUILD_INTERFACE:${DEPS_DIR}>
    $<INSTALL_INTERFACE:${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR}>)
# Windows: httplib hard-errors unless _WIN32_WINNT >= 0x0A00 (Windows 10).
# Set it on the INTERFACE so every TU that links httplib picks it up,
# regardless of whether it also links asio.
if(WIN32)
    target_compile_definitions(httplib INTERFACE
        _WIN32_WINNT=0x0A00
        WIN32_LEAN_AND_MEAN
        NOMINMAX)
endif()
# httplib's TLS path on Apple pulls in system certs via
# SecTrustCopyAnchorCertificates (Security.framework) and
# CFArray/CFData (CoreFoundation.framework). These must be on the
# final link line for any target that links httplib with SSL.
if(APPLE)
    target_link_libraries(httplib INTERFACE
        "-framework CoreFoundation"
        "-framework Security")
endif()

# moodycamel::ConcurrentQueue (header-only) — used by util (PRIVATE)
add_library(concurrentqueue INTERFACE)
target_include_directories(concurrentqueue INTERFACE
    $<BUILD_INTERFACE:${DEPS_DIR}>
    $<INSTALL_INTERFACE:${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR}>)

# cppdotenv (header-only) — used by examples that read .env for API keys
add_library(cppdotenv INTERFACE)
target_include_directories(cppdotenv INTERFACE
    $<BUILD_INTERFACE:${DEPS_DIR}>
    $<INSTALL_INTERFACE:${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR}>)

# standalone asio (header-only) — used by the async runtime layer.
# Vendored as `deps/asio/include/` so the public macro ASIO_STANDALONE
# turns off the Boost.System coupling. Any TU linking this must also
# link a threads lib (std::thread backend).
add_library(asio INTERFACE)
add_library(asio::asio ALIAS asio)
target_include_directories(asio INTERFACE
    $<BUILD_INTERFACE:${DEPS_DIR}/asio/include>
    $<BUILD_INTERFACE:${NEOGRAPH_GENERATED_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR}>)
target_compile_definitions(asio INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
# Windows: target Windows 10+ so httplib compiles (it hard-errors on
# _WIN32_WINNT < 0x0A00) and asio's newer overlapped/pipe paths light up.
# Also scrub min/max macros from <windows.h> that clobber std::min/max,
# and disable ASIO_HAS_STD_ATOMIC_WAIT so Asio 1.38.2+ keeps the same
# strand_executor_service / strand_impl layout as SchemaProvider::transport
# (which compiles at _WIN32_WINNT=0x0601 < 0x0602 on MSVC C++20).
if(WIN32)
    target_compile_definitions(asio INTERFACE
        _WIN32_WINNT=0x0A00
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        ASIO_DISABLE_STD_ATOMIC_WAIT)
endif()
if(NEOGRAPH_THREADS)
    target_link_libraries(asio INTERFACE Threads::Threads)
else()
    # Exported with the target, so a consumer that links it agrees with the build (neograph/build_config.h).
    target_compile_definitions(asio INTERFACE ASIO_DISABLE_THREADS)
endif()

# QuickJS 2026-06-04 — private implementation detail of the experimental
# JavaScript control runtime.  Do not add quickjs-libc.c: it supplies the
# standalone std/os modules, filesystem/process helpers, and module loader
# that the sealed NeoGraph contexts must never expose.  This target is neither
# exported nor installed; Core does not link it, directly or transitively.
if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
    # The durable runtime identity in source.h includes the exact MSVC overlay
    # hash. Any port edit must therefore update that identity explicitly.
    file(READ
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/NeoGraphQuickJSMsvcPort.cmake"
        _neograph_quickjs_msvc_port_source)
    string(REPLACE "\r\n" "\n"
        _neograph_quickjs_msvc_port_source
        "${_neograph_quickjs_msvc_port_source}")
    string(SHA256 _neograph_quickjs_msvc_port_sha256
        "${_neograph_quickjs_msvc_port_source}")
    file(READ
        "${CMAKE_CURRENT_SOURCE_DIR}/include/neograph/program/source.h"
        _neograph_program_source_header)
    string(FIND "${_neograph_program_source_header}"
        "${_neograph_quickjs_msvc_port_sha256}"
        _neograph_quickjs_msvc_port_identity_match)
    if(_neograph_quickjs_msvc_port_identity_match EQUAL -1)
        message(FATAL_ERROR
            "NeoGraph QuickJS MSVC port changed without updating "
            "ProgramSource::JAVASCRIPT_QUICKJS_BUILD_OPTIONS")
    endif()
    unset(_neograph_program_source_header)
    unset(_neograph_quickjs_msvc_port_identity_match)
    unset(_neograph_quickjs_msvc_port_source)
    unset(_neograph_quickjs_msvc_port_sha256)
    # POSIX toolchains compile pristine upstream sources through symbol-prefix
    # wrappers. MSVC compiles deterministic build-directory copies produced by
    # a fail-closed portability overlay; the vendored archive itself stays
    # byte-for-byte upstream.
    set(_neograph_quickjs_wrapper_dir ${DEPS_DIR}/quickjs/neograph)
    if(MSVC)
        set(_neograph_quickjs_msvc_output_dir
            "${CMAKE_CURRENT_BINARY_DIR}/generated/quickjs-msvc")
        include(cmake/NeoGraphQuickJSMsvcPort.cmake)
        neograph_prepare_quickjs_msvc_sources(
            "${DEPS_DIR}/quickjs"
            "${_neograph_quickjs_msvc_output_dir}"
            _neograph_quickjs_sources)
    else()
        set(_neograph_quickjs_sources
            ${_neograph_quickjs_wrapper_dir}/quickjs.c
            ${_neograph_quickjs_wrapper_dir}/cutils.c
            ${_neograph_quickjs_wrapper_dir}/dtoa.c
            ${_neograph_quickjs_wrapper_dir}/libregexp.c
            ${_neograph_quickjs_wrapper_dir}/libunicode.c)
    endif()
    add_library(neograph_quickjs OBJECT ${_neograph_quickjs_sources})
    target_include_directories(neograph_quickjs PRIVATE
        ${_neograph_quickjs_wrapper_dir}
        ${DEPS_DIR}/quickjs)
    if(MSVC)
        target_include_directories(neograph_quickjs PRIVATE
            "${_neograph_quickjs_msvc_output_dir}")
    endif()
    target_compile_definitions(neograph_quickjs PRIVATE
        CONFIG_VERSION=\"2026-06-04\")
    set_target_properties(neograph_quickjs PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS ON
        POSITION_INDEPENDENT_CODE ON
        # CMP0063 is NEW through cmake_minimum_required(3.16), so the
        # object files retain hidden C visibility when absorbed into a
        # shared neograph_program. Public NeoGraph APIs are C++ symbols
        # explicitly exported through the component API macros and remain unaffected.
        C_VISIBILITY_PRESET hidden)
    function(_neograph_attach_quickjs_runtime target)
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:neograph_quickjs>)
        target_include_directories(${target} PRIVATE ${_neograph_quickjs_wrapper_dir})
        if(MSVC)
            target_include_directories(${target} PRIVATE
                "${_neograph_quickjs_msvc_output_dir}")
        endif()
        if(NEOGRAPH_THREADS)
            target_link_libraries(${target} PRIVATE Threads::Threads)
        endif()
        if(UNIX AND NOT APPLE)
            target_link_libraries(${target} PRIVATE m)
        endif()
    endfunction()
    if(MSVC)
        target_compile_definitions(neograph_quickjs PRIVATE _CRT_SECURE_NO_WARNINGS)
        # /O2 implies /Oi, but MSVC cannot use intrinsic CRT math names such
        # as floor/ceil/log2 as constant function pointers in QuickJS's
        # static Math table (C2099). Keep optimization, disable only intrinsic
        # substitution for this private C target.
        target_compile_options(neograph_quickjs PRIVATE /Oi-)
    endif()
    # Upstream's opcode-set mask macros intentionally pack bits into a signed
    # int (for example M4(...) in quickjs.c). UBSan's shift check reports that
    # representation detail even though the engine treats the result strictly
    # as a bit mask. Keep ASan and every other UBSan check enabled; do not
    # carry a source fork merely to rewrite upstream opcode macros.
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(neograph_quickjs PRIVATE -fno-sanitize=shift)
    endif()
endif()

# Zstandard (deps/zstd/pin.json) — private targets for segment compression and
# dictionary training. The compression objects are compiled into the library
# that uses them; the dictionary builder stays a separate static target. Neither
# target is exported, installed, or exposed in any public header; the assembly
# decoder, legacy format decoders, and multithreading remain disabled.
if(NEOGRAPH_BUILD_ZSTD)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${DEPS_DIR}/zstd/pin.json")
    file(READ "${DEPS_DIR}/zstd/pin.json" _neograph_zstd_pin_json)
    string(JSON NEOGRAPH_ZSTD_PINNED_VERSION GET "${_neograph_zstd_pin_json}" version)
    unset(_neograph_zstd_pin_json)

    add_library(neograph_zstd OBJECT
        ${DEPS_DIR}/zstd/lib/common/debug.c
        ${DEPS_DIR}/zstd/lib/common/entropy_common.c
        ${DEPS_DIR}/zstd/lib/common/error_private.c
        ${DEPS_DIR}/zstd/lib/common/fse_decompress.c
        ${DEPS_DIR}/zstd/lib/common/pool.c
        ${DEPS_DIR}/zstd/lib/common/threading.c
        ${DEPS_DIR}/zstd/lib/common/xxhash.c
        ${DEPS_DIR}/zstd/lib/common/zstd_common.c
        ${DEPS_DIR}/zstd/lib/compress/fse_compress.c
        ${DEPS_DIR}/zstd/lib/compress/hist.c
        ${DEPS_DIR}/zstd/lib/compress/huf_compress.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_compress.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_compress_literals.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_compress_sequences.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_compress_superblock.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_double_fast.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_fast.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_lazy.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_ldm.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_opt.c
        ${DEPS_DIR}/zstd/lib/compress/zstd_preSplit.c
        ${DEPS_DIR}/zstd/lib/compress/zstdmt_compress.c
        ${DEPS_DIR}/zstd/lib/decompress/huf_decompress.c
        ${DEPS_DIR}/zstd/lib/decompress/zstd_ddict.c
        ${DEPS_DIR}/zstd/lib/decompress/zstd_decompress.c
        ${DEPS_DIR}/zstd/lib/decompress/zstd_decompress_block.c)
    target_include_directories(neograph_zstd PUBLIC
        "${DEPS_DIR}/zstd/lib")
    target_compile_definitions(neograph_zstd
        PRIVATE
            ZSTD_DISABLE_ASM
            ZSTD_LEGACY_SUPPORT=0
            XXH_NAMESPACE=ZSTD_
        PUBLIC
            ZSTDLIB_VISIBLE=
            ZSTDERRORLIB_VISIBLE=)

    add_library(neograph_zstd_dictbuilder STATIC
        ${DEPS_DIR}/zstd/lib/dictBuilder/cover.c
        ${DEPS_DIR}/zstd/lib/dictBuilder/divsufsort.c
        ${DEPS_DIR}/zstd/lib/dictBuilder/fastcover.c
        ${DEPS_DIR}/zstd/lib/dictBuilder/zdict.c)
    target_link_libraries(neograph_zstd_dictbuilder PUBLIC neograph_zstd)
    target_compile_definitions(neograph_zstd_dictbuilder
        PRIVATE
            ZSTD_DISABLE_ASM
            ZSTD_LEGACY_SUPPORT=0
            XXH_NAMESPACE=ZSTD_
        PUBLIC
            ZDICTLIB_VISIBLE=)

    foreach(_zstd_target neograph_zstd neograph_zstd_dictbuilder)
        set_target_properties(${_zstd_target} PROPERTIES
            C_STANDARD 11
            C_STANDARD_REQUIRED ON
            C_EXTENSIONS ON
            POSITION_INDEPENDENT_CODE ON
            C_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON
            COMPILE_WARNING_AS_ERROR OFF)
        if(MSVC)
            target_compile_definitions(${_zstd_target} PRIVATE _CRT_SECURE_NO_WARNINGS)
            target_compile_options(${_zstd_target} PRIVATE /WX-)
        elseif(EMSCRIPTEN)
            target_compile_options(${_zstd_target} PRIVATE -Oz -fno-stack-protector -Wno-error)
        else()
            target_compile_options(${_zstd_target} PRIVATE -Wno-error)
        endif()
    endforeach()
    unset(_zstd_target)
endif()

# NeoGraph's HTTPS clients link OpenSSL::SSL and OpenSSL::Crypto themselves; the SDK
# has no OpenSSL dependency. Reject incompatible component selections before linking.
# A host-only neograph::llm (WebAssembly, single-thread) links neither.
if(NEOGRAPH_BUILD_LLM AND NOT NEOGRAPH_LLM_HOST_ONLY)
    set(_neograph_llm_needs_async ON)
else()
    set(_neograph_llm_needs_async OFF)
endif()
if(NOT NEOGRAPH_BUILD_ASYNC AND (_neograph_llm_needs_async OR NEOGRAPH_BUILD_A2A OR NEOGRAPH_BUILD_PYBIND))
    message(FATAL_ERROR
        "NEOGRAPH_BUILD_ASYNC=OFF is incompatible with "
        "NEOGRAPH_BUILD_LLM/A2A/PYBIND=ON — those targets link "
        "against neograph_async. Either flip ASYNC back ON, or turn "
        "the dependent components OFF in the same configure call.")
endif()
if(NEOGRAPH_BUILD_ASYNC OR _neograph_llm_needs_async OR
   NEOGRAPH_BUILD_ACP_HTTP_SERVER OR NEOGRAPH_BUILD_A2A)
    find_package(OpenSSL REQUIRED)
endif()

# SQLite3 — required by neograph::sqlite (SqliteCheckpointStore).
# Available as a system package on every Linux distro; on macOS comes
# with the system. find_package(SQLite3) is provided by CMake itself.
# The oldest SQLite the checkpoint store runs on: its save statement uses
# RETURNING. The same floor goes to the installed package's find_dependency
# and, as a version number, to the store, which refuses an older library
# loaded at run time.
set(NEOGRAPH_SQLITE_MIN_VERSION "3.35.0")
if(NEOGRAPH_BUILD_SQLITE)
    include(cmake/NeoGraphSQLite.cmake)
endif()

# libpq — required by neograph::postgres (PostgresCheckpointStore).
# Stage 3 / Sem 3.3: dropped libpqxx in favour of libpq directly.
# libpqxx-7.8t64 on Ubuntu 24.04 has a C++17/C++20 ABI split that
# broke the C++20 build; libpq's C ABI is stable.
# PostgreSQL::PostgreSQL target comes from CMake's bundled FindPostgreSQL.
if(NEOGRAPH_BUILD_POSTGRES)
    find_package(PostgreSQL REQUIRED)
endif()

# Protobuf + gRPC — only probed when NEOGRAPH_BUILD_GRPC=ON. A default
# build (option OFF) never calls these, so a host without grpc++ /
# protoc still configures and builds the whole engine. This is the
# cmake-option-default-flip-trap discipline applied up front: the dep
# discovery lives strictly inside the option gate, default OFF.
if(NEOGRAPH_BUILD_GRPC)
    find_package(Protobuf REQUIRED)
    find_package(gRPC REQUIRED)
    if(NOT TARGET gRPC::grpc++ OR NOT TARGET protobuf::libprotobuf)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_GRPC=ON but gRPC::grpc++ / protobuf::libprotobuf "
            "targets not found. Install grpc++ + protobuf-compiler (apt: "
            "libgrpc++-dev protobuf-compiler-grpc) or set "
            "-DNEOGRAPH_BUILD_GRPC=OFF (default).")
    endif()
endif()

# ===========================================================================
# Schema embedding (build-time code generation)
# ===========================================================================
# Python3: always need Interpreter (drives the schema-embedding code
# generator). When the pybind11 binding is on, also need
# Development.Module so pybind11_add_module's underlying
# `python3_add_library` is available. Asking for both up-front avoids
# CMake's "package already found, ignoring new components" caching
# behaviour from short-circuiting a second find_package() call deeper
# in the tree.
if(NEOGRAPH_BUILD_PYBIND)
    find_package(Python3 REQUIRED COMPONENTS Interpreter Development.Module)
else()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()

# Precompile standard-library headers (and GoogleTest when requested) on
# GCC/Clang when NEOGRAPH_USE_PCH is enabled. MSVC is skipped because ccache
# does not support /Yu precompiled headers; on GCC, -fpch-preprocess lets ccache
# hash preprocessed source when pch_defines/time_macros sloppiness is enabled,
# and on Clang/AppleClang, -fno-pch-timestamp makes rebuilt .pch files deterministic.
function(neograph_enable_stl_pch target)
    cmake_parse_arguments(_ng_pch "WITH_GTEST" "" "" ${ARGN})
    if(NOT NEOGRAPH_USE_PCH OR MSVC OR NOT TARGET "${target}")
        return()
    endif()
    # <chrono> and <filesystem> are left out on purpose: in C++20 both pull in std::quoted, which
    # argument-dependent lookup then prefers over a file-local quoted(std::string_view) helper.
    set(_ng_pch_headers)
    foreach(_ng_hdr IN ITEMS
        algorithm array atomic condition_variable cstdint
        functional future map memory mutex optional
        queue set span sstream stdexcept string string_view
        thread tuple type_traits unordered_map unordered_set
        utility variant vector
    )
        list(APPEND _ng_pch_headers "$<$<COMPILE_LANGUAGE:CXX>:<${_ng_hdr}>>")
    endforeach()
    target_precompile_headers(${target} PRIVATE ${_ng_pch_headers})
    if(_ng_pch_WITH_GTEST)
        target_precompile_headers(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:<gtest/gtest.h>>")
    endif()
    target_compile_options(${target} PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU>>:-fpch-preprocess>
        "$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:Clang,AppleClang>>:SHELL:-Xclang -fno-pch-timestamp>")
endfunction()


# ===========================================================================
# neograph::core — Graph engine + foundation types
# ===========================================================================
set(NEOGRAPH_CORE_SOURCES
    src/core/json.cpp
    src/core/canonical_json.cpp
    src/core/sha256.cpp
    src/core/cancel.cpp
    src/core/graph_invocation.cpp
    src/core/provider.cpp
    src/core/provider_wake.cpp
    src/core/host_loop.cpp
    src/core/artifact_provider.cpp
    src/core/tool.cpp
    src/core/tool_execution.cpp
    src/core/hook.cpp
    src/core/hook_outbox.cpp
    src/core/hook_runtime.cpp
    src/core/hook_rpc.cpp
    src/core/host_admission.cpp
    src/core/evidence_ledger.cpp
    src/core/runtime_context.cpp
    src/core/context_store.cpp
    src/core/context_transform.cpp
    src/core/runtime_turn_assembler.cpp
    src/core/prompt_prefix.cpp
    src/core/controlled_provider.cpp
    src/core/runtime_interposition_controller.cpp
    src/core/strict_runtime.cpp
    src/core/run_context_runtime.cpp
    src/core/graph_engine.cpp
    src/core/graph_safe_point.cpp
    src/core/graph_compiler.cpp
    src/core/graph_validator.cpp
    src/core/graph_soundness.cpp
    src/core/graph_coordinator.cpp
    src/core/graph_executor.cpp
    src/core/node_cache.cpp
    src/core/scheduler.cpp
    src/core/graph_state.cpp
    src/core/graph_events.cpp
    src/core/graph_node.cpp
    src/core/tool_dispatch.cpp
    src/core/tool_failure.cpp
    src/core/failure_routing.cpp
    src/core/text_safety.cpp
    src/core/graph_loader.cpp
    src/core/endpoint_nodes.cpp
    src/core/graph_checkpoint.cpp
    src/core/managed_budget_journal.cpp
    src/core/react_graph.cpp
    src/core/plan_execute_graph.cpp
    src/core/deep_research_graph.cpp
    src/core/store.cpp
    src/core/history.cpp
    src/core/evolution.cpp
    src/core/harness_bench.cpp
    src/core/tenant.cpp
    src/core/process_generation.cpp
    src/core/plugin.cpp
    src/observability/openinference.cpp
)
add_library(neograph_core ${NEOGRAPH_CORE_SOURCES})
set_source_files_properties(src/core/json.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fvisibility=hidden;-fvisibility-inlines-hidden>"
    SKIP_PRECOMPILE_HEADERS ON)
# postgres_checkpoint.cpp is built into a separate target below
# (neograph_postgres) so projects without libpq can still link
# neograph::core.

target_include_directories(neograph_core
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# NEOGRAPH_BUILDING_LIBRARY toggles the NEOGRAPH_API macro in
# include/neograph/api.h to dllexport on Windows. The flag is PRIVATE
# because downstream consumers (binding, tests, other neograph_*
# libraries) must see dllimport — which is what they get when this
# define is absent from their compile line.
target_compile_definitions(neograph_core PRIVATE NEOGRAPH_BUILDING_LIBRARY NEOGRAPH_BUILDING_CORE)
if(NOT BUILD_SHARED_LIBS)
    # Directory definitions do not propagate back to parent-directory consumers
    # or downstream find_package callers.
    target_compile_definitions(neograph_core PUBLIC NEOGRAPH_STATIC_BUILD)
endif()
if(NOT NEOGRAPH_ENABLE_SHA256_ACCELERATION)
    target_compile_definitions(neograph_core PRIVATE NEOGRAPH_DISABLE_SHA256_ACCELERATION=1)
endif()
# Stamp the version (single source of truth: pyproject.toml, parsed near
# the top of this file into NEOGRAPH_VERSION) into the binary so
# NodeFactory::export_schema() can emit it for drift detection by
# external tooling (e.g. the visual topology editor, issue #56).
target_compile_definitions(neograph_core PRIVATE
    NEOGRAPH_VERSION_STR="${NEOGRAPH_VERSION}")

target_link_libraries(neograph_core
    PUBLIC asio SchemaProvider::runtime
    PRIVATE neojson::neojson
)
if(NEOGRAPH_THREADS)
    target_link_libraries(neograph_core PUBLIC Threads::Threads)
endif()
if(CMAKE_DL_LIBS AND NOT NEOGRAPH_WASM_HOST)
    target_link_libraries(neograph_core PRIVATE ${CMAKE_DL_LIBS})
endif()

# Owned provider requests/results and asio coroutines are public C++20 contracts.
target_compile_features(neograph_core PUBLIC cxx_std_20)

# Link the smoke program to the same core target as native builds so its
# source list cannot drift when the engine gains a new core implementation.
if(NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS)
    if(NOT EMSCRIPTEN)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_WASM=ON requires the Emscripten toolchain")
    endif()
    # Emscripten 3.1.x supports C++20 coroutines but does not expose the
    # feature-test macro Asio uses to enable awaitable.hpp. Keep the public
    # header surface consistent with native builds for the WASM smoke target.
    target_compile_definitions(neograph_core PUBLIC
        ASIO_HAS_CO_AWAIT=1)
    # -fexceptions and, for the pthread build (NEOGRAPH_THREADS=ON), -pthread are set for every target (build modes
    # above). The pthread smoke programs add a pool of four workers; the single-thread build has no -pthread at all.
    # No NeoGraph library or program of this build is compiled for link-time optimisation: one setting for all of
    # them. An object compiled without it that refers to a function of a bitcode object only through a virtual table
    # (a Tool that does not override execute_async) links with a function signature mismatch, and a call through the
    # table fails at run time. Every warning of wasm-ld fails these links, so the next mismatch fails the build.
    set(_neograph_wasm_codegen -O3 -fno-stack-protector)
    set(_neograph_wasm_link_checks -Wl,--fatal-warnings)
    set(_neograph_wasm_link -O3 ${_neograph_wasm_link_checks} -sALLOW_MEMORY_GROWTH=1 -sEXIT_RUNTIME=1)
    if(NEOGRAPH_THREADS)
        list(APPEND _neograph_wasm_link -sPTHREAD_POOL_SIZE=4)
    endif()
    target_compile_options(neograph_core PRIVATE ${_neograph_wasm_codegen})
    if(TARGET neograph_sqlite3)
        target_compile_options(neograph_sqlite3 PRIVATE ${_neograph_wasm_codegen})
    endif()
endif()
if(NEOGRAPH_BUILD_WASM)
    add_executable(neograph_wasm_smoke wasm/smoke.cpp)
    target_link_libraries(neograph_wasm_smoke PRIVATE neograph_core)
    target_compile_options(neograph_wasm_smoke PRIVATE ${_neograph_wasm_codegen})
    target_link_options(neograph_wasm_smoke PRIVATE ${_neograph_wasm_link})
    set_target_properties(neograph_wasm_smoke PROPERTIES
        OUTPUT_NAME smoke
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/wasm")
endif()

add_library(neograph::core ALIAS neograph_core)
neograph_enable_stl_pch(neograph_core)

# ===========================================================================
# neograph::program — optional Program durable values
# ===========================================================================
# A switch over an enumeration that has no default arm must name every value: the Program libraries compile with
# this error, and the NegativeCompile tests use the same options to check that it rejects a switch that misses one.
set(NEOGRAPH_ENUM_SWITCH_ERROR_OPTIONS
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Werror=switch>
    $<$<CXX_COMPILER_ID:MSVC>:/we4062>)

if(NEOGRAPH_BUILD_PROGRAM)
    add_library(neograph_program
        src/program/authoring.cpp
        src/program/command.cpp
        src/program/command_journal.cpp
        src/program/contract.cpp
        src/program/gate.cpp
        src/program/bundle.cpp
        src/program/diagnostic.cpp
    src/program/source.cpp
    src/program/synthesis.cpp
    src/program/child_synthesis.cpp
        src/program/javascript_capabilities.cpp
        src/program/task_graph_proposal.cpp
        src/program/task_graph_fragment.cpp
        src/program/step_plan.cpp
        src/program/step_plan_repair.cpp
        src/program/javascript.cpp
        src/program/native.cpp
        src/program/bundle.cpp
        src/program/module.cpp
        src/program/version.cpp
        src/program/registry.cpp
        src/program/admission.cpp
        src/program/compiler.cpp
        src/program/plan.cpp
        src/program/result.cpp
        src/program/event.cpp
        src/program/pending.cpp
        src/program/fork.cpp
        src/program/graph_migration.cpp
        src/program/replacement.cpp
        src/program/replay.cpp
        src/program/store.cpp
        src/program/activation.cpp
        src/program/migration.cpp
        src/program/journal.cpp
        src/program/lineage.cpp
        src/program/run_record.cpp
        src/program/core_tool_grant_store.cpp
        src/program/transition_store.cpp
        src/program/memory_transition_store.cpp
        src/program/catalog.cpp
    src/program/runtime.cpp
    src/program/runtime_instruction.cpp
        src/program/core_progress.cpp
        src/program/lock_audit.cpp
        src/program/store_call.cpp
        src/program/store_method_counters.cpp
        src/program/run_attempt.cpp
        src/program/invocation.cpp
        src/program/monetary.cpp
        src/program/provider_binding.cpp
        src/program/memory_v3_layout.cpp
        src/program/memory_v3_codec.cpp
        src/program/memory_v3_reads.cpp
        src/program/v3_v2_reencode_planner.cpp
        src/program/record_v3_cbor.cpp
        src/program/record_v3_peers.cpp
        src/program/record_v3_segment.cpp
        src/program/record_v3_stream.cpp
        src/program/record_v3_tuple.cpp
        src/program/record_v3_typed.cpp
        src/program/native_plugin.cpp
        src/program/wasm_runtime.cpp
        src/program/custom_node_loader.cpp
    )
    target_include_directories(neograph_program
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_features(neograph_program PUBLIC cxx_std_20)
    target_compile_options(neograph_program PRIVATE ${NEOGRAPH_ENUM_SWITCH_ERROR_OPTIONS})
    target_compile_definitions(neograph_program PRIVATE NEOGRAPH_BUILDING_PROGRAM)
    # The lock audit (src/program/lock_audit.h) changes the layout of the runtime's internal types, so a consumer that
    # includes them (the tests) must agree: the definition is public.
    option(NEOGRAPH_PROGRAM_LOCK_AUDIT
           "Check that no mutex of the Program runtime that guards memory is held across a store call" OFF)
    if(NEOGRAPH_PROGRAM_LOCK_AUDIT OR CMAKE_BUILD_TYPE STREQUAL "Debug")
        target_compile_definitions(neograph_program PUBLIC NEOGRAPH_PROGRAM_LOCK_AUDIT=1)
    endif()
    if(NOT BUILD_SHARED_LIBS)
        target_compile_definitions(neograph_program INTERFACE NEOGRAPH_STATIC_BUILD)
    endif()
    target_link_libraries(neograph_program PUBLIC neograph_core)
    if(TARGET neograph_zstd)
        target_sources(neograph_program PRIVATE
            src/program/record_v3_codec.cpp
            src/program/record_v3_dictionary.cpp
            $<TARGET_OBJECTS:neograph_zstd>)
        target_include_directories(neograph_program PRIVATE
            $<TARGET_PROPERTY:neograph_zstd,INTERFACE_INCLUDE_DIRECTORIES>)
        target_compile_definitions(neograph_program PRIVATE
            $<TARGET_PROPERTY:neograph_zstd,INTERFACE_COMPILE_DEFINITIONS>
            NEOGRAPH_PROGRAM_HAS_ZSTD=1)
    endif()
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_program PRIVATE NEOGRAPH_PROGRAM_HAS_QUICKJS=1)
        _neograph_attach_quickjs_runtime(neograph_program)
    endif()
    if(NEOGRAPH_BUILD_WASM_NODES)
        target_compile_definitions(neograph_program PRIVATE NEOGRAPH_PROGRAM_HAS_WASM_NODES=1)
        target_link_libraries(neograph_program PRIVATE vmlib)
    endif()
    add_library(neograph::program ALIAS neograph_program)

    # Format v3 record schema data: checked against its freeze and its JSON Schemas, then turned into C++ tables.
    set(_ng_record_schema_dir "${PROJECT_SOURCE_DIR}/src/program/record_schema")
    file(GLOB_RECURSE _ng_record_schema_inputs CONFIGURE_DEPENDS "${_ng_record_schema_dir}/*.json")
    file(GLOB _ng_record_json_schemas CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/schemas/*.json")
    set(_ng_record_schema_cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/record_v3_schema_data.cpp")
    add_custom_command(
        OUTPUT "${_ng_record_schema_cpp}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/record_schema.py" generate
            --schema-dir "${_ng_record_schema_dir}"
            --json-schema-dir "${PROJECT_SOURCE_DIR}/schemas"
            --output "${_ng_record_schema_cpp}"
        DEPENDS "${PROJECT_SOURCE_DIR}/cmake/record_schema.py" ${_ng_record_schema_inputs} ${_ng_record_json_schemas}
        COMMENT "Checking the record schema data and generating its tables"
        VERBATIM)
    set_source_files_properties("${_ng_record_schema_cpp}" PROPERTIES
        GENERATED TRUE
        INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/src/program"
        SKIP_PRECOMPILE_HEADERS ON)
    target_sources(neograph_program PRIVATE src/program/record_v3_schema.cpp "${_ng_record_schema_cpp}")
    neograph_enable_stl_pch(neograph_program)

    # The Program stores of a JavaScript host: the adapters from a JavaScript object to the five store interfaces
    # (wasm/js_stores.*) and the in-memory stores as the reference JavaScript store (wasm/memory_stores.*), with their
    # JavaScript half, wasm/stores.mjs. An object library, so that the functions that only JavaScript calls are kept
    # in whatever links it.
    if(EMSCRIPTEN AND (NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS))
        add_library(neograph_wasm_js_stores OBJECT wasm/js_stores.cpp wasm/js_v3_reads.cpp wasm/js_v3_writes.cpp wasm/memory_stores.cpp wasm/pglite_planner.cpp)
        target_link_libraries(neograph_wasm_js_stores PUBLIC neograph_program)
        # The adapters begin a publication with the first step of the transition state machine, a header of src/program.
        target_include_directories(neograph_wasm_js_stores PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
        target_compile_options(neograph_wasm_js_stores PRIVATE ${_neograph_wasm_codegen})
        if(TARGET neograph_zstd)
            target_include_directories(neograph_wasm_js_stores PRIVATE
                $<TARGET_PROPERTY:neograph_zstd,INTERFACE_INCLUDE_DIRECTORIES>)
            target_compile_definitions(neograph_wasm_js_stores PRIVATE
                $<TARGET_PROPERTY:neograph_zstd,INTERFACE_COMPILE_DEFINITIONS>
                NEOGRAPH_PROGRAM_HAS_ZSTD=1)
        endif()
        if(NEOGRAPH_BUILD_SQLITE)
            file(READ "${PROJECT_SOURCE_DIR}/wasm/sqlite_config.json" _neograph_wasm_sqlite_cfg_json)
            string(JSON _neograph_wasm_sqlite_mount_root GET "${_neograph_wasm_sqlite_cfg_json}" "mount_root")
            string(JSON _neograph_wasm_sqlite_db_filename GET "${_neograph_wasm_sqlite_cfg_json}" "database_filename")
            string(JSON _neograph_wasm_sqlite_memory_path GET "${_neograph_wasm_sqlite_cfg_json}" "memory_path")
            string(JSON _neograph_wasm_sqlite_default_journal GET "${_neograph_wasm_sqlite_cfg_json}" "default_journal_mode")
            target_sources(neograph_wasm_js_stores PRIVATE wasm/sqlite_stores.cpp)
            target_compile_definitions(neograph_wasm_js_stores PUBLIC
                NEOGRAPH_BUILD_SQLITE=1
                NEOGRAPH_WASM_SQLITE_MOUNT_ROOT="${_neograph_wasm_sqlite_mount_root}"
                NEOGRAPH_WASM_SQLITE_DB_FILENAME="${_neograph_wasm_sqlite_db_filename}"
                NEOGRAPH_WASM_SQLITE_MEMORY_PATH="${_neograph_wasm_sqlite_memory_path}"
                NEOGRAPH_WASM_SQLITE_DEFAULT_JOURNAL_MODE="${_neograph_wasm_sqlite_default_journal}")
        endif()
        configure_file("${PROJECT_SOURCE_DIR}/wasm/stores.mjs" "${CMAKE_BINARY_DIR}/wasm/stores.mjs" COPYONLY)
        configure_file("${PROJECT_SOURCE_DIR}/wasm/pglite_stores.mjs" "${CMAKE_BINARY_DIR}/wasm/pglite_stores.mjs" COPYONLY)
        configure_file("${PROJECT_SOURCE_DIR}/wasm/package.json.in" "${CMAKE_BINARY_DIR}/wasm/package.json" @ONLY)
    endif()

    # Persistent Program lifecycle adapter. Kept separate from the core
    # SQLite checkpoint target so consumers can opt into the dependency.
    if(NEOGRAPH_BUILD_SQLITE)
        set(_ng_sqlite_v3_schema_json "${PROJECT_SOURCE_DIR}/src/program/sqlite_v3_schema/sqlite_v3_schema.json")
        set(_ng_record_configuration_json "${PROJECT_SOURCE_DIR}/src/program/record_schema/configuration.json")
        set(_ng_sqlite_v3_schema_h "${CMAKE_CURRENT_BINARY_DIR}/generated/sqlite_v3_schema_generated.h")
        add_custom_command(
            OUTPUT "${_ng_sqlite_v3_schema_h}"
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/sqlite_v3_schema.py" generate
                --schema "${_ng_sqlite_v3_schema_json}"
                --record-configuration "${_ng_record_configuration_json}"
                --output "${_ng_sqlite_v3_schema_h}"
            DEPENDS "${PROJECT_SOURCE_DIR}/cmake/sqlite_v3_schema.py" "${_ng_sqlite_v3_schema_json}" "${_ng_record_configuration_json}"
            COMMENT "Generating SQLite v3 schema header"
            VERBATIM)
        add_custom_target(neograph_sqlite_v3_schema_codegen
            DEPENDS "${_ng_sqlite_v3_schema_h}")
        add_library(neograph_sqlite_v3
            src/program/sqlite_statement_cache.cpp
            src/program/sqlite_v3_gc.cpp
            src/program/sqlite_v3_reencode.cpp
            src/program/sqlite_v3_sql.cpp
            src/program/sqlite_v3_mixed_reads.cpp
            src/program/sqlite_v3_seeded_source.cpp
            src/program/sqlite_v3_source.cpp
            src/program/sqlite_v3_writer.cpp
            "${_ng_sqlite_v3_schema_h}"
        )
        add_dependencies(neograph_sqlite_v3 neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_sqlite_v3
            PUBLIC
                $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                $<INSTALL_INTERFACE:include>
            PRIVATE
                ${CMAKE_CURRENT_BINARY_DIR}/generated
        )
        target_compile_features(neograph_sqlite_v3 PUBLIC cxx_std_20)
        target_compile_definitions(neograph_sqlite_v3 PRIVATE NEOGRAPH_BUILDING_SQLITE_V3)
        if(NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS)
            target_compile_options(neograph_sqlite_v3 PRIVATE ${_neograph_wasm_codegen})
        endif()
        target_link_libraries(neograph_sqlite_v3
            PUBLIC neograph_program
            PRIVATE SQLite::SQLite3
        )
        add_library(neograph::sqlite_v3 ALIAS neograph_sqlite_v3)

        add_library(neograph_program_sqlite
            src/program/sqlite_store.cpp
            src/program/sqlite_transition_store.cpp
            src/program/sqlite_core_tool_grant_store.cpp
            src/program/sqlite_provider_call_broker.cpp
        )
        add_dependencies(neograph_program_sqlite neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_program_sqlite
            PUBLIC
                $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                $<INSTALL_INTERFACE:include>
            PRIVATE
                ${CMAKE_CURRENT_BINARY_DIR}/generated
        )
        target_compile_features(neograph_program_sqlite PUBLIC cxx_std_20)
        # The journal records which NeoGraph build encoded a call (#543).
        target_compile_definitions(neograph_program_sqlite PRIVATE NEOGRAPH_BUILDING_PROGRAM
            NEOGRAPH_VERSION_STR="${NEOGRAPH_VERSION}")
        if(NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS)
            target_compile_options(neograph_program_sqlite PRIVATE ${_neograph_wasm_codegen})
        endif()
        target_link_libraries(neograph_program_sqlite
            PUBLIC neograph_program
            PRIVATE neograph_sqlite_v3 SQLite::SQLite3
        )
        add_library(neograph::program_sqlite ALIAS neograph_program_sqlite)
    endif()
    # PostgreSQL-backed Program lifecycle adapter. It shares libpq with the
    # checkpoint adapter but keeps Program persistence as a separate target.
    if(NEOGRAPH_BUILD_POSTGRES)
        set(_ng_postgres_v3_schema_json "${PROJECT_SOURCE_DIR}/src/program/postgres_v3_schema/postgres_v3_schema.json")
        set(_ng_postgres_record_configuration_json "${PROJECT_SOURCE_DIR}/src/program/record_schema/configuration.json")
        set(_ng_postgres_v3_schema_h "${CMAKE_CURRENT_BINARY_DIR}/generated/postgres_v3_schema_generated.h")
        # Statements only tests use live in their own header in their own folder; no product target has that folder.
        set(_ng_postgres_v3_schema_test_h
            "${CMAKE_CURRENT_BINARY_DIR}/generated_test/postgres_v3_schema_test_generated.h")
        add_custom_command(
            OUTPUT "${_ng_postgres_v3_schema_h}" "${_ng_postgres_v3_schema_test_h}"
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/postgres_v3_schema.py" generate
                --schema "${_ng_postgres_v3_schema_json}"
                --record-configuration "${_ng_postgres_record_configuration_json}"
                --output "${_ng_postgres_v3_schema_h}"
                --test-output "${_ng_postgres_v3_schema_test_h}"
            DEPENDS "${PROJECT_SOURCE_DIR}/cmake/postgres_v3_schema.py"
                "${PROJECT_SOURCE_DIR}/src/program/postgres_v3_schema/postgres_reserved_words.json"
                "${_ng_postgres_v3_schema_json}"
                "${_ng_postgres_record_configuration_json}"
            COMMENT "Generating PostgreSQL v3 schema header"
            VERBATIM)
        add_custom_target(neograph_postgres_v3_schema_codegen
            DEPENDS "${_ng_postgres_v3_schema_h}" "${_ng_postgres_v3_schema_test_h}")
        add_library(neograph_program_postgres
            src/program/postgres_store.cpp
            src/program/postgres_transition_store.cpp
            src/program/postgres_v3_gc.cpp
            src/program/postgres_v3_reencode.cpp
            src/program/postgres_v3_source.cpp
            src/program/postgres_v3_writer.cpp
            src/program/postgres_v3_mixed_reads.cpp
            src/program/postgres_v3_seed.cpp
            "${_ng_postgres_v3_schema_h}"
        )
        add_dependencies(neograph_program_postgres neograph_postgres_v3_schema_codegen)
        target_include_directories(neograph_program_postgres
            PUBLIC
                $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                $<INSTALL_INTERFACE:include>
            PRIVATE
                ${CMAKE_CURRENT_BINARY_DIR}/generated
        )
        target_compile_features(neograph_program_postgres PUBLIC cxx_std_20)
        target_compile_definitions(neograph_program_postgres PRIVATE NEOGRAPH_BUILDING_PROGRAM)
        target_link_libraries(neograph_program_postgres
            PUBLIC neograph_program
            PRIVATE PostgreSQL::PostgreSQL
        )
        add_library(neograph::program_postgres ALIAS neograph_program_postgres)
    endif()
endif()

# The wasm32 checks (wasm/checks.cpp). They also exercise the Program native-plugin refusal when Program is built.
if(NEOGRAPH_BUILD_WASM)
    add_executable(neograph_wasm_checks wasm/checks.cpp)
    target_link_libraries(neograph_wasm_checks PRIVATE neograph_core)
    if(TARGET neograph_program)
        target_link_libraries(neograph_wasm_checks PRIVATE neograph_program)
        target_compile_definitions(neograph_wasm_checks PRIVATE NEOGRAPH_WASM_CHECKS_PROGRAM)
    endif()
    target_compile_options(neograph_wasm_checks PRIVATE ${_neograph_wasm_codegen})
    target_link_options(neograph_wasm_checks PRIVATE ${_neograph_wasm_link})
    set_target_properties(neograph_wasm_checks PROPERTIES
        OUTPUT_NAME checks
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/wasm")
endif()

# The Program store conformance suites against the JavaScript adapters, under Node (wasm/test/store_conformance_test.mjs).
# The suites of tests/ that every store backend meets (ProgramTransitionStoreConformance, ProgramStoreConformance and
# the graph migration capsule row) run in the single-thread build with the JavaScript backend of
# tests/fixtures/program_store_backends.h. Their cases that race two writers on threads take turns on the one thread.
if(NEOGRAPH_BUILD_WASM_STORE_TESTS)
    if(NOT NEOGRAPH_BUILD_WASM OR NOT TARGET neograph_wasm_js_stores)
        message(FATAL_ERROR "NEOGRAPH_BUILD_WASM_STORE_TESTS=ON needs NEOGRAPH_BUILD_WASM=ON and NEOGRAPH_BUILD_PROGRAM=ON")
    endif()
    if(NEOGRAPH_THREADS)
        message(FATAL_ERROR "NEOGRAPH_BUILD_WASM_STORE_TESTS=ON is the single-thread build: NEOGRAPH_THREADS=OFF")
    endif()
    include(FetchContent)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
        GIT_SHALLOW TRUE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    # No pthread: there is no thread to create in this build.
    set(gtest_disable_pthreads ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_executable(neograph_wasm_store_conformance EXCLUDE_FROM_ALL
        tests/test_program_transition_store.cpp
        tests/test_program_catalog.cpp
        tests/test_graph_migration_capsule.cpp
        wasm/test/js_store_deployment.cpp)
    target_include_directories(neograph_wasm_store_conformance PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_wasm_store_conformance PRIVATE neograph_wasm_js_stores neograph_program GTest::gtest_main)
    target_compile_definitions(neograph_wasm_store_conformance PRIVATE NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES)
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_wasm_store_conformance PRIVATE NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS)
    endif()
    # The suites are template-heavy and long: compile them for speed of the build, not of the run.
    target_compile_options(neograph_wasm_store_conformance PRIVATE -O1)
    set(_neograph_conformance_runtime_methods "callMain,UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8")
    set(_neograph_conformance_fs_flags "")
    if(NEOGRAPH_BUILD_SQLITE)
        set(_neograph_conformance_runtime_methods "callMain,UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8,FS,NODEFS")
        set(_neograph_conformance_fs_flags -sFILESYSTEM=1 -lnodefs.js)
    endif()
    target_link_options(neograph_wasm_store_conformance PRIVATE -O1 ${_neograph_wasm_link_checks}
                        -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=5242880
                        -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createStoreConformanceModule -sENVIRONMENT=node
                        -sINVOKE_RUN=0 -sEXIT_RUNTIME=1
                        -sEXPORTED_RUNTIME_METHODS=${_neograph_conformance_runtime_methods}
                        ${_neograph_conformance_fs_flags})
    set_target_properties(neograph_wasm_store_conformance PROPERTIES
        OUTPUT_NAME store_conformance
        SUFFIX ".mjs"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/wasm")

    # The adapters against a JavaScript store whose methods settle Promises in later tasks of the event loop
    # (wasm/test/js_stores_test.mjs drives it): a module with no main, whose host loop JavaScript pumps.
    add_executable(neograph_wasm_store_checks EXCLUDE_FROM_ALL wasm/store_checks.cpp)
    target_include_directories(neograph_wasm_store_checks PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_wasm_store_checks PRIVATE neograph_wasm_js_stores neograph_program)
    if(TARGET neograph_zstd AND TARGET neograph_zstd_dictbuilder)
        target_link_libraries(neograph_wasm_store_checks PRIVATE neograph_zstd_dictbuilder)
        target_include_directories(neograph_wasm_store_checks PRIVATE
            $<TARGET_PROPERTY:neograph_zstd,INTERFACE_INCLUDE_DIRECTORIES>
            ${PROJECT_SOURCE_DIR}/src/core)
        target_compile_definitions(neograph_wasm_store_checks PRIVATE
            $<TARGET_PROPERTY:neograph_zstd,INTERFACE_COMPILE_DEFINITIONS>
            NEOGRAPH_PROGRAM_HAS_ZSTD=1)
    endif()
    target_compile_options(neograph_wasm_store_checks PRIVATE -O1)
    set(_neograph_checks_runtime_methods "UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8")
    set(_neograph_checks_fs_flags "")
    if(NEOGRAPH_BUILD_SQLITE)
        set(_neograph_checks_runtime_methods "UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8,FS,NODEFS")
        set(_neograph_checks_fs_flags -sFILESYSTEM=1 -lnodefs.js)
    endif()
    target_link_options(neograph_wasm_store_checks PRIVATE -O1 ${_neograph_wasm_link_checks}
                        -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576
                        -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createStoreChecksModule -sENVIRONMENT=node
                        -sEXPORTED_RUNTIME_METHODS=${_neograph_checks_runtime_methods}
                        ${_neograph_checks_fs_flags} --no-entry)
    set_target_properties(neograph_wasm_store_checks PROPERTIES
        OUTPUT_NAME store_checks
        SUFFIX ".mjs"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/wasm")
endif()

# ===========================================================================
# neograph::async — asio-based async runtime (PoC stage)
#
# Experimental. Not yet exposed through public headers. Goal: run a
# single-core io_context that multiplexes many in-flight LLM / PG / MCP
# calls so one agent no longer needs one OS thread. See
# benchmarks/bench_async_fanout for the scaling measurement that
# justifies (or kills) the bigger refactor.
# ===========================================================================
if(NEOGRAPH_BUILD_ASYNC)
add_library(neograph_async
    src/async/async_smoke.cpp
    src/async/http_client.cpp
    # curl_h2_pool.cpp always compiles — its body is #ifdef'd on
    # NEOGRAPH_HAVE_LIBCURL so the destructor (referenced by
    # SchemaProvider::~SchemaProvider via unique_ptr<CurlH2Pool>)
    # always has a definition the linker can resolve, even when
    # the libcurl backend itself is disabled.
    src/async/curl_h2_pool.cpp
    src/async/conn_pool.cpp
    src/async/sse_parser.cpp
    src/async/ws_client.cpp
)
target_include_directories(neograph_async
    PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
)
target_compile_definitions(neograph_async PRIVATE NEOGRAPH_BUILDING_LIBRARY)
target_link_libraries(neograph_async PUBLIC asio OpenSSL::SSL OpenSSL::Crypto)
if(NEOGRAPH_USE_LIBCURL)
    # libcurl drives the opt-in HTTP/2 client (CurlH2Pool). Pulls in
    # HTTP/2 (via nghttp2), keep-alive pool, ALPN, and HTTP/3 if the
    # runtime libcurl was compiled with it.
    find_package(CURL REQUIRED)
    target_link_libraries(neograph_async PRIVATE CURL::libcurl)
    # PRIVATE: NEOGRAPH_HAVE_LIBCURL is consulted only inside
    # src/async/curl_h2_pool.cpp. Demoting from PUBLIC keeps the
    # build-time toggle out of consumer ABI — a downstream binary
    # built against a libcurl-less SDK shouldn't compile differently
    # vs one built against a libcurl-enabled SDK.
    target_compile_definitions(neograph_async PRIVATE NEOGRAPH_HAVE_LIBCURL)
endif()
# C++20 coroutines require this on GCC < 14 when using -std=c++20.
target_compile_features(neograph_async PUBLIC cxx_std_20)
add_library(neograph::async ALIAS neograph_async)

# Smoke binaries — dev-only; their *_main.cpp uses internal symbols
# (e.g. run_smoke) that aren't part of the engine's exported public
# surface. On Windows BUILD_SHARED_LIBS=ON they fail with LNK2019
# because run_smoke isn't NEOGRAPH_API-decorated, and there's no
# reason to ship them in a wheel either way. Gate behind
# NEOGRAPH_BUILD_EXAMPLES (default ON for source builds, OFF in the
# pyproject.toml cibw config).
if(NEOGRAPH_BUILD_EXAMPLES)
    add_executable(neograph_async_smoke src/async/async_smoke_main.cpp)
    target_link_libraries(neograph_async_smoke PRIVATE neograph_async)

    # Live-network smoke for the TLS path. Not in ctest (offline-safe
    # by default). Run manually after touching http_client.cpp's TLS
    # branch.
    add_executable(neograph_async_https_smoke src/async/async_https_smoke_main.cpp)
    target_link_libraries(neograph_async_https_smoke PRIVATE neograph_async)

    if(NEOGRAPH_USE_LIBCURL)
        # Libcurl-backend HTTP/2 smoke. Bench candidate: passes CF WAF (it
        # IS curl), gives us multiplexing + pool + future HTTP/3 for free.
        add_executable(neograph_h2_curl_smoke src/async/h2_curl_smoke_main.cpp)
        target_link_libraries(neograph_h2_curl_smoke PRIVATE CURL::libcurl)

        # Multiplex check — 5 parallel POSTs over libcurl HTTP/2.
        # NUM_CONNECTS should be 1 across all handles when multiplex works.
        add_executable(neograph_h2_curl_multiplex src/async/h2_curl_multiplex_main.cpp)
        target_link_libraries(neograph_h2_curl_multiplex PRIVATE CURL::libcurl)
    endif()
endif()
endif()  # NEOGRAPH_BUILD_ASYNC

# ===========================================================================
# neograph::postgres — PostgresCheckpointStore (libpq)
#
# Optional persistent CheckpointStore backed by PostgreSQL. Schema mirrors
# LangGraph's PostgresSaver (three tables: checkpoints, blobs, writes)
# with a `neograph_` prefix so a single database can host both NeoGraph
# and LangGraph state without name collisions.
# ===========================================================================
if(NEOGRAPH_BUILD_POSTGRES)
    add_library(neograph_postgres
        src/core/postgres_checkpoint.cpp
    )

    target_include_directories(neograph_postgres
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(neograph_postgres PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    target_link_libraries(neograph_postgres
        PUBLIC  neograph_core
        PRIVATE PostgreSQL::PostgreSQL
    )

    add_library(neograph::postgres ALIAS neograph_postgres)
endif()

# ===========================================================================
# neograph::sqlite — SqliteCheckpointStore (libsqlite3)
#
# Single-file persistent CheckpointStore. Same schema shape as the
# Postgres variant (neograph_* tables, blob dedup via ON CONFLICT) but
# zero server. Picked when the deployment is single-process / embedded
# / desktop-CLI.
# ===========================================================================
if(NEOGRAPH_BUILD_SQLITE)
    add_library(neograph_sqlite
        src/core/sqlite_checkpoint.cpp
        src/core/sqlite_evidence_ledger.cpp
        src/core/research_task_board.cpp
        src/core/sqlite_runtime_stores.cpp
        src/core/sqlite_tool_effect_broker.cpp
    )

    target_include_directories(neograph_sqlite
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(neograph_sqlite PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    # NEOGRAPH_SQLITE_MIN_VERSION as SQLite numbers its versions (sqlite3_libversion_number).
    string(REPLACE "." ";" _neograph_sqlite_floor "${NEOGRAPH_SQLITE_MIN_VERSION}")
    list(GET _neograph_sqlite_floor 0 _neograph_sqlite_floor_major)
    list(GET _neograph_sqlite_floor 1 _neograph_sqlite_floor_minor)
    list(GET _neograph_sqlite_floor 2 _neograph_sqlite_floor_patch)
    math(EXPR _neograph_sqlite_floor_number
        "${_neograph_sqlite_floor_major} * 1000000 + ${_neograph_sqlite_floor_minor} * 1000 + ${_neograph_sqlite_floor_patch}")
    target_compile_definitions(neograph_sqlite PRIVATE
        NEOGRAPH_SQLITE_MIN_VERSION_NUMBER=${_neograph_sqlite_floor_number})
    unset(_neograph_sqlite_floor)
    unset(_neograph_sqlite_floor_major)
    unset(_neograph_sqlite_floor_minor)
    unset(_neograph_sqlite_floor_patch)
    unset(_neograph_sqlite_floor_number)
    if(NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS)
        target_compile_options(neograph_sqlite PRIVATE ${_neograph_wasm_codegen})
    endif()
    target_link_libraries(neograph_sqlite
        PUBLIC  neograph_core
        PRIVATE SQLite::SQLite3
    )

    add_library(neograph::sqlite ALIAS neograph_sqlite)

    if(TARGET neograph_wasm_js_stores)
        target_link_libraries(neograph_wasm_js_stores PUBLIC neograph_sqlite)
        if(TARGET neograph_program_sqlite)
            target_link_libraries(neograph_wasm_js_stores PUBLIC neograph_program_sqlite)
        endif()
    endif()
    if(TARGET neograph_wasm_checks)
        target_link_libraries(neograph_wasm_checks PRIVATE neograph_sqlite)
        target_compile_definitions(neograph_wasm_checks PRIVATE
            NEOGRAPH_BUILD_SQLITE=1
            NEOGRAPH_WASM_CHECKS_SQLITE)
        target_link_options(neograph_wasm_checks PRIVATE -sFILESYSTEM=1)
        if(TARGET neograph_program_sqlite)
            target_link_libraries(neograph_wasm_checks PRIVATE neograph_program_sqlite)
        endif()
    endif()
    if(TARGET neograph_wasm_store_conformance)
        target_compile_definitions(neograph_wasm_store_conformance PRIVATE
            NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
            NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT)
        target_link_libraries(neograph_wasm_store_conformance PRIVATE SQLite::SQLite3)
    endif()

    # A build without threads cannot build the tests, which need OS threads: what the store does there (no commit
    # queue; its asynchronous writes refuse) is checked by a program of its own, `ctest -R
    # SqliteCheckpointStoreWithoutThreads` in such a build.
    option(NEOGRAPH_BUILD_SINGLE_THREAD_CHECKS
           "Build the checks of a build without threads (needs NEOGRAPH_THREADS=OFF)" OFF)
    if(NEOGRAPH_BUILD_SINGLE_THREAD_CHECKS)
        if(NEOGRAPH_THREADS)
            message(FATAL_ERROR "NEOGRAPH_BUILD_SINGLE_THREAD_CHECKS=ON is for a build without threads: NEOGRAPH_THREADS=OFF")
        endif()
        add_executable(neograph_sqlite_without_threads_check tests/sqlite_checkpoint_without_threads.cpp)
        target_link_libraries(neograph_sqlite_without_threads_check PRIVATE neograph::sqlite)
        enable_testing()
        add_test(NAME SqliteCheckpointStoreWithoutThreads
                 COMMAND neograph_sqlite_without_threads_check ${CMAKE_CURRENT_BINARY_DIR}/sqlite_without_threads_check)
        # A store that queued its write here would wait for an answer that this build cannot deliver: the bound ends
        # such a run as a failure.
        set_tests_properties(SqliteCheckpointStoreWithoutThreads PROPERTIES TIMEOUT 120)
    endif()
endif()

# ===========================================================================
# neograph::llm — Typed SchemaProvider and Agent
# ===========================================================================
if(NEOGRAPH_BUILD_LLM)
    add_library(neograph_llm
        src/llm/schema_provider.cpp
        src/llm/agent.cpp
    )

    target_include_directories(neograph_llm
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(neograph_llm PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    # SchemaProvider::runtime (through neograph_core) is the client API; the libcurl backend that
    # constructs a client lives in SchemaProvider::transport, linked only here. It is PUBLIC so that
    # code constructing an sp::runtime::Client next to neograph::llm links it as well, also against
    # shared libraries, which do not pass PRIVATE dependencies on to executables.
    target_link_libraries(neograph_llm PUBLIC neograph_core)
    if(NEOGRAPH_LLM_HOST_ONLY)
        # No libcurl transport and no neograph::async: SchemaProvider is built with the host's executor and
        # transport (WebAssembly: sp_js_host), and TLS is the host's.
        if(NEOGRAPH_BUILD_WASM OR NEOGRAPH_BUILD_WASM_JS)
            target_compile_options(neograph_llm PRIVATE ${_neograph_wasm_codegen})
        endif()
    else()
        target_link_libraries(neograph_llm
            PUBLIC  SchemaProvider::transport
            PRIVATE neograph_async
        )
        target_compile_definitions(neograph_llm PRIVATE NEOGRAPH_HAVE_SP_TRANSPORT)
    endif()

    add_library(neograph::llm ALIAS neograph_llm)

    # The wasm32 checks also run a blocking run against a host-pumped provider.
    if(TARGET neograph_wasm_checks)
        target_link_libraries(neograph_wasm_checks PRIVATE neograph_llm)
        target_compile_definitions(neograph_wasm_checks PRIVATE NEOGRAPH_WASM_CHECKS_LLM)
    endif()

    # The JavaScript module (wasm/module.cpp, wasm/neograph.mjs): a graph engine whose model calls go through the
    # host's fetch. Its glue and its .wasm are written to the build directory's wasm/.
    if(NEOGRAPH_BUILD_WASM_JS)
        add_executable(neograph_js wasm/module.cpp wasm/js_host_callbacks.cpp)
        target_link_libraries(neograph_js PRIVATE neograph_llm neograph_core SchemaProvider::js_host)
        target_include_directories(neograph_js PRIVATE ${PROJECT_SOURCE_DIR}/src/core)
        set(_neograph_js_with_sqlite OFF)
        # The Program API of the module (wasm/programs.cpp): compile and admit a Program from its source, start a run,
        # observe its events, resume, fork, cancel. It needs the Program component; a JavaScript source needs the
        # QuickJS control runtime as well, and without it only a document source is accepted. A module without it
        # (NEOGRAPH_WASM_JS_PROGRAMS=OFF) runs graphs only, and neograph.mjs says so from programs().
        if(NEOGRAPH_WASM_JS_PROGRAMS AND TARGET neograph_program)
            target_sources(neograph_js PRIVATE wasm/programs.cpp)
            target_compile_definitions(neograph_js PRIVATE NEOGRAPH_WASM_JS_PROGRAMS=1)
            target_link_libraries(neograph_js PRIVATE neograph_program)
            target_include_directories(neograph_js PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
            if(TARGET neograph_wasm_js_stores)
                # The Program stores of a JavaScript host (wasm/js_stores.h); stores.mjs is copied beside the module.
                target_link_libraries(neograph_js PRIVATE neograph_wasm_js_stores)
                target_compile_definitions(neograph_js PRIVATE NEOGRAPH_JS_STORES)
            endif()
            if(NEOGRAPH_BUILD_SQLITE)
                set(_neograph_js_with_sqlite ON)
                target_link_libraries(neograph_js PRIVATE neograph_sqlite)
                target_compile_definitions(neograph_js PRIVATE NEOGRAPH_BUILD_SQLITE=1)
                if(TARGET neograph_program_sqlite)
                    target_link_libraries(neograph_js PRIVATE neograph_program_sqlite)
                endif()
            endif()
        endif()
        target_compile_options(neograph_js PRIVATE ${_neograph_wasm_codegen})
        if(_neograph_js_with_sqlite)
            set(_neograph_js_runtime_methods "UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8,FS,NODEFS")
            set(_neograph_js_fs_flags -sFILESYSTEM=1 -lnodefs.js)
        else()
            set(_neograph_js_runtime_methods "UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8")
            set(_neograph_js_fs_flags)
        endif()
        target_link_options(neograph_js PRIVATE -O3 ${_neograph_wasm_link_checks}
                            -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576
                            -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createNeoGraphModule
                            -sENVIRONMENT=web,worker,node
                            -sEXPORTED_RUNTIME_METHODS=${_neograph_js_runtime_methods}
                            ${_neograph_js_fs_flags} --no-entry)
        set_target_properties(neograph_js PROPERTIES
            OUTPUT_NAME neograph_module
            SUFFIX ".mjs"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/wasm")
        # The API beside the module it wraps; a change to it reconfigures and copies it again.
        configure_file("${PROJECT_SOURCE_DIR}/wasm/neograph.mjs" "${CMAKE_BINARY_DIR}/wasm/neograph.mjs" COPYONLY)
        configure_file("${PROJECT_SOURCE_DIR}/wasm/neograph.d.ts" "${CMAKE_BINARY_DIR}/wasm/neograph.d.ts" COPYONLY)
        # neograph.mjs imports the bridge to the host's stores, a module of its own that a module without Program support
        # does not use.
        configure_file("${PROJECT_SOURCE_DIR}/wasm/stores.mjs" "${CMAKE_BINARY_DIR}/wasm/stores.mjs" COPYONLY)
        configure_file("${PROJECT_SOURCE_DIR}/wasm/pglite_stores.mjs" "${CMAKE_BINARY_DIR}/wasm/pglite_stores.mjs" COPYONLY)
        configure_file("${PROJECT_SOURCE_DIR}/wasm/package.json.in" "${CMAKE_BINARY_DIR}/wasm/package.json" @ONLY)
    endif()
endif()

# ===========================================================================
# MCP shared values, client, stdio server, and Streamable HTTP server (none link neograph::async or OpenSSL).
# ===========================================================================
if((NEOGRAPH_BUILD_MCP_CLIENT OR NEOGRAPH_BUILD_MCP_SERVER OR NEOGRAPH_BUILD_MCP_HTTP_SERVER)
   AND NOT NEOGRAPH_WASM_HOST AND NEOGRAPH_THREADS)
    include(cmake/NeoGraphNeomcp.cmake)
elseif(NEOGRAPH_BUILD_MCP_CLIENT OR NEOGRAPH_BUILD_MCP_SERVER OR NEOGRAPH_BUILD_MCP_HTTP_SERVER)
    message(FATAL_ERROR
        "MCP components require neomcp (OS threads, non-WASM host); pass -DNEOGRAPH_BUILD_MCP=OFF -DNEOGRAPH_BUILD_MCP_CLIENT=OFF -DNEOGRAPH_BUILD_MCP_SERVER=OFF -DNEOGRAPH_BUILD_MCP_HTTP_SERVER=OFF.")
else()
    set(NEOGRAPH_HAS_NEOMCP OFF)
endif()

if(NEOGRAPH_BUILD_MCP_CLIENT OR NEOGRAPH_BUILD_MCP_SERVER)
    add_library(neograph_mcp_types
        src/mcp/types.cpp
        src/mcp/json_schema.cpp
    )
    set_source_files_properties(src/mcp/json_schema.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fvisibility=hidden;-fvisibility-inlines-hidden>")
    target_include_directories(neograph_mcp_types
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_definitions(neograph_mcp_types PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    target_link_libraries(neograph_mcp_types PUBLIC neograph_core)
    if(NEOGRAPH_HAS_NEOMCP)
        target_link_libraries(neograph_mcp_types PRIVATE neomcp::schema)
        if(NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS AND BUILD_SHARED_LIBS)
            target_link_options(neograph_mcp_types PRIVATE ${NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS})
        endif()
    endif()
    add_library(neograph::mcp_types ALIAS neograph_mcp_types)
endif()

if(NEOGRAPH_BUILD_MCP_CLIENT)
    add_library(neograph_mcp
        src/mcp/client.cpp
        src/mcp/hook_rpc.cpp
    )
    set_source_files_properties(src/mcp/client.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fvisibility=hidden;-fvisibility-inlines-hidden>")

    target_include_directories(neograph_mcp
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    # The client names the library's version in clientInfo.
    target_compile_definitions(neograph_mcp PRIVATE NEOGRAPH_BUILDING_LIBRARY
        NEOGRAPH_VERSION_STR="${NEOGRAPH_VERSION}")
    target_link_libraries(neograph_mcp
        PUBLIC  neograph_core neograph_mcp_types
    )
    if(NEOGRAPH_HAS_NEOMCP)
        target_link_libraries(neograph_mcp
            PRIVATE neomcp::client neomcp::client_http)
        if(TARGET neomcp::client_stdio)
            target_link_libraries(neograph_mcp PRIVATE neomcp::client_stdio)
        endif()
        if(NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS AND BUILD_SHARED_LIBS)
            target_link_options(neograph_mcp PRIVATE ${NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS})
        endif()
    endif()

    add_library(neograph::mcp ALIAS neograph_mcp)
endif()

if(NEOGRAPH_BUILD_MCP_SERVER)
    add_library(neograph_mcp_server
        src/mcp/server.cpp
    )
    set_source_files_properties(src/mcp/server.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fvisibility=hidden;-fvisibility-inlines-hidden>")
    target_include_directories(neograph_mcp_server
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_definitions(neograph_mcp_server PRIVATE
        NEOGRAPH_BUILDING_LIBRARY NEOGRAPH_BUILDING_MCP_SERVER)
    target_link_libraries(neograph_mcp_server
        PUBLIC neograph_core neograph_mcp_types
    )
    if(NEOGRAPH_HAS_NEOMCP)
        target_link_libraries(neograph_mcp_server
            PRIVATE neomcp::server neomcp::stdio)
        if(NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS AND BUILD_SHARED_LIBS)
            target_link_options(neograph_mcp_server PRIVATE ${NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS})
        endif()
    endif()
    add_library(neograph::mcp_server ALIAS neograph_mcp_server)
endif()
if(NEOGRAPH_BUILD_MCP_SERVER AND NEOGRAPH_BUILD_PROGRAM)
    add_library(neograph_harness
        src/mcp/harness.cpp
        src/mcp/tenant.cpp
        src/mcp/harness_file_store.cpp
        src/mcp/harness_journal.cpp
        src/mcp/harness_provider.cpp
        src/mcp/harness_host_agent.cpp
        src/mcp/harness_program_translator.cpp
        src/mcp/harness_program_store.cpp
        src/mcp/harness_program_host.cpp
        src/harness/contract.cpp
    )
    if(NEOGRAPH_BUILD_MCP_CLIENT)
        target_sources(neograph_harness PRIVATE
            src/mcp/harness_mcp_backend.cpp
            src/mcp/adoption.cpp
        )
    endif()
    if(NEOGRAPH_BUILD_A2A)
        target_sources(neograph_harness PRIVATE src/a2a/harness_backend.cpp)
    endif()
    target_include_directories(neograph_harness
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src/core
    )
    target_compile_options(neograph_harness PRIVATE ${NEOGRAPH_ENUM_SWITCH_ERROR_OPTIONS})
    target_compile_definitions(neograph_harness PRIVATE
        NEOGRAPH_BUILDING_LIBRARY NEOGRAPH_BUILDING_HARNESS)
    target_link_libraries(neograph_harness
        PUBLIC neograph_program neograph_mcp_server
    )
    if(NEOGRAPH_BUILD_MCP_CLIENT)
        target_link_libraries(neograph_harness PUBLIC neograph_mcp)
    endif()
    if(NEOGRAPH_BUILD_A2A)
        target_link_libraries(neograph_harness PUBLIC neograph_a2a)
    endif()
    add_library(neograph::harness ALIAS neograph_harness)
endif()


if(TARGET neograph_harness AND NEOGRAPH_BUILD_SQLITE)
    add_library(neograph_mcp_sqlite
        src/mcp/sqlite_harness_store.cpp
    )
    add_dependencies(neograph_mcp_sqlite neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_mcp_sqlite
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_features(neograph_mcp_sqlite PUBLIC cxx_std_20)
    target_compile_definitions(neograph_mcp_sqlite PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    if(NEOGRAPH_BUILD_TESTS)
        target_compile_definitions(neograph_mcp_sqlite PRIVATE NEOGRAPH_TESTING)
    endif()
    target_link_libraries(neograph_mcp_sqlite
        PUBLIC neograph_harness
        PRIVATE neograph_sqlite_v3 SQLite::SQLite3
    )
    add_library(neograph::mcp_sqlite ALIAS neograph_mcp_sqlite)
endif()

if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
    if(NOT NEOGRAPH_BUILD_MCP_SERVER)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_MCP_HTTP_SERVER=ON requires "
            "NEOGRAPH_BUILD_MCP_SERVER=ON")
    endif()
    add_library(neograph_mcp_http_server
        src/mcp/http_server.cpp
    )
    set_source_files_properties(src/mcp/http_server.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fvisibility=hidden;-fvisibility-inlines-hidden>")
    target_include_directories(neograph_mcp_http_server
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_definitions(neograph_mcp_http_server PRIVATE
        NEOGRAPH_BUILDING_LIBRARY)
    target_link_libraries(neograph_mcp_http_server
        PUBLIC neograph_mcp_server)
    if(NEOGRAPH_HAS_NEOMCP)
        target_link_libraries(neograph_mcp_http_server PRIVATE neomcp::http)
        if(NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS AND BUILD_SHARED_LIBS)
            target_link_options(neograph_mcp_http_server PRIVATE ${NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS})
        endif()
    endif()
    add_library(neograph::mcp_http_server ALIAS neograph_mcp_http_server)
endif()

# ===========================================================================
# neograph::a2a — Agent-to-Agent client (JSON-RPC over Streamable HTTP)
# ===========================================================================
if(NEOGRAPH_BUILD_A2A)
    add_library(neograph_a2a
        src/a2a/types.cpp
        src/a2a/ids.cpp
        src/a2a/collaboration.cpp
        src/a2a/client.cpp
        src/a2a/server.cpp
        src/a2a/a2a_caller_node.cpp
        src/a2a/agent_card_candidate.cpp
    )

    if(NEOGRAPH_BUILD_PROGRAM)
        target_sources(neograph_a2a PRIVATE src/a2a/program_adapter.cpp)
        target_compile_features(neograph_a2a PUBLIC cxx_std_20)
        target_compile_definitions(neograph_a2a PUBLIC NEOGRAPH_A2A_PROGRAM)
    endif()

    target_include_directories(neograph_a2a
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(neograph_a2a PRIVATE NEOGRAPH_BUILDING_LIBRARY)
    target_link_libraries(neograph_a2a
        PUBLIC  neograph_core
        PRIVATE neograph_async httplib OpenSSL::SSL OpenSSL::Crypto
    )
    if(NEOGRAPH_BUILD_PROGRAM)
        target_link_libraries(neograph_a2a PUBLIC neograph_program)
    endif()

    add_library(neograph::a2a ALIAS neograph_a2a)
endif()
if(TARGET neograph_harness AND NEOGRAPH_BUILD_A2A)
    target_sources(neograph_harness PRIVATE src/a2a/harness_backend.cpp)
    target_link_libraries(neograph_harness PUBLIC neograph_a2a)
endif()


# ===========================================================================
# neograph::acp — Agent Client Protocol server (JSON-RPC over stdio)
#
# Editor↔agent protocol — analogous to LSP, popularised by Zed +
# Gemini CLI + Neovim/CodeCompanion. Exposes a NeoGraph engine as the
# "agent" side. The default transport is newline-delimited JSON over
# std::cin/std::cout, which is what every editor uses to talk to a
# locally-launched agent sub-process. The library depends on Core only.
# The experimental remote transports (Streamable HTTP and WebSocket, which
# follow a draft of the protocol) are a separate opt-in library below.
# ===========================================================================
if(NEOGRAPH_BUILD_ACP)
    add_library(neograph_acp
        src/acp/types.cpp
        src/acp/server.cpp
    )

    target_include_directories(neograph_acp
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(neograph_acp PRIVATE NEOGRAPH_BUILDING_LIBRARY
        NEOGRAPH_VERSION_STR="${NEOGRAPH_VERSION}")
    target_link_libraries(neograph_acp
        PUBLIC neograph_core
    )
    # Client-supplied stdio MCP servers (session/new mcpServers) are started
    # with NeoGraph's own MCP client when it is built.
    if(NEOGRAPH_BUILD_MCP_CLIENT)
        target_link_libraries(neograph_acp PRIVATE neograph_mcp)
        target_compile_definitions(neograph_acp PRIVATE NEOGRAPH_ACP_MCP)
    endif()

    add_library(neograph::acp ALIAS neograph_acp)
endif()

# neograph::acp_http_server — EXPERIMENTAL ACP over Streamable HTTP and
# WebSocket (src/acp/http_server.cpp). Opt-in and off by default: it needs
# cpp-httplib and OpenSSL, which neograph::acp does not.
if(NEOGRAPH_BUILD_ACP_HTTP_SERVER)
    if(NOT NEOGRAPH_BUILD_ACP)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_ACP_HTTP_SERVER=ON requires NEOGRAPH_BUILD_ACP=ON")
    endif()
    add_library(neograph_acp_http_server
        src/acp/http_server.cpp
    )
    target_include_directories(neograph_acp_http_server
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_definitions(neograph_acp_http_server PRIVATE
        NEOGRAPH_BUILDING_LIBRARY
        CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(neograph_acp_http_server
        PUBLIC neograph_acp
        PRIVATE httplib OpenSSL::SSL OpenSSL::Crypto)
    add_library(neograph::acp_http_server ALIAS neograph_acp_http_server)
endif()

# ===========================================================================
# neograph::grpc_client — schema-driven gRPC client via SchemaProvider::grpc.
# ===========================================================================
if(_neograph_build_grpc_client)
    set(_ng_grpc_bundle "${PROJECT_SOURCE_DIR}/proto/neograph.grpc-bundle.json")
    set(_ng_grpc_client_gen "${CMAKE_CURRENT_BINARY_DIR}/grpc_client_gen")
    file(MAKE_DIRECTORY "${_ng_grpc_client_gen}")

    add_custom_command(
        OUTPUT "${_ng_grpc_client_gen}/neograph_proto_bundle.h"
        COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/scripts/embed_grpc_bundle.py"
                --input "${_ng_grpc_bundle}"
                --output "${_ng_grpc_client_gen}/neograph_proto_bundle.h"
        DEPENDS
            "${_ng_grpc_bundle}"
            "${PROJECT_SOURCE_DIR}/scripts/embed_grpc_bundle.py"
        COMMENT "Embedding NeoGraph gRPC schema bundle"
        VERBATIM)

    add_library(neograph_grpc_client
        "${_ng_grpc_client_gen}/neograph_proto_bundle.h"
        src/grpc/client_options.cpp
        src/grpc/grpc_checkpoint_client.cpp
        src/grpc/grpc_remote_tool.cpp
        src/grpc/graph_client.cpp
        src/grpc/grpc_tool.cpp
    )
    target_include_directories(neograph_grpc_client
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            $<BUILD_INTERFACE:${_ng_grpc_client_gen}>
    )
    target_compile_definitions(neograph_grpc_client
        PRIVATE NEOGRAPH_BUILDING_GRPC_CLIENT
        PUBLIC  NEOGRAPH_HAVE_GRPC_CLIENT)
    target_link_libraries(neograph_grpc_client
        PUBLIC  neograph_core SchemaProvider::grpc SchemaProvider::transport
    )
    target_compile_features(neograph_grpc_client PUBLIC cxx_std_20)
    add_library(neograph::grpc_client ALIAS neograph_grpc_client)
endif()

# ===========================================================================
# neograph::grpc — expose a compiled GraphEngine over gRPC.
#
# Opt-in only (NEOGRAPH_BUILD_GRPC, default OFF). When ON, protoc +
# the grpc_cpp_plugin generate neograph.pb.* / neograph.grpc.pb.* into
# the build tree, and graph_service.cpp implements the service against
# neograph_core. Independent of MCP — this is NeoGraph's own gRPC API.
#
# The default CI build leaves this OFF. The separate grpc-graph-contract
# CI job installs the toolchain and builds/runs the opt-in host suite.
# ===========================================================================
if(NEOGRAPH_BUILD_GRPC)
    set(_ng_proto "${PROJECT_SOURCE_DIR}/proto/neograph.proto")
    set(_ng_proto_dir "${PROJECT_SOURCE_DIR}/proto")
    set(_ng_grpc_gen "${CMAKE_CURRENT_BINARY_DIR}/grpc_gen")
    file(MAKE_DIRECTORY "${_ng_grpc_gen}")

    get_target_property(_grpc_plugin gRPC::grpc_cpp_plugin LOCATION)

    add_custom_command(
        OUTPUT
            "${_ng_grpc_gen}/neograph.pb.cc"
            "${_ng_grpc_gen}/neograph.pb.h"
            "${_ng_grpc_gen}/neograph.grpc.pb.cc"
            "${_ng_grpc_gen}/neograph.grpc.pb.h"
        COMMAND protobuf::protoc
        ARGS --proto_path=${_ng_proto_dir}
             --cpp_out=${_ng_grpc_gen}
             --grpc_out=${_ng_grpc_gen}
             --plugin=protoc-gen-grpc=${_grpc_plugin}
             ${_ng_proto}
        DEPENDS "${_ng_proto}"
        COMMENT "protoc: neograph.proto → C++ + gRPC stubs"
        VERBATIM)

    add_library(neograph_grpc
        "${_ng_grpc_gen}/neograph.pb.cc"
        "${_ng_grpc_gen}/neograph.grpc.pb.cc"
        src/grpc/error_details.cpp
        src/grpc/graph_service.cpp
        src/grpc/grpc_checkpoint.cpp
        src/grpc/serve.cpp
        src/grpc/tool_service.cpp
    )
    target_include_directories(neograph_grpc
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${_ng_grpc_gen}>
            $<INSTALL_INTERFACE:include>
    )
    # Health reports the library's version.
    target_compile_definitions(neograph_grpc
        PRIVATE NEOGRAPH_BUILDING_LIBRARY
                NEOGRAPH_VERSION_STR="${NEOGRAPH_VERSION}"
        PUBLIC  NEOGRAPH_HAVE_GRPC)
    target_link_libraries(neograph_grpc
        PUBLIC  neograph_grpc_client protobuf::libprotobuf gRPC::grpc++
    )
    target_compile_features(neograph_grpc PUBLIC cxx_std_20)
    add_library(neograph::grpc ALIAS neograph_grpc)
endif()

# ===========================================================================
# neograph::util — Utilities (RequestQueue, header-only)
# ===========================================================================
if(NEOGRAPH_BUILD_UTIL)
    add_library(neograph_util INTERFACE)

    target_include_directories(neograph_util
        INTERFACE
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )

    target_link_libraries(neograph_util
        INTERFACE neograph_core concurrentqueue
    )

    add_library(neograph::util ALIAS neograph_util)
endif()

# Shared-library ABI policy: pre-v1 releases intentionally share ABI generation
# 0 and may announce mandatory rebuild boundaries. Version 1.0 starts the stable
# generation 1 contract. CMake ignores these naming properties for static
# archives and applies the platform-appropriate convention to shared libraries.
set(_NEOGRAPH_VERSIONED_LIBRARY_TARGETS
    neograph_core
    neograph_program
    neograph_sqlite_v3
    neograph_program_postgres
    neograph_program_sqlite
    neograph_async
    neograph_postgres
    neograph_sqlite
    neograph_llm
    neograph_mcp_types
    neograph_mcp
    neograph_mcp_server
    neograph_harness
    neograph_mcp_sqlite
    neograph_mcp_http_server
    neograph_a2a
    neograph_acp
    neograph_acp_http_server
    neograph_grpc_client
    neograph_grpc)
if(UNIX AND NOT APPLE)
    set(_NEOGRAPH_LIBRARY_INSTALL_RPATH "$ORIGIN")
elseif(APPLE)
    set(_NEOGRAPH_LIBRARY_INSTALL_RPATH "@loader_path")
endif()
foreach(_target IN LISTS _NEOGRAPH_VERSIONED_LIBRARY_TARGETS)
    if(TARGET ${_target})
        set_target_properties(${_target} PROPERTIES
            VERSION ${PROJECT_VERSION}
            SOVERSION ${PROJECT_VERSION_MAJOR}
            INSTALL_RPATH "${_NEOGRAPH_LIBRARY_INSTALL_RPATH}")
    endif()
endforeach()
unset(_NEOGRAPH_VERSIONED_LIBRARY_TARGETS)
unset(_NEOGRAPH_LIBRARY_INSTALL_RPATH)

# ===========================================================================
# Installable Harness MCP host. Kept opt-in so library-only and wheel builds do
# not silently gain an executable or provider/runtime dependencies.
# ===========================================================================
if(NEOGRAPH_BUILD_HARNESS_MCP_BINARY)
    if(NOT TARGET neograph_harness OR NOT NEOGRAPH_BUILD_LLM)
        message(FATAL_ERROR
            "NEOGRAPH_BUILD_HARNESS_MCP_BINARY=ON requires "
            "NEOGRAPH_BUILD_PROGRAM=ON, NEOGRAPH_BUILD_MCP_SERVER=ON, and "
            "NEOGRAPH_BUILD_LLM=ON")
    endif()
    add_executable(neograph_harness_mcp examples/60_harness_mcp_server.cpp)
    set_target_properties(neograph_harness_mcp PROPERTIES
        OUTPUT_NAME neograph-harness-mcp)
    target_link_libraries(neograph_harness_mcp PRIVATE
        neograph::harness neograph::llm)
    if(NEOGRAPH_BUILD_SQLITE)
        target_link_libraries(neograph_harness_mcp PRIVATE
            neograph::sqlite neograph::mcp_sqlite)
        target_compile_definitions(neograph_harness_mcp PRIVATE
            NEOGRAPH_HARNESS_HAVE_SQLITE)
    endif()
    if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
        target_link_libraries(neograph_harness_mcp PRIVATE
            neograph::mcp_http_server OpenSSL::Crypto)
        target_compile_definitions(neograph_harness_mcp PRIVATE
            NEOGRAPH_HARNESS_HAVE_HTTP)
    endif()
    install(TARGETS neograph_harness_mcp
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# ===========================================================================
# Examples
# ===========================================================================
if(NEOGRAPH_BUILD_EXAMPLES)
    # P8 public SDK quickstarts.  Keep the Core example outside the LLM gate so
    # a minimal Core-only build remains a valid first build; Program is opt-in
    # and follows the existing NEOGRAPH_BUILD_PROGRAM boundary.
    add_executable(example_core_quickstart examples/62_core_quickstart.cpp)
    target_link_libraries(example_core_quickstart PRIVATE neograph::core)

    if(NEOGRAPH_BUILD_PROGRAM)
        add_executable(example_program_quickstart examples/63_program_quickstart.cpp)
        target_link_libraries(example_program_quickstart PRIVATE neograph::program)

        # External retrievers return immutable ProgramVersion candidates; this
        # example shows NeoGraph's Catalog/adapter/runtime verification boundary.
        add_executable(example_topology_retrieval examples/64_topology_retrieval.cpp)
        target_link_libraries(example_topology_retrieval PRIVATE neograph::program)

        # Plan intake and plan repair with a scripted planner: offline, no provider.
        add_executable(example_program_plan_intake examples/70_program_plan_intake.cpp)
        target_link_libraries(example_program_plan_intake PRIVATE neograph::program)
    endif()

    if(NEOGRAPH_BUILD_LLM)
        add_executable(example_react_agent examples/01_react_agent.cpp)
        target_link_libraries(example_react_agent PRIVATE neograph::core neograph::llm cppdotenv)

        # Issue #4 / PR #10 showcase — outer asio + co_spawn + co_await
        # engine->run_stream_async with SchemaProvider("openai_responses")
        # streaming. The exact shape that segfaulted pre-PR-#10.
        add_executable(example_react_async_streaming examples/40_react_async_streaming.cpp)
        target_link_libraries(example_react_async_streaming PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_custom_graph examples/02_custom_graph.cpp)
        target_link_libraries(example_custom_graph PRIVATE neograph::core neograph::llm)

        add_executable(example_checkpoint_hitl examples/04_checkpoint_hitl.cpp)
        target_link_libraries(example_checkpoint_hitl PRIVATE neograph::core neograph::llm)

        add_executable(example_subgraph examples/06_subgraph.cpp)
        target_link_libraries(example_subgraph PRIVATE neograph::core neograph::llm)

        add_executable(example_intent_routing examples/07_intent_routing.cpp)
        target_link_libraries(example_intent_routing PRIVATE neograph::core neograph::llm)

        add_executable(example_state_management examples/08_state_management.cpp)
        target_link_libraries(example_state_management PRIVATE neograph::core neograph::llm)

        add_executable(example_rag_agent examples/12_rag_agent.cpp)
        target_link_libraries(example_rag_agent PRIVATE neograph::core neograph::llm httplib OpenSSL::SSL OpenSSL::Crypto cppdotenv)

        add_executable(example_openrouter_responses_sse examples/13_openrouter_responses_sse.cpp)
        target_link_libraries(example_openrouter_responses_sse PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_openrouter_responses_tools_sse examples/34_openrouter_responses_tools_sse.cpp)
        target_link_libraries(example_openrouter_responses_tools_sse PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_plan_executor examples/14_plan_executor.cpp)
        target_link_libraries(example_plan_executor PRIVATE neograph::core)

        add_executable(example_reflexion examples/15_reflexion.cpp)
        target_link_libraries(example_reflexion PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_tree_of_thoughts examples/16_tree_of_thoughts.cpp)
        target_link_libraries(example_tree_of_thoughts PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_self_ask examples/17_self_ask.cpp)
        target_link_libraries(example_self_ask PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_multi_agent_debate examples/18_multi_agent_debate.cpp)
        target_link_libraries(example_multi_agent_debate PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_rewoo examples/19_rewoo.cpp)
        target_link_libraries(example_rewoo PRIVATE neograph::core neograph::llm cppdotenv)

        add_executable(example_deep_research examples/25_deep_research.cpp)
        target_link_libraries(example_deep_research PRIVATE neograph::core neograph::llm httplib OpenSSL::SSL OpenSSL::Crypto cppdotenv)

        # Example 27: async concurrent runs (Stage 3 / Sem 4.1).
        # Demonstrates engine->run_async() under asio::io_context.
        add_executable(example_async_concurrent_runs examples/27_async_concurrent_runs.cpp)
        target_link_libraries(example_async_concurrent_runs PRIVATE neograph::core)

        # Example 56: conversation history compaction (neograph::history).
        # Offline — MockProvider returns a canned summary, no API key.
        # neograph::async only for the run_sync bridge in the demo.
        add_executable(example_history_compaction examples/56_history_compaction.cpp)
        # Constructs an sp::runtime::Client itself, hence the SchemaProvider transport.
        target_link_libraries(example_history_compaction PRIVATE
            neograph::core neograph::async SchemaProvider::transport)

        # Example 28: Corrective RAG (arXiv:2401.15884) over /v1/responses.
        # Links neograph::async explicitly: 28/29/30 directly call
        # neograph::async::async_post(). Worked transitively under STATIC
        # builds (neograph::llm pulls neograph::async PRIVATE), but SHARED
        # libs don't propagate PRIVATE deps to executables — needs to be
        # spelled out so BUILD_SHARED_LIBS=ON also links cleanly.
        add_executable(example_corrective_rag examples/28_corrective_rag.cpp)
        target_link_libraries(example_corrective_rag PRIVATE neograph::core neograph::llm neograph::async cppdotenv)

        # Example 29: /v1/responses raw envelope dump — debug / pedagogy aid.
        add_executable(example_responses_envelope examples/29_responses_envelope.cpp)
        target_link_libraries(example_responses_envelope PRIVATE neograph::core neograph::llm neograph::async cppdotenv)

        # Example 30: reasoning_effort tradeoff sweep on /v1/responses.
        add_executable(example_reasoning_effort examples/30_reasoning_effort.cpp)
        target_link_libraries(example_reasoning_effort PRIVATE neograph::core neograph::llm neograph::async cppdotenv)

        # Example 31: NeoGraph driving a local OpenAI-compatible inference
        # server (llama.cpp server, vLLM OpenAI-compat, etc.).
        # Demonstrates that the two-process agent/inference split
        # keeps the agent L3-resident even when the model is multi-GB.
        add_executable(example_local_transformer examples/31_local_transformer.cpp)
        target_link_libraries(example_local_transformer PRIVATE neograph::core neograph::llm)

        # Example 26 needs both LLM (Claude provider) and the Postgres
        # backend; gate it on both build flags so a project that turns
        # off Postgres doesn't try to link a missing target.
        if(NEOGRAPH_BUILD_POSTGRES)
            add_executable(example_postgres_react_hitl
                examples/26_postgres_react_hitl/main.cpp)
            target_link_libraries(example_postgres_react_hitl PRIVATE
                neograph::core neograph::llm neograph::postgres
                httplib OpenSSL::SSL OpenSSL::Crypto cppdotenv)
        endif()

        if(NEOGRAPH_BUILD_A2A)
            add_executable(example_a2a_client examples/37_a2a_client.cpp)
            target_link_libraries(example_a2a_client PRIVATE
                neograph::core neograph::a2a)

            add_executable(example_a2a_server examples/38_a2a_server.cpp)
            target_link_libraries(example_a2a_server PRIVATE
                neograph::core neograph::a2a)

        endif()

        if(NEOGRAPH_BUILD_ACP)
            add_executable(example_acp_server examples/39_acp_server.cpp)
            target_link_libraries(example_acp_server PRIVATE
                neograph::core neograph::acp)
        endif()

        if(NEOGRAPH_BUILD_GRPC)
            add_executable(example_grpc_server examples/45_grpc_server.cpp)
            target_link_libraries(example_grpc_server PRIVATE
                neograph::core neograph::grpc)

            # Pure gRPC client — links neograph::grpc only for the
            # generated stubs + grpc++; never touches the engine.
            add_executable(example_grpc_client examples/53_grpc_client.cpp)
            target_link_libraries(example_grpc_client PRIVATE
                neograph::grpc)

            # Remote CheckpointStore over gRPC + honest overhead bench.
            add_executable(example_grpc_checkpoint examples/54_grpc_checkpoint.cpp)
            target_link_libraries(example_grpc_checkpoint PRIVATE
                neograph::core neograph::grpc)

            # Head-to-head: tool calling in JSON-RPC vs gRPC. Links
            # httplib for the JSON-RPC (MCP-shaped) server half.
            add_executable(example_grpc_vs_jsonrpc
                examples/55_grpc_vs_jsonrpc_toolcall.cpp)
            target_link_libraries(example_grpc_vs_jsonrpc PRIVATE
                neograph::core neograph::grpc httplib)

            # Example 57: consume a remote gRPC tool as a neograph::Tool
            # (mirror of 55's serve side).
            add_executable(example_grpc_remote_tool
                examples/57_grpc_remote_tool.cpp)
            target_link_libraries(example_grpc_remote_tool PRIVATE
                neograph::core neograph::grpc)
        endif()

        # Reopen the A2A guarded block for the cookbook executables that
        # follow — they need NEOGRAPH_BUILD_A2A AND NEOGRAPH_BUILD_LLM.
        if(NEOGRAPH_BUILD_A2A)

            # AI National Assembly cookbook — multi-persona A2A demo
            # built as a fresh NeoGraph user from the public docs only.
            # Binaries land in the top-level build dir so the cookbook's
            # run_session.sh finds them at the same path as other
            # examples.
            if(NEOGRAPH_BUILD_LLM)
                add_executable(cookbook_ai_assembly_member
                    examples/cookbook/ai-assembly/member_server.cpp)
                target_link_libraries(cookbook_ai_assembly_member PRIVATE
                    neograph::core neograph::llm neograph::a2a neograph::async)

                add_executable(cookbook_ai_assembly_speaker
                    examples/cookbook/ai-assembly/speaker.cpp)
                target_link_libraries(cookbook_ai_assembly_speaker PRIVATE
                    neograph::core neograph::a2a neograph::async)
            endif()
        endif()

        # Multi-tenant chatbot cookbook — JSON graph-as-data + compile
        # cache → 한 process 가 N customer 의 N 다른 topology 를 동시
        # 서빙하는 시나리오. 두 변형: (a) Mock provider 로 NG capacity
        # 만 측정 (외부 의존성 0), (b) OpenRouter 의 DeepSeek
        # (~deepseek/deepseek-v4-flash-latest) 로 production-like.
        add_executable(cookbook_multi_tenant_mock
            examples/cookbook/multi_tenant_chatbot/server.cpp)
        target_link_libraries(cookbook_multi_tenant_mock PRIVATE
            neograph::core)
        add_executable(cookbook_multi_tenant_isolated_host
            examples/cookbook/multi_tenant_chatbot/isolated_host.cpp)
        target_link_libraries(cookbook_multi_tenant_isolated_host PRIVATE
            neograph::core)

        if(NEOGRAPH_BUILD_LLM)
            add_executable(cookbook_multi_tenant_live
                examples/cookbook/multi_tenant_chatbot/server_live_llm.cpp)
            target_link_libraries(cookbook_multi_tenant_live PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Legacy Core demos choose a topology for the next request.
            add_executable(cookbook_self_evolving_chatbot
                examples/cookbook/self_evolving_chatbot/server.cpp)
            target_link_libraries(cookbook_self_evolving_chatbot PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Same cookbook, multi-customer 확장 — 5 명이 각자 별도
            # evolution timeline 거치고 emergent cluster 형성 시연.
            add_executable(cookbook_self_evolving_chatbot_multi
                examples/cookbook/self_evolving_chatbot/server_multi.cpp)
            target_link_libraries(cookbook_self_evolving_chatbot_multi PRIVATE
                neograph::core neograph::llm cppdotenv)

            if(NEOGRAPH_BUILD_PROGRAM AND NEOGRAPH_BUILD_QUICKJS_CONTROL AND
               (NEOGRAPH_BUILD_SQLITE OR NEOGRAPH_BUILD_POSTGRES))
                add_executable(cookbook_program_chatbot
                    examples/cookbook/self_evolving_chatbot/program_server.cpp
                    examples/cookbook/self_evolving_chatbot/program_chat.cpp
                    examples/cookbook/self_evolving_chatbot/chat_store.cpp)
                target_link_libraries(cookbook_program_chatbot PRIVATE
                    neograph::program neograph::llm httplib OpenSSL::Crypto cppdotenv)
                target_compile_definitions(cookbook_program_chatbot PRIVATE
                    CHAT_PAGE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/examples/cookbook/self_evolving_chatbot/program_chat.html"
                    CHAT_SKILL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/skills/neograph-harness-authoring/SKILL.md"
                    CHAT_SKILL_MODE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/skills/neograph-harness-authoring/references/chat-template-proposals.md")
                if(NEOGRAPH_BUILD_SQLITE)
                    target_compile_definitions(cookbook_program_chatbot PRIVATE CHAT_SQLITE)
                    target_link_libraries(cookbook_program_chatbot PRIVATE
                        neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
                endif()
                if(NEOGRAPH_BUILD_POSTGRES)
                    target_compile_definitions(cookbook_program_chatbot PRIVATE CHAT_POSTGRES)
                    target_link_libraries(cookbook_program_chatbot PRIVATE
                        neograph::program_postgres neograph::postgres PostgreSQL::PostgreSQL)
                endif()

                if(NEOGRAPH_BUILD_SQLITE)
                    add_executable(cookbook_program_coding_swarm
                        examples/cookbook/program-coding-swarm/program_coding_swarm.cpp)
                    target_include_directories(cookbook_program_coding_swarm PRIVATE
                        "${CMAKE_CURRENT_SOURCE_DIR}/examples")
                    configure_file(
                        "${CMAKE_CURRENT_SOURCE_DIR}/examples/cookbook/program-coding-swarm/demo-models.json"
                        "${CMAKE_CURRENT_BINARY_DIR}/examples/cookbook/program-coding-swarm/demo-models.json"
                        COPYONLY)
                    configure_file(
                        "${CMAKE_CURRENT_SOURCE_DIR}/examples/cookbook/program-coding-swarm/live-models.json"
                        "${CMAKE_CURRENT_BINARY_DIR}/examples/cookbook/program-coding-swarm/live-models.json"
                        COPYONLY)
                    target_link_libraries(cookbook_program_coding_swarm PRIVATE
                        neograph::program neograph::llm neograph::program_sqlite
                        neograph::sqlite SQLite::SQLite3 OpenSSL::Crypto cppdotenv)
                endif()
            endif()

            # "The Beast" — a self-evolving agent that WRITES its own
            # harness as strict Core JSON, gates it through strict compile +
            # TV → validate, and spawns the survivor as a disposable
            # sub-agent. The category only NeoGraph makes safe: the
            # authored topology is canonical data and the compiler proves it
            # coherent before a single node runs. Offline, no provider
            # (deterministic stub nodes).
            add_executable(cookbook_the_beast
                examples/cookbook/the-beast/the_beast.cpp)
            target_link_libraries(cookbook_the_beast PRIVATE
                neograph::core neograph::llm)

            # Live variant: a real LLM (DeepSeek v4 flash via OpenRouter)
            # authors the harness; the three gates validate it with a
            # self-repair loop. Needs OPENROUTER_API_KEY in .env.
            add_executable(cookbook_the_beast_live
                examples/cookbook/the-beast/the_beast_live.cpp)
            target_link_libraries(cookbook_the_beast_live PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Copy Ninja bridge: a live Beast authors a topology that is
            # constrained to one digest-pinned, behaviorally verified local
            # A2A compatibility node. The source card is collected only; its
            # endpoint and text never become executable graph behavior.
            if(NEOGRAPH_BUILD_A2A)
                add_executable(cookbook_the_beast_copy_ninja
                    examples/cookbook/the-beast/the_beast_copy_ninja.cpp)
                target_compile_definitions(cookbook_the_beast_copy_ninja PRIVATE
                    CPPHTTPLIB_OPENSSL_SUPPORT)
                target_link_libraries(cookbook_the_beast_copy_ninja PRIVATE
                    neograph::core neograph::llm neograph::a2a cppdotenv httplib
                    OpenSSL::SSL OpenSSL::Crypto)
            endif()

            # Apex variant: the model devours a tool catalog and authors a
            # ReAct tool-calling agent (llm_call <-> tool_dispatch). Gated
            # for coherence, then spawned WITH THE TOOLS BOUND — it calls
            # tools autonomously. Needs OPENROUTER_API_KEY in .env.
            add_executable(cookbook_the_beast_apex
                examples/cookbook/the-beast/the_beast_apex.cpp)
            target_link_libraries(cookbook_the_beast_apex PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Script variant: the "universal cartridge". A single custom
            # node type (script_node) runs model-written code that controls
            # its own logic AND graph flow (goto). Contract-checked + runtime
            # -enforced, zero core change. Needs OPENROUTER_API_KEY in .env.
            add_executable(cookbook_the_beast_script
                examples/cookbook/the-beast/the_beast_script.cpp)
            target_link_libraries(cookbook_the_beast_script PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Memetic evolution: continuous numeric fitness + Darwinian
            # mutation/selection + optional Lamarckian LLM injection. Unlike
            # evolution.h's exact-output scorer, near misses receive gradients.
            add_executable(cookbook_the_beast_evolve
                examples/cookbook/the-beast/the_beast_evolve.cpp)
            target_link_libraries(cookbook_the_beast_evolve PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Empirical soundness eval of the coherence gate: labeled topology
            # corpus, validator verdict vs actual execution, cross-checked.
            # Offline/deterministic — CI-gatable (answers "is the gate sound?").
            add_executable(cookbook_the_beast_gate_eval
                examples/cookbook/the-beast/the_beast_gate_eval.cpp)
            target_link_libraries(cookbook_the_beast_gate_eval PRIVATE
                neograph::core)

            # Statistically-powered soundness of the coherence gate: fuzz a
            # coherent seed with random mutators, tally the validator-vs-engine
            # confusion matrix (precision/recall), gate on ZERO soundness
            # violations over N mutants. Offline/deterministic — CI-gatable.
            add_executable(cookbook_the_beast_gate_fuzz
                examples/cookbook/the-beast/the_beast_gate_fuzz.cpp)
            target_link_libraries(cookbook_the_beast_gate_fuzz PRIVATE
                neograph::core)

            # Darwinian vs Baldwinian vs Lamarckian memetic evolution of
            # harness topologies (Hinton-Nowlan needle + Whitley deceptive
            # landscape). Fitness = signature of the assembled harness when
            # run. Offline/deterministic — CI-gatable on the robust Baldwin
            # effect; the Baldwin-vs-Lamarck comparison is measured, not gated.
            add_executable(cookbook_the_beast_baldwin
                examples/cookbook/the-beast/the_beast_baldwin.cpp)
            target_link_libraries(cookbook_the_beast_baldwin PRIVATE
                neograph::core)

            # Adversarial deceptive-gradient landscape + real hill-climb learning
            # (stronger "memetic beats blind": blind is DECEIVED, not just at the
            # chance floor). Reports the Baldwin-vs-Lamarck comparison honestly —
            # the Whitley reversal does not reproduce here. Offline/deterministic.
            add_executable(cookbook_the_beast_baldwin_adv
                examples/cookbook/the-beast/the_beast_baldwin_adv.cpp)
            target_link_libraries(cookbook_the_beast_baldwin_adv PRIVATE
                neograph::core)

            # The LLM as the literal learning operator: the Baldwin/Lamarck
            # toggle = "does the model's fix become heritable?" Offline uses a
            # deterministic oracle learner; --llm (with OPENROUTER_API_KEY) makes
            # the model the learner. Prints the per-generation trace, not a gated claim.
            add_executable(cookbook_the_beast_baldwin_llm
                examples/cookbook/the-beast/the_beast_baldwin_llm.cpp)
            target_link_libraries(cookbook_the_beast_baldwin_llm PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Prompt in → a light-novel-length manuscript out as plain .txt. A
            # graph over an explicit story state (outline/bible/summary channels)
            # that cures "lost in the middle": each chapter is generated fresh
            # against compact externalized state, not the whole prior text. The
            # writer node self-loops via goto. Offline uses a deterministic stub;
            # OPENROUTER_API_KEY makes the model write the prose.
            add_executable(cookbook_the_beast_novelist
                examples/cookbook/the-beast/the_beast_novelist.cpp)
            target_link_libraries(cookbook_the_beast_novelist PRIVATE
                neograph::core neograph::llm cppdotenv)

            # Optional: run the model-written python under Google Sandbox2
            # (own user/pid/mount/net namespaces + read-only FS view + CPU/
            # wall/file rlimits). Default OFF — ON pulls sandboxed-api via
            # FetchContent (needs libcap-dev, libunwind-dev, clang/gcc,
            # ninja). Verified on Linux/WSL2. The clang header-generator is
            # skipped (SAPI_CLANG_TOOL_EXECUTABLE) — only sandbox2 is needed.
            # Google's sandboxed-api embeds poorly via FetchContent (its
            # bundled Abseil demands a gtest/gmock target the parent must
            # provide, a brittle cascade). It builds cleanly STANDALONE,
            # though, so this option links against a pre-built tree instead:
            #
            #   git clone https://github.com/google/sandboxed-api.git /path/sapi
            #   cmake -S /path/sapi -B /path/sapi/build -G Ninja \
            #     -DSAPI_CLANG_TOOL_EXECUTABLE=/bin/true
            #   ninja -C /path/sapi/build \
            #     sandboxed_api/sandbox2/libsandbox2_sandbox2.a
            #   cmake -S . -B build -DNEOGRAPH_BEAST_SANDBOX=ON \
            #     -DSANDBOX2_SRC=/path/sapi
            #
            # Needs libcap-dev + libunwind-dev. See the cookbook README.
            option(NEOGRAPH_BEAST_SANDBOX
                "Isolate the_beast_script's python under a pre-built Google Sandbox2 (set SANDBOX2_SRC)" OFF)
            if(NEOGRAPH_BEAST_SANDBOX)
                if(NOT SANDBOX2_SRC OR NOT EXISTS "${SANDBOX2_SRC}/build")
                    message(FATAL_ERROR "NEOGRAPH_BEAST_SANDBOX=ON requires -DSANDBOX2_SRC=<sandboxed-api clone with a built build/ dir>. See examples/cookbook/the-beast/README.md.")
                endif()
                file(GLOB_RECURSE _beast_sbx_libs
                    "${SANDBOX2_SRC}/build/sandboxed_api/*.a"
                    "${SANDBOX2_SRC}/build/_deps/absl-build/*.a"
                    "${SANDBOX2_SRC}/build/_deps/protobuf-build/*.a")
                target_include_directories(cookbook_the_beast_script PRIVATE
                    "${SANDBOX2_SRC}" "${SANDBOX2_SRC}/build"
                    "${SANDBOX2_SRC}/build/_deps/absl-src"
                    "${SANDBOX2_SRC}/build/_deps/protobuf-src/src"
                    "${SANDBOX2_SRC}/build/_deps/protobuf-src/third_party/utf8_range")
                target_link_libraries(cookbook_the_beast_script PRIVATE
                    -Wl,--start-group ${_beast_sbx_libs} -Wl,--end-group
                    cap unwind pthread dl rt)
                target_compile_definitions(cookbook_the_beast_script PRIVATE
                    BEAST_SANDBOX2)
            endif()
        endif()

        # JARVIS voice meta-orchestrator cookbook.
        # 라이브 음성에는 whisper.cpp + onnxruntime + miniaudio + supertonic helper
        # + 모델 가중치가 필요하다. 외부 의존성이 없으면 mock으로 빌드.
        # MCP / A2A / LLM 셋 다 켜져 있어야 의미가 있음.
        option(NEOGRAPH_BUILD_COOKBOOK_JARVIS
            "Build JARVIS voice cookbook (mock fallback without voice dependencies)"
            OFF)
        if(NEOGRAPH_BUILD_COOKBOOK_JARVIS
           AND NEOGRAPH_BUILD_LLM
           AND NEOGRAPH_BUILD_MCP_CLIENT)
            add_subdirectory(examples/cookbook/jarvis)
        endif()

        if(NEOGRAPH_BUILD_MCP_CLIENT)
            add_executable(example_mcp_agent examples/03_mcp_agent.cpp)
            target_link_libraries(example_mcp_agent PRIVATE neograph::core neograph::llm neograph::mcp)

            add_executable(example_mcp_hitl examples/20_mcp_hitl.cpp)
            target_link_libraries(example_mcp_hitl PRIVATE neograph::core neograph::llm neograph::mcp)

            add_executable(example_mcp_fanout examples/21_mcp_fanout.cpp)
            target_link_libraries(example_mcp_fanout PRIVATE neograph::core neograph::mcp)

            add_executable(example_mcp_stdio examples/22_mcp_stdio.cpp)
            target_link_libraries(example_mcp_stdio PRIVATE neograph::core neograph::llm neograph::mcp)

            # minimal-mcp cookbook — MCP client round-trip with NO LLM and
            # NO fastmcp: a ~60-line stdlib stdio server (min_stdio_server.py)
            # paired with this harness. Demonstrates that NeoGraph's MCP
            # client only needs a process that speaks the wire protocol.
            add_executable(cookbook_minimal_mcp examples/cookbook/minimal-mcp/client_harness.cpp)
            target_link_libraries(cookbook_minimal_mcp PRIVATE neograph::core neograph::mcp)

            # "The Beast" forge — discovers tools over MCP, writes (forges) the
            # ones it lacks as a Python MCP server, re-discovers them, then
            # authors + gates + spawns a ReAct agent using them all. Needs
            # OPENROUTER_API_KEY in .env and python3 on PATH.
            add_executable(cookbook_the_beast_forge
                examples/cookbook/the-beast/the_beast_forge.cpp)
            target_link_libraries(cookbook_the_beast_forge PRIVATE
                neograph::core neograph::llm neograph::mcp cppdotenv)

            add_executable(example_mcp_multi examples/23_mcp_multi.cpp)
            target_link_libraries(example_mcp_multi PRIVATE neograph::core neograph::llm neograph::mcp)

            add_executable(example_mcp_feedback examples/24_mcp_feedback.cpp)
            target_link_libraries(example_mcp_feedback PRIVATE neograph::core neograph::llm neograph::mcp)

            add_executable(example_re_agent examples/35_re_agent.cpp)
            target_link_libraries(example_re_agent PRIVATE neograph::core neograph::llm neograph::mcp)
        endif()

        # Example 36: small-model classifier fan-out — pure orchestration
        # demo (no inference runtime dependency). The example body shows
        # how to wrap an Ort::Session in a GraphNode but uses a mock
        # latency stand-in so the build doesn't pull onnxruntime headers.
        add_executable(example_classifier_fanout examples/36_classifier_fanout.cpp)
        target_link_libraries(example_classifier_fanout PRIVATE neograph::core)

        # ─── API-coverage batch (examples 41-50) ───────────────────────
        # Targeted at API surface that the existing example set did not
        # exercise. All offline (mock providers / pure orchestration /
        # in-memory checkpoint backends), exit 0 on success, suitable
        # for CI smoke-runs and for first-time readers as concrete
        # docs.

        # Example 41: multi-turn chatbot via RunConfig::resume_if_exists.
        add_executable(example_resume_if_exists_chat examples/41_resume_if_exists_chat.cpp)
        target_link_libraries(example_resume_if_exists_chat PRIVATE neograph::core SchemaProvider::transport)

        # Example 43: cross-thread Store driving per-user node behaviour.
        add_executable(example_store_personalization examples/43_store_personalization.cpp)
        target_link_libraries(example_store_personalization PRIVATE neograph::core)

        # Example 44: RequestQueue backpressure / rejection path.
        add_executable(example_request_queue_backpressure examples/44_request_queue_backpressure.cpp)
        target_link_libraries(example_request_queue_backpressure PRIVATE neograph::core neograph::util)

        # Example 46: CancelToken — cooperative cancellation from another thread.
        add_executable(example_cancel_token examples/46_cancel_token.cpp)
        target_link_libraries(example_cancel_token PRIVATE neograph::core)

        # Example 47: NodeCache — opt-in result memoization for pure nodes.
        add_executable(example_node_cache examples/47_node_cache.cpp)
        target_link_libraries(example_node_cache PRIVATE neograph::core)

        # Example 48: SqliteCheckpointStore — single-file durable runs.
        if(NEOGRAPH_BUILD_SQLITE)
            add_executable(example_sqlite_checkpoint examples/48_sqlite_checkpoint.cpp)
            target_link_libraries(example_sqlite_checkpoint PRIVATE neograph::core neograph::sqlite)
        endif()

        # Example 49: OpenInference observability — Tracer adapter pattern.
        add_executable(example_openinference examples/49_openinference.cpp)
        target_link_libraries(example_openinference PRIVATE neograph::core SchemaProvider::transport)

        # Example 50: AsyncTool — coroutine-shaped tool execution.
        add_executable(example_async_tool examples/50_async_tool.cpp)
        target_link_libraries(example_async_tool PRIVATE neograph::core)

        # Harness evolution loop (issue #80). Example 32: reproduce the
        # README evolution benchmark from a strict Core seed + task fixture.
        #   ./example_evolution seed.json task.json > lineage.json
        add_executable(example_evolution examples/32_evolution.cpp)
        target_link_libraries(example_evolution PRIVATE neograph::core)

        # Harness convergence benchmark (issue #81). Example 58:
        #   ./example_harness_bench --smoke
        add_executable(example_harness_bench examples/58_harness_bench.cpp)
        target_link_libraries(example_harness_bench PRIVATE neograph::core)

        # Clay + Raylib chatbot (optional — requires Raylib)
        option(NEOGRAPH_BUILD_CLAY_EXAMPLE "Build Clay chatbot example (fetches Raylib)" OFF)
        if(NEOGRAPH_BUILD_CLAY_EXAMPLE)
            include(FetchContent)
            FetchContent_Declare(raylib
                GIT_REPOSITORY https://github.com/raysan5/raylib.git
                GIT_TAG 5.5
                GIT_SHALLOW TRUE)
            set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
            set(BUILD_GAMES OFF CACHE BOOL "" FORCE)
            FetchContent_MakeAvailable(raylib)

            add_executable(example_clay_chatbot examples/11_clay_chatbot.cpp examples/clay_impl.c)
            target_link_libraries(example_clay_chatbot PRIVATE neograph::core neograph::llm raylib cppdotenv)
            target_include_directories(example_clay_chatbot PRIVATE ${DEPS_DIR})
        endif()
    endif()

    # The Core basics (05, 09, 10, 42, 51, 52, 61) need only neograph::core, so they build in
    # a Core-only configuration (NEOGRAPH_BUILD_LLM=OFF) too.
    add_executable(example_parallel_fanout examples/05_parallel_fanout.cpp)
    target_link_libraries(example_parallel_fanout PRIVATE neograph::core)

    add_executable(example_all_features examples/09_all_features.cpp)
    target_link_libraries(example_all_features PRIVATE neograph::core)

    add_executable(example_send_command examples/10_send_command.cpp)
    target_link_libraries(example_send_command PRIVATE neograph::core)

    # Example 42: custom reducer + condition via Registry.
    add_executable(example_custom_reducer_condition examples/42_custom_reducer_condition.cpp)
    target_link_libraries(example_custom_reducer_condition PRIVATE neograph::core)

    # Example 51: channels and typed reads, the smallest program after the quickstart.
    add_executable(example_minimal examples/51_minimal.cpp)
    target_link_libraries(example_minimal PRIVATE neograph::core)

    # Schema dump tool: prints NodeFactory::export_schema() as JSON. The drift-proof artifact
    # source for external tooling (the visual block editor, issue #56): `./example_export_schema
    # > schema.json` in CI keeps an editor's palette pinned to the engine version it was built
    # against.
    add_executable(example_export_schema examples/52_export_schema.cpp)
    target_link_libraries(example_export_schema PRIVATE neograph::core)

    # Example 61: SyncGraphNode needs only neograph::core.
    add_executable(example_sync_node examples/61_sync_node.cpp)
    target_link_libraries(example_sync_node PRIVATE neograph::core)

    # Reusable MCP server smoke target. It has no LLM or client dependency and
    # is the same stdio binary used by Inspector and host interoperability tests.
    if(NEOGRAPH_BUILD_MCP_SERVER)
        add_executable(example_mcp_server examples/59_mcp_server.cpp)
        target_link_libraries(example_mcp_server PRIVATE neograph::mcp_server)
        if(NEOGRAPH_BUILD_LLM AND TARGET neograph_harness)
            add_executable(example_harness_mcp_server
                examples/60_harness_mcp_server.cpp)
            target_link_libraries(example_harness_mcp_server PRIVATE
                neograph::harness neograph::llm)
            if(NEOGRAPH_BUILD_SQLITE)
                target_link_libraries(example_harness_mcp_server PRIVATE
                    neograph::sqlite neograph::mcp_sqlite)
                target_compile_definitions(example_harness_mcp_server PRIVATE
                    NEOGRAPH_HARNESS_HAVE_SQLITE)
            endif()
            if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
                target_link_libraries(example_harness_mcp_server PRIVATE
                    neograph::mcp_http_server OpenSSL::Crypto)
                target_compile_definitions(example_harness_mcp_server PRIVATE
                    NEOGRAPH_HARNESS_HAVE_HTTP)
            endif()
        endif()
    endif()
endif()

# ===========================================================================
# Benchmarks (opt-in)
# ===========================================================================
option(NEOGRAPH_BUILD_BENCHMARKS "Build micro/load benchmark binaries" OFF)
if(NEOGRAPH_BUILD_BENCHMARKS AND NOT NEOGRAPH_THREADS)
    message(FATAL_ERROR "NEOGRAPH_BUILD_BENCHMARKS=ON needs OS threads (NEOGRAPH_THREADS=ON)")
endif()
# Transport-only codec benchmark. Default OFF: it probes optional protobuf and
# Cap'n Proto dependencies only when explicitly requested.
option(NEOGRAPH_BUILD_PROGRAM_CODEC_POC
       "Build protobuf/Cap'n Proto Program publication transport benchmark"
       OFF)
if(NEOGRAPH_BUILD_BENCHMARKS)
    if(NEOGRAPH_BUILD_LLM AND NEOGRAPH_BUILD_ASYNC)
        include("${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/provider_cutover_target.cmake")
    endif()
    add_executable(bench_neograph benchmarks/bench_neograph.cpp)
    target_link_libraries(bench_neograph PRIVATE neograph::core)
    # Idle, cold-start and in-flight memory of the same chain, and the minimal app whose size the footprint table
    # reports. It reads /proc and calls malloc_trim, so it is built on Linux only.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(bench_footprint benchmarks/bench_footprint.cpp)
        target_link_libraries(bench_footprint PRIVATE neograph::core)
    endif()
    add_executable(bench_canonical_json benchmarks/bench_canonical_json.cpp)
    target_link_libraries(bench_canonical_json PRIVATE neograph::core)
    add_executable(bench_sha256 benchmarks/bench_sha256.cpp)
    target_link_libraries(bench_sha256 PRIVATE neograph::core)
    add_executable(bench_provider_outcome_codec benchmarks/bench_provider_outcome_codec.cpp)
    target_link_libraries(bench_provider_outcome_codec PRIVATE neograph::core)
    add_executable(bench_core_quickjs_probe
        benchmarks/bench_core_quickjs_probe.cpp)
    target_link_libraries(bench_core_quickjs_probe PRIVATE neograph::core)
    target_compile_definitions(bench_core_quickjs_probe PRIVATE
        NEOGRAPH_BENCH_QUICKJS_ENABLED=$<BOOL:${NEOGRAPH_BUILD_QUICKJS_CONTROL}>)
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        add_executable(bench_quickjs_primitives
            benchmarks/bench_quickjs_primitives.cpp)
        target_include_directories(bench_quickjs_primitives PRIVATE
            ${_neograph_quickjs_wrapper_dir})
        target_compile_features(bench_quickjs_primitives PRIVATE cxx_std_17)
        _neograph_attach_quickjs_runtime(bench_quickjs_primitives)
    endif()
    if(NEOGRAPH_BUILD_PROGRAM)
        add_executable(bench_program benchmarks/bench_program.cpp)
        target_link_libraries(bench_program PRIVATE neograph::program)
        add_executable(bench_program_dispatch benchmarks/bench_program_dispatch.cpp)
        target_link_libraries(bench_program_dispatch PRIVATE neograph::program)
        if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
            add_executable(bench_quickjs_control
                benchmarks/bench_quickjs_control.cpp)
            target_include_directories(bench_quickjs_control PRIVATE
                ${PROJECT_SOURCE_DIR}/src/program)
            target_link_libraries(bench_quickjs_control PRIVATE neograph::program)
            add_executable(bench_program_cost benchmarks/bench_program_cost.cpp)
            target_include_directories(bench_program_cost PRIVATE
                ${PROJECT_SOURCE_DIR}/src/program)
            target_link_libraries(bench_program_cost PRIVATE neograph::program)
            if(NEOGRAPH_BUILD_SQLITE)
                target_compile_definitions(bench_program_cost PRIVATE NEOGRAPH_COST_SQLITE=1)
                target_link_libraries(bench_program_cost PRIVATE neograph::program_sqlite neograph::sqlite)
            endif()
            if(NEOGRAPH_BUILD_POSTGRES)
                target_compile_definitions(bench_program_cost PRIVATE NEOGRAPH_COST_POSTGRES=1)
                target_link_libraries(bench_program_cost PRIVATE neograph::program_postgres neograph::postgres)
            endif()
            # Durable fan-out of F children on a fresh store (full: F child runs; matched: Core Send in one run).
            add_executable(bench_program_fanout benchmarks/bench_program_fanout.cpp)
            target_include_directories(bench_program_fanout PRIVATE
                ${PROJECT_SOURCE_DIR}/src/program
                ${PROJECT_SOURCE_DIR}/src/core
                ${CMAKE_BINARY_DIR}/generated)
            target_link_libraries(bench_program_fanout PRIVATE neograph::program)
            if(NEOGRAPH_BUILD_SQLITE)
                target_compile_definitions(bench_program_fanout PRIVATE NEOGRAPH_FANOUT_SQLITE=1)
                target_link_libraries(bench_program_fanout PRIVATE
                    neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
            endif()
            if(NEOGRAPH_BUILD_POSTGRES)
                target_compile_definitions(bench_program_fanout PRIVATE NEOGRAPH_FANOUT_POSTGRES=1)
                # PostgreSQL::PostgreSQL: the store's counters are read through its internal header (libpq types).
                target_link_libraries(bench_program_fanout PRIVATE neograph::program_postgres neograph::postgres
                    PostgreSQL::PostgreSQL)
            endif()
            # Long-run scaling benchmark across steps (100, 1000, 10000) for commands/context/hooks/catalog/attempts.
            add_executable(bench_program_long_run benchmarks/bench_program_long_run.cpp)
            target_include_directories(bench_program_long_run PRIVATE
                ${PROJECT_SOURCE_DIR}/src/program
                ${PROJECT_SOURCE_DIR}/src/core
                ${CMAKE_BINARY_DIR}/generated)
            target_link_libraries(bench_program_long_run PRIVATE neograph::program)
            if(NEOGRAPH_BUILD_SQLITE)
                target_compile_definitions(bench_program_long_run PRIVATE NEOGRAPH_LONGRUN_SQLITE=1)
                target_link_libraries(bench_program_long_run PRIVATE
                    neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
            endif()
            # Track 7 [7.O-R6] 10,000+ heterogeneous subagent scaling, dynamic replace, parked wake & low-RAM probe.
            add_executable(bench_refcas_r6_scale benchmarks/bench_refcas_r6_scale.cpp)
            target_link_libraries(bench_refcas_r6_scale PRIVATE neograph::program)
            if(NEOGRAPH_BUILD_SQLITE)
                target_compile_definitions(bench_refcas_r6_scale PRIVATE NEOGRAPH_R6_SQLITE=1)
                target_link_libraries(bench_refcas_r6_scale PRIVATE
                    neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
            endif()
            if(NEOGRAPH_BUILD_POSTGRES)
                target_compile_definitions(bench_refcas_r6_scale PRIVATE NEOGRAPH_R6_POSTGRES=1)
                target_link_libraries(bench_refcas_r6_scale PRIVATE neograph::program_postgres neograph::postgres
                    PostgreSQL::PostgreSQL)
            endif()
            # Live E2E 10,000-agent Gemini benchmark through ProgramRuntime + SchemaProvider (not registered in CTest).
            if(TARGET neograph_llm AND NOT NEOGRAPH_LLM_HOST_ONLY)
                add_executable(bench_live_gemini_10k benchmarks/bench_live_gemini_10k.cpp)
                target_link_libraries(bench_live_gemini_10k PRIVATE neograph::program neograph::llm)
                if(NEOGRAPH_BUILD_SQLITE)
                    target_compile_definitions(bench_live_gemini_10k PRIVATE NEOGRAPH_LIVE_SQLITE=1)
                    target_link_libraries(bench_live_gemini_10k PRIVATE
                        neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
                endif()
            endif()
        endif()
        add_executable(bench_program_serialization_poc
            benchmarks/bench_program_serialization_poc.cpp)
        target_link_libraries(bench_program_serialization_poc PRIVATE neograph::program)
        add_executable(bench_program_binary_poc
            benchmarks/bench_program_binary_poc.cpp)
        target_link_libraries(bench_program_binary_poc PRIVATE neograph::program)
        if(NEOGRAPH_BUILD_PROGRAM_CODEC_POC)
            find_package(Protobuf REQUIRED)
            find_package(CapnProto CONFIG REQUIRED)
            if(NOT TARGET protobuf::libprotobuf)
                message(FATAL_ERROR
                    "Program codec PoC requires the protobuf::libprotobuf target")
            endif()
            if(NOT TARGET CapnProto::capnp OR NOT TARGET CapnProto::kj)
                message(FATAL_ERROR
                    "Program codec PoC requires the Cap'n Proto and KJ runtime targets")
            endif()

            set(_ng_program_codec_generated
                "${CMAKE_CURRENT_BINARY_DIR}/generated/program_codec_poc")
            set(_ng_program_codec_proto
                "${PROJECT_SOURCE_DIR}/benchmarks/program_publication_poc.proto")
            set(_ng_program_codec_capnp
                "${PROJECT_SOURCE_DIR}/benchmarks/program_publication_poc.capnp")
            set(_ng_program_codec_pb_cc
                "${_ng_program_codec_generated}/benchmarks/program_publication_poc.pb.cc")
            set(_ng_program_codec_pb_h
                "${_ng_program_codec_generated}/benchmarks/program_publication_poc.pb.h")
            set(_ng_program_codec_capnp_cc
                "${_ng_program_codec_generated}/benchmarks/program_publication_poc.capnp.c++")
            set(_ng_program_codec_capnp_h
                "${_ng_program_codec_generated}/benchmarks/program_publication_poc.capnp.h")
            if(TARGET protobuf::protoc)
                set(_ng_program_codec_protoc "$<TARGET_FILE:protobuf::protoc>")
                set(_ng_program_codec_protoc_dep protobuf::protoc)
            elseif(Protobuf_PROTOC_EXECUTABLE)
                set(_ng_program_codec_protoc "${Protobuf_PROTOC_EXECUTABLE}")
                set(_ng_program_codec_protoc_dep)
            else()
                message(FATAL_ERROR "Program codec PoC requires protoc")
            endif()
            get_target_property(_ng_program_codec_capnp_library_path
                CapnProto::capnp IMPORTED_LOCATION)
            if(NOT _ng_program_codec_capnp_library_path)
                message(FATAL_ERROR
                    "Program codec PoC could not locate the Cap'n Proto C++ runtime")
            endif()
            get_filename_component(_ng_program_codec_capnp_library_dir
                "${_ng_program_codec_capnp_library_path}" DIRECTORY)
            get_filename_component(_ng_program_codec_capnp_library_parent
                "${_ng_program_codec_capnp_library_dir}" DIRECTORY)
            get_filename_component(_ng_program_codec_capnp_prefix
                "${_ng_program_codec_capnp_library_parent}" DIRECTORY)

            set(_ng_program_codec_capnp_tool_path)
            if(TARGET CapnProto::capnp_tool)
                get_target_property(_ng_program_codec_capnp_tool_path
                    CapnProto::capnp_tool IMPORTED_LOCATION)
            endif()
            if(NOT EXISTS "${_ng_program_codec_capnp_tool_path}")
                unset(_ng_program_codec_capnp_tool_path)
                find_program(_ng_program_codec_capnp_tool_path NAMES capnp
                    PATHS "${_ng_program_codec_capnp_library_parent}/bin"
                          "${_ng_program_codec_capnp_prefix}/bin"
                    NO_DEFAULT_PATH)
            endif()

            set(_ng_program_codec_capnpc_cpp_path)
            if(TARGET CapnProto::capnpc_cpp)
                get_target_property(_ng_program_codec_capnpc_cpp_path
                    CapnProto::capnpc_cpp IMPORTED_LOCATION)
            endif()
            if(NOT EXISTS "${_ng_program_codec_capnpc_cpp_path}")
                unset(_ng_program_codec_capnpc_cpp_path)
                find_program(_ng_program_codec_capnpc_cpp_path NAMES capnpc-c++
                    PATHS "${_ng_program_codec_capnp_library_parent}/bin"
                          "${_ng_program_codec_capnp_prefix}/bin"
                    NO_DEFAULT_PATH)
            endif()
            if(NOT _ng_program_codec_capnp_tool_path OR
               NOT _ng_program_codec_capnpc_cpp_path)
                message(FATAL_ERROR
                    "Program codec PoC requires capnp and capnpc-c++ tools near its runtime")
            endif()

            set(_ng_program_codec_capnp_includes)
            if(EXISTS "${_ng_program_codec_capnp_prefix}/include/capnp/c++.capnp")
                list(APPEND _ng_program_codec_capnp_includes
                    "${_ng_program_codec_capnp_prefix}/include")
            endif()
            get_target_property(_ng_program_codec_capnp_target_includes
                CapnProto::capnp INTERFACE_INCLUDE_DIRECTORIES)
            list(APPEND _ng_program_codec_capnp_includes
                ${_ng_program_codec_capnp_target_includes})
            if(NOT _ng_program_codec_capnp_includes)
                message(FATAL_ERROR
                    "Program codec PoC could not locate Cap'n Proto schema imports")
            endif()
            list(REMOVE_DUPLICATES _ng_program_codec_capnp_includes)
            set(_ng_program_codec_capnp_import_args)
            foreach(_ng_program_codec_capnp_include
                    IN LISTS _ng_program_codec_capnp_includes)
                list(APPEND _ng_program_codec_capnp_import_args
                    "-I${_ng_program_codec_capnp_include}")
            endforeach()

            add_custom_command(
                OUTPUT "${_ng_program_codec_pb_cc}" "${_ng_program_codec_pb_h}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_ng_program_codec_generated}/benchmarks"
                COMMAND "${_ng_program_codec_protoc}"
                    "--proto_path=${PROJECT_SOURCE_DIR}"
                    "--cpp_out=${_ng_program_codec_generated}"
                    "${_ng_program_codec_proto}"
                DEPENDS "${_ng_program_codec_proto}" ${_ng_program_codec_protoc_dep}
                COMMENT "Generating Protocol Buffers Program codec PoC schema"
                VERBATIM)
            add_custom_command(
                OUTPUT "${_ng_program_codec_capnp_cc}" "${_ng_program_codec_capnp_h}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_ng_program_codec_generated}/benchmarks"
                COMMAND "${_ng_program_codec_capnp_tool_path}" compile
                    ${_ng_program_codec_capnp_import_args}
                    "-o${_ng_program_codec_capnpc_cpp_path}:${_ng_program_codec_generated}"
                    "--src-prefix=${PROJECT_SOURCE_DIR}"
                    "${_ng_program_codec_capnp}"
                DEPENDS "${_ng_program_codec_capnp}"
                    "${_ng_program_codec_capnp_tool_path}"
                    "${_ng_program_codec_capnpc_cpp_path}"
                COMMENT "Generating Cap'n Proto Program codec PoC schema"
                VERBATIM)
            set_source_files_properties(
                "${_ng_program_codec_pb_cc}" "${_ng_program_codec_pb_h}"
                "${_ng_program_codec_capnp_cc}" "${_ng_program_codec_capnp_h}"
                PROPERTIES GENERATED TRUE)
            add_executable(bench_program_codec_poc
                benchmarks/bench_program_codec_poc.cpp
                "${_ng_program_codec_pb_cc}" "${_ng_program_codec_capnp_cc}")
            target_include_directories(bench_program_codec_poc PRIVATE
                "${_ng_program_codec_generated}")
            # A private shared Cap'n Proto prefix needs KJ as a direct ELF dependency:
            # DT_RUNPATH is not searched for Cap'n Proto's transitive dependencies.
            # Keep the linker scope narrow so normal target dependencies retain their defaults.
            if(UNIX AND NOT APPLE)
                target_link_libraries(bench_program_codec_poc PRIVATE
                    neograph::program protobuf::libprotobuf CapnProto::capnp
                    "-Wl,--no-as-needed" CapnProto::kj "-Wl,--as-needed")
            else()
                target_link_libraries(bench_program_codec_poc PRIVATE
                    neograph::program protobuf::libprotobuf CapnProto::capnp CapnProto::kj)
            endif()
        endif()
    endif()
    set(_neograph_benchmark_build_type "${CMAKE_BUILD_TYPE}")
    if(_neograph_benchmark_build_type STREQUAL "")
        set(_neograph_benchmark_build_type "unspecified")
    endif()
    set(_neograph_benchmark_targets bench_neograph bench_core_quickjs_probe bench_canonical_json bench_sha256
        bench_provider_outcome_codec)
    if(NEOGRAPH_BUILD_PROGRAM)
        list(APPEND _neograph_benchmark_targets
            bench_program bench_program_dispatch
            bench_program_serialization_poc bench_program_binary_poc)
        if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
            list(APPEND _neograph_benchmark_targets bench_quickjs_control bench_program_cost bench_program_fanout
                bench_program_long_run bench_refcas_r6_scale)
        endif()
        if(NEOGRAPH_BUILD_PROGRAM_CODEC_POC)
            list(APPEND _neograph_benchmark_targets bench_program_codec_poc)
        endif()
    endif()
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        list(APPEND _neograph_benchmark_targets bench_quickjs_primitives)
    endif()
    if(TARGET bench_footprint)
        list(APPEND _neograph_benchmark_targets bench_footprint)
    endif()
    foreach(_neograph_benchmark_target IN LISTS _neograph_benchmark_targets)
        target_compile_definitions(${_neograph_benchmark_target} PRIVATE
            NEOGRAPH_BENCH_BUILD_TYPE="${_neograph_benchmark_build_type}")
    endforeach()
    unset(_neograph_benchmark_targets)
    unset(_neograph_benchmark_build_type)

    # OpenMP target-offload PoC. The target still builds without a device
    # backend so the executable can report host fallback explicitly.
    find_package(OpenMP QUIET COMPONENTS CXX)
    set(NEOGRAPH_OPENMP_OFFLOAD_ARCH "" CACHE STRING
        "GPU architecture for bench_openmp_offload (for example <gfx_target>)")
    if(OpenMP_CXX_FOUND)
        add_executable(bench_openmp_offload
            benchmarks/bench_openmp_offload.cpp)
        target_link_libraries(bench_openmp_offload PRIVATE OpenMP::OpenMP_CXX)
        target_compile_features(bench_openmp_offload PRIVATE cxx_std_20)

        if(NEOGRAPH_OPENMP_OFFLOAD_ARCH)
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                target_compile_options(bench_openmp_offload PRIVATE
                    "--offload-arch=${NEOGRAPH_OPENMP_OFFLOAD_ARCH}")
                target_link_options(bench_openmp_offload PRIVATE
                    "-fopenmp"
                    "--offload-arch=${NEOGRAPH_OPENMP_OFFLOAD_ARCH}")
                message(STATUS
                    "bench_openmp_offload device arch: "
                    "${NEOGRAPH_OPENMP_OFFLOAD_ARCH}")
            else()
                message(WARNING
                    "NEOGRAPH_OPENMP_OFFLOAD_ARCH is set, but "
                    "${CMAKE_CXX_COMPILER_ID} does not support the "
                    "Clang --offload-arch option; benchmark will use the "
                    "compiler's configured OpenMP target behavior")
            endif()
        endif()
    else()
        message(STATUS
            "OpenMP CXX not found; bench_openmp_offload will not be built")
    endif()

    # Checkpoint-store load benchmark — compares InMemory / SQLite /
    # Postgres under N×M synthetic save workload. Postgres is opt-in
    # via NEOGRAPH_HAVE_POSTGRES so the binary still builds when the
    # PG backend is off.
    if(NEOGRAPH_BUILD_SQLITE)
        add_executable(bench_checkpoint_store benchmarks/bench_checkpoint_store.cpp)
        target_link_libraries(bench_checkpoint_store PRIVATE
            neograph::core neograph::sqlite Threads::Threads)
        if(NEOGRAPH_BUILD_POSTGRES)
            target_link_libraries(bench_checkpoint_store PRIVATE neograph::postgres)
            target_compile_definitions(bench_checkpoint_store PRIVATE NEOGRAPH_HAVE_POSTGRES)
        endif()
    endif()

    if(NEOGRAPH_BUILD_ASYNC)
        # async-runtime PoC: pure-timer fan-out to compare thread-per-agent
        # vs io_context + coroutines at 100/1K/10K concurrency. No HTTP in
        # this cut — measures the scheduling primitive in isolation.
        add_executable(bench_async_fanout benchmarks/bench_async_fanout.cpp)
        target_link_libraries(bench_async_fanout PRIVATE neograph::async)
        target_compile_features(bench_async_fanout PRIVATE cxx_std_20)

        # async-runtime PoC stage 2: mock HTTP server + sync/async clients.
        # Confirms the timer-only advantage survives real TCP / HTTP parse
        # / socket setup overhead.
        add_executable(bench_async_http benchmarks/bench_async_http.cpp)
        target_link_libraries(bench_async_http PRIVATE
            neograph::async httplib OpenSSL::SSL OpenSSL::Crypto)
        target_compile_features(bench_async_http PRIVATE cxx_std_20)
        # bench_async_http includes httplib.h with TLS enabled, so keep the
        # feature macro consistent with the bundled library.
        target_compile_definitions(bench_async_http PRIVATE
            CPPHTTPLIB_OPENSSL_SUPPORT)
    endif()
    # Sustained-burst stress harness — Phase 3 operational-readiness
    # gate. Holds N runs in flight for M wall-clock seconds, samples
    # RSS + per-window p99 latency at fixed intervals, and exits 1 if
    # RSS drift exceeds the configured tolerance (best-effort leak
    # signal — Valgrind / LSan stays the authoritative tool). See
    # benchmarks/stress/README.md for the recipe.
    add_executable(bench_sustained_concurrent
        benchmarks/stress/bench_sustained_concurrent.cpp)
    target_link_libraries(bench_sustained_concurrent PRIVATE neograph::core)
endif()

# ===========================================================================
# Tests (Google Test)
# ===========================================================================
option(NEOGRAPH_BUILD_TESTS "Build unit tests" OFF)
option(NEOGRAPH_BUILD_UTF8_ENUMERATION_TESTS
       "Build the test that compares canonical JSON writing and strict parsing with their earlier code on every byte sequence of one to three bytes (1024 tests, several CPU hours; needs NEOGRAPH_BUILD_TESTS)"
       OFF)
if(NEOGRAPH_BUILD_TESTS AND NOT NEOGRAPH_THREADS)
    message(FATAL_ERROR "NEOGRAPH_BUILD_TESTS=ON needs OS threads (NEOGRAPH_THREADS=ON)")
endif()

if(NEOGRAPH_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
        GIT_SHALLOW TRUE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    if(NEOGRAPH_BUILD_PROGRAM)
        target_compile_definitions(neograph_program PUBLIC NEOGRAPH_PROGRAM_TESTING)
    endif()

    # The SQLite stores' test seams (a store's connection, for the fork tests).
    if(TARGET neograph_sqlite)
        target_compile_definitions(neograph_sqlite PRIVATE NEOGRAPH_TESTING)
    endif()

    if(NEOGRAPH_BUILD_A2A)
        target_compile_definitions(neograph_a2a PRIVATE NEOGRAPH_A2A_TESTING)
    endif()

    if(NEOGRAPH_BUILD_ACP)
        target_compile_definitions(neograph_acp PRIVATE NEOGRAPH_ACP_TESTING)
    endif()

    enable_testing()
    add_subdirectory(tests)

    if(TARGET bench_program_fanout)
        add_test(NAME FanOutBenchSmoke
            COMMAND Python3::Interpreter -I ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/fanout_bench_smoke.py
                $<TARGET_FILE:bench_program_fanout> ${CMAKE_CURRENT_BINARY_DIR}/fanout_bench_smoke)
        set_tests_properties(FanOutBenchSmoke PROPERTIES LABELS "program;benchmark-smoke" TIMEOUT 300)
    endif()
    if(TARGET bench_program_long_run)
        add_test(NAME LongRunBenchSmoke
            COMMAND Python3::Interpreter -I ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/long_run_bench_smoke.py
                $<TARGET_FILE:bench_program_long_run> ${CMAKE_CURRENT_BINARY_DIR}/long_run_bench_smoke)
        set_tests_properties(LongRunBenchSmoke PROPERTIES LABELS "program;benchmark-smoke" TIMEOUT 300)
    endif()
    if(TARGET bench_refcas_r6_scale AND NEOGRAPH_BUILD_SQLITE)
        add_test(NAME RefcasR6BenchSmoke
            COMMAND Python3::Interpreter -I ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/refcas_r6_smoke.py
                $<TARGET_FILE:bench_refcas_r6_scale> ${CMAKE_CURRENT_BINARY_DIR}/refcas_r6_smoke)
        set_tests_properties(RefcasR6BenchSmoke PROPERTIES LABELS "program;benchmark-smoke" TIMEOUT 300)
    endif()

endif()

# Example smoke tests (label examples-offline), the example index check, and the
# per-area example targets in examples/cmake/*.cmake.
option(NEOGRAPH_BUILD_SWAPPABLE_PLUGINS
    "Build the standalone Ego Lite / Blender WASM plugin demo" OFF)
if(NEOGRAPH_BUILD_SWAPPABLE_PLUGINS)
    if(NOT NEOGRAPH_BUILD_WASM_NODES OR NOT NEOGRAPH_BUILD_LLM OR NOT NEOGRAPH_BUILD_SQLITE)
        message(FATAL_ERROR "Swappable plugins require WASM_NODES, LLM and SQLITE")
    endif()
    add_subdirectory(examples/custom_nodes/swappable_plugins)
endif()

if(NEOGRAPH_BUILD_EXAMPLES OR NEOGRAPH_BUILD_TESTS)
    add_subdirectory(examples)
endif()

# Fuzz targets — libFuzzer-driven, Clang only. Separate flag so
# Debug/Release builds aren't impacted by the libFuzzer link
# requirement.
option(NEOGRAPH_BUILD_FUZZ "Build libFuzzer fuzz targets (Clang only)" OFF)
if(NEOGRAPH_BUILD_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(WARNING
            "NEOGRAPH_BUILD_FUZZ=ON requires Clang for -fsanitize=fuzzer; "
            "current compiler is ${CMAKE_CXX_COMPILER_ID}. Skipping.")
    else()
        add_subdirectory(tests/fuzz)
    endif()
endif()

# ===========================================================================
# Python bindings (pybind11)
#
# Optional. Builds the `_neograph` C extension under build/neograph_engine/,
# with the `neograph_engine/` package layout next to it so a
# `PYTHONPATH=build python` can `import neograph_engine` once the package's
# Python dependencies (pydantic>=2, certifi) are installed. Wheel packaging is
# downstream of this option; see bindings/python/CMakeLists.txt for details.
# ===========================================================================
if(NEOGRAPH_BUILD_PYBIND)
    add_subdirectory(bindings/python)
endif()

# C++ installs include headers, schemas and find_package exports. Wheel builds
# disable those rules and install runtime libraries beside the Python extension.
include(GNUInstallDirs)

option(NEOGRAPH_INSTALL_HEADERS
    "Install C++ headers + schemas to the system prefix (off for wheel builds)"
    ON)

if(NEOGRAPH_INSTALL_HEADERS)
    install(DIRECTORY include/neograph
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES "${NEOGRAPH_GENERATED_INCLUDE_DIR}/neograph/build_config.h"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/neograph)

    install(DIRECTORY schemas/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/neograph/schemas)
    if(NEOGRAPH_BUILD_WASM_NODES)
        install(DIRECTORY sdk/wasm_guest_rust/
            DESTINATION ${CMAKE_INSTALL_DATADIR}/neograph/sdk/wasm_guest_rust
            FILES_MATCHING PATTERN "Cargo.toml" PATTERN "*.rs" PATTERN "target" EXCLUDE)
        install(FILES deps/wamr/LICENSE
            DESTINATION ${CMAKE_INSTALL_DATADIR}/neograph/licenses RENAME WAMR.txt)
    endif()

    # ── Vendored headers that leak through the public API (issue #92) ──
    #
    # Without these an installed NeoGraph does not compile downstream: 18 public
    # headers include <asio/...>, and util/request_queue.h includes
    # <concurrentqueue.h>. httplib and cppdotenv ship too — they appear in
    # PRIVATE link interfaces, which still surface as $<LINK_ONLY:...> entries
    # in the export set, so the export would be rejected without them.
    install(DIRECTORY ${DEPS_DIR}/asio/include/asio
        DESTINATION ${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR})
    install(FILES
            ${DEPS_DIR}/httplib.h
            ${DEPS_DIR}/concurrentqueue.h
        DESTINATION ${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR})
    if(EXISTS ${DEPS_DIR}/cppdotenv)
        install(DIRECTORY ${DEPS_DIR}/cppdotenv
            DESTINATION ${NEOGRAPH_VENDOR_INSTALL_INCLUDEDIR})
    endif()
endif()

# ── Export set: the libraries themselves, and find_package() support ────────
#
# Before this, `cmake --install` laid down headers and nothing to link against,
# and there was no package config at all — so `find_package(NeoGraph)` failed
# outright and the only way to consume the engine was to vendor its whole source
# tree as a subdirectory. For a library whose pitch is "embed this in your app",
# that was the most embarrassing gap on the list (issue #92).
#
# Exported target names match the in-tree ALIAS names (neograph::core, ...), so
# the same target_link_libraries line works whether a project consumes NeoGraph
# via add_subdirectory or via find_package.
# Default OFF for wheel builds. scikit-build-core packages whatever
# `cmake --install` lays down, so leaving this on would drop lib/*.a and
# lib/cmake/NeoGraph/ into the wheel alongside the Python extension — the same
# reason NEOGRAPH_INSTALL_HEADERS is turned off there. The wheel installs the
# engine shared objects through its own rules further down.
if(NEOGRAPH_BUILD_PYBIND)
    set(_neograph_install_export_default OFF)
else()
    set(_neograph_install_export_default ON)
endif()

option(NEOGRAPH_INSTALL_EXPORT
    "Install libraries + NeoGraphConfig.cmake for find_package (off for wheel builds)"
    ${_neograph_install_export_default})

if(NEOGRAPH_INSTALL_EXPORT)
    set(NEOGRAPH_EXPORT_TARGETS neograph_core asio)
    # Static archives reference neograph::core's PRIVATE neojson dependency via $<LINK_ONLY:neograph::neojson>.
    if(NOT BUILD_SHARED_LIBS AND TARGET neojson)
        get_target_property(_neograph_neojson_imported neojson IMPORTED)
        if(NOT _neograph_neojson_imported)
            list(APPEND NEOGRAPH_EXPORT_TARGETS neojson)
        endif()
        unset(_neograph_neojson_imported)
    endif()
    set(NEOGRAPH_COMPONENTS_BUILT core)

    # Vendored targets referenced by any exported link interface must
    # be in the export set, PRIVATE ones included.
    foreach(_vendor httplib concurrentqueue cppdotenv)
        if(TARGET ${_vendor})
            list(APPEND NEOGRAPH_EXPORT_TARGETS ${_vendor})
        endif()
    endforeach()
    if(NOT BUILD_SHARED_LIBS AND TARGET neograph_sqlite3)
        list(APPEND NEOGRAPH_EXPORT_TARGETS neograph_sqlite3)
    endif()

    foreach(_comp program program_sqlite program_postgres async llm mcp_types mcp mcp_server harness mcp_sqlite mcp_http_server a2a acp acp_http_server grpc_client grpc util postgres sqlite)
        if(TARGET neograph_${_comp})
            list(APPEND NEOGRAPH_EXPORT_TARGETS neograph_${_comp})
            list(APPEND NEOGRAPH_COMPONENTS_BUILT ${_comp})
        endif()
    endforeach()
    if(TARGET neograph_sqlite_v3)
        list(APPEND NEOGRAPH_EXPORT_TARGETS neograph_sqlite_v3)
    endif()

    # neograph_core -> neograph::core, asio -> neograph::asio, and so on.
    foreach(_t ${NEOGRAPH_EXPORT_TARGETS})
        string(REGEX REPLACE "^neograph_" "" _export_name ${_t})
        set_target_properties(${_t} PROPERTIES EXPORT_NAME ${_export_name})
    endforeach()

    # Static archives of MCP targets privately link neomcp, RE2 and Abseil,
    # which surface in $<LINK_ONLY:...>. Export them with their own target names
    # under lib/neograph/deps without installing third-party headers.
    set(_neograph_neomcp_export_deps "")
    if(NOT BUILD_SHARED_LIBS AND NEOGRAPH_BUILD_WASM_NODES AND TARGET vmlib)
        if(NOT vmlib IN_LIST NEOGRAPH_EXPORT_TARGETS)
            set_property(TARGET vmlib PROPERTY PUBLIC_HEADER "")
            set_target_properties(vmlib PROPERTIES EXPORT_NAME vmlib)
            list(APPEND _neograph_neomcp_export_deps vmlib)
        endif()
    endif()
    if(NOT BUILD_SHARED_LIBS AND NEOGRAPH_HAS_NEOMCP AND NEOGRAPH_NEOMCP_INTERNAL_TARGETS)
        foreach(_dep IN LISTS NEOGRAPH_NEOMCP_INTERNAL_TARGETS)
            if(TARGET ${_dep} AND NOT ${_dep} IN_LIST NEOGRAPH_EXPORT_TARGETS)
                set_property(TARGET ${_dep} PROPERTY PUBLIC_HEADER "")
                set_target_properties(${_dep} PROPERTIES EXPORT_NAME ${_dep})
                list(APPEND _neograph_neomcp_export_deps ${_dep})
            endif()
        endforeach()
    endif()

    install(TARGETS ${NEOGRAPH_EXPORT_TARGETS}
        EXPORT  NeoGraphTargets
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(_neograph_neomcp_export_deps)
        install(TARGETS ${_neograph_neomcp_export_deps}
            EXPORT  NeoGraphTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/neograph/deps)
    endif()
    unset(_neograph_neomcp_export_deps)

    install(EXPORT NeoGraphTargets
        FILE        NeoGraphTargets.cmake
        NAMESPACE   neograph::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NeoGraph)

    if(TARGET neograph_grpc)
        install(FILES
            "${_ng_grpc_gen}/neograph.pb.h"
            "${_ng_grpc_gen}/neograph.grpc.pb.h"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()

    # Re-find, in the consumer's configure, whatever the engine build actually
    # linked. Writing these out per-build rather than hardcoding them is the
    # point: an install that was built without libpq must not make its consumers
    # hunt for PostgreSQL.
    set(NEOGRAPH_CONFIG_DEPENDENCIES "")
    if(NEOGRAPH_THREADS)
        string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "find_dependency(Threads)\n")
    endif()
    string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES
        "find_dependency(SchemaProvider 0.4.9 EXACT CONFIG REQUIRED COMPONENTS ${NEOGRAPH_SCHEMAPROVIDER_COMPONENTS})")
    if(TARGET neograph_async OR (TARGET neograph_llm AND NOT NEOGRAPH_LLM_HOST_ONLY) OR TARGET neograph_acp_http_server)
        string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "\nfind_dependency(OpenSSL)")
    endif()
    if(TARGET neograph_postgres OR TARGET neograph_program_postgres)
        string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "\nfind_dependency(PostgreSQL)")
    endif()
    if((TARGET neograph_sqlite OR TARGET neograph_program_sqlite OR TARGET neograph_sqlite_v3) AND NOT TARGET neograph_sqlite3)
        string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "\nfind_dependency(SQLite3 ${NEOGRAPH_SQLITE_MIN_VERSION})")
    endif()
    if((NEOGRAPH_USE_LIBCURL AND CURL_FOUND) OR (NOT BUILD_SHARED_LIBS AND TARGET neomcp_client_http))
        if(NOT BUILD_SHARED_LIBS AND TARGET neomcp_client_http)
            string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "\nfind_dependency(CURL 8.5.0)")
        else()
            string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES "\nfind_dependency(CURL)")
        endif()
    endif()
    if(TARGET neograph_grpc)
        string(APPEND NEOGRAPH_CONFIG_DEPENDENCIES
            "\nfind_dependency(Protobuf)\nfind_dependency(gRPC)")
    endif()

    include(CMakePackageConfigHelpers)
    configure_package_config_file(
        ${PROJECT_SOURCE_DIR}/cmake/NeoGraphConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/NeoGraphConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NeoGraph)

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/NeoGraphConfigVersion.cmake
        VERSION       ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)

    install(FILES
            ${CMAKE_CURRENT_BINARY_DIR}/NeoGraphConfig.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/NeoGraphConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NeoGraph)
endif()

# Bundle runtime libraries beside the extension; platform repair tools bundle
# their external dependencies and rewrite loader references.
if(NEOGRAPH_BUILD_PYBIND)
    set(NEOGRAPH_PYBIND_LIBS neograph_core neograph_async)
    # The Python Program binding and the A2A adapter both hard-link the
    # optional Program runtime. Keep its loader file beside the extension;
    # otherwise a wheel can build successfully but fail to import after it is
    # moved away from the CMake build directory.
    if(TARGET neograph_program)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_program)
    endif()
    # Durable LocalProgramHost stores and the provider-call journal.
    if(TARGET neograph_program_sqlite AND TARGET neograph_sqlite)
        if(TARGET neograph_sqlite_v3)
            list(APPEND NEOGRAPH_PYBIND_LIBS neograph_sqlite_v3)
        endif()
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_program_sqlite)
    endif()
    if(TARGET neograph_llm)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_llm)
    endif()
    # Optional stores and protocol clients are linked directly by the binding.
    if(TARGET neograph_postgres)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_postgres)
    endif()
    if(TARGET neograph_program_postgres AND TARGET neograph_postgres)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_program_postgres)
    endif()
    # Include SQLite when enabled.
    if(TARGET neograph_sqlite)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_sqlite)
    endif()
    # MCP also depends on the shared protocol types library.
    if(TARGET neograph_mcp)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_mcp_types)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_mcp)
    endif()
    # Include the A2A client when enabled.
    if(TARGET neograph_a2a)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_a2a)
    endif()
    # Include the dependency-free gRPC client when enabled.
    if(TARGET neograph_grpc_client)
        list(APPEND NEOGRAPH_PYBIND_LIBS neograph_grpc_client)
    endif()

    # Installed libraries must not retain SDK checkout or build-tree paths.
    if(UNIX AND NOT APPLE)
        set(_NEOGRAPH_PYBIND_INSTALL_RPATH "$ORIGIN")
    elseif(APPLE)
        set(_NEOGRAPH_PYBIND_INSTALL_RPATH "@loader_path")
    endif()
    foreach(_lib IN LISTS NEOGRAPH_PYBIND_LIBS)
        set_property(TARGET ${_lib} PROPERTY VERSION)
        set_target_properties(${_lib} PROPERTIES
            INSTALL_RPATH "${_NEOGRAPH_PYBIND_INSTALL_RPATH}"
            INSTALL_RPATH_USE_LINK_PATH FALSE)
    endforeach()

    # Omit the full-version filename and development namelink. TARGETS install
    # applies INSTALL_RPATH; copying TARGET_FILE would retain the build RPATH.
    install(TARGETS ${NEOGRAPH_PYBIND_LIBS}
        LIBRARY DESTINATION neograph_engine NAMELINK_SKIP
        RUNTIME DESTINATION neograph_engine
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} EXCLUDE_FROM_ALL)

    # SchemaProvider splits its runtime across libraries. Imported static
    # packages are already absorbed by the engine and need no loader files.
    foreach(_component core json descriptor codecs wire grpc transport runtime)
        set(_sdk_target SchemaProvider::${_component})
        if(NOT TARGET ${_sdk_target})
            continue()
        endif()
        get_target_property(_sdk_type ${_sdk_target} TYPE)
        if(_sdk_type STREQUAL "SHARED_LIBRARY")
            get_target_property(_sdk_imported ${_sdk_target} IMPORTED)
            if(NOT _sdk_imported)
                get_target_property(_sdk_build_target ${_sdk_target} ALIASED_TARGET)
                if(NOT _sdk_build_target)
                    set(_sdk_build_target ${_sdk_target})
                endif()
                set_property(TARGET ${_sdk_build_target} PROPERTY VERSION)
                set_target_properties(${_sdk_build_target} PROPERTIES
                    INSTALL_RPATH "${_NEOGRAPH_PYBIND_INSTALL_RPATH}"
                    INSTALL_RPATH_USE_LINK_PATH FALSE)
                install(TARGETS ${_sdk_build_target}
                    LIBRARY DESTINATION neograph_engine NAMELINK_SKIP
                    RUNTIME DESTINATION neograph_engine
                    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} EXCLUDE_FROM_ALL)
                continue()
            endif()
            if(WIN32)
                install(FILES "$<TARGET_FILE:${_sdk_target}>"
                    DESTINATION neograph_engine)
            else()
                install(FILES "$<TARGET_FILE:${_sdk_target}>"
                    DESTINATION neograph_engine
                    RENAME "$<TARGET_SONAME_FILE_NAME:${_sdk_target}>")
            endif()
        endif()
    endforeach()
endif()
