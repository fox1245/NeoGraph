# With the vcpkg toolchain on Windows, every executable gets a post-link step that copies the DLLs it
# imports next to it. The test executables share one output directory and link in parallel, so two of
# those steps can write the same DLL at once, and the link that loses fails (#515). Copy the DLLs once,
# here, before any target is built, and turn the toolchain's per-target step off for this directory.
if(WIN32 AND VCPKG_APPLOCAL_DEPS AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
    function(_neograph_stage_vcpkg_dlls config destination)
        set(installed "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
        if(config MATCHES "^[Dd][Ee][Bb][Uu][Gg]$")
            string(APPEND installed "/debug")
        endif()
        file(GLOB dlls "${installed}/bin/*.dll")
        if(dlls)
            file(COPY ${dlls} DESTINATION "${destination}")
        endif()
    endfunction()

    if(CMAKE_CONFIGURATION_TYPES)
        foreach(_config IN LISTS CMAKE_CONFIGURATION_TYPES)
            _neograph_stage_vcpkg_dlls("${_config}" "${CMAKE_CURRENT_BINARY_DIR}/${_config}")
        endforeach()
    else()
        _neograph_stage_vcpkg_dlls("${CMAKE_BUILD_TYPE}" "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
    set(VCPKG_APPLOCAL_DEPS OFF)
endif()

add_executable(neograph_tests
    test_canonical_json.cpp
    test_sha256.cpp
    test_graph_state.cpp
    test_graph_engine.cpp
    test_engine_config.cpp
    test_checkpoint.cpp
    test_store.cpp
    test_tenant.cpp
    test_node.cpp
    test_node_header.cpp
    test_fanout_serial_notice.cpp
    test_tool_request_refusal.cpp
    test_loader.cpp
    test_schema_export.cpp
    test_json_array.cpp
    test_json_document_memory.cpp
    test_json_parse_depth.cpp
    test_json_guards.cpp
    test_pending_writes.cpp
    test_channel_write_mode.cpp
    test_graph_state_reducer_ownership.cpp
    test_usage_accounting.cpp
    test_subgraph_context.cpp
    test_node_invocation_identity.cpp
    test_subgraph_output_deltas.cpp
    test_subgraph_persistence.cpp
    test_plan_execute_graph.cpp
    test_deep_research_truncation.cpp
    test_fork_resume_semantics.cpp
    test_signal_dispatch.cpp
    test_multi_node_resume.cpp
    test_resume_if_exists.cpp
    test_cancel_token_propagation.cpp
    test_live_llm_cancel_fanout_cpp.cpp
    test_scheduler.cpp
    test_node_execution.cpp
    test_tool_dispatch_parity.cpp
    test_tool_execution.cpp
    test_tool_failure_contract.cpp
    test_host_admission.cpp
    test_compiler.cpp
    test_compiler_strict.cpp
    test_graph_upgrade.cpp
    test_validator.cpp
    test_graph_registry_local.cpp
    test_pbt_roundtrip.cpp
    test_corpus.cpp
    test_evolution.cpp
    test_harness_bench.cpp
    test_schema_evolution.cpp
    test_barrier_persistence.cpp
    test_coordinator.cpp
    test_sends_interrupt_order.cpp
    test_dynamic_interrupt.cpp
    test_tool_gate.cpp
    test_resume_tool_calls.cpp
    test_multi_send_events.cpp
    test_multi_send_routing.cpp
    test_schema_provider_concurrent.cpp
    test_schema_provider_async.cpp
    test_schema_provider_stream_usage.cpp
    test_schema_provider_responses_stream.cpp
    test_schema_provider_stop_reason.cpp
    test_admin_api_barrier_preservation.cpp
    test_intent_classifier_streaming.cpp
    test_incremental_checkpoint.cpp
    test_schema_provider_wire_contract.cpp
    test_schema_provider_media.cpp
    test_prepared_provider.cpp
    test_provider_endpoints.cpp
    test_endpoint_nodes.cpp
    test_artifact_provider.cpp
    test_run_context_store.cpp
    test_runtime_context.cpp
    test_run_result_channel.cpp
    test_channel_versions.cpp
    test_typed_events.cpp
    test_error_messages_friendly.cpp
    test_schema_provider_extra_fields_temperature.cpp
    test_openai_provider_async.cpp
    test_message_reasoning.cpp
    test_provider_format_upgrade.cpp
    test_provider_family_controls.cpp
    test_checkpoint_async_default.cpp
    test_async_tool.cpp
    test_executor_async_retry.cpp
    test_executor_async_parallel.cpp
    test_async_run_sync_pool.cpp
    test_node_cache.cpp
    test_node_run_dispatch.cpp
    test_cancel_token_fork.cpp
    test_concurrent_stress.cpp
    test_engine_pool_owner_thread.cpp
    test_openinference_cpp.cpp
    test_schema_provider_stream_async_outer_io.cpp
    test_graph_invocation.cpp
    test_graph_safe_point.cpp
)
if(NEOGRAPH_BUILD_ASYNC)
    target_sources(neograph_tests PRIVATE
        test_async_conn_pool.cpp
        test_async_http_errors.cpp
        test_async_sse_parser.cpp
        test_async_ws_codec.cpp
        test_async_ws_loopback.cpp
        test_async_http_stream.cpp
        test_async_http_options.cpp
        test_graph_engine_async_api.cpp
        test_schema_provider_stream_async_nested_thread.cpp
    )
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_ASYNC)
endif()
if(NEOGRAPH_BUILD_PROGRAM)
    add_executable(neograph_program_tests
        test_program_authoring.cpp
        test_program_values.cpp
        test_program_command.cpp
        test_program_native.cpp
        native_abi_c_smoke.c
        test_program_registry.cpp
        test_program_admission.cpp
        test_program_compiler.cpp
        test_program_catalog.cpp
        test_program_module.cpp
        test_program_contract.cpp
        test_program_gate.cpp
        test_program_journal.cpp
        test_program_lineage.cpp
        test_program_pending.cpp
        test_program_fork_replay.cpp
        test_graph_migration_capsule.cpp
        test_program_transition_store.cpp
        test_program_record_identity.cpp
        test_program_runtime.cpp
        test_program_js_join_concurrency.cpp
        test_program_runtime_executor.cpp
        test_program_handle_executor_lifetime.cpp
        test_program_host_pumped_stores.cpp
        test_program_store_awaitable.cpp
        test_program_runtime_instruction.cpp
        test_program_invocation.cpp
        test_program_task_graph_proposal.cpp
        test_program_task_graph_scheduler.cpp
        test_program_task_graph_expansion.cpp
        test_program_step_plan.cpp
        test_program_plan_intake.cpp
        test_program_budget_overrun.cpp
        test_program_wasm_nodes.cpp
        test_program_wasm_host_bridge.cpp
        test_program_wasm_guest_sdk.cpp
        test_coroutine_local_destruction.cpp
    )
    target_include_directories(neograph_program_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
    )
    target_link_libraries(neograph_program_tests PRIVATE
        neograph::program
        GTest::gtest_main
    )
    if(TARGET neograph::llm)
        target_link_libraries(neograph_program_tests PRIVATE neograph::llm)
        target_compile_definitions(neograph_program_tests PRIVATE NEOGRAPH_PROGRAM_TESTS_HAVE_LLM)
    else()
        # Fixtures construct sp::runtime::Client, whose constructor neograph::llm normally brings in.
        target_link_libraries(neograph_program_tests PRIVATE SchemaProvider::transport)
    endif()
    # test_program_runtime.cpp exceeds COFF's default section count; the
    # top-level CMakeLists.txt passes /bigobj to every MSVC target.
    if(NEOGRAPH_BUILD_WASM_NODES)
        set_property(SOURCE test_program_wasm_guest_sdk.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
        target_compile_definitions(neograph_program_tests PRIVATE
            NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES=1
        )
    endif()
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_program_tests PRIVATE
            NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS
        )
        add_executable(program_model_synthesis_probe
            program_model_synthesis_probe.cpp
        )
        target_link_libraries(program_model_synthesis_probe PRIVATE
            neograph::program
        )
        add_test(
            NAME Program.ModelSynthesisProbe
            COMMAND program_model_synthesis_probe
                ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/model_program_synthesis/valid.js
        )
        set_tests_properties(Program.ModelSynthesisProbe PROPERTIES
            LABELS "program;quickjs;synthesis"
        )
        add_executable(program_dsl_capability_probe
            program_dsl_capability_probe.cpp
        )
        target_include_directories(program_dsl_capability_probe PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
        )
        target_link_libraries(program_dsl_capability_probe PRIVATE
            neograph::program
        )
        set(_neograph_dsl_capability_cases
            graph_basics
            graph_routing
            graph_fanout_barrier
            graph_hitl_retry
            registry_mediated
            program_control_flow
            program_map
            program_structured_concurrency
            program_spawn_await
            program_durability
            program_host_capability
        )
        foreach(_case IN LISTS _neograph_dsl_capability_cases)
            add_test(
                NAME Program.DslCapability.${_case}
                COMMAND program_dsl_capability_probe
                    ${_case}
                    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/dsl_capabilities/${_case}.js
            )
            set_tests_properties(Program.DslCapability.${_case} PROPERTIES
                LABELS "program;quickjs;dsl-capability"
            )
        endforeach()
        add_executable(program_model_semantic_migration_probe
            program_model_semantic_migration_probe.cpp
        )
        target_link_libraries(program_model_semantic_migration_probe PRIVATE
            neograph::program
        )
        add_test(
            NAME Program.ModelSemanticMigrationProbe
            COMMAND program_model_semantic_migration_probe
                ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/model_semantic_migration/valid.js
        )
        set_tests_properties(Program.ModelSemanticMigrationProbe PROPERTIES
            LABELS "program;quickjs;synthesis;migration"
        )
    endif()
    if(TARGET example_program_plan_intake)
        add_test(NAME Program.PlanIntakeExample COMMAND example_program_plan_intake)
        set_tests_properties(Program.PlanIntakeExample PROPERTIES
            PASS_REGULAR_EXPRESSION "s3 completed -> 35"
            LABELS "program;example"
        )
    endif()
    if(TARGET neograph_program_sqlite)
        target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_PROGRAM_SQLITE)
        target_link_libraries(neograph_tests PRIVATE neograph::program_sqlite SQLite::SQLite3)
        target_sources(neograph_program_tests PRIVATE test_program_provider_journal.cpp)
        target_compile_definitions(neograph_program_tests PRIVATE
            NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        )
        target_link_libraries(neograph_program_tests PRIVATE
            neograph::program_sqlite
            neograph::sqlite_v3
            SQLite::SQLite3
        )
        if(TARGET neograph_sqlite)
            target_compile_definitions(neograph_program_tests PRIVATE
                NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT
            )
            target_link_libraries(neograph_program_tests PRIVATE
                neograph::sqlite
            )
        endif()
    endif()
    if(TARGET neograph_program_postgres)
        target_compile_definitions(neograph_program_tests PRIVATE
            NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        )
        target_link_libraries(neograph_program_tests PRIVATE
            neograph::program_postgres
            PostgreSQL::PostgreSQL
        )
        if(TARGET neograph_postgres)
            target_compile_definitions(neograph_program_tests PRIVATE NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT)
            target_link_libraries(neograph_program_tests PRIVATE neograph::postgres)
        endif()
    endif()
    # The Harness's SQLite transition store is one more store of the transition tests that need a runtime's safe point.
    if(TARGET neograph_mcp_sqlite)
        target_compile_definitions(neograph_program_tests PRIVATE NEOGRAPH_PROGRAM_TESTS_HAVE_HARNESS_SQLITE)
        target_link_libraries(neograph_program_tests PRIVATE neograph::mcp_sqlite)
    endif()
endif()

if(TARGET neograph_quickjs)
    add_executable(neograph_quickjs_tests
        test_quickjs_runtime.cpp
    )
    target_compile_features(neograph_quickjs_tests PRIVATE cxx_std_17)
    _neograph_attach_quickjs_runtime(neograph_quickjs_tests)
    target_link_libraries(neograph_quickjs_tests PRIVATE
        GTest::gtest_main
    )

    add_executable(neograph_quickjs_c_smoke
        quickjs_c_smoke.c
    )
    set_target_properties(neograph_quickjs_c_smoke PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON)
    _neograph_attach_quickjs_runtime(neograph_quickjs_c_smoke)
endif()

if(TARGET neograph_zstd AND TARGET neograph_zstd_dictbuilder)
    add_executable(neograph_zstd_tests
        test_zstd.cpp
    )
    target_compile_features(neograph_zstd_tests PRIVATE cxx_std_20)
    target_compile_definitions(neograph_zstd_tests PRIVATE
        NEOGRAPH_ZSTD_PINNED_VERSION="${NEOGRAPH_ZSTD_PINNED_VERSION}"
    )
    target_link_libraries(neograph_zstd_tests PRIVATE
        neograph_zstd
        neograph_zstd_dictbuilder
        GTest::gtest_main
    )

    if(TARGET neograph::program)
        add_executable(neograph_record_v3_dictionary_tests
            test_record_v3_dictionary.cpp
        )
        target_include_directories(neograph_record_v3_dictionary_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
        )
        target_compile_features(neograph_record_v3_dictionary_tests PRIVATE cxx_std_20)
        target_link_libraries(neograph_record_v3_dictionary_tests PRIVATE
            neograph::program
            neograph_zstd_dictbuilder
            GTest::gtest_main
        )

        add_executable(neograph_record_v3_codec_tests
            test_record_v3_codec.cpp
        )
        target_include_directories(neograph_record_v3_codec_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
        )
        target_compile_features(neograph_record_v3_codec_tests PRIVATE cxx_std_20)
        target_link_libraries(neograph_record_v3_codec_tests PRIVATE
            neograph::program
            neograph_zstd_dictbuilder
            GTest::gtest_main
        )

        add_executable(neograph_record_v3_dictionary_trainer
            record_v3_dictionary_trainer.cpp
        )
        target_include_directories(neograph_record_v3_dictionary_trainer PRIVATE
            ${PROJECT_SOURCE_DIR}/src/core
        )
        target_compile_features(neograph_record_v3_dictionary_trainer PRIVATE cxx_std_20)
        target_link_libraries(neograph_record_v3_dictionary_trainer PRIVATE
            neograph::core
            neograph_zstd_dictbuilder
        )

        add_executable(neograph_record_v3_dictionary_trainer_tests
            test_record_v3_dictionary_trainer.cpp
        )
        target_include_directories(neograph_record_v3_dictionary_trainer_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
        )
        target_compile_features(neograph_record_v3_dictionary_trainer_tests PRIVATE cxx_std_20)
        target_compile_definitions(neograph_record_v3_dictionary_trainer_tests PRIVATE
            NEOGRAPH_TRAINER_PATH="$<TARGET_FILE:neograph_record_v3_dictionary_trainer>"
        )
        target_link_libraries(neograph_record_v3_dictionary_trainer_tests PRIVATE
            neograph::program
            neograph_zstd_dictbuilder
            GTest::gtest_main
        )
        add_dependencies(neograph_record_v3_dictionary_trainer_tests neograph_record_v3_dictionary_trainer)
    endif()
endif()

if(NEOGRAPH_BUILD_MCP_CLIENT)
    # A stdio MCP tool used from inside a graph run — the combination nothing
    # covered, and a use-after-free until the session stopped depending on an
    # io_context it does not own.
    target_sources(neograph_tests PRIVATE test_mcp_stdio_in_graph.cpp)
    target_sources(neograph_tests PRIVATE
        test_mcp_client_async.cpp
        test_mcp_client_conformance.cpp
        test_mcp_stdio_async.cpp
    )
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_MCP_CLIENT)

    add_executable(neograph_mcp_hook_rpc_tests
        test_hook_rpc_mcp.cpp
    )
    # The fixture is found from the source folder named at configure time, not from the path the compiler saw.
    target_compile_definitions(neograph_mcp_hook_rpc_tests PRIVATE
        NEOGRAPH_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    target_link_libraries(neograph_mcp_hook_rpc_tests PRIVATE
        neograph::mcp
        GTest::gtest_main
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(neograph_mcp_stdio_fd_fallback test_mcp_stdio_fd_fallback.cpp)
        target_link_libraries(neograph_mcp_stdio_fd_fallback PRIVATE neograph::mcp)
    endif()
endif()

if(NEOGRAPH_BUILD_MCP_SERVER)
    target_sources(neograph_tests PRIVATE test_mcp_server.cpp test_mcp_json_schema.cpp)
    target_include_directories(neograph_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/mcp)
endif()

if(TARGET neograph_harness)
    target_sources(neograph_tests PRIVATE
        test_harness_contract.cpp
        test_harness_host_agent.cpp
        test_mcp_adoption.cpp
    )
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_sources(neograph_tests PRIVATE
            test_harness_program_translator.cpp
            test_harness_program_cutover.cpp
        )
    endif()
endif()
if(TARGET neograph_mcp_sqlite)
    target_sources(neograph_tests PRIVATE
        test_harness_program_store.cpp
        test_harness_tenant_persistence.cpp
    )
    add_dependencies(neograph_tests neograph_sqlite_v3_schema_codegen)
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTING)
    # The legacy-record test writes a stored record of the earlier schema, which needs the content identity of the engine.
    target_include_directories(neograph_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/mcp
        ${PROJECT_BINARY_DIR}/generated
    )

    add_executable(neograph_harness_program_store_tests
        test_harness_program_store.cpp
    )
    add_dependencies(neograph_harness_program_store_tests neograph_sqlite_v3_schema_codegen)
    target_compile_definitions(neograph_harness_program_store_tests PRIVATE NEOGRAPH_TESTING)
    target_include_directories(neograph_harness_program_store_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/mcp
        ${PROJECT_BINARY_DIR}/generated
    )
    target_link_libraries(neograph_harness_program_store_tests PRIVATE
        neograph::mcp_sqlite
        neograph::sqlite_v3
        SQLite::SQLite3
        GTest::gtest_main
    )
endif()

if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
    target_sources(neograph_tests PRIVATE test_mcp_http_server.cpp)

    # The NeoGraph MCP server the official-SDK interop suites
    # (bindings/python/tests/interop/mcp) talk to over stdio and HTTP.
    add_executable(neograph_mcp_interop_probe fixtures/mcp_interop_probe_server.cpp)
    target_link_libraries(neograph_mcp_interop_probe PRIVATE neograph::mcp_http_server)
endif()

if(NEOGRAPH_HAS_NEOMCP)
    add_executable(neograph_neomcp_wiring_tests
        test_neomcp_wiring.cpp
    )
    target_link_libraries(neograph_neomcp_wiring_tests PRIVATE
        neograph::core
        neomcp::core
        neomcp::profile
        neomcp::schema
        GTest::gtest_main
    )
    if(NEOGRAPH_BUILD_MCP_CLIENT)
        target_link_libraries(neograph_neomcp_wiring_tests PRIVATE
            neograph::mcp
            neomcp::client
            neomcp::client_http
        )
        target_compile_definitions(neograph_neomcp_wiring_tests PRIVATE
            NEOGRAPH_TEST_HAS_NEOMCP_CLIENT)
        if(TARGET neomcp::client_stdio)
            target_link_libraries(neograph_neomcp_wiring_tests PRIVATE neomcp::client_stdio)
            target_compile_definitions(neograph_neomcp_wiring_tests PRIVATE
                NEOGRAPH_TEST_HAS_NEOMCP_CLIENT_STDIO)
        endif()
    endif()
    if(NEOGRAPH_BUILD_MCP_SERVER)
        target_link_libraries(neograph_neomcp_wiring_tests PRIVATE
            neograph::mcp_server
            neomcp::server
            neomcp::stdio
        )
        target_compile_definitions(neograph_neomcp_wiring_tests PRIVATE
            NEOGRAPH_TEST_HAS_NEOMCP_SERVER)
    endif()
    if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
        target_link_libraries(neograph_neomcp_wiring_tests PRIVATE
            neograph::mcp_http_server
            neomcp::http
        )
        target_compile_definitions(neograph_neomcp_wiring_tests PRIVATE
            NEOGRAPH_TEST_HAS_NEOMCP_HTTP)
    endif()
endif()

if(NEOGRAPH_BUILD_MCP_CLIENT AND TARGET neograph_harness)
    target_sources(neograph_tests PRIVATE test_harness_mcp_backend.cpp)
    # The fixture is found from the source folder named at configure time, not from the path the compiler saw.
    set_source_files_properties(test_harness_mcp_backend.cpp PROPERTIES
        COMPILE_DEFINITIONS NEOGRAPH_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
endif()

# The other tests that read a file under tests/fixtures/ get the same folder, set on their own source file so that
# no other source of their target depends on this source folder's path.
set_source_files_properties(
    test_mcp_stdio_async.cpp
    test_mcp_stdio_in_graph.cpp
    test_tool_failure_contract.cpp
    test_acp_server.cpp
    test_program_step_plan.cpp
    test_program_plan_intake.cpp
    test_program_task_graph_proposal.cpp
    test_corpus.cpp
    test_graph_upgrade.cpp
    test_schema_evolution.cpp
    PROPERTIES COMPILE_DEFINITIONS NEOGRAPH_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

if(NEOGRAPH_BUILD_A2A)
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_A2A_TESTING)
    target_sources(neograph_tests PRIVATE
        test_a2a_types.cpp
        test_a2a_collaboration.cpp
        test_a2a_client.cpp
        test_a2a_server.cpp
        test_a2a_conformance.cpp
    )

    add_executable(neograph_a2a_collaboration_tests
        test_a2a_collaboration.cpp
    )
    target_compile_definitions(neograph_a2a_collaboration_tests PRIVATE
        NEOGRAPH_A2A_TESTING)
    target_link_libraries(neograph_a2a_collaboration_tests PRIVATE
        neograph::a2a
        httplib
        OpenSSL::SSL
        OpenSSL::Crypto
        GTest::gtest_main
    )
    add_test(NAME neograph.a2a_collaboration
             COMMAND neograph_a2a_collaboration_tests)
    add_executable(neograph_a2a_graph_contract_tests
        test_graph_host_a2a_contract.cpp)
    target_compile_definitions(neograph_a2a_graph_contract_tests PRIVATE
        NEOGRAPH_A2A_TESTING)
    target_link_libraries(neograph_a2a_graph_contract_tests PRIVATE
        neograph::a2a SchemaProvider::transport GTest::gtest_main)
    add_test(NAME neograph.a2a_graph_contract
             COMMAND neograph_a2a_graph_contract_tests)

    # Deterministic native A2A agent driven by the official A2A SDKs in
    # bindings/python/tests/interop/a2a_suite (no provider, no keys).
    add_executable(neograph_a2a_probe_server fixtures/a2a_probe_server.cpp)
    target_link_libraries(neograph_a2a_probe_server PRIVATE neograph::a2a)
endif()

# The Agent Card Copy Ninja PoC intentionally has no LLM, Harness, or remote
# agent dependency. Keep its end-to-end loopback test independently runnable
# in the minimal A2A configuration.
if(NEOGRAPH_BUILD_A2A)
    add_executable(neograph_a2a_agent_card_candidate_tests
        test_a2a_agent_card_candidate.cpp
    )
    target_link_libraries(neograph_a2a_agent_card_candidate_tests PRIVATE
        neograph::a2a
        httplib
        OpenSSL::SSL
        OpenSSL::Crypto
        GTest::gtest_main
    )
endif()

# The Host and Origin checks and the request size limit of the A2A server.
# Its own binary, so that it runs without the aggregate test binary.
if(NEOGRAPH_BUILD_A2A)
    add_executable(neograph_a2a_http_limits_tests
        test_a2a_http_limits.cpp
    )
    target_link_libraries(neograph_a2a_http_limits_tests PRIVATE
        neograph::a2a
        httplib
        asio
        OpenSSL::SSL
        OpenSSL::Crypto
        GTest::gtest_main
    )
endif()

# The experimental ACP remote transports (Streamable HTTP and WebSocket). Its
# own binary, so that it runs without the aggregate test binary.
if(NEOGRAPH_BUILD_ACP_HTTP_SERVER)
    add_executable(neograph_acp_http_server_tests
        test_acp_http_server.cpp
    )
    target_link_libraries(neograph_acp_http_server_tests PRIVATE
        neograph::acp_http_server
        neograph::acp
        neograph::core
        SchemaProvider::transport
        httplib
        asio
        OpenSSL::SSL
        OpenSSL::Crypto
        GTest::gtest_main
    )
endif()

if(NEOGRAPH_BUILD_UTIL)
    target_sources(neograph_tests PRIVATE test_request_queue.cpp)
endif()

if(NEOGRAPH_BUILD_ACP)
    target_sources(neograph_tests PRIVATE
        test_acp_types.cpp
        test_acp_server.cpp
    )
endif()


# Keep the protocol-neutral invocation and ACP adapter contract independently
# buildable.  The aggregate neograph_tests target also contains HTTP/schema
# tests that require OpenSSL headers; ACP itself depends only on Core and must
# retain a runnable build gate in minimal dependency environments.
if(NEOGRAPH_BUILD_ACP)
    add_executable(neograph_acp_tests
        test_graph_invocation.cpp
        test_acp_types.cpp
        test_acp_server.cpp
    )
    target_link_libraries(neograph_acp_tests PRIVATE
        neograph::core
        neograph::acp
        SchemaProvider::transport
        GTest::gtest_main
    )

    add_executable(neograph_acp_graph_contract_tests
        test_graph_host_acp_contract.cpp)
    target_link_libraries(neograph_acp_graph_contract_tests PRIVATE
        neograph::acp SchemaProvider::transport GTest::gtest_main)
    add_test(NAME neograph.acp_graph_contract
             COMMAND neograph_acp_graph_contract_tests)

    if(NEOGRAPH_BUILD_MCP_CLIENT)
        # ACPServer starts client-supplied stdio MCP servers in this build.
        target_compile_definitions(neograph_acp_tests PRIVATE NEOGRAPH_ACP_MCP_TESTS)
        target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_ACP_MCP_TESTS)
    endif()

    # Deterministic stdio ACP agent driven by the official ACP SDKs in
    # bindings/python/tests/interop/acp_suite/ (no provider, no keys).
    add_executable(neograph_acp_probe_agent fixtures/acp_probe_agent.cpp)
    target_link_libraries(neograph_acp_probe_agent PRIVATE
        neograph::core neograph::acp SchemaProvider::transport)
    if(NEOGRAPH_BUILD_ACP_HTTP_SERVER)
        # --http serves the same agent over the remote transports.
        target_link_libraries(neograph_acp_probe_agent PRIVATE neograph::acp_http_server)
        target_compile_definitions(neograph_acp_probe_agent PRIVATE NEOGRAPH_ACP_PROBE_HTTP)
    endif()
endif()

if(_neograph_build_grpc_client)
    add_executable(neograph_grpc_client_tests
        test_grpc_client.cpp)
    target_link_libraries(neograph_grpc_client_tests PRIVATE
        neograph::grpc_client GTest::gtest_main)
    target_compile_definitions(neograph_grpc_client_tests PRIVATE
        NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
        NEOGRAPH_EXPECTED_VERSION="${NEOGRAPH_VERSION}")
    if(NEOGRAPH_BUILD_GRPC)
        target_link_libraries(neograph_grpc_client_tests PRIVATE neograph::grpc)
        target_compile_definitions(neograph_grpc_client_tests PRIVATE
            NEOGRAPH_TEST_HAS_GRPC_SERVER)
    endif()
    add_test(NAME neograph.grpc_client
             COMMAND neograph_grpc_client_tests)
endif()

if(NEOGRAPH_BUILD_GRPC)
    add_executable(neograph_grpc_graph_contract_tests
        test_graph_host_grpc_contract.cpp)
    target_link_libraries(neograph_grpc_graph_contract_tests PRIVATE
        neograph::grpc SchemaProvider::transport GTest::gtest_main)
    target_compile_definitions(neograph_grpc_graph_contract_tests PRIVATE
        NEOGRAPH_EXPECTED_VERSION="${NEOGRAPH_VERSION}")
    add_test(NAME neograph.grpc_graph_contract
             COMMAND neograph_grpc_graph_contract_tests)

    # Each public header on its own, in a translation unit that includes
    # nothing else of gRPC: the service factories return a pointer to
    # ::grpc::Service, which has to be complete wherever it is destroyed.
    foreach(_header tool_service checkpoint)
        add_executable(neograph_grpc_${_header}_header_tests
            test_grpc_${_header}_header.cpp)
        target_link_libraries(neograph_grpc_${_header}_header_tests PRIVATE
            neograph::grpc SchemaProvider::transport GTest::gtest_main)
        add_test(NAME neograph.grpc_${_header}_header
                 COMMAND neograph_grpc_${_header}_header_tests)
    endforeach()
endif()

if(NOT NEOGRAPH_WASM_HOST)
    add_library(neograph_test_native_plugin MODULE
        fixtures/test_native_plugin.c)
    target_include_directories(neograph_test_native_plugin PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    if(TARGET Threads::Threads)
        target_link_libraries(neograph_test_native_plugin PRIVATE Threads::Threads)
    endif()
    set_target_properties(neograph_test_native_plugin PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON)

    add_library(neograph_test_bad_native_plugin MODULE
        fixtures/test_bad_native_plugin.c)
    target_include_directories(neograph_test_bad_native_plugin PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    set_target_properties(neograph_test_bad_native_plugin PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON)

    add_executable(neograph_plugin_tests
        test_native_plugin.cpp
        plugin_abi_c_smoke.c)
    target_link_libraries(neograph_plugin_tests PRIVATE
        neograph::core
        GTest::gtest_main)
    set_source_files_properties(plugin_abi_c_smoke.c PROPERTIES
        LANGUAGE C)
    set_target_properties(neograph_plugin_tests PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON)
    if(TARGET neograph::program)
        target_link_libraries(neograph_plugin_tests PRIVATE neograph::program)
        target_compile_definitions(neograph_plugin_tests PRIVATE NEOGRAPH_TEST_HAS_PROGRAM)
    endif()
    target_compile_definitions(neograph_plugin_tests PRIVATE
        NEOGRAPH_TEST_NATIVE_PLUGIN_PATH="$<TARGET_FILE:neograph_test_native_plugin>"
        NEOGRAPH_TEST_BAD_NATIVE_PLUGIN_PATH="$<TARGET_FILE:neograph_test_bad_native_plugin>")
    add_dependencies(neograph_plugin_tests
        neograph_test_native_plugin
        neograph_test_bad_native_plugin)
    add_test(NAME neograph.plugin COMMAND neograph_plugin_tests)
    if(TARGET neograph_program_tests)
        target_compile_definitions(neograph_program_tests PRIVATE
            NEOGRAPH_TEST_NATIVE_PLUGIN_PATH="$<TARGET_FILE:neograph_test_native_plugin>")
        add_dependencies(neograph_program_tests
            neograph_test_native_plugin)
    endif()
endif()

# Smoke tests for the async::async_get helper added with the A2A client
# — the GET path was new and build_request gained a method parameter,
# so these guard the surface against future POST/GET regressions.
if(NEOGRAPH_BUILD_ASYNC)
    target_sources(neograph_tests PRIVATE test_async_get.cpp)
endif()

# PostgresCheckpointStore integration tests are gated on NEOGRAPH_BUILD_POSTGRES
# at the build level (so projects without libpqxx still build the test
# binary) and on NEOGRAPH_TEST_POSTGRES_URL at runtime (skipped if unset).
# The repo's habit is to gate a whole test FILE on its backend. That does not
# fit a file whose backend cases sit next to backend-independent ones (see
# test_channel_write_mode.cpp), so those get a compile definition to guard on
# instead. Without it the file references SqliteCheckpointStore /
# PostgresCheckpointStore unconditionally and the link fails on any build
# without them — which is what the Windows and TSan jobs are.
if(NEOGRAPH_BUILD_POSTGRES)
    target_sources(neograph_tests PRIVATE test_postgres_checkpoint.cpp)
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_POSTGRES)

    add_executable(neograph_postgres_old_header_abi
        test_postgres_old_header_abi.cpp)
    target_link_libraries(neograph_postgres_old_header_abi PRIVATE
        neograph::postgres)
endif()

if(NEOGRAPH_BUILD_SQLITE)
    target_sources(neograph_tests PRIVATE test_sqlite_checkpoint.cpp test_evidence_ledger.cpp test_sqlite_runtime_stores.cpp)
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_SQLITE)
    # The runtime-store tests read the schemas under schemas/.
    set_source_files_properties(test_sqlite_runtime_stores.cpp PROPERTIES
        COMPILE_DEFINITIONS NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

target_sources(neograph_tests PRIVATE test_provider_constructor_exception_safety.cpp)

target_link_libraries(neograph_tests PRIVATE
    neograph::core
    GTest::gtest_main
)

# Reaches into core internals (`detail::` binding scopes) that a shared library
# does not export, so it is built only against the static core.
if(NOT BUILD_SHARED_LIBS)
    target_sources(neograph_tests PRIVATE test_run_context_runtime_registry.cpp)
    if(NEOGRAPH_BUILD_SQLITE)
        target_sources(neograph_tests PRIVATE test_tool_effect_not_started.cpp)
    endif()
endif()

# A program that links neograph::core alone must not load libcurl (only neograph::llm links the
# SchemaProvider transport). Reads /proc/self/maps, so Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(neograph_core_footprint_probe core_footprint_probe.cpp)
    target_link_libraries(neograph_core_footprint_probe PRIVATE neograph::core)
    add_test(NAME core_links_no_libcurl COMMAND neograph_core_footprint_probe)
endif()

# Keep the core and Program test targets buildable in the minimal dependency
# configuration.  The corresponding source files are already compile-gated
# where a component-specific API is used; a test target must not manufacture a
# link dependency on an optional library that was intentionally disabled.
foreach(_neograph_test_component IN ITEMS llm async mcp mcp_server harness mcp_http_server a2a acp util postgres)
    if(TARGET neograph::${_neograph_test_component})
        target_link_libraries(neograph_tests PRIVATE neograph::${_neograph_test_component})
    endif()
endforeach()
if(TARGET httplib)
    target_link_libraries(neograph_tests PRIVATE httplib)
endif()
if(TARGET cppdotenv)
    target_link_libraries(neograph_tests PRIVATE cppdotenv)
endif()
if(TARGET OpenSSL::SSL)
    target_link_libraries(neograph_tests PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_OPENSSL)
endif()

if(NEOGRAPH_BUILD_MCP_CLIENT)
    target_link_libraries(neograph_tests PRIVATE neograph::mcp)
endif()

if(NEOGRAPH_BUILD_MCP_SERVER)
    target_link_libraries(neograph_tests PRIVATE neograph::mcp_server)
endif()

if(TARGET neograph_harness)
    target_link_libraries(neograph_tests PRIVATE neograph::harness)
    # test_a2a_client.cpp runs its Harness adapter tests when this is set.
    target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_TESTS_HAVE_HARNESS)
endif()

if(NEOGRAPH_BUILD_MCP_HTTP_SERVER)
    target_link_libraries(neograph_tests PRIVATE neograph::mcp_http_server)
endif()

if(NEOGRAPH_BUILD_A2A)
    target_link_libraries(neograph_tests PRIVATE neograph::a2a)
endif()

if(NEOGRAPH_BUILD_ACP)
    target_link_libraries(neograph_tests PRIVATE neograph::acp)
endif()

if(NEOGRAPH_BUILD_UTIL)
    target_link_libraries(neograph_tests PRIVATE neograph::util)
endif()

if(NEOGRAPH_BUILD_POSTGRES)
    # The test TU pokes libpq directly (PQconnectdb + pg_terminate_backend
    # sibling path in RetriesAfterBrokenConnection), so it needs the
    # libpq include / link in addition to neograph::postgres.
    target_link_libraries(neograph_tests PRIVATE neograph::postgres PostgreSQL::PostgreSQL)
endif()

if(NEOGRAPH_BUILD_SQLITE)
    target_link_libraries(neograph_tests PRIVATE neograph::sqlite SQLite::SQLite3)
    if(TARGET neograph_mcp_sqlite)
        target_link_libraries(neograph_tests PRIVATE neograph::mcp_sqlite neograph::sqlite_v3 SQLite::SQLite3)
    endif()
endif()

include(GoogleTest)

# gtest_discover_tests lists each test binary's tests after it is built and
# gives up after 5 s by default. On a loaded CI runner (seen on the Windows
# Visual Studio lane) listing a large binary can take longer, which fails the
# build, so every test binary is discovered through this wrapper with a 120 s
# limit. Extra arguments are passed through unchanged, except LABELS.
#
# gtest_discover_tests writes the properties it is given as one flat list into a file that CTest reads, and
# set_tests_properties reads that list as key and value pairs. A LABELS value with several labels ("a;b") therefore
# lost its separator: only the first label was a label, the next word became a key without a value, and every pair
# after it shifted (a TIMEOUT written after the labels was lost). So LABELS is not given to the discovery. Its value
# (the one argument after LABELS in PROPERTIES, which may be a list such as "core;json") is set after the discovery,
# on the tests it lists, by a small file that CTest reads after the discovered tests. Each discovery has its own list
# variable and its own file, because one target can be discovered more than once (a TEST_FILTER pair, the second
# discovery of a binary). Every other argument is passed through as written.
option(NEOGRAPH_CTEST_BINARY_MODE
       "Register CTest entries per test binary/filter instead of per-case gtest_discover_tests"
       OFF)

function(neograph_discover_tests target)
    if(NEOGRAPH_CTEST_BINARY_MODE)
        set(_ng_test_prefix "")
        set(_ng_test_filter "")
        set(_ng_in_properties FALSE)
        set(_ng_has_resource_lock FALSE)
        set(_ng_has_timeout FALSE)
        set(_ng_timeout "")
        set(_ng_prop_n 0)
        set(_ng_envs "")
        set(_ng_i 1)
        while(_ng_i LESS ARGC)
            set(_ng_arg "${ARGV${_ng_i}}")
            if(_ng_arg STREQUAL "PROPERTIES")
                set(_ng_in_properties TRUE)
            elseif(_ng_arg STREQUAL "TEST_PREFIX")
                set(_ng_in_properties FALSE)
                math(EXPR _ng_i "${_ng_i} + 1")
                if(_ng_i GREATER_EQUAL ARGC)
                    message(FATAL_ERROR "neograph_discover_tests(${target}): TEST_PREFIX has no value")
                endif()
                set(_ng_test_prefix "${ARGV${_ng_i}}")
            elseif(_ng_arg STREQUAL "TEST_FILTER")
                set(_ng_in_properties FALSE)
                math(EXPR _ng_i "${_ng_i} + 1")
                if(_ng_i GREATER_EQUAL ARGC)
                    message(FATAL_ERROR "neograph_discover_tests(${target}): TEST_FILTER has no value")
                endif()
                set(_ng_test_filter "${ARGV${_ng_i}}")
            elseif(_ng_in_properties)
                set(_ng_prop_key "${_ng_arg}")
                math(EXPR _ng_i "${_ng_i} + 1")
                if(_ng_i GREATER_EQUAL ARGC)
                    message(FATAL_ERROR "neograph_discover_tests(${target}): ${_ng_prop_key} has no value")
                endif()
                set(_ng_prop_val "${ARGV${_ng_i}}")
                if(_ng_prop_key STREQUAL "TIMEOUT")
                    set(_ng_timeout "${_ng_prop_val}")
                    set(_ng_has_timeout TRUE)
                elseif(_ng_prop_key STREQUAL "ENVIRONMENT")
                    list(APPEND _ng_envs "${_ng_prop_val}")
                else()
                    if(_ng_prop_key STREQUAL "RESOURCE_LOCK")
                        set(_ng_has_resource_lock TRUE)
                    endif()
                    set(_ng_prop_key_${_ng_prop_n} "${_ng_prop_key}")
                    set(_ng_prop_val_${_ng_prop_n} "${_ng_prop_val}")
                    math(EXPR _ng_prop_n "${_ng_prop_n} + 1")
                endif()
            else()
                message(FATAL_ERROR "neograph_discover_tests(${target}): unsupported argument '${_ng_arg}' in binary mode")
            endif()
            math(EXPR _ng_i "${_ng_i} + 1")
        endwhile()

        set(_ng_shard_count 1)
        if((target STREQUAL "neograph_tests"
                OR target STREQUAL "neograph_program_tests"
                OR target STREQUAL "neograph_canonical_json_differential_tests"
                OR target STREQUAL "neograph_program_resume_model_tests"
                OR target STREQUAL "neograph_join_model_tests"
                OR target STREQUAL "neograph_resume_model_tests"
                OR target STREQUAL "neograph_graph_soundness_tests")
            AND "${_ng_test_prefix}" STREQUAL ""
            AND NOT _ng_has_resource_lock)
            set(_ng_shard_count 4)
            # A sharded program must not pass the sharding variables on to a copy of itself that
            # a crash or restart test starts with its own --gtest_filter.
            get_property(_ng_shard_isolated TARGET ${target} PROPERTY NEOGRAPH_SHARD_ENV_ISOLATION)
            if(NOT _ng_shard_isolated)
                target_sources(${target} PRIVATE
                    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/gtest_shard_env_isolation.cpp)
                set_property(TARGET ${target} PROPERTY NEOGRAPH_SHARD_ENV_ISOLATION TRUE)
            endif()
        endif()

        set(_ng_base_name "${_ng_test_prefix}${target}")
        string(MAKE_C_IDENTIFIER "${_ng_base_name}" _ng_call_key)
        get_property(_ng_call_idx GLOBAL PROPERTY "_NEOGRAPH_CTEST_CALL_${_ng_call_key}")
        if(NOT _ng_call_idx)
            set(_ng_call_idx 1)
        else()
            math(EXPR _ng_call_idx "${_ng_call_idx} + 1")
        endif()
        set_property(GLOBAL PROPERTY "_NEOGRAPH_CTEST_CALL_${_ng_call_key}" ${_ng_call_idx})
        set(_ng_stem "${_ng_base_name}")
        if(_ng_call_idx GREATER 1)
            set(_ng_stem "${_ng_base_name}.${_ng_call_idx}")
        endif()

        set(_ng_cmd $<TARGET_FILE:${target}>)
        if(NOT "${_ng_test_filter}" STREQUAL "")
            list(APPEND _ng_cmd "--gtest_filter=${_ng_test_filter}")
        endif()

        math(EXPR _ng_last_shard "${_ng_shard_count} - 1")
        foreach(_ng_shard_idx RANGE 0 ${_ng_last_shard})
            if(_ng_shard_count GREATER 1)
                math(EXPR _ng_shard_num "${_ng_shard_idx} + 1")
                set(_ng_test_name "${_ng_stem}.shard${_ng_shard_num}")
            else()
                set(_ng_test_name "${_ng_stem}")
            endif()
            add_test(NAME "${_ng_test_name}" COMMAND ${_ng_cmd})
            if(_ng_has_timeout)
                math(EXPR _ng_scaled_timeout "${_ng_timeout} * 2")
                if(_ng_scaled_timeout LESS 600)
                    set(_ng_effective_timeout 600)
                else()
                    set(_ng_effective_timeout "${_ng_scaled_timeout}")
                endif()
                set_tests_properties("${_ng_test_name}" PROPERTIES TIMEOUT "${_ng_effective_timeout}")
            endif()
            if(_ng_prop_n GREATER 0)
                math(EXPR _ng_prop_last "${_ng_prop_n} - 1")
                foreach(_ng_p RANGE 0 ${_ng_prop_last})
                    set_property(TEST "${_ng_test_name}" PROPERTY
                        "${_ng_prop_key_${_ng_p}}" "${_ng_prop_val_${_ng_p}}")
                endforeach()
            endif()
            foreach(_ng_env_item IN LISTS _ng_envs)
                set_property(TEST "${_ng_test_name}" APPEND PROPERTY
                    ENVIRONMENT "${_ng_env_item}")
            endforeach()
            if(_ng_shard_count GREATER 1)
                set_property(TEST "${_ng_test_name}" APPEND PROPERTY
                    ENVIRONMENT "GTEST_TOTAL_SHARDS=${_ng_shard_count}" "GTEST_SHARD_INDEX=${_ng_shard_idx}")
            endif()
        endforeach()
        return()
    endif()
    set(_ng_args "")
    set(_ng_labels "")
    set(_ng_has_labels FALSE)
    set(_ng_in_properties FALSE)
    set(_ng_i 1)
    while(_ng_i LESS ARGC)
        set(_ng_arg "${ARGV${_ng_i}}")
        if("${_ng_arg}" STREQUAL "PROPERTIES")
            set(_ng_in_properties TRUE)
            list(APPEND _ng_args "${_ng_arg}")
        elseif(_ng_in_properties AND "${_ng_arg}" STREQUAL "LABELS")
            math(EXPR _ng_i "${_ng_i} + 1")
            if(_ng_i GREATER_EQUAL ARGC)
                message(FATAL_ERROR "neograph_discover_tests(${target}): LABELS has no value")
            endif()
            set(_ng_labels "${ARGV${_ng_i}}")
            set(_ng_has_labels TRUE)
        else()
            list(APPEND _ng_args "${_ng_arg}")
        endif()
        math(EXPR _ng_i "${_ng_i} + 1")
    endwhile()

    if(NOT _ng_has_labels)
        gtest_discover_tests(${target} DISCOVERY_TIMEOUT 120 ${ARGN})
        return()
    endif()
    list(FIND _ng_args TEST_LIST _ng_has_list)
    if(NOT _ng_has_list EQUAL -1)
        message(FATAL_ERROR "neograph_discover_tests(${target}): TEST_LIST cannot be combined with LABELS")
    endif()

    # PROPERTIES with nothing after it is dropped.
    list(LENGTH _ng_args _ng_n)
    if(_ng_n GREATER 0)
        math(EXPR _ng_last "${_ng_n} - 1")
        list(GET _ng_args ${_ng_last} _ng_tail)
        if(_ng_tail STREQUAL "PROPERTIES")
            list(REMOVE_AT _ng_args ${_ng_last})
        endif()
    endif()

    get_property(_ng_seq GLOBAL PROPERTY NEOGRAPH_TEST_LABELS_SEQ)
    if(NOT _ng_seq)
        set(_ng_seq 0)
    endif()
    math(EXPR _ng_seq "${_ng_seq} + 1")
    set_property(GLOBAL PROPERTY NEOGRAPH_TEST_LABELS_SEQ ${_ng_seq})
    set(_ng_list "neograph_discovered_${target}_${_ng_seq}")
    set(_ng_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_labels_${_ng_seq}.cmake")

    gtest_discover_tests(${target} DISCOVERY_TIMEOUT 120 TEST_LIST ${_ng_list} ${_ng_args})

    file(WRITE "${_ng_file}"
        "if(${_ng_list})\n"
        "  set_tests_properties(\${${_ng_list}} PROPERTIES LABELS \"${_ng_labels}\")\n"
        "endif()\n")
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${_ng_file}")
endfunction()

# A suite instantiated over tests/fixtures/checkpoint_backends.h also runs on
# PostgreSQL when it is built. Those cases drop the shared checkpoint tables,
# so they hold the postgres_test_db lock; the other cases stay parallel. The
# lock comes first: gtest_discover_tests flattens a list-valued property.
function(neograph_discover_backend_tests target labels)
    if(TARGET neograph_postgres)
        target_link_libraries(${target} PRIVATE neograph::postgres)
        target_compile_definitions(${target} PRIVATE NEOGRAPH_TESTS_HAVE_POSTGRES)
        neograph_discover_tests(${target} TEST_FILTER "*/Postgres*"
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "${labels};postgres")
        neograph_discover_tests(${target} TEST_FILTER "-*/Postgres*"
            PROPERTIES LABELS "${labels}")
    else()
        neograph_discover_tests(${target} PROPERTIES LABELS "${labels}")
    endif()
endfunction()

# A test program that counts allocations or makes them fail links tests/allocation_family.cpp, which replaces the whole
# family of global allocation and release functions (see that file). Only the programs that call this function get it:
# a replaced allocation function in every test program would change what the other programs' sanitizer runs see.
function(neograph_use_allocation_family target)
    target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/allocation_family.cpp)
endfunction()

if(TARGET neograph_mcp_hook_rpc_tests)
    neograph_discover_tests(neograph_mcp_hook_rpc_tests)
endif()
if(TARGET neograph_neomcp_wiring_tests)
    neograph_discover_tests(neograph_neomcp_wiring_tests PROPERTIES LABELS "mcp")
endif()

# Keep durable runtime-contract verification independent from optional provider
# transports so canonical identity tests remain runnable in minimal Core builds.
add_executable(neograph_runtime_context_tests
    test_runtime_context.cpp
    test_context_transform.cpp
    test_context_stability.cpp
)
# The stability tests check the stored values against the schemas under schemas/.
set_source_files_properties(test_context_stability.cpp PROPERTIES
    COMPILE_DEFINITIONS NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(neograph_runtime_context_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_runtime_context_tests)

# A blocking bridge whose coroutine is destroyed without completing (an initiation that throws, an operation that
# drops its handler). A bridge that waited for the completion would never return, so these tests have a bound of
# their own: each takes milliseconds, and the bound ends one that hangs.
add_executable(neograph_run_sync_initiation_tests test_run_sync_initiation.cpp)
target_link_libraries(neograph_run_sync_initiation_tests PRIVATE neograph::core GTest::gtest_main)
neograph_discover_tests(neograph_run_sync_initiation_tests PROPERTIES TIMEOUT 30 LABELS "core;async")

# Hook planning is Core-only and intentionally does not depend on providers,
# model tool calls, or optional transport libraries.
add_executable(neograph_hook_tests
    test_hook.cpp
    test_checkpoint_hook.cpp
)
target_link_libraries(neograph_hook_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_hook_tests)

add_executable(neograph_hook_rpc_tests
    test_hook_rpc.cpp
)
target_link_libraries(neograph_hook_rpc_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_hook_rpc_tests)

add_executable(neograph_context_store_tests
    test_context_store.cpp
)
target_link_libraries(neograph_context_store_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_context_store_tests)

# The allocations of a step on the in-memory store, counted through the replaced global allocation functions: the
# executable replaces them, so it holds no other tests.
add_executable(neograph_step_hot_path_tests
    test_step_hot_path.cpp
)
target_link_libraries(neograph_step_hot_path_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_step_hot_path_tests PROPERTIES LABELS "core;checkpoint")

# The canonical JSON writer, the owned copy and the strict parsers against a copy of them as they were
# (canonical_json_oracle.h), over the JSON texts of this folder and seeded generated values. The corpus is read
# from the source folder named at configure time.
# The longest of them take about 30 s in a release build; a sanitizer or debug build gets the longest budget
# this folder states.
add_executable(neograph_canonical_json_differential_tests
    test_canonical_json_differential.cpp
    test_canonical_json_utf8_bounded.cpp
)
target_compile_definitions(neograph_canonical_json_differential_tests PRIVATE
    NEOGRAPH_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(neograph_canonical_json_differential_tests PRIVATE
    neograph::core
    yyjson
    GTest::gtest_main
)
neograph_discover_tests(neograph_canonical_json_differential_tests PROPERTIES LABELS "core;json;exhaustive" TIMEOUT 600)

# The same comparison over every byte sequence of one to three bytes and the four-byte ones of the continuation
# boundaries, split over 1024 tests of under a minute each in a release build: several CPU hours in all, so it is
# built only when asked for (the default suite runs a bounded enumeration).
if(NEOGRAPH_BUILD_UTF8_ENUMERATION_TESTS)
    add_executable(neograph_canonical_json_utf8_tests
        test_canonical_json_utf8_enumeration.cpp
    )
    target_link_libraries(neograph_canonical_json_utf8_tests PRIVATE
        neograph::core
        yyjson
        GTest::gtest_main
    )
    neograph_discover_tests(neograph_canonical_json_utf8_tests
        PROPERTIES LABELS "core;json;utf8-enumeration" TIMEOUT 600)
endif()

# The work of the same functions, with allocations counted through the replaced global allocation functions: the
# executable replaces them, so it holds no other tests.
add_executable(neograph_canonical_json_work_tests
    test_canonical_json_work.cpp
)
target_link_libraries(neograph_canonical_json_work_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_canonical_json_work_tests PROPERTIES LABELS "core;json")

if(NEOGRAPH_BUILD_SQLITE)
    # Keep runtime-store migration and outcome lifecycle tests independently
    # buildable on Windows; unrelated checkpoint fixtures include POSIX-only
    # test helpers in some developer configurations.
    add_executable(neograph_sqlite_runtime_store_tests
        test_sqlite_runtime_stores.cpp
    )
    target_link_libraries(neograph_sqlite_runtime_store_tests PRIVATE
        neograph::core
        neograph::sqlite
        SQLite::SQLite3
        GTest::gtest_main
    )
    neograph_discover_tests(neograph_sqlite_runtime_store_tests)
    if(TARGET neograph::llm)
        target_link_libraries(neograph_sqlite_runtime_store_tests PRIVATE neograph::llm)
        target_compile_definitions(neograph_sqlite_runtime_store_tests PRIVATE NEOGRAPH_SQLITE_TOOL_TESTS_HAVE_LLM)
        target_compile_definitions(neograph_tests PRIVATE NEOGRAPH_SQLITE_TOOL_TESTS_HAVE_LLM)
    endif()
endif()

if(NEOGRAPH_BUILD_SQLITE AND NOT WIN32)
    # A store that a child made by fork inherited from its parent (fork_child.h). Each test takes milliseconds; a child
    # that hangs is ended with its test by the bound below. The label lets a sanitizer leg select these tests.
    add_executable(neograph_store_fork_tests test_store_in_forked_child.cpp)
    target_compile_definitions(neograph_store_fork_tests PRIVATE NEOGRAPH_TESTING)
    target_link_libraries(neograph_store_fork_tests PRIVATE
        neograph::core
        neograph::sqlite
        SQLite::SQLite3
        GTest::gtest_main
    )
    if(TARGET neograph_program_sqlite)
        target_compile_definitions(neograph_store_fork_tests PRIVATE NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE)
        target_link_libraries(neograph_store_fork_tests PRIVATE neograph::program neograph::program_sqlite neograph::sqlite_v3)
        if(TARGET neograph::llm)
            target_link_libraries(neograph_store_fork_tests PRIVATE neograph::llm)
        else()
            # Fixtures construct sp::runtime::Client, whose constructor neograph::llm normally brings in.
            target_link_libraries(neograph_store_fork_tests PRIVATE SchemaProvider::transport)
        endif()
    endif()
    if(TARGET neograph_mcp_sqlite)
        target_compile_definitions(neograph_store_fork_tests PRIVATE NEOGRAPH_STORE_FORK_TESTS_HAVE_HARNESS)
        target_link_libraries(neograph_store_fork_tests PRIVATE neograph::mcp_sqlite)
    endif()
    if(TARGET neograph_program_postgres)
        target_include_directories(neograph_store_fork_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${CMAKE_BINARY_DIR}/generated)
        target_compile_definitions(neograph_store_fork_tests PRIVATE
            NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_POSTGRES)
        target_link_libraries(neograph_store_fork_tests PRIVATE
            neograph::program neograph::program_postgres PostgreSQL::PostgreSQL)
    endif()
    if(TARGET neograph_postgres)
        # The PostgreSQL checkpoint and Program stores' cases drop shared tables: they hold the database's lock.
        target_compile_definitions(neograph_store_fork_tests PRIVATE NEOGRAPH_STORE_FORK_TESTS_HAVE_POSTGRES)
        target_link_libraries(neograph_store_fork_tests PRIVATE neograph::postgres)
    endif()
    if(TARGET neograph_postgres OR TARGET neograph_program_postgres)
        set(_neograph_pg_fork_filter
            "PostgresCheckpointStoreInForkedChild.*:PostgreSQLProgramStoreInForkedChild.*:PostgreSQLProgramTransitionStoreInForkedChild.*")
        neograph_discover_tests(neograph_store_fork_tests TEST_FILTER "${_neograph_pg_fork_filter}"
            PROPERTIES TIMEOUT 30 RESOURCE_LOCK postgres_test_db LABELS "postgres;fork")
        neograph_discover_tests(neograph_store_fork_tests TEST_FILTER "-${_neograph_pg_fork_filter}"
            PROPERTIES TIMEOUT 30 LABELS "sqlite;fork")
    else()
        neograph_discover_tests(neograph_store_fork_tests PROPERTIES TIMEOUT 30 LABELS "sqlite;fork")
    endif()
endif()

if(NOT WIN32)
    # The pools and threads that the library keeps for the whole process, in a child made by fork (fork_child.h). A
    # child that hangs is ended with its test by the bound below.
    add_executable(neograph_pool_fork_tests test_process_pools_in_forked_child.cpp)
    target_link_libraries(neograph_pool_fork_tests PRIVATE neograph::core GTest::gtest_main)
    if(TARGET neograph_postgres)
        # The connection pool's case ends a session of the test database: it holds the database's lock.
        target_compile_definitions(neograph_pool_fork_tests PRIVATE NEOGRAPH_POOL_FORK_TESTS_HAVE_POSTGRES)
        target_link_libraries(neograph_pool_fork_tests PRIVATE neograph::postgres PostgreSQL::PostgreSQL)
        neograph_discover_tests(neograph_pool_fork_tests TEST_FILTER "PostgresConnectionPoolInForkedChild.*"
            PROPERTIES TIMEOUT 30 RESOURCE_LOCK postgres_test_db LABELS "postgres;fork")
        neograph_discover_tests(neograph_pool_fork_tests TEST_FILTER "-PostgresConnectionPoolInForkedChild.*"
            PROPERTIES TIMEOUT 30 LABELS "core;fork")
    else()
        neograph_discover_tests(neograph_pool_fork_tests PROPERTIES TIMEOUT 30 LABELS "core;fork")
    endif()
endif()

if(NEOGRAPH_BUILD_SQLITE)
    # Data written by a released version still opens, reads and resumes with
    # the current stores (#609). Each test copies the committed file first.
    add_executable(neograph_released_data_compat_tests test_released_data_compat.cpp)
    target_compile_definitions(neograph_released_data_compat_tests PRIVATE
        NEOGRAPH_RELEASED_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released")
    target_link_libraries(neograph_released_data_compat_tests PRIVATE
        neograph::core
        neograph::sqlite
        SQLite::SQLite3
        GTest::gtest_main
    )
    if(TARGET neograph_program AND TARGET neograph_program_sqlite)
        target_compile_definitions(neograph_released_data_compat_tests PRIVATE
            NEOGRAPH_RELEASED_COMPAT_HAVE_PROGRAM)
        target_include_directories(neograph_released_data_compat_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program)
        target_link_libraries(neograph_released_data_compat_tests PRIVATE
            neograph::program
            neograph::program_sqlite
            neograph::sqlite_v3
        )
    endif()
    neograph_discover_tests(neograph_released_data_compat_tests PROPERTIES LABELS "released-data;model-free")
endif()

add_executable(neograph_runtime_turn_tests
    test_runtime_turn_assembler.cpp
    test_controlled_provider.cpp
)
target_link_libraries(neograph_runtime_turn_tests PRIVATE
    neograph::core
    SchemaProvider::transport
    GTest::gtest_main
)
if(TARGET neograph::llm)
    # llm::Agent runs the same tool loop outside a graph (#444).
    target_link_libraries(neograph_runtime_turn_tests PRIVATE neograph::llm)
    target_compile_definitions(neograph_runtime_turn_tests PRIVATE NEOGRAPH_RUNTIME_TURN_TESTS_HAVE_LLM)
endif()
neograph_discover_tests(neograph_runtime_turn_tests)

if(TARGET neograph::llm)
    # Live end-to-end checks with real provider keys. Built so that they compile with every change, run only by
    # scripts/live_e2e.py (tests/live/README.md), never by CTest.
    add_executable(neograph_live_e2e_tests live_e2e_test.cpp)
    target_link_libraries(neograph_live_e2e_tests PRIVATE neograph::llm GTest::gtest_main)
endif()

# Keep the live safe-point boundary independently runnable from optional
# backend tests in the aggregate Core binary.
add_executable(neograph_graph_safe_point_tests
    test_graph_safe_point.cpp
)
target_link_libraries(neograph_graph_safe_point_tests PRIVATE
    neograph::core
    GTest::gtest_main
)
neograph_discover_tests(neograph_graph_safe_point_tests)

# The fail-closed cross-repository compatibility check runs when its metadata files are
# present; a clean checkout does not depend on them.
set(NEOGRAPH_COMPATIBILITY_METADATA
    ${PROJECT_SOURCE_DIR}/spec/cross-repository-compatibility-v1.json)
set(NEOGRAPH_COMPATIBILITY_SCHEMA
    ${PROJECT_SOURCE_DIR}/spec/cross-repository-compatibility-v1.schema.json)
if(EXISTS "${NEOGRAPH_COMPATIBILITY_METADATA}" AND EXISTS "${NEOGRAPH_COMPATIBILITY_SCHEMA}")
    add_test(NAME CrossRepositoryCompatibility.Metadata
        COMMAND Python3::Interpreter
            ${PROJECT_SOURCE_DIR}/scripts/check_cross_repository_compatibility.py
            --metadata ${NEOGRAPH_COMPATIBILITY_METADATA}
            --schema ${NEOGRAPH_COMPATIBILITY_SCHEMA})
    set_tests_properties(CrossRepositoryCompatibility.Metadata
        PROPERTIES LABELS "compatibility;metadata")
endif()

# Q7 uses a frozen-storage audit rather than a claim inferred from source
# availability. Keep its Python contract runnable in minimal configurations.
add_test(NAME QuickJS.LegacyDrainAudit
    COMMAND Python3::Interpreter
        ${PROJECT_SOURCE_DIR}/tests/test_legacy_drain_audit.py)
set_tests_properties(QuickJS.LegacyDrainAudit
    PROPERTIES LABELS "quickjs;migration;metadata")

# Public-text hygiene: scripts/check_public_text.py keeps internal trivia (names of earlier
# projects, private links, narrated decisions and reviews, home paths, addresses, secrets) out of
# the public text. The tree scan covers the documents too: Markdown, docs/, README* and CHANGELOG*.
add_test(NAME public_text_guard
    COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/scripts/check_public_text.py
        --tree --scope all --root ${PROJECT_SOURCE_DIR})
add_test(NAME public_text_guard_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_public_text_guard.py)
set_tests_properties(public_text_guard public_text_guard_selftest
    PROPERTIES LABELS "hygiene" TIMEOUT 300)

# The benchmark A/B gate runner, the script that checks the absolute limits, and their data file
# (benchmarks/ci_ab_gates.json) against stand-in benchmarks.
add_test(NAME ci_ab_gates_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_ci_ab_gates.py)
set_tests_properties(ci_ab_gates_selftest PROPERTIES LABELS "hygiene" TIMEOUT 120)

# The cross-framework benchmark tooling: the cell-validity rule of benchmarks/compare, the driver's handling of a
# failed cell, and the generator (scripts/render_bench_report.py) that renders every table and chart of
# benchmarks/README.md from a checked-in record. bench_report_current fails when a rendered document or chart no
# longer matches the record that benchmarks/records/CURRENT (and CURRENT_DR_COMPARE) names.
add_test(NAME bench_compare_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_bench_compare.py)
add_test(NAME bench_report_current
    COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/scripts/render_bench_report.py --check
        --docs benchmarks/README benchmarks/concurrent/CONCURRENT benchmarks/dr_compare/README)
set_tests_properties(bench_compare_selftest bench_report_current PROPERTIES LABELS "hygiene" TIMEOUT 120)

# Engine code waits on async::HostTimer (src/core/host_timer.h), never on a raw Asio timer: a HostLoop cannot see Asio's
# timer queue, so a timer that it was not told about never fires on a WebAssembly host (#567). The scan covers src/ and
# include/; scripts/host_timer_allowlist.txt lists the code that never runs on a host loop, each with its reason.
add_test(NAME host_timer_guard
    COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/scripts/check_host_timers.py --root ${PROJECT_SOURCE_DIR})
add_test(NAME host_timer_guard_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_host_timer_guard.py)
set_tests_properties(host_timer_guard host_timer_guard_selftest PROPERTIES LABELS "hygiene" TIMEOUT 120)

add_test(NAME vendored_zstd_offline
    COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/cmake/verify_vendored_zstd.py)
add_test(NAME vendored_zstd_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_verify_vendored_zstd.py)
set_tests_properties(vendored_zstd_offline vendored_zstd_selftest
    PROPERTIES LABELS "hygiene;zstd" TIMEOUT 120)

if(NEOGRAPH_BUILD_SQLITE AND NOT NEOGRAPH_WASM_HOST)
    add_test(NAME sqlite_floor_selftest
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_sqlite_floor.py)
    set_tests_properties(sqlite_floor_selftest
        PROPERTIES LABELS "hygiene;sqlite" TIMEOUT 120)
endif()

add_test(NAME wasm_size_gate_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_wasm_size_gate.py)
set_tests_properties(wasm_size_gate_selftest
    PROPERTIES LABELS "hygiene;wasm" TIMEOUT 120)

if(NOT WIN32)
    add_test(NAME macos_wheel_openssl_selftest
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_macos_wheel_openssl.py)
    set_tests_properties(macos_wheel_openssl_selftest
        PROPERTIES LABELS "hygiene;wheel" TIMEOUT 120)
endif()

add_test(NAME older_binary_compat_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_older_binary_compatibility.py)
set_tests_properties(older_binary_compat_selftest
    PROPERTIES LABELS "hygiene" TIMEOUT 120)

add_test(NAME ci_relevance_selftest
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_ci_relevance.py)
set_tests_properties(ci_relevance_selftest
    PROPERTIES LABELS "hygiene" TIMEOUT 120)

if(TARGET neograph_program_tests)
    if(NEOGRAPH_BUILD_POSTGRES)
        # Keep the Program PostgreSQL store integration cases off the shared
        # checkpoint fixture while other test cases remain parallelizable.
        set(NEOGRAPH_PROGRAM_PG_LOCKED_TESTS
            "*Postgre*:*JavaScriptPendingSpawnBeforeChildCreationPersistence.*:*TaskGraphExpansionCompileReservationRecovery.*:ProgramRuntimeTest.TypedAwaitRetainsPausedChildWhenParentPausePublicationThrows:ProgramRuntimeTest.TransientStepCheckpointWriteFailureLeavesRunRecoverable:ProgramRuntimeTest.TransientRunningProgressPublicationFailureLeavesRunRecoverable:ProgramRuntimeTest.TransientChildInitialAndPausePublicationFailuresLeaveHierarchyRecoverable:ProgramRuntimeTest.AmbiguousParentCrashRecoveryTakeoverAndDurableBackends:ProgramRuntimeTest.ChildLeftToTheEnderOfAParentWhoseEndIsBlockedStaysPaused:ProgramRuntimeTest.AnEndRefusedForALimitEmitsTheLifecycleHooksOfAnOrdinaryEndOfItsStatus:ProgramRuntimeTest.StartAndChildSpawnMakeOneProgramStorePairEach:ProgramRuntimeTest.RefusesAtBarriersCheckpointStoreAndAcceptsPerStep:ProgramSynthesisGateway.AsyncSemanticValidatorAcceptsRefusesChecksIdentitiesAndRefusesSyncEntryPoints:TaskGraphExpansionPause.ExpandTaskGraphRetainsPausedChildWhenParentPausePublicationFails:TaskGraphExpansionPause.ExpandTaskGraphRetainsPausedChildWhenActiveTaskFragmentUpdateFails:TaskGraphExpansionPause.ExpandTaskGraphRetainsPausedChildWhenParentPauseCheckpointFenceConflicts:TaskGraphExpansionPause.ExpansionTransientCompareUpdateAndChildCheckpointLeaveRunRecoverable:ProgramTransitionStoreTest.LineageLedgerWithZeroClaimReadsNoRelationHead:ProgramTransitionStoreTest.SelfParentRelationInFinalPublicationIsRefused:ProgramRuntimeExecutorTest.AViewWithoutAPolicyRefusesToWaitForAStoreInsideAHostTurn:ProgramRuntimeExecutorTest.ACoreResultIsReadFromAnExhaustedCheckpointPoolWithoutHoldingTheExecutor:ProgramRuntimeExecutorTest.ATerminalCheckpointIsSavedToAnExhaustedCheckpointPoolWithoutHoldingTheExecutor")
        neograph_discover_tests(neograph_program_tests
            TEST_FILTER "${NEOGRAPH_PROGRAM_PG_LOCKED_TESTS}"
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "postgres")
        neograph_discover_tests(neograph_program_tests
            TEST_FILTER "-${NEOGRAPH_PROGRAM_PG_LOCKED_TESTS}")
    else()
        neograph_discover_tests(neograph_program_tests)
    endif()
endif()
if(TARGET neograph_harness_program_store_tests)
    neograph_discover_tests(neograph_harness_program_store_tests)
endif()
if(TARGET neograph_a2a_agent_card_candidate_tests)
    neograph_discover_tests(neograph_a2a_agent_card_candidate_tests)
endif()
if(TARGET neograph_a2a_http_limits_tests)
    neograph_discover_tests(neograph_a2a_http_limits_tests)
endif()
if(TARGET neograph_acp_tests)
    neograph_discover_tests(neograph_acp_tests)
endif()
if(TARGET neograph_acp_http_server_tests)
    neograph_discover_tests(neograph_acp_http_server_tests)
endif()
if(TARGET neograph_quickjs_tests)
    neograph_discover_tests(neograph_quickjs_tests)
endif()
if(TARGET neograph_quickjs)
    add_test(NAME QuickJS.MsvcPortSource
        COMMAND ${CMAKE_COMMAND}
            -DNEOGRAPH_SOURCE_DIR=${PROJECT_SOURCE_DIR}
            -DNEOGRAPH_BINARY_DIR=${PROJECT_BINARY_DIR}
            -P ${PROJECT_SOURCE_DIR}/tests/verify_quickjs_msvc_port.cmake)
    set_tests_properties(QuickJS.MsvcPortSource PROPERTIES LABELS "quickjs;portability")
endif()


if(TARGET neograph_quickjs_c_smoke)
    add_test(NAME QuickJS.CEmbeddingSmoke COMMAND neograph_quickjs_c_smoke)
    set_tests_properties(QuickJS.CEmbeddingSmoke PROPERTIES LABELS "quickjs;abi")
endif()
if(TARGET neograph_zstd_tests)
    neograph_discover_tests(neograph_zstd_tests PROPERTIES LABELS "zstd")
endif()
if(TARGET neograph_record_v3_dictionary_tests)
    neograph_discover_tests(neograph_record_v3_dictionary_tests PROPERTIES LABELS "zstd")
endif()
if(TARGET neograph_record_v3_codec_tests)
    neograph_discover_tests(neograph_record_v3_codec_tests PROPERTIES LABELS "zstd")
endif()
if(TARGET neograph_record_v3_dictionary_trainer_tests)
    neograph_discover_tests(neograph_record_v3_dictionary_trainer_tests PROPERTIES LABELS "zstd")
endif()
if(TARGET neograph_mcp_stdio_fd_fallback)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME MCPStdioFallback.ClosesHighDescriptors
            COMMAND neograph_mcp_stdio_fd_fallback ${Python3_EXECUTABLE})
        set_tests_properties(MCPStdioFallback.ClosesHighDescriptors PROPERTIES
            TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "mcp;isolation")
    endif()
endif()

if(NEOGRAPH_BUILD_POSTGRES)
    add_test(NAME PostgresCheckpointAbiTest.OldHeaderNewLibrary
        COMMAND neograph_postgres_old_header_abi)
    set_tests_properties(PostgresCheckpointAbiTest.OldHeaderNewLibrary
        PROPERTIES RESOURCE_LOCK postgres_test_db)
endif()

if(TARGET cookbook_program_chatbot AND NEOGRAPH_BUILD_SQLITE)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_executable(program_chat_policy_fixture fixtures/program_chat_policy.cpp)
        target_link_libraries(program_chat_policy_fixture PRIVATE neograph::core)
        add_test(NAME ProgramChatbot.SQLite
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/examples/cookbook/self_evolving_chatbot/test_program_chat.py
                $<TARGET_FILE:cookbook_program_chatbot>
                $<TARGET_FILE:program_chat_policy_fixture>)
        set_tests_properties(ProgramChatbot.SQLite PROPERTIES
            TIMEOUT 240 LABELS "program;example;integration"
            ENVIRONMENT "NEOGRAPH_CHAT_POSTGRES_URL=")
    endif()
endif()

if(TARGET neograph_harness_mcp)
    set(NEOGRAPH_HARNESS_CLI_TEST_TARGET neograph_harness_mcp)
elseif(TARGET example_harness_mcp_server)
    set(NEOGRAPH_HARNESS_CLI_TEST_TARGET example_harness_mcp_server)
endif()
if(NEOGRAPH_HARNESS_CLI_TEST_TARGET)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME HarnessCLI.CompileStartGet
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_harness_cli.py
                $<TARGET_FILE:${NEOGRAPH_HARNESS_CLI_TEST_TARGET}>)
        set_tests_properties(HarnessCLI.CompileStartGet PROPERTIES
            TIMEOUT 60 LABELS "program;cli;integration")
    endif()
endif()

# ThreadSanitizer ASLR notice: when CMAKE_CXX_FLAGS contains
# `-fsanitize=thread`, the test binaries can FATAL with
# "unexpected memory mapping" on Linux kernels with high
# mmap_rnd_bits (newer Ubuntu / RHEL defaults). Workaround is to
# invoke ctest itself through `setarch x86_64 -R` — the
# ADDR_NO_RANDOMIZE flag inherits through fork, so every test
# child also gets a low-randomization layout TSan understands:
#
#     setarch x86_64 -R ctest -E "BIG_|valgrind"
#
# CI's tsan-test job does this in its run-step. There is no clean
# CMake hook to inject the launcher into add_test commands
# generated by gtest_discover_tests, so we document the contract
# rather than try to hide it.
if(CMAKE_CXX_FLAGS MATCHES "fsanitize=thread")
    message(STATUS "TSan detected — invoke ctest through "
                   "`setarch x86_64 -R ctest ...` to avoid the "
                   "ASLR/`unexpected memory mapping` FATAL.")
endif()

if(NEOGRAPH_BUILD_POSTGRES)
    # PostgresCheckpointTest cases share one DB and call drop_schema in
    # SetUp/TearDown — running them in parallel collides on DDL. Mark
    # them with a RESOURCE_LOCK so ctest serializes only this group
    # while the other ~200 tests still run concurrently.
    # Channel-write and subgraph persistence cases use the same checkpoint
    # tables; the Postgres suite's drop_schema() must not race those fixtures.
    set(NEOGRAPH_PG_LOCKED_TESTS
        "PostgresCheckpointTest.*:ChannelWriteModeTest.OverwriteSurvivesReplayThroughPostgres:SubgraphPersistence.PostgreSQL*")
    neograph_discover_tests(neograph_tests
        TEST_FILTER "${NEOGRAPH_PG_LOCKED_TESTS}"
        PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "postgres"
    )
    neograph_discover_tests(neograph_tests
        TEST_FILTER "-${NEOGRAPH_PG_LOCKED_TESTS}"
    )
else()
    neograph_discover_tests(neograph_tests)
endif()

# History preservation and summary trust, including authentic native fixtures.
add_executable(neograph_history_compaction_tests test_history_compaction.cpp)
target_link_libraries(neograph_history_compaction_tests PRIVATE
    neograph::core SchemaProvider::transport GTest::gtest_main)
neograph_discover_tests(neograph_history_compaction_tests)

if(NEOGRAPH_BUILD_PROGRAM)
    add_executable(neograph_program_join_signal_tests test_program_join_signal.cpp)
    target_include_directories(neograph_program_join_signal_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_compile_features(neograph_program_join_signal_tests PRIVATE cxx_std_20)
    target_link_libraries(neograph_program_join_signal_tests PRIVATE neograph::core asio GTest::gtest_main)
    neograph_discover_tests(neograph_program_join_signal_tests)
endif()

# Negative-compile checks of the checked store publisher (tests/negative_compile). Each check is a pair of object
# targets built from one source: the "reject" target holds one offending line and must fail to compile, and its
# "twin" target holds the line the code should have, and must compile. A reject that failed for any other cause (a
# typo, a missing include) would be paired with a twin that fails the same way. The targets are left out of the
# default build; each test builds one of them with the project's own compile options, so one failing compile never
# stops the others. The builds share one build directory, so the tests hold one resource lock.
if(TARGET neograph_program_tests)
    set(_neograph_negative_libs neograph::program)
    if(TARGET neograph::llm)
        list(APPEND _neograph_negative_libs neograph::llm)
    else()
        list(APPEND _neograph_negative_libs SchemaProvider::transport)
    endif()

    # neograph_add_negative_compile(<name> <source> <reject definitions> <twin definitions>)
    function(neograph_add_negative_compile name source reject_definitions twin_definitions)
        foreach(_role IN ITEMS reject twin)
            set(_target neograph_negative_compile_${name}_${_role})
            add_library(${_target} OBJECT EXCLUDE_FROM_ALL ${source})
            target_include_directories(${_target} PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
            target_link_libraries(${_target} PRIVATE ${_neograph_negative_libs})
            target_compile_options(${_target} PRIVATE ${NEOGRAPH_ENUM_SWITCH_ERROR_OPTIONS})
            if(_role STREQUAL "reject")
                target_compile_definitions(${_target} PRIVATE ${reject_definitions})
            else()
                target_compile_definitions(${_target} PRIVATE ${twin_definitions})
            endif()
            add_test(NAME NegativeCompile.${name}.${_role}
                COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ${_target} --config $<CONFIG>)
            set_tests_properties(NegativeCompile.${name}.${_role} PROPERTIES
                RESOURCE_LOCK neograph_negative_compile TIMEOUT 600 LABELS "program;negative-compile")
            if(_role STREQUAL "reject")
                set_tests_properties(NegativeCompile.${name}.${_role} PROPERTIES WILL_FAIL TRUE)
            endif()
        endforeach()
    endfunction()

    set(_neograph_negative_dir ${CMAKE_CURRENT_SOURCE_DIR}/negative_compile)
    # A direct call of each publishing operation on the store a RunControl holds, and on the blocking handle.
    foreach(_case IN ITEMS 1 2 3 4 5)
        neograph_add_negative_compile(AsyncDirectCall${_case}
            ${_neograph_negative_dir}/publish_direct_async.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_DIRECT_CALL" "NEOGRAPH_CASE=${_case}")
        neograph_add_negative_compile(BlockingDirectCall${_case}
            ${_neograph_negative_dir}/publish_direct_blocking.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_DIRECT_CALL" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # Comparing two publish results with == and with !=.
    foreach(_case IN ITEMS 1 2)
        neograph_add_negative_compile(ResultComparison${_case}
            ${_neograph_negative_dir}/publish_result_comparison.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # A switch over the publish result that misses one value.
    neograph_add_negative_compile(ResultSwitch
        ${_neograph_negative_dir}/publish_result_switch.cpp
        "NEOGRAPH_NEGATIVE" "NEOGRAPH_TWIN")
    # A checked run of visible entries made from entries nobody checked: by its constructor, on the stack, and by placing
    # the entries in a scope of checked runs.
    foreach(_case IN ITEMS 1 2 3)
        neograph_add_negative_compile(CheckedRunForgery${_case}
            ${_neograph_negative_dir}/checked_run_forgery.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # Product-mode translation unit without NEOGRAPH_PROGRAM_TESTING exposes no memory_v3 write-plan observer.
    neograph_add_negative_compile(MemoryV3NoWritePlanObserver
        ${_neograph_negative_dir}/memory_v3_write_plan_observer.cpp
        "NEOGRAPH_NEGATIVE" "NEOGRAPH_TWIN")
    foreach(_role IN ITEMS reject twin)
        target_compile_options(neograph_negative_compile_MemoryV3NoWritePlanObserver_${_role} PRIVATE
            $<$<CXX_COMPILER_ID:MSVC>:/UNEOGRAPH_PROGRAM_TESTING>
            $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNEOGRAPH_PROGRAM_TESTING>)
    endforeach()
    # Product-mode translation unit: the codec's memo of typed command journal entries has no switch, no count of typed
    # builds and no statistics.
    foreach(_case IN ITEMS 1 2 3 4)
        neograph_add_negative_compile(DecodeMemoNoTestingSurface${_case}
            ${_neograph_negative_dir}/decode_memo_testing_surface.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
        foreach(_role IN ITEMS reject twin)
            target_compile_options(neograph_negative_compile_DecodeMemoNoTestingSurface${_case}_${_role} PRIVATE
                $<$<CXX_COMPILER_ID:MSVC>:/UNEOGRAPH_PROGRAM_TESTING>
                $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNEOGRAPH_PROGRAM_TESTING>)
        endforeach()
    endforeach()
    # Product-mode translation unit: the PostgreSQL store's test hooks have no first-batch statement seam.
    neograph_add_negative_compile(PostgresStoreNoFirstBatchSeam
        ${_neograph_negative_dir}/postgres_store_test_seam.cpp
        "NEOGRAPH_NEGATIVE" "NEOGRAPH_TWIN")
    foreach(_role IN ITEMS reject twin)
        target_compile_options(neograph_negative_compile_PostgresStoreNoFirstBatchSeam_${_role} PRIVATE
            $<$<CXX_COMPILER_ID:MSVC>:/UNEOGRAPH_PROGRAM_TESTING>
            $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNEOGRAPH_PROGRAM_TESTING>)
    endforeach()
    # Product-mode translation unit: the PostgreSQL store's test access has no hooks inside its reads; its counters stay.
    if(NEOGRAPH_BUILD_POSTGRES)
        neograph_add_negative_compile(PostgresStoreNoReadHooks
            ${_neograph_negative_dir}/postgres_store_read_hooks.cpp
            "NEOGRAPH_NEGATIVE" "NEOGRAPH_TWIN")
        foreach(_role IN ITEMS reject twin)
            target_compile_options(neograph_negative_compile_PostgresStoreNoReadHooks_${_role} PRIVATE
                $<$<CXX_COMPILER_ID:MSVC>:/UNEOGRAPH_PROGRAM_TESTING>
                $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNEOGRAPH_PROGRAM_TESTING>)
            target_link_libraries(neograph_negative_compile_PostgresStoreNoReadHooks_${_role} PRIVATE PostgreSQL::PostgreSQL)
        endforeach()
    endif()
    # Direct read, replay, and plan calls refuse bare V3LayoutSource references and temporary read scopes.
    foreach(_case IN ITEMS 1 2 3 4)
        neograph_add_negative_compile(MemoryV3UnscopedDirectAccess${_case}
            ${_neograph_negative_dir}/memory_v3_unscoped_direct_access.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # A vouched canonical text constructed from a string directly rather than through a typed mint function.
    foreach(_case IN ITEMS 1 2 3)
        neograph_add_negative_compile(VouchedTextForgery${_case}
            ${_neograph_negative_dir}/vouched_text_forgery.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # Exhaustive switch over each corruption-corpus reason enumeration without a default arm.
    foreach(_case IN ITEMS 1 2 3 4)
        neograph_add_negative_compile(SqliteV3CorpusEnumSwitch${_case}
            ${_neograph_negative_dir}/sqlite_v3_corpus_enum_switch.cpp
            "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
    endforeach()
    # PostgreSQL parameter descriptors constructed only via named factories and never from temporary std::string values.
    if(NEOGRAPH_BUILD_POSTGRES AND TARGET neograph::program_postgres)
        foreach(_case IN ITEMS 1 2 3 4 5 6 7 8 9 10 11)
            neograph_add_negative_compile(PgParamConstruction${_case}
                ${_neograph_negative_dir}/postgres_param_construction.cpp
                "NEOGRAPH_CASE=${_case};NEOGRAPH_NEGATIVE" "NEOGRAPH_CASE=${_case}")
            foreach(_role IN ITEMS reject twin)
                target_link_libraries(neograph_negative_compile_PgParamConstruction${_case}_${_role} PRIVATE
                    neograph::program_postgres PostgreSQL::PostgreSQL)
            endforeach()
        endforeach()
    endif()
endif()

if(TARGET neograph::llm AND TARGET httplib AND TARGET OpenSSL::SSL)
    add_executable(neograph_tool_result_grouping_tests test_tool_result_grouping.cpp)
    target_link_libraries(neograph_tool_result_grouping_tests PRIVATE
        neograph::core neograph::llm httplib OpenSSL::SSL OpenSSL::Crypto GTest::gtest_main)
    target_compile_definitions(neograph_tool_result_grouping_tests PRIVATE
        NEOGRAPH_TESTS_HAVE_OPENSSL)
    neograph_discover_tests(neograph_tool_result_grouping_tests)
endif()

if(TARGET neograph::llm)
    add_executable(neograph_example_support_tests
        test_example_utf8_prefix.cpp test_jarvis_provider_support.cpp)
    target_link_libraries(neograph_example_support_tests PRIVATE
        neograph::core neograph::llm GTest::gtest_main)
    neograph_discover_tests(neograph_example_support_tests)
endif()

if(TARGET neograph::llm)
    # The engine on a host's event loop (#535): async::HostLoop pumps the io_context from tasks the host runs, and a
    # SchemaProvider built over the SDK's host seam sends through the host's transport. A manual executor stands for
    # the host; no network. The loop's work runs on the test's thread, and the last tests hand it work from other
    # threads (#602).
    add_executable(neograph_host_loop_tests test_host_loop.cpp)
    target_link_libraries(neograph_host_loop_tests PRIVATE neograph::core neograph::llm GTest::gtest_main)
    neograph_discover_tests(neograph_host_loop_tests PROPERTIES TIMEOUT 60 LABELS "host;model-free")
endif()

if(TARGET neograph_program_sqlite AND TARGET neograph_sqlite AND TARGET neograph::llm)
    add_executable(neograph_program_provider_journal_runtime_tests
        test_program_provider_journal_runtime.cpp)
    target_link_libraries(neograph_program_provider_journal_runtime_tests PRIVATE
        neograph::program neograph::program_sqlite neograph::sqlite
        neograph::llm SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_program_provider_journal_runtime_tests)

    # A host-bound provider for llm_call nodes and monetary budgets (#372).
    add_executable(neograph_program_provider_binding_tests test_program_provider_binding.cpp)
    target_include_directories(neograph_program_provider_binding_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_program_provider_binding_tests PRIVATE
        neograph::program neograph::program_sqlite neograph::sqlite
        neograph::llm SchemaProvider::transport httplib OpenSSL::SSL OpenSSL::Crypto
        SQLite::SQLite3 GTest::gtest_main)
    if(TARGET OpenSSL::SSL)
        target_compile_definitions(neograph_program_provider_binding_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_OPENSSL)
    endif()
    if(WIN32)
        target_link_libraries(neograph_program_provider_binding_tests PRIVATE advapi32)
    endif()
    target_include_directories(neograph_program_provider_binding_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/deps)
    neograph_discover_tests(neograph_program_provider_binding_tests)

    # Bounded-exhaustive resume/replay harness at the Program level: the
    # runtime as LocalProgramHost wires it, against a reference of the
    # join/interrupt and once-per-run charging contract.
    # NEOGRAPH_PROGRAM_RESUME_MODEL_BOUND=extended runs the larger bound.
    add_executable(neograph_program_resume_model_tests
        test_program_resume_model.cpp test_program_join_recovery.cpp
        test_program_command_recovery.cpp)
    target_include_directories(neograph_program_resume_model_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_program_resume_model_tests PRIVATE
        neograph::program neograph::program_sqlite neograph::sqlite
        neograph::llm SQLite::SQLite3 GTest::gtest_main)
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_program_resume_model_tests PRIVATE
            NEOGRAPH_PROGRAM_RESUME_MODEL_HAVE_QUICKJS)
    endif()
    neograph_discover_tests(neograph_program_resume_model_tests PROPERTIES LABELS "program;resume-model" TIMEOUT 1200)

    # Recovery of a running Core-only root that holds an execution lease: takeover by the fence, the lease deleted in
    # the same step, the absolute wall deadline kept, and a taken-over process stopped before its next checkpoint.
    add_executable(neograph_program_root_lease_tests test_program_root_lease_takeover.cpp)
    target_include_directories(neograph_program_root_lease_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_program_root_lease_tests PRIVATE
        neograph::program neograph::program_sqlite neograph::sqlite_v3 neograph::sqlite
        neograph::llm SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_program_root_lease_tests PROPERTIES LABELS "program" TIMEOUT 300)
endif()

if(NEOGRAPH_BUILD_PROGRAM AND TARGET neograph::program AND TARGET neograph::llm)
    # Provider calls made by host-registered custom nodes directly or through
    # RuntimeInterpositionConsumer::invoke_provider under a provider broker or an
    # enforced model-token ceiling (#86).
    add_executable(neograph_custom_node_provider_accounting_tests
        test_custom_node_provider_accounting.cpp)
    target_include_directories(neograph_custom_node_provider_accounting_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_custom_node_provider_accounting_tests PRIVATE
        neograph::program neograph::llm GTest::gtest_main)
    if(TARGET neograph_program_sqlite AND TARGET neograph_sqlite)
        target_link_libraries(neograph_custom_node_provider_accounting_tests PRIVATE
            neograph::program_sqlite neograph::sqlite SQLite::SQLite3)
        target_compile_definitions(neograph_custom_node_provider_accounting_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_SQLITE)
    endif()
    if(TARGET SchemaProvider::transport AND TARGET httplib)
        target_include_directories(neograph_custom_node_provider_accounting_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/deps)
        target_link_libraries(neograph_custom_node_provider_accounting_tests PRIVATE
            SchemaProvider::transport httplib)
        if(TARGET OpenSSL::SSL)
            target_link_libraries(neograph_custom_node_provider_accounting_tests PRIVATE
                OpenSSL::SSL OpenSSL::Crypto)
        endif()
        target_compile_definitions(neograph_custom_node_provider_accounting_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER)
    endif()
    if(TARGET neograph_harness)
        target_link_libraries(neograph_custom_node_provider_accounting_tests PRIVATE
            neograph::harness)
        target_compile_definitions(neograph_custom_node_provider_accounting_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_HARNESS=1)
    endif()
    neograph_discover_tests(neograph_custom_node_provider_accounting_tests PROPERTIES LABELS "program;model-free")
endif()

if(NEOGRAPH_BUILD_SQLITE)
    add_executable(neograph_tool_effect_integration_tests test_tool_effects_standalone.cpp)
    target_link_libraries(neograph_tool_effect_integration_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    if(TARGET neograph::llm)
        target_link_libraries(neograph_tool_effect_integration_tests PRIVATE neograph::llm)
        target_compile_definitions(neograph_tool_effect_integration_tests PRIVATE
            NEOGRAPH_TOOL_EFFECT_TESTS_HAVE_LLM)
    endif()
    if(TARGET neograph_program_sqlite)
        target_sources(neograph_tool_effect_integration_tests PRIVATE
            test_program_tool_effects_runtime.cpp)
        target_compile_definitions(neograph_tool_effect_integration_tests PRIVATE
            NEOGRAPH_TOOL_EFFECT_TESTS_HAVE_PROGRAM)
        target_link_libraries(neograph_tool_effect_integration_tests PRIVATE neograph::program_sqlite)
    endif()
    neograph_discover_tests(neograph_tool_effect_integration_tests)
endif()

if(TARGET neograph::llm)
    add_executable(neograph_schema_provider_interface_tests
        test_schema_provider_interface.cpp)
    target_link_libraries(neograph_schema_provider_interface_tests PRIVATE
        neograph::core neograph::llm SchemaProvider::transport
        httplib OpenSSL::SSL OpenSSL::Crypto GTest::gtest_main)
    if(TARGET OpenSSL::SSL)
        target_compile_definitions(neograph_schema_provider_interface_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_OPENSSL)
    endif()
    if(WIN32)
        target_link_libraries(neograph_schema_provider_interface_tests PRIVATE advapi32)
    endif()
    target_include_directories(neograph_schema_provider_interface_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/deps)
    neograph_discover_tests(neograph_schema_provider_interface_tests
        PROPERTIES TIMEOUT 60 LABELS "provider;interface;model-free")

    # What a provider failure costs the token bank: a completed HTTP 4xx answer
    # releases the reservation, every other failure keeps it, and the usage
    # labels (missing, partial, derived) decide what a call is settled on.
    add_executable(neograph_provider_rejection_accounting_tests
        test_provider_rejection_accounting.cpp)
    target_link_libraries(neograph_provider_rejection_accounting_tests PRIVATE
        neograph::core neograph::llm SchemaProvider::transport
        httplib OpenSSL::SSL OpenSSL::Crypto GTest::gtest_main)
    if(TARGET OpenSSL::SSL)
        target_compile_definitions(neograph_provider_rejection_accounting_tests PRIVATE
            NEOGRAPH_TESTS_HAVE_OPENSSL)
    endif()
    if(WIN32)
        target_link_libraries(neograph_provider_rejection_accounting_tests PRIVATE advapi32)
    endif()
    target_include_directories(neograph_provider_rejection_accounting_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/deps)
    neograph_discover_tests(neograph_provider_rejection_accounting_tests
        PROPERTIES TIMEOUT 60 LABELS "provider;accounting;model-free")
endif()

# Program API v2 guards (#363-#365). Each suite is its own executable so the
# work packages that change Core and Program files never edit these lists.
add_executable(neograph_text_safety_tests test_text_safety.cpp)
target_link_libraries(neograph_text_safety_tests PRIVATE neograph::core GTest::gtest_main)
neograph_discover_tests(neograph_text_safety_tests PROPERTIES LABELS "core;text-safety")

# One classifier for node and tool failures, and effect-aware node retry
# (#364). Reaches into core internals (tool_failure.h), so it is built only
# against the static core, like test_run_context_runtime_registry.cpp.
if(NOT BUILD_SHARED_LIBS)
    add_executable(neograph_node_failure_tests test_node_failure_classifier.cpp)
    target_link_libraries(neograph_node_failure_tests PRIVATE neograph::core GTest::gtest_main)
    neograph_discover_tests(neograph_node_failure_tests PROPERTIES LABELS "core;node-failure")
    # #383: every checkpoint save path writes the same run metadata for the
    # same run state; also checks the one helper they share (core internals).
    add_executable(neograph_checkpoint_metadata_tests test_checkpoint_run_metadata.cpp)
    target_link_libraries(neograph_checkpoint_metadata_tests PRIVATE neograph::core GTest::gtest_main)
    neograph_discover_tests(neograph_checkpoint_metadata_tests PROPERTIES LABELS "core;checkpoint")
endif()
if(NEOGRAPH_BUILD_SQLITE)
    # #364 failure routing runtime: handled failures on every dispatch path,
    # retry timing, the ceiling, max_visits, failure exits, crash-resume.
    add_executable(neograph_failure_routing_tests test_failure_routing_runtime.cpp)
    target_link_libraries(neograph_failure_routing_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_failure_routing_tests PROPERTIES LABELS "core;failure-routing")
    add_executable(neograph_node_failure_effect_tests test_node_failure_effects.cpp)
    target_link_libraries(neograph_node_failure_effect_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_node_failure_effect_tests PROPERTIES LABELS "core;node-failure")
    # #382: only a resume that answers an interrupt skips its interrupt_before
    # gate, including recovery from a Completed checkpoint on SQLite.
    add_executable(neograph_interrupt_gate_tests test_interrupt_resume_gate.cpp)
    target_link_libraries(neograph_interrupt_gate_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_interrupt_gate_tests PROPERTIES LABELS "core;interrupt")
    # #364 attempt timeouts and deadline-aware backoff (WP12) on the
    # dispatched-attempt execution model (#367, #368): the late completion is
    # discarded on every dispatch path, the stop deadline, crash-resume.
    add_executable(neograph_attempt_timeout_tests test_attempt_timeout.cpp)
    target_link_libraries(neograph_attempt_timeout_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_attempt_timeout_tests PROPERTIES LABELS "core;failure-routing")
    # A dispatched node attempt is released after its run has been woken, possibly after the executor the run ran on is
    # gone: it holds nothing of that executor by then.
    add_executable(neograph_dispatched_attempt_release_tests test_dispatched_attempt_release.cpp)
    target_include_directories(neograph_dispatched_attempt_release_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_dispatched_attempt_release_tests PRIVATE
        neograph::core GTest::gtest_main)
    neograph_discover_tests(neograph_dispatched_attempt_release_tests PROPERTIES LABELS "core;failure-routing")
    # #385: a Send target that interrupts pauses the run like any other node,
    # on every entry point, in memory and on SQLite.
    add_executable(neograph_send_interrupt_tests test_send_interrupt.cpp)
    target_link_libraries(neograph_send_interrupt_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_send_interrupt_tests PROPERTIES LABELS "core;interrupt")
    # #390: a fork of a NodeInterrupt checkpoint carries its pending writes, so
    # the forked run replays the finished siblings as a resume does.
    add_executable(neograph_fork_pending_writes_tests test_fork_pending_writes.cpp)
    target_link_libraries(neograph_fork_pending_writes_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_fork_pending_writes_tests PROPERTIES LABELS "core;interrupt")
    # #389: one Send and many Sends follow one contract: a payload is visible
    # only to its own Send, live, retried and replayed.
    add_executable(neograph_send_isolation_tests test_send_isolation.cpp)
    target_link_libraries(neograph_send_isolation_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_send_isolation_tests PROPERTIES LABELS "core;send")
    # #424: RunResult::execution_trace lists every node execution, Send-started
    # ones included, in one order, on every entry point.
    add_executable(neograph_execution_trace_tests test_execution_trace.cpp)
    target_link_libraries(neograph_execution_trace_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_execution_trace_tests PROPERTIES LABELS "core;send")
    # #388: several NodeInterrupts of one super-step are answered one at a
    # time, by the interrupt a resume names.
    add_executable(neograph_interrupt_identity_tests test_interrupt_identity.cpp)
    target_link_libraries(neograph_interrupt_identity_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_interrupt_identity_tests PROPERTIES LABELS "core;interrupt")
    # #393: a resume value reaches only the invocation the resume answers, in
    # the step it re-enters; later steps ask again, on every checkpoint store.
    add_executable(neograph_resume_value_scope_tests test_resume_value_scope.cpp)
    target_link_libraries(neograph_resume_value_scope_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_backend_tests(neograph_resume_value_scope_tests "core;interrupt")
    # #392: a fan-out step and the Sends of a step end by one rule, whatever
    # the index of the sibling that failed or paused, with one worker or many.
    add_executable(neograph_step_outcome_tests test_step_outcome.cpp)
    target_link_libraries(neograph_step_outcome_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_step_outcome_tests PROPERTIES LABELS "core;interrupt")
    # #396: each interrupt_before gate of a step is answered on its own; one
    # resume no longer passes every gate of the step it re-enters.
    add_executable(neograph_gate_identity_tests test_gate_identity.cpp)
    target_link_libraries(neograph_gate_identity_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_backend_tests(neograph_gate_identity_tests "core;interrupt")
    # #600: a pause that follows an abandoned pause on the same thread resumes,
    # and takes only the pending writes of its own super-step.
    add_executable(neograph_abandoned_pause_tests test_abandoned_pause.cpp)
    target_link_libraries(neograph_abandoned_pause_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_backend_tests(neograph_abandoned_pause_tests "core;interrupt")
    # #604: a thread whose history branches: the pending writes a resume
    # replays, and the channel values each checkpoint reads back.
    add_executable(neograph_linear_history_tests test_linear_history.cpp)
    target_link_libraries(neograph_linear_history_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_backend_tests(neograph_linear_history_tests "core;interrupt")
    # What the checkpoint stores write and read for a thread whose history is one
    # line, how they read data stored before, and the shape a reader refuses.
    add_executable(neograph_checkpoint_blob_variants_tests test_checkpoint_blob_variants.cpp)
    target_link_libraries(neograph_checkpoint_blob_variants_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    target_compile_definitions(neograph_checkpoint_blob_variants_tests PRIVATE
        NEOGRAPH_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    if(TARGET neograph_postgres)
        target_link_libraries(neograph_checkpoint_blob_variants_tests PRIVATE PostgreSQL::PostgreSQL)
    endif()
    neograph_use_allocation_family(neograph_checkpoint_blob_variants_tests)
    neograph_discover_backend_tests(neograph_checkpoint_blob_variants_tests "core;checkpoint")

    add_executable(neograph_step_commit_tests test_step_commit.cpp)
    target_compile_definitions(neograph_step_commit_tests PRIVATE
        NEOGRAPH_RELEASED_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released")
    target_link_libraries(neograph_step_commit_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_step_commit_tests PROPERTIES LABELS "core;checkpoint")

    add_executable(neograph_step_commit_review_tests test_step_commit_review.cpp)
    target_link_libraries(neograph_step_commit_review_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_step_commit_review_tests PROPERTIES LABELS "core;checkpoint")

    # Concurrent asynchronous writes of the SQLite checkpoint store share one transaction (a store option).
    add_executable(neograph_sqlite_checkpoint_commit_queue_tests test_sqlite_checkpoint_commit_queue.cpp)
    target_link_libraries(neograph_sqlite_checkpoint_commit_queue_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_use_allocation_family(neograph_sqlite_checkpoint_commit_queue_tests)
    neograph_discover_tests(neograph_sqlite_checkpoint_commit_queue_tests PROPERTIES LABELS "core;checkpoint")

    # D1 WAL xSync logging & unsynced tail-loss fixture spike.
    add_executable(neograph_wal_sync_log_tests test_wal_sync_log.cpp)
    target_link_libraries(neograph_wal_sync_log_tests PRIVATE SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_wal_sync_log_tests PROPERTIES LABELS "core;checkpoint")

    # CheckpointDurability (PerStep vs AtBarriers) store, engine, and gate tests.
    add_executable(neograph_checkpoint_durability_tests test_checkpoint_durability.cpp)
    target_link_libraries(neograph_checkpoint_durability_tests PRIVATE
        neograph::core neograph::sqlite SchemaProvider::transport SQLite::SQLite3 GTest::gtest_main)
    if(NEOGRAPH_BUILD_A2A)
        target_link_libraries(neograph_checkpoint_durability_tests PRIVATE
            neograph::a2a httplib OpenSSL::SSL OpenSSL::Crypto)
        target_compile_definitions(neograph_checkpoint_durability_tests PRIVATE NEOGRAPH_DURABILITY_HAVE_A2A)
    endif()
    neograph_use_allocation_family(neograph_checkpoint_durability_tests)
    neograph_discover_tests(neograph_checkpoint_durability_tests PROPERTIES LABELS "core;checkpoint")
endif()

if(NEOGRAPH_BUILD_PROGRAM)
    # Golden identity corpus: pins definition hashes, compiled-plan identities
    # and bundle ids. Regenerating it is opt-in; see test_identity_golden.cpp.
    add_executable(neograph_identity_golden_tests test_identity_golden.cpp)
    target_link_libraries(neograph_identity_golden_tests PRIVATE
        neograph::program GTest::gtest_main)
    target_compile_definitions(neograph_identity_golden_tests PRIVATE
        NEOGRAPH_IDENTITY_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/identity_corpus")
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_identity_golden_tests PRIVATE
            NEOGRAPH_IDENTITY_CORPUS_HAVE_QUICKJS)
    endif()
    neograph_discover_tests(neograph_identity_golden_tests PROPERTIES LABELS "program;identity")
endif()

if(NEOGRAPH_BUILD_PROGRAM)
    # Format v3 record schema: the generated tables, the generator's checks, and the stored records of a release.
    add_executable(neograph_record_v3_schema_tests test_record_v3_schema.cpp)
    target_include_directories(neograph_record_v3_schema_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_schema_tests PRIVATE
        neograph::program GTest::gtest_main)
    # A second table set for the lookup tests: test data whose codes, ids, stream kinds and omitted spans differ from
    # the positions of their entries, generated by the same generator under its own function name.
    set(_ng_record_schema_sparse_dir "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sparse")
    file(GLOB_RECURSE _ng_record_schema_sparse_inputs CONFIGURE_DEPENDS "${_ng_record_schema_sparse_dir}/*.json")
    set(_ng_record_schema_sparse_cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/record_v3_schema_sparse_data.cpp")
    add_custom_command(
        OUTPUT "${_ng_record_schema_sparse_cpp}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/record_schema.py" generate
            --schema-dir "${_ng_record_schema_sparse_dir}"
            --json-schema-dir "${PROJECT_SOURCE_DIR}/schemas"
            --output "${_ng_record_schema_sparse_cpp}"
            --accessor sparse_schema_data
        DEPENDS "${PROJECT_SOURCE_DIR}/cmake/record_schema.py" ${_ng_record_schema_sparse_inputs}
        COMMENT "Checking the sparse record schema test data and generating its tables"
        VERBATIM)
    set_source_files_properties("${_ng_record_schema_sparse_cpp}" PROPERTIES GENERATED TRUE)
    target_sources(neograph_record_v3_schema_tests PRIVATE "${_ng_record_schema_sparse_cpp}")
    # The dictionary tests add the sparse set's manifest entry, so they build that set under its own function name too.
    if(TARGET neograph_record_v3_dictionary_tests)
        target_sources(neograph_record_v3_dictionary_tests PRIVATE "${_ng_record_schema_sparse_cpp}")
    endif()
    neograph_discover_tests(neograph_record_v3_schema_tests PROPERTIES LABELS "program;record-v3")
    add_test(NAME record_schema_selftest
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_record_schema.py)
    add_test(NAME record_schema_released_records
        COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/cmake/record_schema.py check-records
            --schema-dir ${PROJECT_SOURCE_DIR}/src/program/record_schema
            --columns ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sqlite_v2_columns.json
            --db ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released/0.16.0/program/program.db)
    # The self-test runs about four minutes on Linux and longer on Windows under parallel CTest.
    set_tests_properties(record_schema_selftest PROPERTIES LABELS "program;record-v3;hygiene" TIMEOUT 900)
    set_tests_properties(record_schema_released_records PROPERTIES
        LABELS "program;record-v3;hygiene" TIMEOUT 120)
    add_test(NAME RecordV3SchemaGeneratorRefusals
        COMMAND Python3::Interpreter -m unittest
            test_record_schema.RecordSchemaTests.test_r4_write_container_version_missing
            test_record_schema.RecordSchemaTests.test_r4_write_container_version_not_an_integer
            test_record_schema.RecordSchemaTests.test_r4_write_container_version_not_in_container_versions
            test_record_schema.RecordSchemaTests.test_write_container_version_is_generated_and_unfrozen
            test_record_schema.RecordSchemaTests.test_r16_write_container_version_fits_uint32
            test_record_schema.RecordSchemaTests.test_product_configuration_declares_history_chunk_entries
            test_record_schema.RecordSchemaTests.test_history_chunk_entries_setting_missing_is_refused_by_r26
            test_record_schema.RecordSchemaTests.test_r22_history_chunk_entries_default_below_min_is_refused
            test_record_schema.RecordSchemaTests.test_history_chunk_entries_is_generated
            test_record_schema.RecordSchemaTests.test_product_configuration_declares_kept_scopes_budget_bytes
            test_record_schema.RecordSchemaTests.test_kept_scopes_budget_bytes_setting_missing_is_refused_by_r26
            test_record_schema.RecordSchemaTests.test_r22_kept_scopes_budget_bytes_zero_is_accepted_and_negative_is_refused
            test_record_schema.RecordSchemaTests.test_kept_scopes_budget_bytes_is_generated
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(RecordV3SchemaGeneratorRefusals PROPERTIES
        LABELS "program;record-v3;hygiene" TIMEOUT 120)
endif()
if(NEOGRAPH_BUILD_PROGRAM AND NEOGRAPH_BUILD_SQLITE)
    add_test(NAME SqliteV3SchemaSelftest
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_sqlite_v3_schema.py)
    set_tests_properties(SqliteV3SchemaSelftest PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_store_tests test_sqlite_v3_store.cpp)
    add_dependencies(neograph_sqlite_v3_store_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_store_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_store_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_store_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_layout_tests test_sqlite_v3_layout.cpp)
    add_dependencies(neograph_sqlite_v3_layout_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_layout_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_layout_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_layout_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_reads_tests test_sqlite_v3_reads.cpp)
    add_dependencies(neograph_sqlite_v3_reads_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_reads_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_reads_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_reads_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_shared_blob_tests test_sqlite_v3_shared_blob.cpp)
    add_dependencies(neograph_sqlite_v3_shared_blob_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_shared_blob_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_shared_blob_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_shared_blob_tests PROPERTIES LABELS "program;sqlite-v3")

    # The codec's memo of typed command journal entries on the SQLite store: a head read the memo answers still checks
    # the rows its segment is read with.
    add_executable(neograph_decode_memo_stores_tests test_decode_memo_stores.cpp)
    target_include_directories(neograph_decode_memo_stores_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_decode_memo_stores_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_decode_memo_stores_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_mixed_reads_tests test_sqlite_v3_mixed_reads.cpp)
    add_dependencies(neograph_sqlite_v3_mixed_reads_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_mixed_reads_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_mixed_reads_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_mixed_reads_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_writer_tests test_sqlite_v3_writer.cpp)
    add_dependencies(neograph_sqlite_v3_writer_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_writer_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_writer_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_writer_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_kept_tests test_sqlite_v3_kept.cpp)
    add_dependencies(neograph_sqlite_v3_kept_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_kept_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_kept_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_kept_tests PROPERTIES LABELS "program;sqlite-v3")

    # Several publications in one call (and, on the SQLite store, one transaction).
    add_executable(neograph_sqlite_v3_batch_tests test_sqlite_v3_batch.cpp)
    add_dependencies(neograph_sqlite_v3_batch_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_batch_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_batch_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_batch_tests PROPERTIES LABELS "program;sqlite-v3")

    # The commit queue: concurrent asynchronous publications share one transaction.
    add_executable(neograph_sqlite_v3_queue_tests test_sqlite_v3_queue.cpp)
    add_dependencies(neograph_sqlite_v3_queue_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_queue_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_queue_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_queue_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_lower_interfaces_tests test_sqlite_v3_lower_interfaces.cpp)
    add_dependencies(neograph_sqlite_v3_lower_interfaces_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_lower_interfaces_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_lower_interfaces_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_lower_interfaces_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_corpus_tests test_sqlite_v3_corpus.cpp)
    add_dependencies(neograph_sqlite_v3_corpus_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_corpus_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    set_source_files_properties(test_sqlite_v3_corpus.cpp PROPERTIES
        COMPILE_DEFINITIONS NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    target_link_libraries(neograph_sqlite_v3_corpus_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_corpus_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_sqlite_v3_prefix_tests test_sqlite_v3_prefix.cpp)
    add_dependencies(neograph_sqlite_v3_prefix_tests neograph_sqlite_v3_schema_codegen)
    target_include_directories(neograph_sqlite_v3_prefix_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_sqlite_v3_prefix_tests PRIVATE
        neograph::sqlite_v3 neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_prefix_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_v3_gc_tests test_v3_gc.cpp)
    add_dependencies(neograph_v3_gc_tests neograph_sqlite_v3_schema_codegen)
    target_compile_definitions(neograph_v3_gc_tests PRIVATE NEOGRAPH_TESTING)
    target_include_directories(neograph_v3_gc_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${PROJECT_SOURCE_DIR}/src/mcp
        ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(neograph_v3_gc_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    if(TARGET neograph_mcp_sqlite)
        target_compile_definitions(neograph_v3_gc_tests PRIVATE NEOGRAPH_V3_GC_TESTS_HAVE_HARNESS)
        target_link_libraries(neograph_v3_gc_tests PRIVATE neograph::mcp_sqlite)
    endif()
    neograph_discover_tests(neograph_v3_gc_tests PROPERTIES LABELS "program;sqlite-v3")

    add_executable(neograph_v3_reencode_tests test_v3_reencode.cpp)
    add_dependencies(neograph_v3_reencode_tests neograph_sqlite_v3_schema_codegen)
    target_compile_definitions(neograph_v3_reencode_tests PRIVATE NEOGRAPH_TESTING)
    target_include_directories(neograph_v3_reencode_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${PROJECT_SOURCE_DIR}/tests
        ${CMAKE_BINARY_DIR}/generated
        ${CMAKE_BINARY_DIR}/generated_test)
    target_link_libraries(neograph_v3_reencode_tests PRIVATE
        neograph::sqlite_v3 neograph::program_sqlite neograph::program SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_v3_reencode_tests PROPERTIES LABELS "program;sqlite-v3")
endif()

if(NEOGRAPH_BUILD_PROGRAM AND NEOGRAPH_BUILD_POSTGRES)
    add_test(NAME PostgresV3SchemaSelftest
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/test_postgres_v3_schema.py)
    set_tests_properties(PostgresV3SchemaSelftest PROPERTIES LABELS "program;postgres-v3-selftest")

    add_executable(neograph_postgres_v3_schema_tests test_postgres_v3_schema.cpp)
    add_dependencies(neograph_postgres_v3_schema_tests neograph_postgres_v3_schema_codegen)
    target_include_directories(neograph_postgres_v3_schema_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${PROJECT_SOURCE_DIR}/tests
        ${CMAKE_BINARY_DIR}/generated
        ${CMAKE_BINARY_DIR}/generated_test)
    target_compile_definitions(neograph_postgres_v3_schema_tests PRIVATE
        NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
        NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES)
    target_link_libraries(neograph_postgres_v3_schema_tests PRIVATE
        neograph::program_postgres neograph::program PostgreSQL::PostgreSQL GTest::gtest_main)
    neograph_discover_tests(neograph_postgres_v3_schema_tests
        PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

    add_executable(neograph_postgres_v3_source_tests test_postgres_v3_source.cpp)
    add_dependencies(neograph_postgres_v3_source_tests neograph_postgres_v3_schema_codegen)
    target_include_directories(neograph_postgres_v3_source_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_BINARY_DIR}/generated
        ${CMAKE_BINARY_DIR}/generated_test)
    target_link_libraries(neograph_postgres_v3_source_tests PRIVATE
        neograph::program_postgres neograph::program PostgreSQL::PostgreSQL GTest::gtest_main)
    neograph_discover_tests(neograph_postgres_v3_source_tests
        PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

    add_executable(neograph_postgres_v3_reads_tests test_postgres_v3_reads.cpp)
    add_dependencies(neograph_postgres_v3_reads_tests neograph_postgres_v3_schema_codegen)
    target_include_directories(neograph_postgres_v3_reads_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core
        ${PROJECT_SOURCE_DIR}/tests
        ${CMAKE_BINARY_DIR}/generated
        ${CMAKE_BINARY_DIR}/generated_test)
    target_link_libraries(neograph_postgres_v3_reads_tests PRIVATE
        neograph::program_postgres neograph::program PostgreSQL::PostgreSQL GTest::gtest_main)
    neograph_discover_tests(neograph_postgres_v3_reads_tests
        PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

    # The writer's bytes are compared with the SQLite store's writer on the same transactions.
    if(NEOGRAPH_BUILD_SQLITE)
        add_executable(neograph_postgres_v3_writer_tests test_postgres_v3_writer.cpp)
        add_dependencies(neograph_postgres_v3_writer_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_postgres_v3_writer_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_postgres_v3_writer_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_postgres_v3_writer_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

        add_executable(neograph_postgres_v3_store_tests test_postgres_v3_store.cpp)
        add_dependencies(neograph_postgres_v3_store_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_postgres_v3_store_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_postgres_v3_store_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_postgres_v3_store_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

        add_executable(neograph_postgres_v3_gc_tests test_postgres_v3_gc.cpp)
        add_dependencies(neograph_postgres_v3_gc_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_postgres_v3_gc_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_postgres_v3_gc_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_postgres_v3_gc_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

        add_executable(neograph_postgres_v3_reencode_tests test_postgres_v3_reencode.cpp)
        add_dependencies(neograph_postgres_v3_reencode_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_compile_definitions(neograph_postgres_v3_reencode_tests PRIVATE NEOGRAPH_TESTING)
        target_include_directories(neograph_postgres_v3_reencode_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_postgres_v3_reencode_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_postgres_v3_reencode_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")

        add_executable(neograph_postgres_v3_shared_blob_tests test_postgres_v3_shared_blob.cpp)
        add_dependencies(neograph_postgres_v3_shared_blob_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_postgres_v3_shared_blob_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_postgres_v3_shared_blob_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_postgres_v3_shared_blob_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")
        # The codec's memo of typed command journal entries on the PostgreSQL store, whose every head read decodes.
        add_executable(neograph_decode_memo_postgres_tests test_decode_memo_postgres.cpp)
        add_dependencies(neograph_decode_memo_postgres_tests
            neograph_postgres_v3_schema_codegen neograph_sqlite_v3_schema_codegen)
        target_include_directories(neograph_decode_memo_postgres_tests PRIVATE
            ${PROJECT_SOURCE_DIR}/src/program
            ${PROJECT_SOURCE_DIR}/src/core
            ${PROJECT_SOURCE_DIR}/tests
            ${CMAKE_BINARY_DIR}/generated
            ${CMAKE_BINARY_DIR}/generated_test)
        target_link_libraries(neograph_decode_memo_postgres_tests PRIVATE
            neograph::program_postgres neograph::program_sqlite neograph::sqlite_v3 neograph::program
            PostgreSQL::PostgreSQL SQLite::SQLite3 GTest::gtest_main)
        neograph_discover_tests(neograph_decode_memo_postgres_tests
            PROPERTIES RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")
    endif()
endif()

# Bounded-exhaustive join harness: the real Scheduler and GraphEngine against
# a reference interpreter of the #363 join semantics (tests/model/ has the TLA+
# model). NEOGRAPH_JOIN_MODEL_BOUND=extended runs the larger bound.
add_executable(neograph_join_model_tests test_join_exhaustive.cpp)
target_link_libraries(neograph_join_model_tests PRIVATE neograph::core GTest::gtest_main)
neograph_discover_tests(neograph_join_model_tests PROPERTIES LABELS "core;join-model" TIMEOUT 1200)

# Bounded-exhaustive resume/replay harness: the real GraphEngine against a
# reference interpreter of the interrupt/resume contract, through every answer
# order, a crash at every durable point and a fork of every pause.
# NEOGRAPH_RESUME_MODEL_BOUND=extended runs the larger bound.
if(NEOGRAPH_BUILD_SQLITE)
    add_executable(neograph_resume_model_tests test_resume_model.cpp)
    target_link_libraries(neograph_resume_model_tests PRIVATE
        neograph::core neograph::sqlite SQLite::SQLite3 GTest::gtest_main)
    neograph_discover_tests(neograph_resume_model_tests PROPERTIES LABELS "core;resume-model" TIMEOUT 1200)
endif()

# Opt-in soundness check (X3): findings on hand-written graphs, the Program
# compiler path, and agreement with the join harness's reference interpreter on
# every graph of its family. NEOGRAPH_JOIN_MODEL_BOUND=extended runs the larger
# bound here too.
add_executable(neograph_graph_soundness_tests test_graph_soundness.cpp)
target_link_libraries(neograph_graph_soundness_tests PRIVATE neograph::core GTest::gtest_main)
if(NEOGRAPH_BUILD_PROGRAM)
    target_include_directories(neograph_graph_soundness_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_graph_soundness_tests PRIVATE neograph::program)
    target_compile_definitions(neograph_graph_soundness_tests PRIVATE NEOGRAPH_SOUNDNESS_HAVE_PROGRAM)
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_graph_soundness_tests PRIVATE
            NEOGRAPH_SOUNDNESS_HAVE_QUICKJS)
    endif()
endif()
neograph_discover_tests(neograph_graph_soundness_tests PROPERTIES LABELS "core;soundness" TIMEOUT 900)

if(NEOGRAPH_BUILD_PROGRAM)
    # Program API v2 (#362-#365): diagnostics help, the capability manifest,
    # graph metadata, any_of join slots, witness paths and failure routing keys.
    add_executable(neograph_program_v2_tests
        test_program_diagnostics_help.cpp
        test_capability_manifest.cpp
        test_graph_metadata.cpp
        test_any_of_slots.cpp
        test_witness_paths.cpp
        test_failure_routing_keys.cpp
    )
    target_include_directories(neograph_program_v2_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_program_v2_tests PRIVATE
        neograph::program GTest::gtest_main)
    target_compile_definitions(neograph_program_v2_tests PRIVATE
        NEOGRAPH_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    if(NEOGRAPH_BUILD_QUICKJS_CONTROL)
        target_compile_definitions(neograph_program_v2_tests PRIVATE
            NEOGRAPH_V2_TESTS_HAVE_QUICKJS)
    endif()
    neograph_discover_tests(neograph_program_v2_tests PROPERTIES LABELS "program;program-v2")
endif()

if(NEOGRAPH_BUILD_PROGRAM)
    # Format v3 segment container: deterministic CBOR, header, codec profiles, entry framing and frame positions.
    add_executable(neograph_record_v3_segment_tests test_record_v3_segment.cpp)
    target_include_directories(neograph_record_v3_segment_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_segment_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_segment_tests PROPERTIES LABELS "program;record-v3")
endif()

if(NEOGRAPH_BUILD_PROGRAM)
    # Format v3 tuple codec: references, the id check and the round trip through today's parsers.
    add_executable(neograph_record_v3_tuple_tests test_record_v3_tuple.cpp)
    target_include_directories(neograph_record_v3_tuple_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_tuple_tests PRIVATE
        neograph::program GTest::gtest_main)
    # The codec tests encode, rebuild and identify records of the sparse table set as well, whose envelope fields are
    # named otherwise than the product's.
    target_sources(neograph_record_v3_tuple_tests PRIVATE "${_ng_record_schema_sparse_cpp}")
    neograph_discover_tests(neograph_record_v3_tuple_tests PROPERTIES LABELS "program;record-v3")
    # Format v3 shared blob sub-value deduplication, write memo, cache, verification, and GC.
    add_executable(neograph_record_v3_shared_blob_tests test_record_v3_shared_blob.cpp)
    target_include_directories(neograph_record_v3_shared_blob_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_record_v3_shared_blob_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_shared_blob_tests PROPERTIES LABELS "program;record-v3")
    # Format v3 stream readers: scopes, point reads and replays from stored segments.
    add_executable(neograph_record_v3_stream_tests test_record_v3_stream.cpp)
    target_include_directories(neograph_record_v3_stream_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_record_v3_stream_tests PRIVATE
        neograph::program GTest::gtest_main)
    if(TARGET neograph_zstd AND TARGET neograph_zstd_dictbuilder)
        # The streamed construction is read and written only in a build that has the compression library.
        target_link_libraries(neograph_record_v3_stream_tests PRIVATE neograph_zstd_dictbuilder)
        target_compile_definitions(neograph_record_v3_stream_tests PRIVATE NEOGRAPH_STREAM_TESTS_HAVE_ZSTD=1)
    endif()
    neograph_discover_tests(neograph_record_v3_stream_tests PROPERTIES LABELS "program;record-v3")
    # The in-memory layout of the v3 transition store: ordinal tables, refs, streams, index rows and the staged commit,
    # and the segment source it gives the stream readers.
    add_executable(neograph_memory_v3_layout_tests test_memory_v3_layout.cpp)
    target_include_directories(neograph_memory_v3_layout_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_layout_tests PRIVATE
        neograph::program GTest::gtest_main)
    if(TARGET neograph_zstd AND TARGET neograph_zstd_dictbuilder)
        # The streamed construction is read and written only in a build that has the compression library.
        target_link_libraries(neograph_memory_v3_layout_tests PRIVATE neograph_zstd_dictbuilder)
        target_compile_definitions(neograph_memory_v3_layout_tests PRIVATE NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD=1)
    endif()
    neograph_discover_tests(neograph_memory_v3_layout_tests PROPERTIES LABELS "program;record-v3")
    # Shared v3 seam: adapter parity against MemoryV3Layout and Stage.
    add_executable(neograph_sqlite_v3_seam_tests test_sqlite_v3_seam.cpp)
    target_include_directories(neograph_sqlite_v3_seam_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_sqlite_v3_seam_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_sqlite_v3_seam_tests PROPERTIES LABELS "program;sqlite-v3")
    # The transaction writer and the stream reader over that layout, for the uncompressed codec. The target defines no
    # compression macro and links no compression library.
    add_executable(neograph_memory_v3_codec_tests test_memory_v3_codec.cpp)
    target_include_directories(neograph_memory_v3_codec_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_codec_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_memory_v3_codec_tests PROPERTIES LABELS "program;record-v3")
    # The validator's reads and the public reads of the memory store over that layout, against today's store. Like the
    # codec target, it defines no compression macro and links no compression library.
    add_executable(neograph_memory_v3_reads_tests test_memory_v3_reads.cpp)
    target_include_directories(neograph_memory_v3_reads_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_reads_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_memory_v3_reads_tests PROPERTIES LABELS "program;record-v3")
    add_executable(neograph_record_v3_vouched_tests test_record_v3_vouched.cpp)
    target_include_directories(neograph_record_v3_vouched_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_record_v3_vouched_tests PRIVATE
        neograph::program GTest::gtest_main)
    if(NEOGRAPH_BUILD_SQLITE)
        target_link_libraries(neograph_record_v3_vouched_tests PRIVATE neograph::program_sqlite neograph::sqlite_v3)
        target_compile_definitions(neograph_record_v3_vouched_tests PRIVATE NEOGRAPH_TEST_HAS_SQLITE=1)
    endif()
    neograph_discover_tests(neograph_record_v3_vouched_tests PROPERTIES LABELS "program;record-v3")
    # Planning and reading behaviours of the codec that the codec test does not pin. Built like the codec target: no
    # compression macro, no compression library.
    add_executable(neograph_memory_v3_review_claims_tests test_memory_v3_review_claims.cpp)
    target_include_directories(neograph_memory_v3_review_claims_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_review_claims_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_memory_v3_review_claims_tests PROPERTIES LABELS "program;record-v3")
    # The kept scopes of the store's codec: a live stream keeps the checked scope of its next segment, and a committed
    # write advances it. Built like the reads test, which supplies the fixtures and the scripts it drives.
    add_executable(neograph_memory_v3_live_scope_tests test_memory_v3_live_scope.cpp)
    target_include_directories(neograph_memory_v3_live_scope_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_live_scope_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_memory_v3_live_scope_tests PROPERTIES LABELS "program;record-v3")
    # The codec's memo of typed command journal entries on the reads of the layout: a parent's join is decoded once for
    # all its children, and the reads differential's scripts read the same with the memo off and on.
    add_executable(neograph_memory_v3_decode_memo_tests test_memory_v3_decode_memo.cpp)
    target_include_directories(neograph_memory_v3_decode_memo_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_memory_v3_decode_memo_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_memory_v3_decode_memo_tests PROPERTIES LABELS "program;record-v3")
    add_executable(neograph_record_v3_typed_tests test_record_v3_typed.cpp)
    target_include_directories(neograph_record_v3_typed_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_typed_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_typed_tests PROPERTIES LABELS "program;record-v3")
    # The typed decode of a command journal entry by its content: what it reads, and the codec's memo of it.
    add_executable(neograph_record_v3_decode_memo_tests test_record_v3_decode_memo.cpp)
    target_include_directories(neograph_record_v3_decode_memo_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(neograph_record_v3_decode_memo_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_decode_memo_tests PROPERTIES LABELS "program;record-v3")
    # The typed decoder against the field tables, slot by slot: a null, a missing, an empty or a misshapen slot is read
    # as the table says.
    add_executable(neograph_record_v3_typed_presence_tests test_record_v3_typed_presence.cpp)
    target_include_directories(neograph_record_v3_typed_presence_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_typed_presence_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_typed_presence_tests PROPERTIES LABELS "program;record-v3")
    # Format v3 parser tables: every parser accepts exactly the members its field table lists, and needs those the
    # table calls required.
    add_executable(neograph_record_v3_parser_table_tests test_record_v3_parser_table.cpp)
    target_include_directories(neograph_record_v3_parser_table_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_record_v3_parser_table_tests PRIVATE
        neograph::program GTest::gtest_main)
    neograph_discover_tests(neograph_record_v3_parser_table_tests PROPERTIES LABELS "program;record-v3")
    if(NEOGRAPH_BUILD_SQLITE)
        add_executable(record_v3_corpus_check record_v3_corpus_check.cpp)
        target_include_directories(record_v3_corpus_check PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
        target_link_libraries(record_v3_corpus_check PRIVATE neograph::program SQLite::SQLite3)
        add_test(NAME record_v3_released_corpus
            COMMAND record_v3_corpus_check
                --columns ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sqlite_v2_columns.json
                --expect-cells ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/released_0_16_0_cells.json
                --max-depth 300
                --db ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released/0.16.0/program/program.db)
        set_tests_properties(record_v3_released_corpus PROPERTIES LABELS "program;record-v3" TIMEOUT 300)
        add_test(NAME record_v3_released_corpus_typed
            COMMAND record_v3_corpus_check
                --typed
                --columns ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sqlite_v2_columns.json
                --expect-cells ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/released_0_16_0_cells.json
                --max-depth 300
                --db ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released/0.16.0/program/program.db)
        set_tests_properties(record_v3_released_corpus_typed PROPERTIES LABELS "program;record-v3" TIMEOUT 300)
        # The released Core store fixture holds a context artifact in its context store.
        add_test(NAME record_v3_released_runtime_stores_corpus
            COMMAND record_v3_corpus_check
                --columns ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sqlite_v2_columns.json
                --expect-cells ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/released_0_16_0_runtime_stores_cells.json
                --max-depth 300
                --db ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released/0.16.0/runtime_stores.sqlite)
        set_tests_properties(record_v3_released_runtime_stores_corpus PROPERTIES
            LABELS "program;record-v3" TIMEOUT 300)
        add_test(NAME record_v3_released_runtime_stores_corpus_typed
            COMMAND record_v3_corpus_check
                --typed
                --columns ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/sqlite_v2_columns.json
                --expect-cells ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/record_schema/released_0_16_0_runtime_stores_cells.json
                --max-depth 300
                --db ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/released/0.16.0/runtime_stores.sqlite)
        set_tests_properties(record_v3_released_runtime_stores_corpus_typed PROPERTIES
            LABELS "program;record-v3" TIMEOUT 300)
    endif()
endif()

# Program pricing from the SchemaProvider model catalogue (#520): parity with
# the 0.15 price catalog, reservation bounds, refusals and settlement. No
# network. Built with the LLM component, whose provider types it prices.
if(NEOGRAPH_BUILD_PROGRAM AND TARGET neograph::llm)
    add_executable(neograph_pricing_tests test_pricing.cpp)
    target_include_directories(neograph_pricing_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/program)
    target_link_libraries(neograph_pricing_tests PRIVATE
        neograph::program neograph::llm SchemaProvider::transport httplib OpenSSL::SSL OpenSSL::Crypto
        GTest::gtest_main)
    if(WIN32)
        target_link_libraries(neograph_pricing_tests PRIVATE advapi32)
    endif()
    target_compile_definitions(neograph_pricing_tests PRIVATE
        NEOGRAPH_MODEL_PRICES="${PROJECT_SOURCE_DIR}/tests/fixtures/pricing/model_prices.json"
        NEOGRAPH_MONETARY_SOURCE="${PROJECT_SOURCE_DIR}/src/program/monetary.cpp")
    neograph_discover_tests(neograph_pricing_tests PROPERTIES LABELS pricing)
endif()

# The in-memory Program transition store writes the v3 layout beside its typed one when it is asked to. A test binary that
# builds such stores gets a gtest environment (fixtures/memory_store_shadow_env.cpp). In an ordinary run it does nothing:
# the stores are built as the product builds them, typed maps only. A run that declares the check
# (NEOGRAPH_SHADOW_CHECK_DEPTH=light or full) makes the stores built without the option write the layout and installs a
# check on them: after each write it compares what the two layouts read (fixtures/memory_store_shadow.h). The check is a
# runtime seam of the store, so the product code is the same with and without it; the canary tests of the source file fail
# where the mode is not the declared one.
function(neograph_enable_memory_shadow_check target)
    target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/memory_store_shadow_env.cpp)
    target_include_directories(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(${target} PRIVATE neograph::program GTest::gtest_main)
    target_compile_definitions(${target} PRIVATE NEOGRAPH_SHADOW_CANARY_SUITE=MemoryShadowCanary_${target})
endfunction()
if(NEOGRAPH_BUILD_PROGRAM)
    foreach(_shadow_target
            neograph_program_tests
            neograph_program_root_lease_tests
            neograph_program_provider_binding_tests
            neograph_program_resume_model_tests
            neograph_program_provider_journal_runtime_tests
            neograph_harness_program_store_tests
            neograph_a2a_collaboration_tests
            neograph_memory_v3_reads_tests
            neograph_memory_v3_live_scope_tests)
        if(TARGET ${_shadow_target})
            neograph_enable_memory_shadow_check(${_shadow_target})
        endif()
    endforeach()
    if(TARGET neograph_harness)
        neograph_enable_memory_shadow_check(neograph_tests)
    endif()
endif()

# The suites that compare what a store's v3 layout reads with another answer also run with the codecs' memo of typed
# command journal entries off. A test binary of them gets a gtest environment (fixtures/decode_memo_env.cpp) that does
# nothing in an ordinary run, in which every codec uses its memo as the product's do; a second discovery of the binary,
# prefixed DecodeMemoOff., runs the comparing suites with NEOGRAPH_TEST_DECODE_MEMO=off, so that every codec made in it
# reads without the memo. The canary of the source file fails where the state is not the declared one.
function(neograph_enable_decode_memo_switch target)
    target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/decode_memo_env.cpp)
    target_include_directories(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/program
        ${PROJECT_SOURCE_DIR}/src/core)
    target_compile_definitions(${target} PRIVATE NEOGRAPH_DECODE_MEMO_CANARY_SUITE=MemoryV3DecodeMemoCanary_${target})
endfunction()
if(NEOGRAPH_BUILD_PROGRAM)
    set(_decode_memo_off "NEOGRAPH_TEST_DECODE_MEMO=off")
    if(TARGET neograph_memory_v3_reads_tests)
        neograph_enable_decode_memo_switch(neograph_memory_v3_reads_tests)
        neograph_discover_tests(neograph_memory_v3_reads_tests TEST_PREFIX "DecodeMemoOff."
            TEST_FILTER "*Differential*:MemoryV3DecodeMemoCanary*"
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" LABELS "program;record-v3")
    endif()
    if(TARGET neograph_sqlite_v3_reads_tests)
        neograph_enable_decode_memo_switch(neograph_sqlite_v3_reads_tests)
        neograph_discover_tests(neograph_sqlite_v3_reads_tests TEST_PREFIX "DecodeMemoOff."
            TEST_FILTER "*Differential*:MemoryV3DecodeMemoCanary*"
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" LABELS "program;sqlite-v3")
    endif()
    if(TARGET neograph_sqlite_v3_corpus_tests)
        neograph_enable_decode_memo_switch(neograph_sqlite_v3_corpus_tests)
        neograph_discover_tests(neograph_sqlite_v3_corpus_tests TEST_PREFIX "DecodeMemoOff."
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" LABELS "program;sqlite-v3")
    endif()
    if(TARGET neograph_postgres_v3_reads_tests)
        neograph_enable_decode_memo_switch(neograph_postgres_v3_reads_tests)
        neograph_discover_tests(neograph_postgres_v3_reads_tests TEST_PREFIX "DecodeMemoOff."
            TEST_FILTER "*Differential*:MemoryV3DecodeMemoCanary*"
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")
    endif()
    if(TARGET neograph_postgres_v3_store_tests)
        neograph_enable_decode_memo_switch(neograph_postgres_v3_store_tests)
        neograph_discover_tests(neograph_postgres_v3_store_tests TEST_PREFIX "DecodeMemoOff."
            TEST_FILTER "*ReadsDifferential*:MemoryV3DecodeMemoCanary*"
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")
    endif()
    # The conformance cases of the SQLite and PostgreSQL stores that write the v3 layout.
    if(TARGET neograph_program_tests)
        neograph_enable_decode_memo_switch(neograph_program_tests)
        neograph_discover_tests(neograph_program_tests TEST_PREFIX "DecodeMemoOff."
            TEST_FILTER "*StoreConformance.*/SQLiteV3*:MemoryV3DecodeMemoCanary*"
            PROPERTIES ENVIRONMENT "${_decode_memo_off}" LABELS "program;sqlite-v3")
        if(NEOGRAPH_BUILD_POSTGRES)
            neograph_discover_tests(neograph_program_tests TEST_PREFIX "DecodeMemoOff."
                TEST_FILTER "*StoreConformance.*/PostgreSQLV3:*StoreConformance.*/PostgreSQLV3Awaited"
                PROPERTIES ENVIRONMENT "${_decode_memo_off}" RESOURCE_LOCK postgres_test_db LABELS "program;postgres-v3")
        endif()
    endif()
endif()

if(NEOGRAPH_USE_PCH AND NOT MSVC)
    set_source_files_properties(
        native_abi_c_smoke.c
        test_harness_mcp_backend.cpp
        test_mcp_stdio_async.cpp
        test_mcp_stdio_in_graph.cpp
        test_tool_failure_contract.cpp
        test_acp_server.cpp
        test_program_step_plan.cpp
        test_program_plan_intake.cpp
        test_program_task_graph_proposal.cpp
        test_corpus.cpp
        test_graph_upgrade.cpp
        test_schema_evolution.cpp
        test_sqlite_runtime_stores.cpp
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    neograph_enable_stl_pch(neograph_tests WITH_GTEST)
    neograph_enable_stl_pch(neograph_program_tests WITH_GTEST)
endif()
