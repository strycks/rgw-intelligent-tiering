# SPDX-License-Identifier: LGPL-2.1-or-later
set(daemon "${CMAKE_CURRENT_LIST_DIR}/../daemon")
function(use_rgw target)
  foreach(property COMPILE_DEFINITIONS COMPILE_OPTIONS INCLUDE_DIRECTORIES
                   SYSTEM_INCLUDE_DIRECTORIES CXX_STANDARD)
    get_target_property(value radosgw-admin ${property})
    if(value)
      set_property(TARGET ${target} PROPERTY ${property} "${value}")
    endif()
  endforeach()
  get_property(definitions DIRECTORY "${CMAKE_SOURCE_DIR}/src/rgw" PROPERTY COMPILE_DEFINITIONS)
  target_compile_options(${target} PRIVATE -Werror)
  target_compile_definitions(${target} PRIVATE ${definitions} CLS_CLIENT_HIDE_IOCTX)
  set_property(TARGET ${target} PROPERTY CXX_EXTENSIONS OFF)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/.."
    "${CMAKE_SOURCE_DIR}/src/rgw" "${CMAKE_SOURCE_DIR}/src/rgw/driver/rados")
  get_target_property(libraries radosgw-admin LINK_LIBRARIES)
  target_link_libraries(${target} PRIVATE ${libraries})
endfunction()

add_library(transitiond-common STATIC EXCLUDE_FROM_ALL
  ${daemon}/classify.cc ${daemon}/config.cc ${daemon}/index_lookup.cc
  ${daemon}/inflight.cc ${daemon}/json_line.cc ${daemon}/log_sink.cc
  ${daemon}/metrics.cc ${daemon}/protocol.cc ${daemon}/signals.cc ${daemon}/socket_io.cc)
use_rgw(transitiond-common)

set(daemon_sources
  ${daemon}/main.cc ${daemon}/sal_driver.cc ${daemon}/sal_index.cc
  ${daemon}/sal_head.cc ${daemon}/discover.cc ${daemon}/transition.cc)
add_executable(rgw-tier-transitiond EXCLUDE_FROM_ALL ${daemon_sources})
target_link_libraries(rgw-tier-transitiond PRIVATE transitiond-common)
use_rgw(rgw-tier-transitiond)
