cmake_minimum_required(VERSION 3.20)
project(neograph_cpp_native_plugin_example LANGUAGES CXX)

find_package(NeoGraph CONFIG REQUIRED)

add_library(example_cpp_plugin MODULE plugin.cpp)
target_compile_features(example_cpp_plugin PRIVATE cxx_std_20)
target_include_directories(example_cpp_plugin PRIVATE
    $<TARGET_PROPERTY:neograph::core,INTERFACE_INCLUDE_DIRECTORIES>)
set_target_properties(example_cpp_plugin PROPERTIES PREFIX "")
