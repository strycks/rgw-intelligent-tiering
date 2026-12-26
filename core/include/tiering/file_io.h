// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <filesystem>
#include <string>

#include "tiering/error.h"

namespace tiering {

// Reads the entire contents of a regular file without throwing on directories or I/O errors.
Result<std::string> read_file(const std::filesystem::path& path);

}  // namespace tiering
