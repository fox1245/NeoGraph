# ===========================================================================
# bindings/python — pybind11 Python bindings for NeoGraph
#
# Triggered by -DNEOGRAPH_BUILD_PYBIND=ON in the root CMakeLists. Output
# layout under the build dir:
#
#   build/
#     libneograph_core.so.0        ← engine ABI name, from root CMakeLists
#     libneograph_llm.so.0
#     libneograph_async.so.0
#     ...
#     neograph_engine/             ← Python package (this target)
#       __init__.py                ← copied from source tree at configure
#       _neograph.cpython-*.so     ← pybind11 module (build target)
#
# So a user running from the build dir can do:
#
#   PYTHONPATH=build python -c "import neograph_engine; print(neograph_engine.__version__)"
#
# The build tree installs none of the package's Python dependencies
# (pyproject.toml `dependencies`): `pip install 'pydantic>=2' 'certifi>=2026.10.19'` first.
# The import fails without pydantic; without certifi, TLS uses the host's
# trust store.
#
# Note: distribution name (PyPI) is `neograph-engine`, Python import
# name is `neograph_engine`. The C extension itself stays `_neograph`
# (private; lives inside the package). The bare `neograph` name on
# PyPI was already taken by an unrelated LangGraph wrapper.
#
# RPATH on `_neograph.so` is `$ORIGIN/..` so it finds the libneograph_*.so
# siblings without LD_LIBRARY_PATH. Wheel-packaging downstream relocates
# both the package dir and the .so files into a single relocatable layout
# (see pyproject.toml and the wheel workflow).
#
# pybind11 is fetched via FetchContent rather than vendored as a submodule
# — the engine itself doesn't need it (NEOGRAPH_BUILD_PYBIND is OFF by
# default), and the binding's only consumer is this directory.
# ===========================================================================

# Resolve pybind11. Two paths:
#
#   1. `pip install .` / scikit-build-core supplies pybind11 via the
#      build-system requirement; CMAKE_PREFIX_PATH already includes
#      its install dir. `find_package(pybind11 CONFIG)` succeeds and
#      we use the pip-managed version (no network during install).
#   2. Direct `cmake -DNEOGRAPH_BUILD_PYBIND=ON` from a developer
#      checkout: `find_package` fails, fall through to FetchContent
#      to download pybind11. Vendored into the build dir; no commit
#      to the source tree.
#
# Both produce the same `pybind11::module` import target.
find_package(pybind11 CONFIG QUIET)
if(NOT pybind11_FOUND)
    message(STATUS
        "pybind11 not found via CMAKE_PREFIX_PATH — falling back to "
        "FetchContent. Set pybind11_DIR or install pybind11 via pip "
        "to avoid the download.")
    include(FetchContent)
    FetchContent_Declare(
        pybind11
        GIT_REPOSITORY https://github.com/pybind/pybind11.git
        GIT_TAG v3.1.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(pybind11)
endif()

# pybind11_add_module produces a Python extension target with the right
# suffix (.cpython-XYZ-PLATFORM.so / .pyd) and CXX visibility flags.
pybind11_add_module(_neograph
    src/module.cpp
    src/interpreter_exit.cpp
    src/json_bridge.cpp
    src/bind_provider.cpp
    src/bind_provider_values.cpp
    src/bind_provider_controls.cpp
    src/bind_provider_families.cpp
    src/bind_provider_endpoints.cpp
    src/bind_openinference.cpp
    src/bind_artifact.cpp
    src/bind_state.cpp
    src/bind_graph.cpp
    src/bind_node.cpp
    src/bind_plugin.cpp
    src/bind_parity.cpp
    src/bind_runtime_context.cpp
    src/bind_hooks.cpp
)

# Program / QuickJS control plane. The wheel enables this so Python can author,
# compile, admit, and execute the same immutable Programs as C++.
if(TARGET neograph::program)
    target_sources(_neograph PRIVATE src/bind_program.cpp)
    target_link_libraries(_neograph PRIVATE neograph::program)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_PROGRAM)
    # Exported internal helpers (canonical identities) used by the host binding.
    target_include_directories(_neograph PRIVATE "${PROJECT_SOURCE_DIR}/src")
    # Durable LocalProgramHost(sqlite_directory=...): SQLite Program stores,
    # checkpoints and the provider-call journal.
    if(TARGET neograph::program_sqlite AND TARGET neograph::sqlite)
        target_link_libraries(_neograph PRIVATE neograph::program_sqlite neograph::sqlite)
        target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_PROGRAM_SQLITE)
    endif()
    # Durable PostgreSQL Program stores (PostgresProgramStore / PostgresProgramTransitionStore
    # and LocalProgramHost(postgres_connection_string=...)) when -DNEOGRAPH_BUILD_POSTGRES=ON.
    if(TARGET neograph::program_postgres AND TARGET neograph::postgres)
        target_link_libraries(_neograph PRIVATE neograph::program_postgres neograph::postgres)
        target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_PROGRAM_POSTGRES)
    endif()
endif()

# MCP client (Model Context Protocol). Bound only when neograph::mcp was
# built; surfaces as `neograph_engine.mcp.MCPClient` (issue #95). The wheel
# build turns MCP ON — binding the classes while the wheel compiled them out
# would give an import that works from source and fails on `pip install`,
# which is worse than the honest absence it replaced.
if(TARGET neograph::mcp)
    target_sources(_neograph PRIVATE src/bind_mcp.cpp)
    target_link_libraries(_neograph PRIVATE neograph::mcp)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_MCP)
endif()

# A2A client (Agent-to-Agent protocol). Bound only when neograph::a2a
# was built; surfaces as `neograph_engine.a2a.A2AClient` etc.
if(TARGET neograph::a2a)
    target_sources(_neograph PRIVATE src/bind_a2a.cpp)
    target_link_libraries(_neograph PRIVATE neograph::a2a)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_A2A)
endif()

# Dependency-free gRPC client (SchemaProvider::grpc). Bound when
# neograph::grpc_client was built; surfaces as `neograph_engine.grpc.*`.
if(TARGET neograph::grpc_client)
    target_sources(_neograph PRIVATE src/bind_grpc.cpp)
    target_link_libraries(_neograph PRIVATE neograph::grpc_client)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_GRPC_CLIENT)
endif()

target_link_libraries(_neograph PRIVATE
    neograph::core
)
# Internal core headers the binding uses (the process generation: a child made by fork is told from its parent).
target_include_directories(_neograph PRIVATE "${PROJECT_SOURCE_DIR}/src")
# The closed-descriptor SchemaProvider implementation lives in neograph::llm.
# Core typed request/outcome values remain available without the LLM target.
if(TARGET neograph::llm)
    target_link_libraries(_neograph PRIVATE neograph::llm)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_LLM)
endif()

# Optional Postgres checkpoint store. Only bound when the engine was
# built with -DNEOGRAPH_BUILD_POSTGRES=ON (default OFF in the wheel
# build — bundling libpq into the wheel is a separate cibw setup).
# Source-build users get `neograph_engine.PostgresCheckpointStore`
# as a CheckpointStore subclass.
if(TARGET neograph::postgres)
    target_link_libraries(_neograph PRIVATE neograph::postgres)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_POSTGRES)
endif()

# SQLite checkpoint store. Unlike Postgres this is wired into the
# default build (NEOGRAPH_BUILD_SQLITE=ON) — libsqlite3 is a tiny,
# ubiquitous system library, so the source build and wheel both get
# `neograph_engine.SqliteCheckpointStore` as a durable, cross-process
# CheckpointStore subclass with no DB server to provision.
if(TARGET neograph::sqlite)
    target_link_libraries(_neograph PRIVATE neograph::sqlite)
    target_compile_definitions(_neograph PRIVATE NEOGRAPH_PYBIND_HAS_SQLITE)
endif()

# ── Version sync: pyproject.toml → C extension's __version__ ────────
#
# Read the [project].version line out of the repo-root pyproject.toml
# and pass it to module.cpp as a compile-time string. Single source
# of truth — `neograph_engine.__version__` (Python), the wheel's
# METADATA / dist-info, and `pip show` all agree by construction.
#
# Without this, module.cpp had a hard-coded "0.1.0" that drifted
# silently when pyproject.toml's version was bumped (caught after
# v0.1.1: METADATA said 0.1.1, __version__ printed 0.1.0).
file(READ "${PROJECT_SOURCE_DIR}/pyproject.toml" _NEOGRAPH_PYPROJECT_TXT)
string(REGEX MATCH "version *= *\"([0-9]+\\.[0-9]+\\.[0-9]+(\\.[a-zA-Z0-9]+)?)\""
       _NEOGRAPH_VERSION_MATCH "${_NEOGRAPH_PYPROJECT_TXT}")
if(NOT CMAKE_MATCH_1)
    message(WARNING "Could not parse [project].version from pyproject.toml; "
                    "falling back to 0.0.0+unknown for the binding's __version__.")
    set(_NEOGRAPH_VERSION "0.0.0+unknown")
else()
    set(_NEOGRAPH_VERSION "${CMAKE_MATCH_1}")
endif()
target_compile_definitions(_neograph PRIVATE
    "NEOGRAPH_PY_VERSION=\"${_NEOGRAPH_VERSION}\"")

# Locate the binding next to neograph_engine/__init__.py inside the build
# tree so PYTHONPATH=build finds the package without installing it (its Python
# dependencies still need installing; see the header). CMAKE_LIBRARY_OUTPUT_DIRECTORY
# is the canonical place for module-style libraries (which pybind11_add_module
# creates as MODULE-typed).
set(_NEOGRAPH_PY_PKG_DIR "${CMAKE_BINARY_DIR}/neograph_engine")
set_target_properties(_neograph PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${_NEOGRAPH_PY_PKG_DIR}"
)

# RPATH on the binding so it finds libneograph_core.so.0 (and friends).
#
# Build tree: the engine .so files live one level up from the binding
# (`build/libneograph_*.so` vs `build/neograph_engine/_neograph.so`), so the
# build RPATH includes both `$ORIGIN/..` and `$ORIGIN`.
#
# Install / wheel: the engine .so files are bundled NEXT TO the
# binding (`neograph_engine/_neograph.so` + `neograph_engine/libneograph_*.so`),
# so the install RPATH is just `$ORIGIN`. CMake honours the install
# RPATH only on `cmake --install`; the build-tree binary still uses
# the BUILD_RPATH above.
if(UNIX AND NOT APPLE)
    set_target_properties(_neograph PROPERTIES
        BUILD_RPATH   "$ORIGIN/..;$ORIGIN;$ORIGIN/../schemaprovider;$ORIGIN/../_deps/neograph_schemaprovider-build"
        INSTALL_RPATH "$ORIGIN")
elseif(APPLE)
    set_target_properties(_neograph PROPERTIES
        BUILD_RPATH   "@loader_path/..;@loader_path;@loader_path/../schemaprovider;@loader_path/../_deps/neograph_schemaprovider-build"
        INSTALL_RPATH "@loader_path")
endif()

# Stage the Python source files alongside the binding in the build tree.
# Configure-time copy so editing __init__.py in source re-runs CMake; for
# day-to-day iteration use -DNEOGRAPH_BUILD_PYBIND=ON ; cmake --build then
# re-run cmake -B build to refresh.
#
# The wheel build uses these same install rules; scikit-build-core stages the
# CMake install tree directly, so no separate wheel.packages directive is
# required.
configure_file(neograph_engine/__init__.py      "${_NEOGRAPH_PY_PKG_DIR}/__init__.py"      COPYONLY)
configure_file(neograph_engine/llm.py           "${_NEOGRAPH_PY_PKG_DIR}/llm.py"           COPYONLY)
configure_file(neograph_engine/streaming.py     "${_NEOGRAPH_PY_PKG_DIR}/streaming.py"     COPYONLY)
configure_file(neograph_engine/tracing.py       "${_NEOGRAPH_PY_PKG_DIR}/tracing.py"       COPYONLY)
configure_file(neograph_engine/state_view.py    "${_NEOGRAPH_PY_PKG_DIR}/state_view.py"    COPYONLY)
configure_file(neograph_engine/openinference.py "${_NEOGRAPH_PY_PKG_DIR}/openinference.py" COPYONLY)
configure_file(neograph_engine/protocol.py      "${_NEOGRAPH_PY_PKG_DIR}/protocol.py"      COPYONLY)
configure_file(neograph_engine/provider_controls.py "${_NEOGRAPH_PY_PKG_DIR}/provider_controls.py" COPYONLY)
configure_file(neograph_engine/provider_endpoints.py "${_NEOGRAPH_PY_PKG_DIR}/provider_endpoints.py" COPYONLY)

# Install rule for the wheel build. Tagged with the same component as
# the engine .so files in the root CMakeLists, so a single
# `cmake --install --component NeoGraphPyBindWheel` brings everything
# into the wheel staging dir.
install(TARGETS _neograph
    LIBRARY DESTINATION neograph_engine
    RUNTIME DESTINATION neograph_engine)

# Install the Python sources via cmake too (instead of relying on
# scikit-build-core's `wheel.packages = [...]` directive). Empirically
# wheel.packages produced an inconsistent result with cmake-install on
# Windows (engine .dll siblings missing from the staged wheel even
# though Linux/macOS staged correctly). Routing both Python sources
# AND engine .dlls through the same install mechanism keeps the
# Windows wheel consistent with the other platforms.
install(FILES
    neograph_engine/__init__.py
    neograph_engine/llm.py
    neograph_engine/streaming.py
    neograph_engine/tracing.py
    neograph_engine/state_view.py
    neograph_engine/openinference.py
    neograph_engine/protocol.py
    neograph_engine/provider_controls.py
    neograph_engine/provider_endpoints.py
    DESTINATION neograph_engine)

# Make smoke tests runnable straight from the build tree:
#   ctest -V -R pybind_smoke
# Skipped if pytest isn't on the system Python.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND NEOGRAPH_BUILD_TESTS)
    add_test(NAME pybind_smoke
        COMMAND "${Python3_EXECUTABLE}" -m pytest
                -q "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
    set(_pybind_smoke_env "PYTHONPATH=${CMAKE_BINARY_DIR}")
    if(TARGET neograph_test_native_plugin)
        list(APPEND _pybind_smoke_env
            "NEOGRAPH_TEST_PLUGIN_PATH=$<TARGET_FILE:neograph_test_native_plugin>")
    endif()
    set_tests_properties(pybind_smoke PROPERTIES
        ENVIRONMENT "${_pybind_smoke_env}"
        TIMEOUT 900)

    # The interpreter's exit, alone and quickly: the exit hook of the binding in a process that exits cleanly, and in
    # a child made by fork. A hung child is ended by the TIMEOUT (the tests wait for no time themselves), so each case
    # of the fork file is a test of its own and a hang in one does not hide the others.
    add_test(NAME pybind_interpreter_exit
        COMMAND "${Python3_EXECUTABLE}" -m pytest -q
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_interpreter_exit.py"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
    set_tests_properties(pybind_interpreter_exit PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_BINARY_DIR}"
        LABELS "pybind;fork"
        TIMEOUT 240)
    foreach(_fork_case
            after_work:exits_normally_after_the_binding_ran_work
            node_attempt:exit_hook_of_a_child_made_while_a_node_attempt_runs
            own_work:runs_work_of_its_own_after_the_fork
            no_prior_work:started_no_thread_before_the_fork)
        string(REPLACE ":" ";" _fork_case_parts "${_fork_case}")
        list(GET _fork_case_parts 0 _fork_case_name)
        list(GET _fork_case_parts 1 _fork_case_selector)
        add_test(NAME pybind_fork_${_fork_case_name}
            COMMAND "${Python3_EXECUTABLE}" -m pytest -q
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_interpreter_fork.py"
                    -k "${_fork_case_selector}"
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
        set_tests_properties(pybind_fork_${_fork_case_name} PROPERTIES
            ENVIRONMENT "PYTHONPATH=${CMAKE_BINARY_DIR}"
            LABELS "pybind;fork"
            TIMEOUT 60)
    endforeach()
endif()
