# SPDX-License-Identifier: LGPL-2.1-or-later
find_package(Threads REQUIRED)

add_library(tiering_core STATIC src/access_event.cc src/bucket_control.cc src/clock.cc
                                src/fake_clock.cc src/interfaces.cc src/rados_names.cc
                                src/storage_key.cc src/tiering_state.cc src/transition_protocol.cc)
target_include_directories(tiering_core PUBLIC include)
target_link_libraries(tiering_core PUBLIC tiering_options Threads::Threads)

tiering_test(core_test SOURCES tests/access_event_test.cc tests/bucket_control_test.cc
             tests/clock_test.cc tests/error_test.cc tests/rados_names_test.cc
             tests/storage_key_test.cc tests/tiering_state_test.cc tests/transition_protocol_test.cc
             LIBS tiering_core)
