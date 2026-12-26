# SPDX-License-Identifier: LGPL-2.1-or-later
include_guard(GLOBAL)
# Wait for RGW to define the admin target and its private build requirements.
function(add_transition_daemon)
  include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Targets.cmake")
endfunction()
cmake_language(DEFER CALL add_transition_daemon)
