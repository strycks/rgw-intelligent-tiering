# SPDX-License-Identifier: LGPL-2.1-or-later
add_library(tiering_ingress STATIC src/chunk_writer.cc src/config.cc src/control_cache.cc
                                   src/counter_worker.cc src/flush_worker.cc src/flusher.cc
                                   src/manager.cc src/metrics.cc src/process_lock.cc
                                   src/receiver.cc src/retry.cc src/socket.cc)
target_include_directories(tiering_ingress PUBLIC include)
target_link_libraries(tiering_ingress PUBLIC tiering_core tiering_options)

tiering_test(ingress_config_test SOURCES tests/config_test.cc LIBS tiering_ingress)
tiering_test(ingress_control_cache_test SOURCES tests/control_cache_test.cc LIBS tiering_ingress tiering_fakes)
tiering_test(ingress_flusher_test
             SOURCES tests/flusher_test.cc tests/flusher_outcome_test.cc
                     tests/flusher_control_test.cc tests/flusher_stress_test.cc
             LIBS tiering_ingress tiering_fakes)
tiering_test(ingress_metrics_test SOURCES tests/metrics_test.cc LIBS tiering_ingress)
tiering_test(ingress_retry_test SOURCES tests/retry_test.cc LIBS tiering_ingress)
tiering_test(ingress_socket_test SOURCES tests/socket_test.cc LIBS tiering_ingress)
tiering_test(ingress_pipeline_test
             SOURCES tests/manager_test.cc tests/receiver_test.cc tests/worker_test.cc
             LIBS tiering_ingress)

if(TARGET tiering_rados)
  add_executable(rgw-tiering-ingress cmd/rgw-tiering-ingress/main.cc)
  target_link_libraries(rgw-tiering-ingress PRIVATE tiering_ingress tiering_rados tiering_flags)
else()
  message(STATUS "librados C++ development files unavailable, skipping rgw-tiering-ingress")
endif()
