# RGW access sender

[postrequest.lua](postrequest.lua) loads a C11 module in RGW after each request. It checks
the bucket placement target first (`intelligent-tiering` only) and sends one RGWA v1 datagram
to [ingress](../ingress/README.md) without retrying or affecting the S3 response. See
[design/sender.md](../docs/design/sender.md) for tracked operations, identity limits, and error
codes, and [configuration.md](../docs/configuration.md#sender) for Lua settings.

## Build and install

Install the Lua 5.4 development package matching RGW (the module uses host Lua symbols, not Ceph
linkage) and run from the project root:

```sh
cmake --preset release
cmake --build --preset release --target rgw_tiering_sender
```

Follow [deployment.md](../docs/operations/deployment.md#step-8-install-the-sender) to create
`/opt/rgw-tiering`, stage and rename `rgw_tiering_sender.so` on the same filesystem, edit
`sender/postrequest.lua` with the deployed module and socket paths (for example
`/run/rgw-tiering/ingress/access.sock` instead of the default `/run/rgw-tiering/access.sock`),
and restart RGW after upload.

Inspect the existing script before installing. A put replaces the script for that context:

```sh
radosgw-admin script get --context postrequest
radosgw-admin script put --context postrequest --infile /opt/rgw-tiering/postrequest.lua
```

RGW looks up scripts by bucket tenant. For a tenant, add `--tenant "$tenant" --uid "$uid"`
to each command. Remove the script with `radosgw-admin script rm --context postrequest`
before uninstalling the module.

## Verify

```sh
cmake --preset debug
cmake --build --preset debug --target access_wire_test sender_test rgw-tiering-ingress
ctest --preset debug -R '^(AccessWire|Sender)\.'
build-debug/sender/sender_test --gtest_output=xml:memory.xml
python3 -m pytest -q -s tests/test_sender.py
```

The XML property `peak_bytes` measured **34,517 bytes** with Lua 5.4.6 for a 4,096-byte
identity. The standalone test tracks Lua allocations with standard libraries, a synthetic
request, the adapter and the loaded module. It excludes native stack and RGW allocations.

Inside RGW v21.2.2, three PUT requests each measured **36,839 bytes** of Lua memory
immediately after sending. The measurement script kept the real bucket, HTTP and response
fields and substituted a key padded to produce a 4,096-byte identity. It sampled
`collectgarbage("count") * 1024` after the adapter returned and verified a 4,108-byte
datagram at the receiver. This is a snapshot. RGW v21 defaults to 128,000 bytes and
1,000 ms per Lua state.

Run pytest on a disposable vstart cluster as the RGW user. Configure both the default
placement and `intelligent-tiering` in the zonegroup and zone. Add the COLD storage
class to `intelligent-tiering` in both places and enable S3 Select
(`rgw_disable_s3select=false`). The tests require an empty postrequest context, permission
to create and delete pools, and the Python packages pytest, boto3 and requests.
Set `S3_ENDPOINT`, `SENDER_MODULE` or `INGRESS_BIN` to override the local endpoint or debug
build paths. The suite removes its scripts, buckets, tenant user and temporary pools.
