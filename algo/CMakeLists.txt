# SPDX-License-Identifier: LGPL-2.1-or-later
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(tiering_algo STATIC src/go_rand.cc src/trace.cc)
target_include_directories(tiering_algo PUBLIC include)
target_link_libraries(tiering_algo PUBLIC tiering_core tiering_options ZLIB::ZLIB OpenSSL::Crypto)

tiering_test(algo_test SOURCES tests/go_rand_test.cc tests/trace_test.cc LIBS tiering_algo)
target_compile_definitions(algo_test PRIVATE
                           TIERING_ALGO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
