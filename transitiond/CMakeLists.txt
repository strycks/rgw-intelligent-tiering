# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(transitiond STATIC
  daemon/classify.cc daemon/config.cc daemon/index_lookup.cc daemon/inflight.cc
  daemon/json_line.cc daemon/log_sink.cc daemon/metrics.cc daemon/protocol.cc
  daemon/signals.cc daemon/socket_io.cc)
target_include_directories(transitiond PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(transitiond PUBLIC tiering_options)

foreach(module bounded_queue classify config index_lookup inflight json_line log_sink
               metrics protocol signals socket_io stop_signal test_hooks)
  tiering_test(transitiond_${module}_test SOURCES tests/${module}_test.cc LIBS transitiond)
endforeach()
target_compile_definitions(transitiond_config_test PRIVATE
  TRANSITIOND_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_sources(transitiond_test_hooks_test PRIVATE daemon/test_hooks.cc)
target_compile_definitions(transitiond_test_hooks_test PRIVATE TRANSITIOND_TEST_HOOKS=1)

# Fault injection replaces the same allocation functions that sanitizers intercept.
if(NOT TIERING_SANITIZE)
  tiering_test(transitiond_log_sink_alloc_test SOURCES tests/log_sink_alloc_test.cc LIBS transitiond)
  target_link_options(transitiond_log_sink_alloc_test PRIVATE -Wl,--wrap=_Znwm,--wrap=_Znam)
endif()
