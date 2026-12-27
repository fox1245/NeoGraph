find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
find_program(NG_GUEST_CC NAMES clang clang-19 clang-18 clang-15 REQUIRED)
find_program(NG_GUEST_LD NAMES wasm-ld wasm-ld-19 wasm-ld-18 wasm-ld-15 REQUIRED)
set(root "${CMAKE_CURRENT_SOURCE_DIR}")
set(out "${CMAKE_CURRENT_BINARY_DIR}")
set(demo_dir "${CMAKE_BINARY_DIR}/swappable/$<CONFIG>")

function(ng_demo_plugin name folder)
    set(gen "${out}/generated/${name}")
    add_custom_command(OUTPUT "${gen}/plugin_data.h"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
        COMMAND Python3::Interpreter "${root}/cmake/pack.py" "${folder}" "${gen}"
                "${NG_GUEST_CC}" "${NG_GUEST_LD}" "${PROJECT_SOURCE_DIR}/include"
        DEPENDS "${root}/cmake/pack.py" "${root}/guest.c" "${root}/worker.py"
                "${folder}/SKILL.md" "${folder}/manifest.json" "${folder}/adapter.py"
                "${PROJECT_SOURCE_DIR}/include/neograph/wasm_guest.h" ${ARGN}
        VERBATIM)
    add_library(ng_demo_${name} MODULE plugin.cpp "${gen}/plugin_data.h")
    target_include_directories(ng_demo_${name} PRIVATE "${gen}" "${PROJECT_SOURCE_DIR}/include")
    target_compile_features(ng_demo_${name} PRIVATE cxx_std_17)
    set_target_properties(ng_demo_${name} PROPERTIES OUTPUT_NAME "neograph_${name}"
        LIBRARY_OUTPUT_DIRECTORY "${demo_dir}/available" CXX_VISIBILITY_PRESET hidden)
    if(APPLE)
        set_target_properties(ng_demo_${name} PROPERTIES SUFFIX ".dylib")
    endif()
endfunction()

ng_demo_plugin(ego_lite "${root}/plugins/ego_lite" "${root}/plugins/ego_lite/editor.html")
ng_demo_plugin(blender "${root}/plugins/blender" "${root}/plugins/blender/scene.py")
add_executable(ng_swappable main.cpp)
target_link_libraries(ng_swappable PRIVATE neograph_program neograph_sqlite neograph_llm)
target_compile_features(ng_swappable PRIVATE cxx_std_20)
set_target_properties(ng_swappable PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${demo_dir}")
add_custom_target(ng_demo_assets
    COMMAND ${CMAKE_COMMAND} -E make_directory "${demo_dir}/plugins"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${root}/topology" "${demo_dir}/topology"
    COMMAND Python3::Interpreter "${root}/cmake/allowlist.py" "${demo_dir}/approved.json"
            "$<TARGET_FILE:ng_demo_ego_lite>" "$<TARGET_FILE:ng_demo_blender>"
    DEPENDS ng_demo_ego_lite ng_demo_blender VERBATIM)
add_dependencies(ng_swappable ng_demo_assets)

if(NEOGRAPH_BUILD_TESTS)
    ng_demo_plugin(probe "${root}/tests/probe")
    set_target_properties(ng_demo_probe PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${demo_dir}/testing")
    add_dependencies(ng_swappable ng_demo_probe)
    add_test(NAME ng_plugin_swap COMMAND Python3::Interpreter -B "${root}/tests/swap.py"
        "$<TARGET_FILE:ng_swappable>" "$<TARGET_FILE:ng_demo_ego_lite>"
        "$<TARGET_FILE:ng_demo_blender>" "$<TARGET_FILE:ng_demo_probe>")
    set_tests_properties(ng_plugin_swap PROPERTIES TIMEOUT 150 LABELS "program;wasm;plugins")
endif()
