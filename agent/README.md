# RGW tiering agent

The agent scans due schedule entries, sums access counters from ingress, and evaluates the
configured tier policy. It asks the transition daemon to move objects through RGW. A reconciler
repairs missing schedule entries and purges records for deleted buckets.

Build with GCC 13, CMake, Ninja, GoogleTest and the librados C++ development files installed.

```sh
cmake --preset release
cmake --build --preset release --target rgw-tiering-agent
agent=build-release/agent/rgw-tiering-agent
cfg=/etc/rgw-tiering/agent.json
"$agent" mode get --config "$cfg"
"$agent" run --config "$cfg"
```

Use a JSON file with the same pools and base namespace as ingress, one decimal ingress ID per
line in the IDs file, and the Unix socket served by the transition daemon. For example,

```json
{
  "ceph_conf": "/etc/ceph/ceph.conf",
  "ceph_identity": "client.tiering",
  "keyring_path": "/etc/ceph/ceph.client.tiering.keyring",
  "base_namespace": "tiering-v1",
  "state_pool": "tiering-state",
  "control_pool": "tiering-control",
  "counter_pool": "tiering-cnt",
  "schedule_pool": "tiering-schedule",
  "ingress_ids_file": "/etc/rgw-tiering/ingress-ids",
  "transition_socket": "/run/rgw-tiering/transition.sock",
  "policy": {
    "ewma_alpha": 0.5,
    "tiers": [
      {"storage_class": "STANDARD", "min_score": 1},
      {"storage_class": "COLD", "min_score": 0}
    ],
    "defer_days": 1,
    "max_eval_horizon_days": 30
  }
}
```

Stop the daemon with SIGINT or SIGTERM. To run one pass or inspect a key, use the bucket
instance from RGW and the hex encoding of the storage key. Here `6b6579` means `key`.

```sh
"$agent" once --config "$cfg"
"$agent" inspect --config "$cfg" --bucket-instance "$instance" --key-hex 6b6579
"$agent" eval --config "$cfg" --bucket-instance "$instance" --key-hex 6b6579
"$agent" reconcile --config "$cfg" --dry-run
```

`once` processes closed days by default. Add `--day N` to filter by schedule day or
`--include-open-day` to include today. `eval` runs a worker immediately and can move the object.
`inspect` is read-only. Omit `--dry-run` to apply reconciliation.

`mode set --config "$cfg" --day-seconds 86400` changes the shared day length. Changing it
selects a different namespace. Restart all agents and ingress processes after a change.

Run program tests with `AGENT_BIN="$agent" python3 -m pytest tests/test_agent_*.py`.
Set `GO_AGENT_BIN` to compare with a reference executable. Cluster tests require the local
vstart environment and create temporary pools and buckets.
