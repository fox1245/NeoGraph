set(NEOGRAPH_NEOMCP_SOURCE_DIR "" CACHE PATH
    "Optional neomcp source checkout; otherwise fetch the pinned revision")
option(NEOGRAPH_FETCH_NEOMCP
    "Download the pinned neomcp source when no target or local checkout is supplied" ON)

# Pin the neomcp source revision, not a moving branch or tag.
set(NEOGRAPH_NEOMCP_REVISION
    "effd269201fa61009592a26323bf956e04d32f24")  # v0.4.0

set(NEOGRAPH_HAS_NEOMCP OFF)
set(NEOGRAPH_NEOMCP_INTERNAL_TARGETS "")
set(NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS "")
set(_neograph_neomcp_owned OFF)

# Walk the transitive dependency graph starting from the selected neomcp
# targets while excluding IMPORTED targets and targets already owned by NeoGraph.
function(_neograph_neomcp_collect_closure out_var)
    set(_seen "")
    set(_pending ${ARGN})
    set(_found "")
    set(_neograph_owned neojson neojson_yyjson asio httplib concurrentqueue cppdotenv)
    while(_pending)
        list(POP_FRONT _pending _raw)
        if(NOT TARGET "${_raw}")
            continue()
        endif()
        get_target_property(_aliased ${_raw} ALIASED_TARGET)
        if(_aliased)
            set(_real "${_aliased}")
        else()
            set(_real "${_raw}")
        endif()
        get_target_property(_imported ${_real} IMPORTED)
        if(_imported OR _real IN_LIST _seen OR _real IN_LIST _neograph_owned OR _real MATCHES "^neograph_")
            continue()
        endif()
        list(APPEND _seen "${_real}")
        list(APPEND _found "${_real}")

        get_target_property(_type ${_real} TYPE)
        set(_items "")
        if(_type STREQUAL "STATIC_LIBRARY")
            get_target_property(_links ${_real} LINK_LIBRARIES)
            if(_links)
                list(APPEND _items ${_links})
            endif()
        endif()
        get_target_property(_iface_links ${_real} INTERFACE_LINK_LIBRARIES)
        if(_iface_links)
            list(APPEND _items ${_iface_links})
        endif()
        foreach(_item IN LISTS _items)
            if(_item MATCHES "^\\$<LINK_ONLY:([^>]+)>$")
                set(_item "${CMAKE_MATCH_1}")
            endif()
            if(TARGET "${_item}")
                list(APPEND _pending "${_item}")
            endif()
        endforeach()
    endwhile()
    set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

if(NOT TARGET neomcp::core)
    set(_neograph_neomcp_owned ON)
    # Build neomcp (and RE2 / Abseil if fetched) as static PIC archives absorbed
    # into NeoGraph's MCP libraries so shared builds and wheels carry no extra .so files.
    set(_neograph_neomcp_saved_vars
        BUILD_SHARED_LIBS
        CMAKE_CXX_STANDARD
        CMAKE_CXX_STANDARD_REQUIRED
        CMAKE_CXX_EXTENSIONS
        NEOMCP_BUILD_TESTS
        NEOMCP_INSTALL
        NEOMCP_BUILD_EXAMPLES
        NEOMCP_WARNINGS_AS_ERRORS
        NEOMCP_INTEROP_TESTS
        NEOMCP_HTTP_CLIENT
        NEOMCP_JWT
        NEOMCP_CLIENT_OAUTH_LOOPBACK)
    foreach(_var IN LISTS _neograph_neomcp_saved_vars)
        if(DEFINED ${_var})
            set(_neograph_had_${_var} ON)
            set(_neograph_saved_${_var} "${${_var}}")
        else()
            set(_neograph_had_${_var} OFF)
        endif()
    endforeach()

    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(NEOMCP_BUILD_TESTS OFF)
    set(NEOMCP_INSTALL OFF)
    set(NEOMCP_BUILD_EXAMPLES OFF)
    set(NEOMCP_WARNINGS_AS_ERRORS OFF)
    set(NEOMCP_INTEROP_TESTS OFF)
    set(NEOMCP_HTTP_CLIENT ${NEOGRAPH_BUILD_MCP_CLIENT})
    set(NEOMCP_JWT OFF)
    set(NEOMCP_CLIENT_OAUTH_LOOPBACK OFF)

    if(NOT NEOGRAPH_NEOMCP_SOURCE_DIR AND NOT NEOGRAPH_FETCH_NEOMCP)
        foreach(_var IN LISTS _neograph_neomcp_saved_vars)
            if(_neograph_had_${_var})
                set(${_var} "${_neograph_saved_${_var}}")
            else()
                unset(${_var})
            endif()
            unset(_neograph_had_${_var})
            unset(_neograph_saved_${_var})
        endforeach()
        unset(_neograph_neomcp_saved_vars)
        message(FATAL_ERROR
            "neomcp target not found. Set NEOGRAPH_NEOMCP_SOURCE_DIR or enable NEOGRAPH_FETCH_NEOMCP.")
    endif()

    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    set(_neograph_fc_url_opts "")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
        set(_neograph_fc_url_opts DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    endif()

    # Pre-declare neomcp's transitive FetchContent dependencies as pinned HTTPS
    # archive URLs matching neomcp v0.4.0 (cmake/NeomcpRe2.cmake: Abseil
    # 20260817.0, RE2 2025-11-05; cmake/NeomcpHttplib.cmake: cpp-httplib 0.67.0).
    # CMake's first-declaration-wins rule avoids invoking git-remote-https, which
    # inherits LD_LIBRARY_PATH in manylinux wheel builds where bundled libcurl
    # intentionally omits distro CA paths.
    if(NOT TARGET re2::re2)
        if(NOT TARGET absl::base)
            FetchContent_Declare(neomcp_abseil
                URL "https://github.com/abseil/abseil-cpp/archive/2065f4ded0558c6f89fee67c8e5228feb4eb960e.tar.gz"
                ${_neograph_fc_url_opts})
        endif()
        FetchContent_Declare(neomcp_re2
            URL "https://github.com/google/re2/archive/927f5d53caf8111721e734cf24724686bb745f55.tar.gz"
            ${_neograph_fc_url_opts})
    endif()
    if(NOT TARGET neomcp_httplib)
        FetchContent_Declare(neomcp_httplib
            URL "https://github.com/yhirose/cpp-httplib/archive/7800c3dc5b33285cbb18baa5998de4ff7ef63515.tar.gz"
            SOURCE_SUBDIR no-cmake-project-here
            ${_neograph_fc_url_opts})
    endif()

    if(NEOGRAPH_NEOMCP_SOURCE_DIR)
        add_subdirectory("${NEOGRAPH_NEOMCP_SOURCE_DIR}"
            "${CMAKE_CURRENT_BINARY_DIR}/neomcp" EXCLUDE_FROM_ALL)
        set(_neograph_neomcp_dir "${NEOGRAPH_NEOMCP_SOURCE_DIR}")
    else()
        FetchContent_Declare(neograph_neomcp
            URL "https://github.com/fox1245/neomcp/archive/${NEOGRAPH_NEOMCP_REVISION}.tar.gz"
            ${_neograph_fc_url_opts})
        FetchContent_MakeAvailable(neograph_neomcp)
        set(_neograph_neomcp_dir "${neograph_neomcp_SOURCE_DIR}")
        set_property(DIRECTORY "${_neograph_neomcp_dir}" PROPERTY EXCLUDE_FROM_ALL TRUE)
    endif()
    unset(_neograph_fc_url_opts)

    foreach(_var IN LISTS _neograph_neomcp_saved_vars)
        if(_neograph_had_${_var})
            set(${_var} "${_neograph_saved_${_var}}")
        else()
            unset(${_var})
        endif()
        unset(_neograph_had_${_var})
        unset(_neograph_saved_${_var})
    endforeach()
    unset(_neograph_neomcp_saved_vars)

    get_directory_property(_neograph_neomcp_fetched_neojson
        DIRECTORY "${_neograph_neomcp_dir}" DEFINITION NEOMCP_NEOJSON_FETCHED)
    get_directory_property(_neograph_neomcp_fetched_asio
        DIRECTORY "${_neograph_neomcp_dir}" DEFINITION NEOMCP_ASIO_FETCHED)
    if(_neograph_neomcp_fetched_neojson OR _neograph_neomcp_fetched_asio OR TARGET neomcp_asio)
        message(FATAL_ERROR
            "neomcp unexpectedly fetched its own neojson or Asio instead of reusing NeoGraph's targets")
    endif()
    unset(_neograph_neomcp_fetched_neojson)
    unset(_neograph_neomcp_fetched_asio)
    unset(_neograph_neomcp_dir)
endif()

foreach(_req neomcp::core neomcp::profile neomcp::describe neomcp::schema neomcp::crypto)
    if(NOT TARGET ${_req})
        message(FATAL_ERROR "neomcp does not provide the expected ${_req} target")
    endif()
endforeach()
unset(_req)

set(_neograph_neomcp_seeds neomcp::core neomcp::profile neomcp::describe neomcp::schema)
if(NEOGRAPH_BUILD_MCP_CLIENT)
    foreach(_req neomcp::client neomcp::client_http)
        if(NOT TARGET ${_req})
            message(FATAL_ERROR "neomcp does not provide the expected ${_req} target")
        endif()
        list(APPEND _neograph_neomcp_seeds ${_req})
    endforeach()
    unset(_req)
    if(TARGET neomcp::client_stdio)
        list(APPEND _neograph_neomcp_seeds neomcp::client_stdio)
    endif()
endif()
if(NEOGRAPH_BUILD_MCP_SERVER)
    foreach(_req neomcp::server neomcp::stdio)
        if(NOT TARGET ${_req})
            message(FATAL_ERROR "neomcp does not provide the expected ${_req} target")
        endif()
        list(APPEND _neograph_neomcp_seeds ${_req})
    endforeach()
    unset(_req)
endif()
if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
    foreach(_req neomcp::http neomcp::http_base)
        if(NOT TARGET ${_req})
            message(FATAL_ERROR "neomcp does not provide the expected ${_req} target")
        endif()
        list(APPEND _neograph_neomcp_seeds ${_req})
    endforeach()
    unset(_req)
endif()

if(_neograph_neomcp_owned)
    _neograph_neomcp_collect_closure(_neograph_neomcp_closure ${_neograph_neomcp_seeds})
    foreach(_t IN LISTS _neograph_neomcp_closure)
        get_target_property(_t_type ${_t} TYPE)
        if(NOT _t_type STREQUAL "INTERFACE_LIBRARY")
            set_target_properties(${_t} PROPERTIES
                POSITION_INDEPENDENT_CODE ON
                CXX_VISIBILITY_PRESET hidden
                VISIBILITY_INLINES_HIDDEN ON)
        endif()
        if(_t MATCHES "^neomcp_")
            get_target_property(_t_includes ${_t} INTERFACE_INCLUDE_DIRECTORIES)
            if(_t_includes)
                set_target_properties(${_t} PROPERTIES
                    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_t_includes}")
            endif()
            unset(_t_includes)
        endif()
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _t_type STREQUAL "STATIC_LIBRARY")
            list(APPEND NEOGRAPH_NEOMCP_SHARED_LINK_OPTIONS
                "LINKER:--exclude-libs,$<TARGET_FILE_NAME:${_t}>")
        endif()
        unset(_t_type)
    endforeach()
    set(NEOGRAPH_NEOMCP_INTERNAL_TARGETS "${_neograph_neomcp_closure}")
    unset(_neograph_neomcp_closure)
endif()
unset(_neograph_neomcp_seeds)
unset(_neograph_neomcp_owned)
set(NEOGRAPH_HAS_NEOMCP ON)
