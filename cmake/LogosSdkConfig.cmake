# LogosSdkConfig.cmake: CMake package configuration for logos-sdk-cpp (stepSDK-plan §4.4).
#
# Provides:
#   - LogosSdk::sdk          INTERFACE target (C++20, SDK + core C headers, Threads::Threads)
#   - LOGOS_SDK_INCLUDE_DIR  include directory containing <logos/sdk/sdk.hpp>, <logos_types.h> and the
#                            C headers the shipped renders in <logos/sdk/gen/> include
#   - LOGOS_CPP_GEN          path to `logos-cpp-gen`
#   - LOGOS_MODULE_CHECK     path to `logos-module-check`
#   - logos_configure_module_target(...) helper applying §4.4 visibility, export lists,
#     static C++ runtime (Q9(a)), -fno-gnu-unique (GCC only), and P2 placement enforcement.
#
# Its version file, LogosSdkConfigVersion.cmake, is written beside it when the package is built
# (nix/c6.nix, from VERSION).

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
    # [DECISIONS G106, G900] A phone runs one process: the app's, where every module is linked in and
    # registered direct_static. There is no Module Host to place a module in, so no shared C++ runtime either.
    if((ANDROID OR IOS) AND ARG_PLACEMENT STREQUAL "process")
        message(FATAL_ERROR "logos_configure_module_target: PLACEMENT process has no host on Android or iOS, where a module runs in the app's process (DECISIONS G106, G900)")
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
        if(IOS)
            # The app embeds the library and finds it through its own run paths: the install name is
            # @rpath/<file>, whatever CMP0042 is set to (DECISIONS I47). A project's INSTALL_NAME_DIR still
            # wins, and mobile-audit refuses the result (G910).
            set_target_properties(${ARG_TARGET} PROPERTIES MACOSX_RPATH ON)
        endif()
        # macOS and iOS: the system's libc++ (/usr/lib/libc++.1.dylib), the only C++ runtime there is.
        if(ARG_EXPORTS_EXP)
            target_link_options(${ARG_TARGET} PRIVATE
                "-Wl,-exported_symbols_list,${ARG_EXPORTS_EXP}"
            )
        endif()
    elseif(ANDROID)
        # The NDK's clang: -static-libstdc++ links its static libc++ (libc++_static, libc++abi) whatever
        # ANDROID_STL says, so the library needs no libc++_shared.so (Q9(a), DECISIONS I46). Each module in
        # the app's process then has a copy of its own, which is safe as on Linux: nothing C++ crosses a
        # module's boundary, and the runtime's symbols are hidden by --exclude-libs and the version script.
        # The NDK has no libgcc; its unwinder is linked statically already, so there is no -static-libgcc.
        # Android 15 devices may use 16 KiB pages: every segment is aligned to them, as NDK r28 and later
        # do anyway.
        target_link_options(${ARG_TARGET} PRIVATE
            "-Wl,-z,defs"
            "-static-libstdc++"
            "-Wl,--exclude-libs,ALL"
            "-Wl,-z,max-page-size=16384"
        )
        if(ARG_EXPORTS_MAP)
            target_link_options(${ARG_TARGET} PRIVATE
                "-Wl,--version-script=${ARG_EXPORTS_MAP}"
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
