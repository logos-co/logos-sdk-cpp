# A module project's view of the installed package (nix/c6.nix, c6-package-consumer): find it by
# version through CMAKE_PREFIX_PATH alone, then build and run a program that includes every header
# the prefix ships, linked only to LogosSdk::sdk.
#
#   LOGOS_SDK_REQUEST           the version find_package asks for
#   LOGOS_SDK_EXACT             EXACT, or empty
#   LOGOS_SDK_EXPECTED_VERSION  the version the package must report
#   LOGOS_SDK_HEADERS           a file naming every shipped header, one path under include/ a line
cmake_minimum_required(VERSION 3.24)
project(logos_sdk_consumer LANGUAGES CXX)

find_package(LogosSdk ${LOGOS_SDK_REQUEST} ${LOGOS_SDK_EXACT} CONFIG REQUIRED)

if(NOT LogosSdk_VERSION VERSION_EQUAL LOGOS_SDK_EXPECTED_VERSION)
    message(FATAL_ERROR "LogosSdk reports version '${LogosSdk_VERSION}', not ${LOGOS_SDK_EXPECTED_VERSION}")
endif()
if(NOT TARGET LogosSdk::sdk)
    message(FATAL_ERROR "the package defines no LogosSdk::sdk")
endif()

file(STRINGS "${LOGOS_SDK_HEADERS}" _headers)
list(LENGTH _headers _count)
if(_count EQUAL 0)
    message(FATAL_ERROR "no headers listed in ${LOGOS_SDK_HEADERS}")
endif()
set(_tu "// Every header logos-sdk-cpp's prefix ships, in one translation unit.\n")
foreach(_h IN LISTS _headers)
    string(APPEND _tu "#include <${_h}>\n")
endforeach()
string(APPEND _tu "\nint main() { return 0; }\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/all_headers.cpp" "${_tu}")

add_executable(logos_sdk_consumer "${CMAKE_CURRENT_BINARY_DIR}/all_headers.cpp")
target_compile_options(logos_sdk_consumer PRIVATE -Wall -Wextra -Wpedantic -Werror)
set_target_properties(logos_sdk_consumer PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_link_libraries(logos_sdk_consumer PRIVATE LogosSdk::sdk)
