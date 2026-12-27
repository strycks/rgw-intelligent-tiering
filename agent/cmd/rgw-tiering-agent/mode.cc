// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cstdint>
#include <iostream>
#include <optional>
#include <utility>

#include "commands.h"
#include "tiering/agent/config.h"
#include "tiering/error.h"
#include "tiering/go_json.h"
#include "tiering/rados_names.h"
#include "tiering/store.h"

namespace tiering::agent::cli {
int mode_error(const Error& error) {
  if (error.kind == ErrorKind::kInvalid) {
    return failure("read_mode", "tiering.mode object or day_seconds key is corrupt", 2);
  }
  return failure("read_mode", error.message);
}

int mode(ModeStore& store, const Config& config, std::optional<std::int64_t> day_seconds) {
  const bool setting = day_seconds.has_value();
  if (setting) {
    if (auto result = store.write_day_seconds(*day_seconds); !result) {
      return failure("write_mode", result.error().message);
    }
  } else {
    auto result = store.read_day_seconds();
    if (!result) {
      return mode_error(result.error());
    }
    day_seconds = *result;
  }
  GoJson::Object fields{{"event", setting ? "mode_set" : "mode"},
                        {"day_seconds", *day_seconds},
                        {"namespace", effective_namespace(config.base_namespace, *day_seconds)}};
  if (setting) {
    fields.emplace_back("note", "restart all ingress and agent processes");
  }
  std::cout << go_json_dump(std::move(fields)).value() << '\n';
  return 0;
}
}  // namespace tiering::agent::cli
