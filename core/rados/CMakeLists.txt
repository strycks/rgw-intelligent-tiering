# SPDX-License-Identifier: LGPL-2.1-or-later
find_path(RADOS_INCLUDE_DIR rados/librados.hpp)
find_library(RADOS_LIBRARY rados)

# Discover the live cases even without development headers so CTest reports skips.
add_executable(rados_store_test ../tests/store_test.cc)
target_link_libraries(rados_store_test PRIVATE tiering_fakes GTest::gmock_main)
target_compile_definitions(rados_store_test PRIVATE TIERING_RADOS_TEST)
if(RADOS_INCLUDE_DIR AND RADOS_LIBRARY)
  add_library(tiering_rados STATIC stores.cc)
  target_include_directories(tiering_rados SYSTEM PRIVATE ${RADOS_INCLUDE_DIR})
  target_link_libraries(tiering_rados PUBLIC tiering_core PRIVATE ${RADOS_LIBRARY})
  target_link_libraries(rados_store_test PRIVATE tiering_rados)
  target_include_directories(rados_store_test SYSTEM PRIVATE ${RADOS_INCLUDE_DIR})
  target_compile_definitions(rados_store_test PRIVATE TIERING_HAVE_RADOS)
else()
  message(STATUS "librados C++ development files unavailable, skipping tiering_rados")
endif()

if(TIERING_SANITIZE STREQUAL "thread")
  set(tsan_properties PROPERTIES ENVIRONMENT
      "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan.supp")
endif()
gtest_discover_tests(rados_store_test DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 60
                     ${tsan_properties})
