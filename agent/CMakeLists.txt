# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_agent STATIC src/config.cc src/control_cache.cc src/countersum.cc src/dispatch.cc
                                 src/job.cc src/metrics.cc)
target_include_directories(tiering_agent PUBLIC include)
target_link_libraries(tiering_agent PUBLIC tiering_core tiering_options)

tiering_test(agent_test SOURCES tests/config_test.cc tests/control_cache_test.cc tests/countersum_test.cc
             tests/dispatch_test.cc tests/job_test.cc tests/metrics_test.cc tests/pending_cache_test.cc
             LIBS tiering_agent tiering_fakes)
