# SPDX-License-Identifier: LGPL-2.1-or-later
set(AGENT_SOURCES src/assembly.cc src/config.cc src/control_cache.cc src/countersum.cc
                  src/dispatch.cc src/lane.cc src/lifecycle.cc src/transition.cc src/worker.cc
                  src/inspect.cc src/gc.cc src/job.cc src/metrics.cc src/page_readers.cc src/reaper.cc
                  src/reconcile.cc src/scheduler.cc src/thread_group.cc)
if(TIERING_FAULT_HOOKS)
  list(APPEND AGENT_SOURCES src/fault_hooks.cc)
else()
  list(APPEND AGENT_SOURCES src/fault_hooks_stub.cc)
endif()

add_library(tiering_agent STATIC ${AGENT_SOURCES})
target_include_directories(tiering_agent PUBLIC include)
target_link_libraries(tiering_agent PUBLIC tiering_core tiering_options)

tiering_test(fault_hooks_test SOURCES tests/fault_hooks_test.cc src/fault_hooks.cc
             LIBS tiering_core)
target_include_directories(fault_hooks_test PRIVATE include src)

tiering_test(agent_test SOURCES tests/assembly_test.cc tests/config_test.cc
             tests/control_cache_test.cc tests/countersum_test.cc tests/dispatch_test.cc
             tests/fault_hooks_stub_test.cc tests/job_test.cc tests/lifecycle_edge_test.cc
             tests/lifecycle_shutdown_test.cc tests/lifecycle_startup_test.cc
             tests/lifecycle_stop_test.cc tests/lifecycle_test.cc tests/metrics_test.cc
             tests/inspect_test.cc tests/pending_cache_test.cc
             tests/worker_test.cc tests/gc_test.cc tests/recovery_test.cc tests/transition_test.cc
             tests/lane_test.cc tests/lane_stress_test.cc tests/reaper_test.cc
             tests/schedule_oid_test.cc tests/scheduler_scale_test.cc
             tests/scheduler_pipeline_test.cc tests/scheduler_scale_random_test.cc
             tests/scheduler_test.cc tests/scheduler_stop_test.cc
             tests/scheduler_cache_test.cc tests/scheduler_guards_test.cc
             tests/object_oid_test.cc
             tests/reconcile_test.cc
             tests/reconcile_purge_test.cc
             LIBS tiering_agent tiering_fakes)
target_compile_definitions(agent_test PRIVATE
                           AGENT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

if(TARGET tiering_rados)
  set(agent_cmd cmd/rgw-tiering-agent)
  add_executable(rgw-tiering-agent
    ${agent_cmd}/main.cc ${agent_cmd}/start.cc ${agent_cmd}/mode.cc
    ${agent_cmd}/inspect.cc ${agent_cmd}/reconcile.cc ${agent_cmd}/eval.cc
    ${agent_cmd}/run.cc ${agent_cmd}/once.cc)
  target_link_libraries(rgw-tiering-agent PRIVATE tiering_agent tiering_rados tiering_flags)
endif()
