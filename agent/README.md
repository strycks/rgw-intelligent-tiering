# RGW tiering agent

The agent scans due schedule entries, sums access counters from ingress, evaluates the configured
policy, and asks `transitiond` to move objects through RGW. `reconcile` schedules unconsumed counts
and removes tiering records for already deleted buckets (retaining the `PURGED` control record; it
does not purge RGW buckets). See [design/agent.md](../docs/design/agent.md) for architecture and
[configuration.md](../docs/configuration.md#agent) for all keys.

Build with GCC 13, CMake >= 3.28, Ninja, Python 3, `nlohmann_json` >= 3.10, zlib, OpenSSL,
GoogleTest/GoogleMock, and `librados` C++ development files installed:

```sh
cmake --preset release
cmake --build --preset release --target rgw-tiering-agent
```

`agent` and `ingress` must share the same pools and `base_namespace` (see
[configuration.md](../docs/configuration.md)). For installation, CephX grants, and minimal
configuration files, see
[deployment.md](../docs/operations/deployment.md#steps-57-configure-and-start-services). Run the
installed binary with its private config under the `tier-agent` user (or run
`build-release/agent/rgw-tiering-agent` with your own config):

```sh
agent=/opt/rgw-tiering/rgw-tiering-agent
cfg=/opt/rgw-tiering/agent/config.json
sudo -u tier-agent "$agent" mode get --config "$cfg"
sudo -u tier-agent "$agent" run --config "$cfg"
```

Stop the daemon with SIGINT or SIGTERM. For single-object commands, pass the RGW bucket instance
and hex-encoded storage key (`6b6579` is `key`; add `--tenant "$tenant"` for tenanted buckets):

```sh
sudo -u tier-agent "$agent" once --config "$cfg"
sudo -u tier-agent "$agent" inspect --config "$cfg" --bucket-instance "$instance" --key-hex 6b6579
sudo -u tier-agent "$agent" eval --config "$cfg" --bucket-instance "$instance" --key-hex 6b6579
sudo -u tier-agent "$agent" reconcile --config "$cfg" --dry-run
```

`once` processes closed days by default (optional `--day N` or `--include-open-day`). `eval`
runs immediately and can move the object. `inspect` is read-only. Omit `--dry-run` to apply
reconciliation. See [runbook.md](../docs/operations/runbook.md#1-operator-commands) for exit codes
and job results.

`mode set` only writes `day_seconds` and prints the derived namespace name; it does not check
whether the destination namespace is empty or migrate data, and switching back can reactivate old
hints, leases, and scores. Verify emptiness and follow
[mode switch](../docs/operations/deployment.md#4-mode-switch-day_seconds) as administrator.

Run program tests with `AGENT_BIN=build-release/agent/rgw-tiering-agent python3 -m pytest tests/test_agent_*.py`.
Set `GO_AGENT_BIN` to compare with a reference executable. Cluster tests require a disposable
vstart environment and create temporary pools and buckets.
