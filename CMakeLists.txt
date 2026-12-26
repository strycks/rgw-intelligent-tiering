# SPDX-License-Identifier: LGPL-2.1-or-later
cmake_minimum_required(VERSION 3.28)
project(rgw_intelligent_tiering LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/options.cmake)

enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)

add_subdirectory(core)
add_subdirectory(algo)
add_subdirectory(ingress)
add_subdirectory(transitiond)
add_subdirectory(agent)
add_subdirectory(sender)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME Docs.ConfigurationKeysMatchParsers
         COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_config_docs.py
                 ${CMAKE_CURRENT_SOURCE_DIR})
