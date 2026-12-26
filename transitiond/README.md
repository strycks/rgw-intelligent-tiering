# RGW transition daemon

The daemon accepts one binary DISCOVER or TRANSITION request per Unix socket
connection. It uses the RGW storage abstraction layer to check the object head
and move data. The optional bucket index point lookup reads OMAP and falls
back to an ordered listing when the result is ambiguous.

## Build

The repository presets build the Ceph-independent library and GoogleTest suites.
For the executable, prepare the Ceph v21.2.2 container and build tree using
the [Ceph build scripts](../tools/ceph/). From this repository run

```sh
tools/ceph/build-transitiond.sh
```

The executable is in `$CEPH_ROOT/build/bin`. Run it with the matching Ceph
libraries and RGW release. The daemon requires at least 21.2.1 because older
versions can report success after losing the final ID tag comparison.

### Known issue in Ceph

Ceph 20.2.1 and the 21.x releases up to 21.2.2 skip the final ID tag comparison for
an object that has a version ID ([issue](https://tracker.ceph.com/issues/83294),
[proposed fix](https://github.com/ceph/ceph/pull/74033)). If such a version is
deleted or its tags change while it is being moved, the deleted version comes back or
the new tags are lost, and the daemon reports `COMPLETED`. RGW's own lifecycle
transitions use the same code. Objects without a version ID are not affected. This
project uses Ceph unmodified, so the issue remains until a Ceph release contains the fix.

## Run

Copy [the example](config.example.json) to a private directory. Set the Ceph
identity, keyring and configuration paths, allowed placements and storage
classes, and create the socket and lock directory with appropriate permissions.

```sh
rgw-tier-transitiond --config /absolute/path/to/config.json
```

Wait for the JSON ready event on stdout before connecting. Send SIGTERM for a
graceful shutdown. Active operations can finish during the configured grace
period. Revalidate ambiguous results with DISCOVER before retrying.

## Disposable cluster tools

```sh
tools/ceph/build-transitiond.sh rgw-tier-transitiond-testhooks rgw-tier-index-pending-tool
```

The hooks binary reads `RGW_TIER_TRANSITIOND_TEST_PAUSE_DIR`. Create
`pretransition.arm` there to pause the next native transition. Wait for
`pretransition.reached`, then create `pretransition.release` to resume.

The pending tool issues a prepare or cancel operation on a bucket index.
Use it only on a disposable test cluster. Pair each prepare with a cancel
using the same bucket instance, object, version and tag.
