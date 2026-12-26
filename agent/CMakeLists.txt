# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_agent STATIC src/config.cc src/control_cache.cc src/countersum.cc src/dispatch.cc
                                 src/lane.cc src/transition.cc src/worker.cc src/gc.cc src/job.cc
                                 src/metrics.cc src/page_readers.cc src/reaper.cc src/scheduler.cc
                                 src/thread_group.cc)
target_include_directories(tiering_agent PUBLIC include)
target_link_libraries(tiering_agent PUBLIC tiering_core tiering_options)

tiering_test(agent_test SOURCES tests/config_test.cc tests/control_cache_test.cc tests/countersum_test.cc
             tests/dispatch_test.cc tests/job_test.cc tests/metrics_test.cc tests/pending_cache_test.cc
             tests/worker_test.cc tests/gc_test.cc tests/recovery_test.cc tests/transition_test.cc
             tests/lane_test.cc tests/lane_stress_test.cc tests/reaper_test.cc
             tests/schedule_oid_test.cc tests/scheduler_scale_test.cc tests/scheduler_test.cc
             LIBS tiering_agent tiering_fakes)
target_compile_definitions(agent_test PRIVATE
                           AGENT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
