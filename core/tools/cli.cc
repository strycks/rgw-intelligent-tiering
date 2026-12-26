// SPDX-License-Identifier: LGPL-2.1-or-later
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <random>
#include <string>
#include <system_error>

#include "flags.h"
#include "tiering/clock.h"
#include "tiering/go_json.h"
#include "tiering/socket_transition_client.h"
#include "tiering/storage_key.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace tiering::tools {
int print_response(const TransitionResponse& response) {
  const auto snapshot = response.snapshot.value_or(ObjectSnapshot{});
  int flags = (response.snapshot ? kTransitionSnapshotPresent : 0) |
              (snapshot.has_id_tag ? kTransitionSnapshotIdTagReal : 0) |
              (snapshot.is_current ? kTransitionSnapshotIsCurrent : 0);
  auto output = go_json_dump(GoJson::object({{"outcome", transition_outcome_name(response.outcome)},
                                             {"error_code", response.error_code},
                                             {"mtime_ns", std::to_string(snapshot.mtime_ns)},
                                             {"olh_epoch", snapshot.olh_epoch},
                                             {"size", snapshot.size},
                                             {"storage_class", snapshot.storage_class},
                                             {"duration_us", response.duration_us},
                                             {"message", response.message},
                                             {"snapshot_flags", flags},
                                             {"snapshot_present", response.snapshot.has_value()},
                                             {"id_tag_real", snapshot.has_id_tag},
                                             {"is_current", snapshot.is_current},
                                             {"job_id", response.job_id}}));
  if (!output) {
    std::cerr << "Error formatting JSON: " << output.error().message << "\n";
    return 4;
  }
  std::cout << *output << "\n";
  switch (response.outcome) {
    case TransitionOutcome::kDiscovered:
    case TransitionOutcome::kCompleted:
    case TransitionOutcome::kAlreadyInTarget:
      return 0;
    case TransitionOutcome::kStale:
      return 2;
    case TransitionOutcome::kNotFound:
      return 3;
    default:
      return 4;
  }
}
}  // namespace tiering::tools

int main(int argc, char** argv) {
  using namespace tiering;
  using namespace tiering::tools;
  using namespace std::chrono;
  Flags flags{{"op", {"transition", "Operation: 'discover' or 'transition'"}},
              {"job-id", {"", "Job ID (default: auto-generated timestamp + random)"}},
              {"tenant", {"", "Tenant ID (optional)"}},
              {"bucket", {"", "Bucket name (mandatory)"}},
              {"bucket-id", {"", "Bucket instance ID (mandatory)"}},
              {"object", {"", "Object name (mandatory)"}},
              {"version-id", {"", "Version ID (empty or 'null' for unversioned)"}},
              {"target", {"", "Target storage class (for transition)"}},
              {"expected-mtime-ns", {"", "Expected mtime in nanoseconds since epoch"}}};
  nanoseconds timeout = 30min;
  if (auto status = parse_flags(argc, argv, flags, timeout)) {
    return *status;
  }
  auto get = [&](const std::string& name) -> const std::string& { return flags.at(name).value; };
  if (get("bucket").empty() || get("bucket-id").empty() || get("object").empty()) {
    std::cerr << "Error: --bucket, --bucket-id, and --object are required\n";
    return 4;
  }
  const auto& op = get("op");
  bool discover = op == "discover" || op == "DISCOVER";
  if (!discover && op != "transition" && op != "TRANSITION") {
    std::cerr << "Error: invalid --op \"" << op << "\" (must be discover or transition)\n";
    return 4;
  }
  SystemClock clock;
  TransitionRequest request;
  request.job_id = get("job-id");
  if (request.job_id.empty()) {
    request.job_id =
        std::format("job-{}-{:08x}", floor<seconds>(clock.now()).time_since_epoch().count(),
                    std::random_device{}());
  }
  const auto& mtime = get("expected-mtime-ns");
  if (!mtime.empty()) {
    std::uint64_t value = 0;
    auto result = std::from_chars(mtime.data(), mtime.data() + mtime.size(), value);
    if (result.ec != std::errc{} || result.ptr != mtime.data() + mtime.size()) {
      std::cerr << "Error: invalid --expected-mtime-ns \"" << mtime
                << "\": strconv.ParseUint: parsing \"" << mtime << "\": "
                << (result.ec == std::errc::result_out_of_range ? "value out of range"
                                                                : "invalid syntax")
                << "\n";
      return 4;
    }
    request.expected_mtime_ns = value;
  }
  auto key = build_transition_storage_key(get("object"), get("version-id"));
  if (!key) {
    std::cerr << "Error: constructing storage key: " << key.error().message << "\n";
    return 4;
  }
  request.object = {{get("tenant"), get("bucket-id")}, *key};
  request.bucket_name = get("bucket");
  request.target_storage_class = get("target");
  SocketTransitionClient client(get("socket"), clock);
  auto response =
      discover ? client.discover(request, timeout, {}) : client.transition(request, timeout, {});
  if (!response) {
    std::cerr << "Transport/daemon error: " << response.error().message << "\n";
    return 5;
  }
  return print_response(*response);
}
