# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_core INTERFACE)
target_include_directories(tiering_core INTERFACE include)
target_link_libraries(tiering_core INTERFACE tiering_options)

tiering_test(core_test SOURCES tests/error_test.cc LIBS tiering_core)
