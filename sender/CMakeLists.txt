# SPDX-License-Identifier: LGPL-2.1-or-later
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)

add_library(access_wire STATIC access_wire.c)
set_target_properties(access_wire PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(access_wire PUBLIC .)
target_link_libraries(access_wire PRIVATE tiering_options)
tiering_test(access_wire_test SOURCES tests/access_wire_test.cc LIBS access_wire tiering_core)

find_package(Lua 5.4 EXACT QUIET)
if(LUA_FOUND)
  add_library(rgw_tiering_sender MODULE rgw_tiering_sender.c)
  set_target_properties(rgw_tiering_sender PROPERTIES PREFIX "")
  target_include_directories(rgw_tiering_sender PRIVATE ${LUA_INCLUDE_DIR})
  # The host supplies Lua symbols. Loading another runtime would mix Lua states.
  target_link_libraries(rgw_tiering_sender PRIVATE tiering_options access_wire)

  tiering_test(sender_test SOURCES tests/sender_test.cc LIBS tiering_core ${LUA_LIBRARIES})
  target_include_directories(sender_test PRIVATE ${LUA_INCLUDE_DIR})
  target_compile_definitions(sender_test PRIVATE SENDER_MODULE="$<TARGET_FILE:rgw_tiering_sender>"
                             SENDER_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  add_dependencies(sender_test rgw_tiering_sender)
endif()
