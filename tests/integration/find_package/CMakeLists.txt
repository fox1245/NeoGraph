# A throwaway downstream project. It knows nothing about NeoGraph's source tree
# — it only sees an install prefix, exactly like a real consumer would.
#
# If this configures, builds and runs, then `find_package(NeoGraph)` works. If
# it does not, the library is not consumable no matter how green the unit tests
# are (issue #92).
cmake_minimum_required(VERSION 3.16)
project(neograph_consumer LANGUAGES CXX)

find_package(NeoGraph CONFIG REQUIRED)

if(DEFINED NEOGRAPH_EXPECTED_ABI_SOVERSION
   AND NOT NEOGRAPH_ABI_SOVERSION STREQUAL NEOGRAPH_EXPECTED_ABI_SOVERSION)
    message(FATAL_ERROR
        "NeoGraph ABI generation mismatch: package reports "
        "${NEOGRAPH_ABI_SOVERSION}, expected ${NEOGRAPH_EXPECTED_ABI_SOVERSION}")
endif()

add_executable(consumer main.cpp)
# The consumer constructs an sp::runtime::Client itself, so it links the SchemaProvider transport
# (the libcurl backend); neograph::core alone no longer brings it.
target_link_libraries(consumer PRIVATE neograph::core SchemaProvider::transport)
if(TARGET neograph::mcp_types)
    target_link_libraries(consumer PRIVATE neograph::mcp_types)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_MCP_TYPES)
endif()
if(TARGET neograph::mcp)
    target_link_libraries(consumer PRIVATE neograph::mcp)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_MCP_CLIENT)
endif()
if(TARGET neograph::mcp_server)
    target_link_libraries(consumer PRIVATE neograph::mcp_server)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_MCP_SERVER)
endif()
if(TARGET neograph::mcp_http_server)
    target_link_libraries(consumer PRIVATE neograph::mcp_http_server)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_MCP_HTTP_SERVER)
endif()
if(TARGET neograph::mcp_sqlite)
    target_link_libraries(consumer PRIVATE neograph::mcp_sqlite)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_MCP_SQLITE)
endif()
if(TARGET neograph::a2a)
    target_link_libraries(consumer PRIVATE neograph::a2a)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_A2A)
endif()
if(TARGET neograph::acp)
    target_link_libraries(consumer PRIVATE neograph::acp)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_ACP)
endif()
if(TARGET neograph::grpc_client)
    target_link_libraries(consumer PRIVATE neograph::grpc_client)
    target_compile_definitions(consumer PRIVATE NEOGRAPH_CONSUMER_HAS_GRPC_CLIENT)
endif()
