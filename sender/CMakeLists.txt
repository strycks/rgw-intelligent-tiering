# SPDX-License-Identifier: LGPL-2.1-or-later
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)

add_library(access_wire STATIC access_wire.c)
set_target_properties(access_wire PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(access_wire PUBLIC .)
target_link_libraries(access_wire PRIVATE tiering_options)
tiering_test(access_wire_test SOURCES tests/access_wire_test.cc LIBS access_wire tiering_core)
