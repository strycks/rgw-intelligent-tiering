# SPDX-License-Identifier: LGPL-2.1-or-later
# Generates build_info.h with git revision, dirty flag, and compiler identity.
# Rewrites the output file only when its contents change.

if(NOT DEFINED SOURCE_DIR OR NOT DEFINED OUTPUT_FILE)
  message(FATAL_ERROR "SOURCE_DIR and OUTPUT_FILE must be defined")
endif()

set(SIM_REV "unknown")
set(VCS_MOD "std::nullopt")

find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" rev-parse HEAD
    OUTPUT_VARIABLE GIT_HEAD_OUT
    ERROR_QUIET
    RESULT_VARIABLE GIT_HEAD_RC
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(GIT_HEAD_RC EQUAL 0 AND NOT "${GIT_HEAD_OUT}" STREQUAL "")
    set(SIM_REV "${GIT_HEAD_OUT}")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" status --porcelain
      OUTPUT_VARIABLE GIT_STATUS_OUT
      ERROR_QUIET
      RESULT_VARIABLE GIT_STATUS_RC)
    if(GIT_STATUS_RC EQUAL 0)
      string(STRIP "${GIT_STATUS_OUT}" GIT_STATUS_STRIPPED)
      if("${GIT_STATUS_STRIPPED}" STREQUAL "")
        set(VCS_MOD "false")
      else()
        set(VCS_MOD "true")
      endif()
    endif()
  endif()
endif()

set(COMPILER_STR "${COMPILER_ID} ${COMPILER_VERSION}")
string(STRIP "${COMPILER_STR}" COMPILER_STR)
if("${COMPILER_STR}" STREQUAL "")
  set(COMPILER_STR "unknown")
endif()
string(REPLACE "\\" "\\\\" COMPILER_STR "${COMPILER_STR}")
string(REPLACE "\"" "\\\"" COMPILER_STR "${COMPILER_STR}")
string(REPLACE "\\" "\\\\" SIM_REV "${SIM_REV}")
string(REPLACE "\"" "\\\"" SIM_REV "${SIM_REV}")

set(NEW_CONTENT "// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <optional>
#include <string_view>

namespace tiering::algo::build_info {

inline constexpr std::string_view kSimulatorRevision = \"${SIM_REV}\";
inline constexpr std::optional<bool> kVcsModified = ${VCS_MOD};
inline constexpr std::string_view kCompiler = \"${COMPILER_STR}\";

}  // namespace tiering::algo::build_info
")

get_filename_component(OUT_DIR "${OUTPUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${OUT_DIR}")

set(OLD_CONTENT "")
if(EXISTS "${OUTPUT_FILE}")
  file(READ "${OUTPUT_FILE}" OLD_CONTENT)
endif()

if(NOT "${OLD_CONTENT}" STREQUAL "${NEW_CONTENT}")
  file(WRITE "${OUTPUT_FILE}" "${NEW_CONTENT}")
endif()
