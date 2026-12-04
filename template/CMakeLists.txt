cmake_minimum_required(VERSION 3.24)
project(greeter_module LANGUAGES CXX)

find_package(LogosSdk REQUIRED)

set(LOGOS_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH
    "Directory containing generated greeter_module bindings and C headers")
set(LOGOS_PLACEMENT "direct" CACHE STRING "Logos placement mode (direct or process)")
option(LOGOS_SHARED_RUNTIME "Link the shared C++ runtime (requires LOGOS_PLACEMENT=process)" OFF)
option(LOGOS_NO_EXCEPTIONS "Build the module with -fno-exceptions" OFF)

add_library(greeter_module SHARED
    "${LOGOS_GENERATED_DIR}/greeter_module_module.cpp"
    src/greeter_impl.cpp
)

target_include_directories(greeter_module PRIVATE "${LOGOS_GENERATED_DIR}")
target_compile_options(greeter_module PRIVATE -Wall -Wextra -Wpedantic -Werror)

set(_cfg_args
    TARGET greeter_module
    EXPORTS_MAP "${LOGOS_GENERATED_DIR}/greeter_module.map"
    EXPORTS_EXP "${LOGOS_GENERATED_DIR}/greeter_module.exp"
    PLACEMENT "${LOGOS_PLACEMENT}"
)
if(LOGOS_SHARED_RUNTIME)
    list(APPEND _cfg_args SHARED_RUNTIME)
endif()
if(LOGOS_NO_EXCEPTIONS)
    list(APPEND _cfg_args NO_EXCEPTIONS)
endif()

logos_configure_module_target(${_cfg_args})
