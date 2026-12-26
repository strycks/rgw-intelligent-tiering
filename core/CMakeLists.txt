# SPDX-License-Identifier: LGPL-2.1-or-later
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)

add_library(tiering_core STATIC src/access_event.cc src/bucket_control.cc src/clock.cc
                                src/ewma.cc src/fake_clock.cc src/file_io.cc src/go_json.cc
                                src/go_math.cc src/interfaces.cc
                                src/policy.cc src/policy_json.cc src/rados_names.cc src/storage_key.cc
                                src/socket_transition_client.cc src/store_error.cc
                                src/strict_json.cc src/text.cc src/tiering_state.cc
                                src/transition_protocol.cc)
target_include_directories(tiering_core PUBLIC include)
target_link_libraries(tiering_core PUBLIC tiering_options Threads::Threads
                                          nlohmann_json::nlohmann_json)

tiering_test(core_test SOURCES tests/access_event_test.cc tests/bounded_queue_test.cc
             tests/bucket_control_test.cc tests/clock_test.cc tests/error_test.cc tests/ewma_test.cc
             tests/file_io_test.cc tests/go_json_test.cc tests/go_math_test.cc tests/policy_test.cc
             tests/rados_names_test.cc tests/storage_key_test.cc tests/strict_json_test.cc
             tests/text_test.cc tests/tiering_state_test.cc
             tests/transition_protocol_test.cc
             LIBS tiering_core)
target_compile_definitions(core_test PRIVATE
                           TIERING_CORE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

add_library(tiering_fakes STATIC src/fake_pools.cc)
target_link_libraries(tiering_fakes PUBLIC tiering_core)
tiering_test(store_test SOURCES tests/store_test.cc tests/fake_pools_test.cc LIBS tiering_fakes)
add_subdirectory(rados)

tiering_test(socket_client_test SOURCES tests/socket_transition_client_test.cc LIBS tiering_core)
target_link_options(socket_client_test PRIVATE -Wl,--wrap=send -Wl,--wrap=recv -Wl,--wrap=connect
                    -Wl,--wrap=poll -Wl,--wrap=__poll_chk -Wl,--wrap=getsockopt)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_library(tiering_flags STATIC tools/flags.cc)
target_link_libraries(tiering_flags PUBLIC tiering_core)
target_include_directories(tiering_flags PUBLIC tools)
tiering_test(flags_test SOURCES tests/flags_test.cc LIBS tiering_flags)
target_compile_definitions(flags_test PRIVATE
                           TIERING_CORE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
add_executable(rgw-tier-transition-cli tools/cli.cc)
target_link_libraries(rgw-tier-transition-cli PRIVATE tiering_flags)
add_test(NAME TransitionCli.OutputAndExitCodes
         COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/transition_cli_test.py
                 $<TARGET_FILE:rgw-tier-transition-cli>)

add_library(transition_ramp STATIC tools/ramp_input.cc tools/ramp_runner.cc tools/ramp_summary.cc)
target_link_libraries(transition_ramp PUBLIC tiering_flags)
add_executable(rgw-tier-transition-ramp tools/ramp.cc)
target_link_libraries(rgw-tier-transition-ramp PRIVATE transition_ramp)
tiering_test(ramp_test SOURCES tests/ramp_test.cc LIBS transition_ramp)
add_test(NAME RampCli.InputAndSummary
         COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/ramp_cli_test.py
                 $<TARGET_FILE:rgw-tier-transition-ramp>)
