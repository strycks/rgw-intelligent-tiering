# SPDX-License-Identifier: LGPL-2.1-or-later
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)

execute_process(
  COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
          -DOUTPUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/generated/tiering/algo/build_info.h
          -DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID} -DCOMPILER_VERSION=${CMAKE_CXX_COMPILER_VERSION}
          -P ${PROJECT_SOURCE_DIR}/cmake/gen_build_info.cmake)
add_custom_target(
  tiering_algo_build_info ALL
  COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
          -DOUTPUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/generated/tiering/algo/build_info.h
          -DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID} -DCOMPILER_VERSION=${CMAKE_CXX_COMPILER_VERSION}
          -P ${PROJECT_SOURCE_DIR}/cmake/gen_build_info.cmake
  BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/generated/tiering/algo/build_info.h)

add_library(tiering_algo STATIC src/aggregate.cc src/artifact_io.cc src/artifact_schema.cc
                              src/artifact_validate.cc src/config.cc src/cost.cc src/dist.cc
                              src/fast.cc src/fast_descent.cc src/fast_exact.cc
                              src/fast_grid.cc src/fast_sweep.cc src/fast_tables.cc
                              src/fullsim.cc src/fullsim_job.cc src/fullsim_results.cc
                              src/gen.cc src/go_rand.cc src/object_prices.cc src/recency.cc
                              src/report_manifest.cc src/report_markdown.cc src/report_small.cc
                              src/report_validate.cc src/trace.cc src/viterbi.cc)
add_dependencies(tiering_algo tiering_algo_build_info)
target_include_directories(tiering_algo PUBLIC include PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(tiering_algo PUBLIC tiering_core tiering_options ZLIB::ZLIB OpenSSL::Crypto)

add_executable(rgw-tiering-sim
  cmd/rgw-tiering-sim/main.cc cmd/rgw-tiering-sim/cli.cc
  cmd/rgw-tiering-sim/opt.cc cmd/rgw-tiering-sim/sweep.cc cmd/rgw-tiering-sim/simulate.cc
  cmd/rgw-tiering-sim/propose.cc cmd/rgw-tiering-sim/recency.cc cmd/rgw-tiering-sim/report.cc cmd/rgw-tiering-sim/run.cc)
target_include_directories(rgw-tiering-sim PRIVATE src)
target_link_libraries(rgw-tiering-sim PRIVATE tiering_algo tiering_flags tiering_options)

tiering_test(algo_test
             SOURCES tests/aggregate_test.cc tests/artifact_results_test.cc tests/artifact_test.cc
                     tests/fast_descent_test.cc tests/fast_grid_test.cc tests/fast_test.cc
                     tests/fast_golden_test.cc tests/fast_tables_test.cc
                     tests/fast_examples_test.cc tests/fast_sweep_test.cc
                     tests/fullsim_golden_test.cc tests/fullsim_input_test.cc
                     tests/fullsim_results_test.cc
                     tests/fullsim_job_test.cc tests/fullsim_metrics_test.cc tests/fullsim_test.cc
                     tests/cli_run_test.cc tests/cli_test.cc tests/config_test.cc tests/cost_test.cc tests/gen_test.cc
                     tests/go_rand_test.cc tests/manifest_test.cc tests/recency_test.cc
                     tests/report_small_test.cc tests/report_test.cc tests/test_oracle.cc
                     tests/test_oracle_test.cc tests/trace_test.cc tests/viterbi_test.cc
             LIBS tiering_algo)
add_dependencies(algo_test rgw-tiering-sim)
target_include_directories(algo_test PRIVATE src)
target_compile_definitions(algo_test PRIVATE
                           TIERING_ALGO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
                           TIERING_ALGO_EXAMPLE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples"
                           TIERING_SIM_BIN="$<TARGET_FILE:rgw-tiering-sim>")

option(TIERING_SWEEP_GOLDENS "Run example sweeps and full simulations against Go (release)" OFF)
if(TIERING_SWEEP_GOLDENS)
  add_test(NAME SweepGoldens COMMAND algo_test --gtest_also_run_disabled_tests
                                               --gtest_filter=SweepExamples.*)
  set_tests_properties(SweepGoldens PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
endif()
