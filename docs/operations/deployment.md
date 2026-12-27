# Deployment and lifecycle

This guide covers installing, upgrading, switching day length, and cleanly removing the tiering
components on a Ceph cluster (v21.2.1 or later; see the Ceph version-ID defect in
[design/transitiond.md](../design/transitiond.md#known-limits)).

Configuration keys and limits live in [configuration.md](../configuration.md). Set `CEPH_CONF`
and `LD_LIBRARY_PATH` if Ceph binaries or libraries are outside the default system paths.

## 1. Ceph users and capabilities

This single-zone example uses separate service accounts and CephX users. Run the blocks
in Bash with `set -euo pipefail` and `umask 077`, in a private directory on an admin host.
Use trusted Ceph library paths only. Stop on any unexpected output.

| CephX user | OSD scope tested with monitor read access |
|---|---|
| `client.rgw-tier-ingress` | Read mode, maintain controls and counters, insert hints |
| `client.rgw-tier-agent` | Read mode, maintain all four stores including purge |
| `client.rgw-tier-transition` | Read zone and bucket metadata with class reads, use log, index and both data pools |

Use these definitions for installation and mode changes. The mode grant matches a prefix
across namespaces. Keep unrelated objects out of these pools. The SAL grants cover this
placement on Ceph 21.2.2 including multipart and versioned copies. Recheck actual pools
and paths in other zones, including any separate multipart data. No extra-pool grant was
needed for completed uploads here.

```bash
tier_caps() {
  local ns="tiering-v1-d$1"
  ingress_caps="allow r pool=tiering-state object_prefix tiering.mode, allow rw pool=tiering-control namespace=$ns, allow rw pool=tiering-cnt namespace=$ns, allow w pool=tiering-schedule namespace=$ns"
  agent_caps="allow r pool=tiering-state object_prefix tiering.mode, allow rw pool=tiering-state namespace=$ns, allow rw pool=tiering-control namespace=$ns, allow rw pool=tiering-cnt namespace=$ns, allow rw pool=tiering-schedule namespace=$ns"
}
transition_caps="allow r class-read pool=.rgw.root, allow r class-read pool=default.rgw.meta, allow rwx pool=default.rgw.buckets.index, allow rwx pool=default.rgw.buckets.data, allow rwx pool=default.rgw.buckets.cold, allow rwx pool=default.rgw.log"
```

## 2. Installation order

Install in this order so each component finds the storage and endpoints it depends on before any
access events arrive.

### Step 0: Build and install the binaries

Build instructions and prerequisites live in [README.md](../../README.md),
[sender/README.md](../../sender/README.md), [ingress/README.md](../../ingress/README.md),
[agent/README.md](../../agent/README.md), and [transitiond/README.md](../../transitiond/README.md).
From the repository root, build all five artifacts:

```sh
cmake --preset release
cmake --build --preset release --target rgw-tiering-agent rgw-tiering-ingress rgw-tier-transition-cli rgw_tiering_sender
tools/ceph/build-transitiond.sh
```

On each host running the corresponding service (or RGW), install the needed binaries into
root-owned `/opt/rgw-tiering` (`0755`). Copy `rgw_tiering_sender.so` in Step 8 instead of
overwriting it directly in place.

```sh
sudo install -d -m 0755 /opt/rgw-tiering
sudo install -m 0755 build-release/agent/rgw-tiering-agent /opt/rgw-tiering/rgw-tiering-agent
sudo install -m 0755 build-release/ingress/rgw-tiering-ingress /opt/rgw-tiering/rgw-tiering-ingress
sudo install -m 0755 build-release/core/rgw-tier-transition-cli /opt/rgw-tiering/rgw-tier-transition-cli
sudo install -m 0755 "${CEPH_ROOT:-/scratch/ceph-v21}/build/bin/rgw-tier-transitiond" /opt/rgw-tiering/rgw-tier-transitiond
```

### Step 1: Create tiering pools and cold storage pool

The four tiering pools must be dedicated replicated pools, and `control_pool` must be distinct
from the other three:

```sh
for p in tiering-state tiering-control tiering-cnt tiering-schedule; do
  ceph osd pool create "$p" 8 8
  ceph osd pool application enable "$p" rados
done
ceph osd pool create default.rgw.buckets.cold 8 8
ceph osd pool application enable default.rgw.buckets.cold rgw
```

### Step 2: Configure the placement target and storage classes

The [sender](../design/sender.md) tracks only buckets placed on `intelligent-tiering`.
Check `radosgw-admin zone get` and reuse your zone's `data_extra_pool` name (on a fresh
cluster `default.rgw.buckets.non-ec` is named by `default-placement` and created lazily
by RGW when needed):

```sh
for sc in STANDARD COLD; do
  pool=default.rgw.buckets.data
  [ "$sc" = COLD ] && pool=default.rgw.buckets.cold
  radosgw-admin zonegroup placement add --rgw-zonegroup default \
    --placement-id intelligent-tiering --storage-class "$sc"
  radosgw-admin zone placement add --rgw-zone default \
    --placement-id intelligent-tiering --storage-class "$sc" \
    --data-pool "$pool" --index-pool default.rgw.buckets.index \
    --data-extra-pool default.rgw.buckets.non-ec
done
```

Restart RGW after changing zonegroup or zone placement.

### Step 3: Create CephX users

Normally choose the day length once. This installation uses 86400 seconds.
For a 10-second test day use 10 for both grants and mode, with `close_grace_ms=1000`
and `scheduler_tick_ms=500`. Create the service identities and export their keys.

```bash
tier_caps 86400
for service in ingress agent transition; do
  var=${service}_caps
  ceph auth get-or-create "client.rgw-tier-$service" mon 'allow r' osd "${!var}" -o "$service.keyring"
done
```

On each service host provision only its own account and credentials. Use local users
`tier-ingress`, `tier-agent`, `tier-transition` with matching private groups. Under
root-owned `/opt/rgw-tiering` (0755) give each service a private directory named
`ingress`, `agent` or `transition` (0700) containing its `client.keyring` and
`config.json` (0600). Set `ceph_identity` and `keyring_path` accordingly.

Recreate these directories under root-owned `/run/rgw-tiering` (0755) at boot.
Keep each lock beside its socket. On separate hosts, arrange local socket access
for the corresponding client and use its group on the server directory.

- `ingress/` mode 2750, owner tier-ingress, group of the RGW process. Bind
  `access.sock` here and set the same full path in Lua.
- `transition/` mode 2750, owner tier-transition, group tier-agent. Bind
  `transition.sock` with `socket_mode` set to `"0660"` and point the agent there.
  Limit membership because `DISCOVER` bypasses the placement allowlist.

### Step 4: Initialize mode as administrator

Create root-owned `/opt/rgw-tiering/admin.json` (`0600`) with the same `state_pool` and
`base_namespace`, Ceph configuration, and an administrator identity and keyring. Only the
operator needs write access to the root mode object.

```json
{
  "ceph_conf": "/etc/ceph/ceph.conf",
  "ceph_identity": "client.admin",
  "keyring_path": "/etc/ceph/ceph.client.admin.keyring",
  "state_pool": "tiering-state",
  "base_namespace": "tiering-v1"
}
```

```bash
admin_agent() {
  sudo env ${LD_LIBRARY_PATH:+LD_LIBRARY_PATH="$LD_LIBRARY_PATH"} /opt/rgw-tiering/rgw-tiering-agent mode "$@" --config /opt/rgw-tiering/admin.json
}
admin_agent set --day-seconds 86400
admin_agent get
```

Verify that `day_seconds` is `86400` and `namespace` is `tiering-v1-d86400`.

### Steps 5–7: Configure and start services

Create one minimal `config.json` (`0600`) in each service's private directory under
`/opt/rgw-tiering/` and run each program as its own user with `--config` pointing to that file.
All 22 non-optional keys are required for `transitiond` (see [config.example.json](../../transitiond/config.example.json)
and [configuration.md](../configuration.md)).

1. **Transition daemon** (`/opt/rgw-tiering/transition/config.json`, owner `tier-transition`).
   Start `rgw-tier-transitiond`, wait for the `ready` JSON line on stdout, and verify discovery
   from the `tier-agent` account with `rgw-tier-transition-cli` (see
   [runbook.md](../operations/runbook.md#1-operator-commands) for the command; a missing test
   bucket returns `NOT_FOUND` with `-2002` and exit code `3`, confirming socket access and
   daemon health).

```json
{
  "socket_path": "/run/rgw-tiering/transition/transition.sock",
  "socket_mode": "0660",
  "lock_path": "/run/rgw-tiering/transition/transition.lock",
  "worker_threads": 2,
  "accept_queue_capacity": 64,
  "request_read_timeout_ms": 5000,
  "response_write_timeout_ms": 5000,
  "shutdown_grace_ms": 60000,
  "metrics_interval_ms": 10000,
  "allowed_placement_ids": ["intelligent-tiering"],
  "allowed_storage_classes": ["STANDARD", "COLD"],
  "ceph_cluster": "ceph",
  "ceph_conf": "/etc/ceph/ceph.conf",
  "ceph_identity": "client.rgw-tier-transition",
  "keyring_path": "/opt/rgw-tiering/transition/client.keyring",
  "admin_socket_path": "",
  "debug_rgw": "1/5",
  "rgw_realm": "",
  "rgw_zonegroup": "",
  "rgw_zone": "",
  "rados_osd_op_timeout_seconds": 0,
  "rados_mon_op_timeout_seconds": 5
}
```

2. **Ingress** (`/opt/rgw-tiering/ingress/config.json`, owner `tier-ingress`).
   Write a distinct [canonical ID](../configuration.md#ingress) (for example `1`) to
   `/opt/rgw-tiering/ingress/ingress-id`, start `rgw-tiering-ingress`, and wait for
   `Ingress service ready on socket:`.

```json
{
  "ingress_id_file": "/opt/rgw-tiering/ingress/ingress-id",
  "socket_path": "/run/rgw-tiering/ingress/access.sock",
  "lock_path": "/run/rgw-tiering/ingress/ingress.lock",
  "ceph_conf": "/etc/ceph/ceph.conf",
  "ceph_identity": "client.rgw-tier-ingress",
  "keyring_path": "/opt/rgw-tiering/ingress/client.keyring"
}
```

3. **Agent** (`/opt/rgw-tiering/agent/config.json`, owner `tier-agent`).
   List all active and retired ingress IDs (one per line) in `/opt/rgw-tiering/agent/ingress-ids`
   until their data is retired. Start `rgw-tiering-agent run`, size for
   [shared workers](../design/transitiond.md#known-limits), and schedule
   [reconcile](runbook.md#1-operator-commands) periodically from one instance.

```json
{
  "ceph_conf": "/etc/ceph/ceph.conf",
  "ceph_identity": "client.rgw-tier-agent",
  "keyring_path": "/opt/rgw-tiering/agent/client.keyring",
  "state_pool": "tiering-state",
  "control_pool": "tiering-control",
  "counter_pool": "tiering-cnt",
  "schedule_pool": "tiering-schedule",
  "ingress_ids_file": "/opt/rgw-tiering/agent/ingress-ids",
  "transition_socket": "/run/rgw-tiering/transition/transition.sock",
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

### Step 8: Install the sender

Stage beside the destination and rename on the same filesystem on every RGW host.
Run from the source tree.

```bash
sudo install -m 0755 build-release/sender/rgw_tiering_sender.so /opt/rgw-tiering/sender.new
sudo mv -f /opt/rgw-tiering/sender.new /opt/rgw-tiering/rgw_tiering_sender.so
```

Check for an existing script before uploading. Put the edited
`sender/postrequest.lua` at the path below with the correct module and socket paths.

```bash
radosgw-admin script get --context postrequest
```

Proceed only on explicit absence during installation. During upgrade replace only your own script.

```bash
radosgw-admin script put --context postrequest --infile /opt/rgw-tiering/postrequest.lua
```

Select the applicable tenant context for each script command (`--tenant "$tenant" --uid "$uid"`).
Restart RGW and verify a tracked operation increments the expected counter.

## 3. Upgrade order

Normally keep S3 traffic flowing. Capture fails open. Accesses during the capture gap
go uncounted, which can make an object look colder than it is. Missing counts never
damage the object. Stage replacements first to keep the gap short.

1. Suspend periodic reconcile and let active commands finish.
2. Stop ingress with SIGTERM. Check final metrics for queue drops, `dropped_delta_*`,
   `shutdown_dropped_delta`, `shutdown_incomplete` and [ambiguous writes](runbook.md#how-to-read-the-counters).
   Exhausted budgets can discard accepted events. Even exit 0 can lose unread socket
   packets without a counter. Reconcile cannot recreate lost counts. For a compatible
   upgrade in the same mode, restart upgraded ingress as soon as it exits.
3. Finish due work, stop agents with SIGTERM and await exit. Keep transitiond available
   until then. Stop it gracefully and wait for clean exit. Client timeout can leave a
   copy running. Resolve forced exits and pending moves before proceeding.
4. Upgrade remaining binaries. For sender upgrades repeat the rename in step 8, update
   the script if changed and restart each RGW in turn. Existing Lua states may still
   use the previous module.
5. Start stopped services in steps 5–7 order. Verify capture and resume scheduled jobs.

**If every count matters**, pause traffic on all gateways before step 1 and wait for
requests and postrequest hooks to finish. Ingress exposes no metric for unread packets in
the kernel Unix datagram buffer, so ensuring it is empty relies on draining gateways and
postrequest hooks first. Before stopping ingress, verify expected receipts and committed
counts (`received_packets`, `valid_events`, `committed_counter_delta`), empty worker
queues, no active keys or pending chunks, and completed flushes. Leave ingress stopped
until step 5. Resume traffic only after checking capture. A pause cannot recover earlier
losses.

When upgrading Ceph itself, verify the version-ID fencing fix status in
[design/transitiond.md](../design/transitiond.md#known-limits) and re-validate
`index_lookup = "point"` (set `"index_lookup": "list"` as a kill switch if needed).

## 4. Mode switch (`day_seconds`)

Changing day length starts over. Nothing migrates. Old counters, controls, scores,
leases and hints stay in the old namespace. Use this only for an intentional reset.

1. Use the **paused** variant of upgrade steps 1–3 in the old mode. Leave ingress
   stopped. Record the mode, grants and configuration. Account for open days, future
   hints and pending moves. Stop if work must carry over.
2. Validate [timing constraints](../configuration.md#agent) first. One second can never
   accommodate the minimum close grace (`1000` ms). For the switch from `86400` to `60`
   seconds below, `close_grace_ms` must be `< 60000` (so the default `600000` ms fails
   startup) and `scheduler_tick_ms` must be `<= 60000` (the default `60000` ms sits at
   the limit). Check every destination pool as administrator; all four commands below
   must succeed with empty output:

```bash
for p in tiering-state tiering-control tiering-cnt tiering-schedule; do
  out=$(rados -p "$p" -N tiering-v1-d60 ls)
  test -z "$out"
done
```

3. Using the definitions above, change mode and grants while stopped.

```bash
admin_agent set --day-seconds 60
admin_agent get
tier_caps 60
for service in ingress agent; do
  var=${service}_caps
  ceph auth caps "client.rgw-tier-$service" mon 'allow r' osd "${!var}" >/dev/null
done
```

4. Start services in order. Check ingress and agent startup day and namespace before
   resuming traffic or reconcile. To roll back before new writes, stop again and
   restore the saved mode, grants and configuration. After writes, switching back
   hides new counts and may revive stale leases against changed objects. Keep traffic
   paused until both histories and actual object states have been checked.

## 5. Removal

S3 can stay online while retiring capture and tiering services. Follow upgrade steps
1–3 without restarting ingress. Use the paused variant if final counts matter.
Resolve pending moves before removing credentials or pools. Remove only your scripts,
verify absence in every context and restart each RGW before deleting its module.

```bash
radosgw-admin script rm --context postrequest
radosgw-admin script get --context postrequest
radosgw-admin bucket stats | jq -r '.[] | select(.placement_rule == "intelligent-tiering") | "\(.tenant)/\(.bucket)"'
```

Keep shared or pre-existing resources. `radosgw-admin bucket list` prints names only;
use `bucket stats` as above (adding `--tenant` for tenant-scoped queries if needed) to
find every bucket placed on `intelligent-tiering`. To retire a dedicated placement target,
block new buckets on it and pause writes to affected buckets before the final
inventory. Drain outstanding operations and repeat the placement inventory across tenants.
Other placements can stay online. Migrate or retire every affected bucket, including
noncurrent versions and incomplete uploads. Drain reads before retiring their source.
Keep the target closed to new use through mapping removal and gateway restart.
Verify no users or defaults reference it. Remove and check both mappings.

```bash
radosgw-admin zone placement rm --rgw-zone default --placement-id intelligent-tiering
radosgw-admin zonegroup placement rm --rgw-zonegroup default --placement-id intelligent-tiering
radosgw-admin zone get | jq -e '.placement_pools | all(.key != "intelligent-tiering")'
radosgw-admin zonegroup get | jq -e '.placement_targets | all(.name != "intelligent-tiering")'
```

Restart RGW. Wait for garbage collection. Check every zone and namespace for remaining
references and data. In this example the cold pool listing must be empty.

```bash
rados -p default.rgw.buckets.cold ls
```

Only for dedicated, retired pools after confirming permanent loss of tiering history
is acceptable, delete the pools and service identities. Omit any shared cold pool.

```bash
for p in tiering-state tiering-control tiering-cnt tiering-schedule default.rgw.buckets.cold; do
  ceph osd pool delete "$p" "$p" --yes-i-really-really-mean-it
done
for service in ingress agent transition; do
  ceph auth del "client.rgw-tier-$service"
done
```

Check the results below (omit the cold check if retained). Expect true and explicit
script absence. Confirm inactive services and remove dedicated accounts, installed
files, sockets, locks and all private keyring copies.

```bash
ceph osd pool ls --format json | jq -e 'all(test("^tiering-(state|control|cnt|schedule)$") | not)'
ceph auth ls --format json | jq -e '.auth_dump | all(.entity | startswith("client.rgw-tier-") | not)'
radosgw-admin script get --context postrequest
ceph osd pool ls --format json | jq -e 'index("default.rgw.buckets.cold") == null'
```

## 6. Throwaway vstart cluster

A packaged vstart host (`tools/ceph/package-build.sh` and `tools/ceph/deploy-build.sh`) ships
runtime files only, not the Ceph source or build tree needed by `tools/ceph/build-transitiond.sh`.
Build `transitiond` on the build host before packaging (or copy all three targets with
`tools/ceph/deploy-transitiond.sh`), then install `/ceph/build/bin/rgw-tier-transitiond` into
`/opt/rgw-tiering/rgw-tier-transitiond` instead of reading from `${CEPH_ROOT:-/scratch/ceph-v21}/build/bin`.

After `tools/ceph/vstart.sh start` (which does not modify the calling shell or create `/etc/ceph`
files):

- Export `PATH="/ceph/build/bin:$PATH"`, `LD_LIBRARY_PATH="/ceph/build/lib"`, and
  `CEPH_CONF="/ceph/build/ceph.conf"`.
- Point `ceph_conf` in `admin.json` and the three service configs at `/ceph/build/ceph.conf`
  (readable by the service users), and point `admin.json`'s `keyring_path` at `/ceph/build/keyring`.
- To exercise the system, create a bucket with `LocationConstraint` set to
  `<zonegroup api_name>:intelligent-tiering` and `PUT` an object; default-placement traffic is
  ignored by the sender.
- Stop the tiering processes (`agent`, `ingress`, `transitiond`) before running
  `tools/ceph/vstart.sh stop`.
