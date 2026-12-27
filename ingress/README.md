# rgw-tiering-ingress

`rgw-tiering-ingress` receives access-event datagrams from RGW over a Unix datagram socket,
aggregates per-object counts in memory, updates cumulative counters with compare-and-swap (CAS),
and inserts schedule hints with separate unconditional OMAP sets.

See [design/ingress.md](../docs/design/ingress.md) for pipeline internals,
[configuration.md](../docs/configuration.md#ingress) for all keys (including the requirement to
match the agent's pools and `base_namespace`), and
[runbook.md](../docs/operations/runbook.md#ingress-errors-and-exit-codes) for metrics, errors,
and exit codes.

## Build

The core library and unit tests build without `librados`. When `librados` C++ development headers
and libraries are installed, CMake also builds `rgw-tiering-ingress`.

```sh
cmake --preset release && cmake --build --preset release --target rgw-tiering-ingress
```

## Run

Minimal configuration and CephX setup live in
[deployment.md](../docs/operations/deployment.md#steps-57-configure-and-start-services). Run the
installed binary with its private config under `tier-ingress` (or run
`build-release/ingress/rgw-tiering-ingress` with your own config):

```sh
sudo -u tier-ingress /opt/rgw-tiering/rgw-tiering-ingress --config /opt/rgw-tiering/ingress/config.json
```

Send `SIGINT` or `SIGTERM` for graceful shutdown; unread kernel socket datagrams are not drained
even on exit `0`.

## Tests

Unit tests run via CTest (`ingress_*_test`). Cluster tests live in `tests/test_ingress.py` (and
end-to-end count checks in `tests/test_access_counts.py`) and run with `pytest` against a
disposable Ceph cluster on dedicated temporary pools.
