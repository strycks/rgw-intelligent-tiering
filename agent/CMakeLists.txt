# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_agent STATIC src/job.cc src/metrics.cc src/dispatch.cc)
target_include_directories(tiering_agent PUBLIC include)
target_link_libraries(tiering_agent PUBLIC tiering_core tiering_options)

tiering_test(agent_test SOURCES tests/job_test.cc tests/metrics_test.cc tests/dispatch_test.cc LIBS tiering_agent tiering_fakes)
