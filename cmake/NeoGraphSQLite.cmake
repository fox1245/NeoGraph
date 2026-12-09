# NeoGraphSQLite.cmake
#
# Resolves SQLite::SQLite3:
# - Native builds locate the host installation via find_package(SQLite3 ${NEOGRAPH_SQLITE_MIN_VERSION} REQUIRED).
# - WebAssembly builds compile the pinned SQLite amalgamation declared in
#   cmake/sqlite-amalgamation.json so the archive uses the module's target ABI.

if(NOT NEOGRAPH_WASM_HOST)
    find_package(SQLite3 ${NEOGRAPH_SQLITE_MIN_VERSION} REQUIRED)
    return()
endif()

set(_neograph_sqlite_manifest "${CMAKE_CURRENT_LIST_DIR}/sqlite-amalgamation.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_neograph_sqlite_manifest}")
file(READ "${_neograph_sqlite_manifest}" _neograph_sqlite_json)

string(JSON _neograph_sqlite_version GET "${_neograph_sqlite_json}" "version")
string(JSON _neograph_sqlite_url GET "${_neograph_sqlite_json}" "url")
string(JSON _neograph_sqlite_sha3_256 GET "${_neograph_sqlite_json}" "sha3_256")

if(_neograph_sqlite_sha3_256 STREQUAL "")
    message(FATAL_ERROR
        "cmake/sqlite-amalgamation.json has an empty sha3_256 digest for SQLite ${_neograph_sqlite_version}; "
        "populate the sha3_256 field (the SHA3-256 that sqlite.org publishes for the archive) before configuring the WebAssembly SQLite build.")
endif()

set(_neograph_sqlite_defs "")
string(JSON _neograph_sqlite_common_len LENGTH "${_neograph_sqlite_json}" "compile_definitions" "common")
if(_neograph_sqlite_common_len GREATER 0)
    math(EXPR _neograph_sqlite_common_last "${_neograph_sqlite_common_len} - 1")
    foreach(_idx RANGE 0 ${_neograph_sqlite_common_last})
        string(JSON _def GET "${_neograph_sqlite_json}" "compile_definitions" "common" ${_idx})
        list(APPEND _neograph_sqlite_defs "${_def}")
    endforeach()
endif()

if(NEOGRAPH_BUILD_THREADS)
    set(_neograph_sqlite_thread_key "multi_thread")
else()
    set(_neograph_sqlite_thread_key "single_thread")
endif()

string(JSON _neograph_sqlite_thread_len LENGTH "${_neograph_sqlite_json}" "compile_definitions" "${_neograph_sqlite_thread_key}")
if(_neograph_sqlite_thread_len GREATER 0)
    math(EXPR _neograph_sqlite_thread_last "${_neograph_sqlite_thread_len} - 1")
    foreach(_idx RANGE 0 ${_neograph_sqlite_thread_last})
        string(JSON _def GET "${_neograph_sqlite_json}" "compile_definitions" "${_neograph_sqlite_thread_key}" ${_idx})
        list(APPEND _neograph_sqlite_defs "${_def}")
    endforeach()
endif()

include(FetchContent)
FetchContent_Declare(
    sqlite_amalgamation
    URL "${_neograph_sqlite_url}"
    URL_HASH "SHA3_256=${_neograph_sqlite_sha3_256}"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite_amalgamation)

add_library(neograph_sqlite3 STATIC
    "${sqlite_amalgamation_SOURCE_DIR}/sqlite3.c"
)
set_target_properties(neograph_sqlite3 PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(neograph_sqlite3 PUBLIC
    $<BUILD_INTERFACE:${sqlite_amalgamation_SOURCE_DIR}>
)
target_compile_definitions(neograph_sqlite3 PRIVATE
    ${_neograph_sqlite_defs}
)
if(_neograph_wasm_codegen)
    target_compile_options(neograph_sqlite3 PRIVATE
        ${_neograph_wasm_codegen}
    )
endif()
add_library(SQLite::SQLite3 ALIAS neograph_sqlite3)
