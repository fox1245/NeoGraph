set(NEOGRAPH_WAMR_SOURCE_DIR "" CACHE PATH
    "Optional wasm-micro-runtime (WAMR) source checkout; otherwise fetch the pinned revision")
option(NEOGRAPH_FETCH_WAMR
    "Download the pinned WAMR source when no target or local checkout is supplied" ON)

# Pin WAMR-2.4.6 commit, not a moving branch or tag.
set(NEOGRAPH_WAMR_REVISION
    "0fa421193212b3fb45c7f59ec53662cc2851fcc7")  # WAMR-2.4.6

if(NOT TARGET vmlib)
    # Build WAMR as a static PIC zero-WASI interpreter library absorbed
    # privately into neograph_program.
    set(_neograph_wamr_saved_vars
        BUILD_SHARED_LIBS
        WAMR_BUILD_INTERP
        WAMR_BUILD_FAST_INTERP
        WAMR_BUILD_INSTRUCTION_METERING
        WAMR_BUILD_AOT
        WAMR_BUILD_JIT
        WAMR_BUILD_FAST_JIT
        WAMR_BUILD_LIBC_WASI
        WAMR_BUILD_LIBC_BUILTIN
        WAMR_BUILD_MULTI_MODULE
        WAMR_BUILD_SHARED_MEMORY
        WAMR_BUILD_LIB_PTHREAD
        WAMR_BUILD_LIB_WASI_THREADS
        WAMR_BUILD_REF_TYPES
        WAMR_BUILD_SIMD
        WAMR_BUILD_MULTI_MEMORY
        WAMR_BUILD_GC
        WAMR_BUILD_EXCE_HANDLING
        WAMR_BUILD_MEMORY64
        WAMR_BUILD_STRINGREF
        WAMR_BUILD_TAIL_CALL
        WAMR_BUILD_BULK_MEMORY
        WAMR_DISABLE_HW_BOUND_CHECK
        WAMR_DISABLE_STACK_HW_BOUND_CHECK
        WAMR_BUILD_GLOBAL_HEAP_POOL
        WAMR_BUILD_MINI_LOADER
        WAMR_BUILD_CUSTOM_NAME_SECTION
        WAMR_BUILD_DUMP_CALL_STACK
        WAMR_BUILD_LOAD_CUSTOM_SECTION)
    foreach(_var IN LISTS _neograph_wamr_saved_vars)
        if(DEFINED ${_var})
            set(_neograph_had_${_var} ON)
            set(_neograph_saved_${_var} "${${_var}}")
        else()
            set(_neograph_had_${_var} OFF)
        endif()
    endforeach()

    set(BUILD_SHARED_LIBS OFF)
    set(WAMR_BUILD_INTERP 1)
    set(WAMR_BUILD_FAST_INTERP 1)
    set(WAMR_BUILD_INSTRUCTION_METERING 1)
    set(WAMR_BUILD_AOT 0)
    set(WAMR_BUILD_JIT 0)
    set(WAMR_BUILD_FAST_JIT 0)
    set(WAMR_BUILD_LIBC_WASI 0)
    set(WAMR_BUILD_LIBC_BUILTIN 0)
    set(WAMR_BUILD_MULTI_MODULE 0)
    set(WAMR_BUILD_SHARED_MEMORY 0)
    set(WAMR_BUILD_LIB_PTHREAD 0)
    set(WAMR_BUILD_LIB_WASI_THREADS 0)
    set(WAMR_BUILD_REF_TYPES 1)
    set(WAMR_BUILD_SIMD 0)
    set(WAMR_BUILD_MULTI_MEMORY 0)
    set(WAMR_BUILD_GC 0)
    set(WAMR_BUILD_EXCE_HANDLING 0)
    set(WAMR_BUILD_MEMORY64 0)
    set(WAMR_BUILD_STRINGREF 0)
    set(WAMR_BUILD_TAIL_CALL 0)
    set(WAMR_BUILD_BULK_MEMORY 1)
    set(WAMR_DISABLE_HW_BOUND_CHECK 1)
    set(WAMR_DISABLE_STACK_HW_BOUND_CHECK 1)
    set(WAMR_BUILD_GLOBAL_HEAP_POOL 0)
    set(WAMR_BUILD_MINI_LOADER 0)
    set(WAMR_BUILD_CUSTOM_NAME_SECTION 0)
    set(WAMR_BUILD_DUMP_CALL_STACK 0)
    set(WAMR_BUILD_LOAD_CUSTOM_SECTION 0)

    if(NEOGRAPH_WAMR_SOURCE_DIR)
        add_subdirectory("${NEOGRAPH_WAMR_SOURCE_DIR}"
            "${CMAKE_CURRENT_BINARY_DIR}/wamr" EXCLUDE_FROM_ALL)
    else()
        if(NOT NEOGRAPH_FETCH_WAMR)
            foreach(_var IN LISTS _neograph_wamr_saved_vars)
                if(_neograph_had_${_var})
                    set(${_var} "${_neograph_saved_${_var}}")
                else()
                    unset(${_var})
                endif()
                unset(_neograph_had_${_var})
                unset(_neograph_saved_${_var})
            endforeach()
            unset(_neograph_wamr_saved_vars)
            message(FATAL_ERROR
                "WAMR target not found. Set NEOGRAPH_WAMR_SOURCE_DIR or enable NEOGRAPH_FETCH_WAMR.")
        endif()
        include(FetchContent)
        if(POLICY CMP0135)
            cmake_policy(SET CMP0135 NEW)
        endif()
        FetchContent_Declare(neograph_wamr
            URL "https://github.com/bytecodealliance/wasm-micro-runtime/archive/${NEOGRAPH_WAMR_REVISION}.tar.gz")
        FetchContent_MakeAvailable(neograph_wamr)
        set_property(DIRECTORY "${neograph_wamr_SOURCE_DIR}"
            PROPERTY EXCLUDE_FROM_ALL TRUE)
    endif()

    foreach(_var IN LISTS _neograph_wamr_saved_vars)
        if(_neograph_had_${_var})
            set(${_var} "${_neograph_saved_${_var}}")
        else()
            unset(${_var})
        endif()
        unset(_neograph_had_${_var})
        unset(_neograph_saved_${_var})
    endforeach()
    unset(_neograph_wamr_saved_vars)

    if(NOT TARGET vmlib)
        message(FATAL_ERROR "WAMR does not provide the expected vmlib target")
    endif()

    set_target_properties(vmlib PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden)
    if(MSVC)
        # WAMR's Windows headers default to dllimport for consumers. Both
        # sides of this private static link need ordinary C declarations.
        target_compile_definitions(vmlib PUBLIC "$<BUILD_INTERFACE:WASM_RUNTIME_API_EXTERN=>")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(vmlib INTERFACE
            "$<BUILD_INTERFACE:$<$<OR:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,MODULE_LIBRARY>>:LINKER:--exclude-libs,libiwasm.a>>")
    endif()
    get_target_property(_neograph_wamr_includes vmlib INTERFACE_INCLUDE_DIRECTORIES)
    if(_neograph_wamr_includes)
        set_target_properties(vmlib PROPERTIES
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_neograph_wamr_includes}")
    endif()
    unset(_neograph_wamr_includes)
endif()
