# LogosSdkConfig.cmake: CMake package configuration for logos-sdk-cpp (stepSDK-plan §4.4).
#
# Provides:
#   - LogosSdk::sdk          INTERFACE target (C++20, SDK + core C headers, Threads::Threads)
#   - LOGOS_SDK_INCLUDE_DIR  include directory containing <logos/sdk/sdk.hpp> and <logos_types.h>
#   - LOGOS_CPP_GEN          path to `logos-cpp-gen`
#   - LOGOS_MODULE_CHECK     path to `logos-module-check`
#   - logos_configure_module_target(...) helper applying §4.4 visibility, export lists,
#     static C++ runtime (Q9(a)), -fno-gnu-unique (GCC only), and P2 placement enforcement.

include_guard(GLOBAL)

include(CMakeFindDependencyMacro)
find_dependency(Threads)

get_filename_component(_LOGOS_SDK_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(LOGOS_SDK_INCLUDE_DIR "${_LOGOS_SDK_PREFIX}/include")
set(LOGOS_CPP_GEN "${_LOGOS_SDK_PREFIX}/bin/logos-cpp-gen")
set(LOGOS_MODULE_CHECK "${_LOGOS_SDK_PREFIX}/bin/logos-module-check")

if(NOT TARGET LogosSdk::sdk)
    add_library(LogosSdk::sdk INTERFACE IMPORTED)
    set_target_properties(LogosSdk::sdk PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${LOGOS_SDK_INCLUDE_DIR}"
        INTERFACE_COMPILE_FEATURES "cxx_std_20"
        INTERFACE_LINK_LIBRARIES "Threads::Threads"
    )
endif()

# Configures a Logos native C++ module SHARED library target according to stepSDK-plan §4.4.
#
# Usage:
#   logos_configure_module_target(
#       TARGET my_module
#       [EXPORTS_MAP path/to/my_module.map]
#       [EXPORTS_EXP path/to/my_module.exp]
#       [PLACEMENT direct|process]
#       [SHARED_RUNTIME]
#       [NO_EXCEPTIONS]
#   )
function(logos_configure_module_target)
    cmake_parse_arguments(
        ARG
        "SHARED_RUNTIME;NO_EXCEPTIONS"
        "TARGET;EXPORTS_MAP;EXPORTS_EXP;PLACEMENT"
        ""
        ${ARGN}
    )

    if(NOT ARG_TARGET)
        message(FATAL_ERROR "logos_configure_module_target: TARGET is required")
    endif()
    if(NOT ARG_PLACEMENT)
        set(ARG_PLACEMENT "direct")
    endif()
    if(NOT ARG_PLACEMENT STREQUAL "direct" AND NOT ARG_PLACEMENT STREQUAL "process")
        message(FATAL_ERROR "logos_configure_module_target: PLACEMENT must be 'direct' or 'process', got '${ARG_PLACEMENT}'")
    endif()
    if(ARG_SHARED_RUNTIME AND NOT ARG_PLACEMENT STREQUAL "process")
        message(FATAL_ERROR "logos_configure_module_target: SHARED_RUNTIME requires PLACEMENT process (stepSDK-plan §4.4 P2)")
    endif()

    target_link_libraries(${ARG_TARGET} PRIVATE LogosSdk::sdk)
    set_target_properties(${ARG_TARGET} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )

    if(ARG_NO_EXCEPTIONS)
        target_compile_options(${ARG_TARGET} PRIVATE -fno-exceptions)
    endif()

    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT APPLE)
        # Second guard against STB_GNU_UNIQUE; GCC only (Clang rejects this flag, §4.4).
        target_compile_options(${ARG_TARGET} PRIVATE -fno-gnu-unique)
    endif()

    if(APPLE)
        if(ARG_EXPORTS_EXP)
            target_link_options(${ARG_TARGET} PRIVATE
                "-Wl,-exported_symbols_list,${ARG_EXPORTS_EXP}"
            )
        endif()
    elseif(UNIX)
        target_link_options(${ARG_TARGET} PRIVATE "-Wl,-z,defs")
        if(NOT ARG_SHARED_RUNTIME)
            target_link_options(${ARG_TARGET} PRIVATE
                "-static-libstdc++"
                "-static-libgcc"
                "-Wl,--exclude-libs,ALL"
            )
        endif()
        if(ARG_EXPORTS_MAP)
            target_link_options(${ARG_TARGET} PRIVATE
                "-Wl,--version-script=${ARG_EXPORTS_MAP}"
            )
        endif()
    endif()
endfunction()
