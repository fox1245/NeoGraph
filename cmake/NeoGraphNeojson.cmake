set(NEOGRAPH_NEOJSON_SOURCE_DIR "" CACHE PATH
    "Optional neojson source checkout; otherwise fetch the pinned revision")
option(NEOGRAPH_FETCH_NEOJSON
    "Download the pinned neojson source when no target or local checkout is supplied" ON)

# Pin the neojson source revision, not a moving branch or tag.
set(NEOGRAPH_NEOJSON_REVISION
    "7dab812d322659e97a29b35f7f254535f878298b")  # v0.1.0 + ILP32/wasm32 layout fix

if(NOT TARGET neojson::neojson)
    # Build neojson as a static PIC library absorbed by neograph_core so shared
    # installs and Python wheels do not carry a separate libneojson shared object.
    set(_neograph_neojson_saved_vars
        BUILD_SHARED_LIBS
        NEOJSON_BUILD_TESTS
        NEOJSON_BUILD_EXAMPLES
        NEOJSON_INSTALL
        NEOJSON_SANITIZE)
    foreach(_var IN LISTS _neograph_neojson_saved_vars)
        if(DEFINED ${_var})
            set(_neograph_had_${_var} ON)
            set(_neograph_saved_${_var} "${${_var}}")
        else()
            set(_neograph_had_${_var} OFF)
        endif()
    endforeach()

    set(BUILD_SHARED_LIBS OFF)
    set(NEOJSON_BUILD_TESTS OFF)
    set(NEOJSON_BUILD_EXAMPLES OFF)
    set(NEOJSON_INSTALL OFF)
    set(NEOJSON_SANITIZE OFF)

    if(NEOGRAPH_NEOJSON_SOURCE_DIR)
        if(NEOGRAPH_BUILD_PYBIND)
            add_subdirectory("${NEOGRAPH_NEOJSON_SOURCE_DIR}"
                "${CMAKE_CURRENT_BINARY_DIR}/neojson" EXCLUDE_FROM_ALL)
        else()
            add_subdirectory("${NEOGRAPH_NEOJSON_SOURCE_DIR}"
                "${CMAKE_CURRENT_BINARY_DIR}/neojson")
        endif()
    else()
        if(NOT NEOGRAPH_FETCH_NEOJSON)
            foreach(_var IN LISTS _neograph_neojson_saved_vars)
                if(_neograph_had_${_var})
                    set(${_var} "${_neograph_saved_${_var}}")
                else()
                    unset(${_var})
                endif()
                unset(_neograph_had_${_var})
                unset(_neograph_saved_${_var})
            endforeach()
            unset(_neograph_neojson_saved_vars)
            message(FATAL_ERROR
                "neojson target not found. Set NEOGRAPH_NEOJSON_SOURCE_DIR or enable NEOGRAPH_FETCH_NEOJSON.")
        endif()
        include(FetchContent)
        if(POLICY CMP0135)
            cmake_policy(SET CMP0135 NEW)
        endif()
        FetchContent_Declare(neograph_neojson
            URL "https://github.com/fox1245/neojson/archive/${NEOGRAPH_NEOJSON_REVISION}.tar.gz")
        FetchContent_MakeAvailable(neograph_neojson)
        if(NEOGRAPH_BUILD_PYBIND)
            set_property(DIRECTORY "${neograph_neojson_SOURCE_DIR}"
                PROPERTY EXCLUDE_FROM_ALL TRUE)
        endif()
    endif()

    foreach(_var IN LISTS _neograph_neojson_saved_vars)
        if(_neograph_had_${_var})
            set(${_var} "${_neograph_saved_${_var}}")
        else()
            unset(${_var})
        endif()
        unset(_neograph_had_${_var})
        unset(_neograph_saved_${_var})
    endforeach()
    unset(_neograph_neojson_saved_vars)

    if(NOT TARGET neojson::neojson)
        message(FATAL_ERROR "neojson does not provide the expected neojson::neojson target")
    endif()

    # Isolate neojson's vendored yyjson symbols from SchemaProvider::runtime's libsp_json.
    set(_neograph_neojson_prefix_hdr "${PROJECT_SOURCE_DIR}/cmake/neojson_yyjson_prefix.h")
    if(TARGET neojson_yyjson)
        set_target_properties(neojson_yyjson PROPERTIES
            POSITION_INDEPENDENT_CODE ON
            C_VISIBILITY_PRESET hidden)
        target_compile_options(neojson_yyjson PRIVATE
            $<$<C_COMPILER_ID:MSVC>:/FI${_neograph_neojson_prefix_hdr}>
            $<$<NOT:$<C_COMPILER_ID:MSVC>>:-include;${_neograph_neojson_prefix_hdr}>)
        if(EMSCRIPTEN)
            target_compile_options(neojson_yyjson PRIVATE -fno-stack-protector)
        endif()
    endif()

    if(TARGET neojson)
        set_target_properties(neojson PROPERTIES
            POSITION_INDEPENDENT_CODE ON
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_options(neojson INTERFACE
                "$<BUILD_INTERFACE:$<$<OR:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,MODULE_LIBRARY>>:LINKER:--exclude-libs,libneojson.a>>"
                "$<BUILD_INTERFACE:$<$<OR:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,MODULE_LIBRARY>>:LINKER:--exclude-libs,libneojson_yyjson.a>>")
        endif()
        target_compile_options(neojson PRIVATE
            $<$<CXX_COMPILER_ID:MSVC>:/FI${_neograph_neojson_prefix_hdr}>
            $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-include;${_neograph_neojson_prefix_hdr}>)
        if(EMSCRIPTEN)
            target_compile_options(neojson PRIVATE -fno-stack-protector)
        endif()
        get_target_property(_neograph_neojson_includes neojson INTERFACE_INCLUDE_DIRECTORIES)
        if(_neograph_neojson_includes)
            set_target_properties(neojson PROPERTIES
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_neograph_neojson_includes}")
        endif()
        unset(_neograph_neojson_includes)
    endif()
    unset(_neograph_neojson_prefix_hdr)
endif()
