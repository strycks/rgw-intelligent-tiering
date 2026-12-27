# SPDX-License-Identifier: LGPL-2.1-or-later
# Compile options shared by every target, through the tiering_options interface library.
set(TIERING_SANITIZE "" CACHE STRING "Sanitizers to enable, for example address,undefined")
option(TIERING_FAULT_HOOKS "Compile in agent fault injection hooks" OFF)

add_library(tiering_options INTERFACE)
target_compile_options(tiering_options INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror
  # Disable fused multiply-add contraction (see docs/adr/0010-native-math-and-random.md).
  -ffp-contract=off)

if(TIERING_SANITIZE)
  target_compile_options(tiering_options INTERFACE
    -fsanitize=${TIERING_SANITIZE} -fno-omit-frame-pointer)
  target_link_options(tiering_options INTERFACE -fsanitize=${TIERING_SANITIZE})
endif()

# tiering_test(<name> SOURCES ... LIBS ...): builds and registers a GoogleTest binary.
function(tiering_test name)
  cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
  add_executable(${name} ${ARG_SOURCES})
  target_link_libraries(${name} PRIVATE tiering_options ${ARG_LIBS} GTest::gmock_main)
  gtest_discover_tests(${name} DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 60)
endfunction()
