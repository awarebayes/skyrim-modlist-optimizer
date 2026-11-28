# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.23)
project(PerfFixes LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The plugin requires Windows x64")
endif()
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(COMMONLIB_PREFIX "" CACHE PATH "Install prefix of a prebuilt CommonLibSSE-NG")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/commonlib-options.cmake")
find_package(CommonLibSSE CONFIG REQUIRED PATHS "${COMMONLIB_PREFIX}" NO_DEFAULT_PATH)
find_package(minhook CONFIG REQUIRED)

add_library(PerfFixes SHARED plugin.cpp)
target_compile_features(PerfFixes PRIVATE cxx_std_23)
target_compile_definitions(PerfFixes PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(PerfFixes PRIVATE CommonLibSSE::CommonLibSSE minhook::minhook)
