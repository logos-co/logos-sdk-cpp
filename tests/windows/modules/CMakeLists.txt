# tests/windows/modules/CMakeLists.txt: the test modules that `lcn-conform` runs on Linux and macOS, as DLLs, built the way
# a module's own project builds one: `find_package(LogosSdk)` and `logos_configure_module_target`.
#
#   LOGOS_TEST_MODULES       a list of `name|implementation|rendered directory|output directory`
#   LOGOS_TEST_INCLUDES      a list of include directories, for all of them
cmake_minimum_required(VERSION 3.24)
project(logos_sdk_test_modules LANGUAGES CXX)

find_package(LogosSdk REQUIRED)
option(LOGOS_NO_EXCEPTIONS "Build the modules with -fno-exceptions" OFF)

set(_no_exceptions "")
if(LOGOS_NO_EXCEPTIONS)
    set(_no_exceptions NO_EXCEPTIONS)
endif()

foreach(_module IN LISTS LOGOS_TEST_MODULES)
    string(REPLACE "|" ";" _parts "${_module}")
    list(GET _parts 0 _name)
    list(GET _parts 1 _impl)
    list(GET _parts 2 _dir)
    list(GET _parts 3 _out)
    set(_target "${_out}_${_name}")
    add_library(${_target} SHARED
        "${_dir}/${_name}_module.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../modules/${_impl}"
    )
    # The module's own directory first: one module is rendered twice, shared and confined.
    target_include_directories(${_target} PRIVATE "${_dir}" ${LOGOS_TEST_INCLUDES})
    target_compile_options(${_target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    set_target_properties(${_target} PROPERTIES
        OUTPUT_NAME "${_name}"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${_out}"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/import/${_out}"
    )
    logos_configure_module_target(TARGET ${_target} EXPORTS_MAP "${_dir}/${_name}.map" ${_no_exceptions})
endforeach()
