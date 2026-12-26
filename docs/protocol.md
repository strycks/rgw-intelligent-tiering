# Wire and storage protocol

This document specifies the binary wire formats, storage key encoding, hashing rules, and RADOS
OMAP layouts shared by `sender`, `ingress`, `agent`, and `transitiond`. All multi-byte integers
are unsigned **big-endian** unless noted as signed two's-complement (`i32be`, `i64be`).

Every worked example below comes from the golden test vectors in `core/tests/` and was checked
against the real `core` encoders and decoders.

Notation:

```text
LP(x) = u32be(byte_length(x)) || exact_bytes(x)
```

---

## 1. Sender datagram (`RGWA` v1)

The [sender](design/sender.md) sends one datagram per eligible S3 access over an `AF_UNIX`
`SOCK_DGRAM` socket to [ingress](design/ingress.md).

### 1.1. Header (12 bytes)

| Offset | Size | Type | Field | Value / rule |
|---:|---:|---|---|---|
| 0 | 4 | ASCII | `magic` | `"RGWA"` (`52 47 57 41`) |
| 4 | 1 | u8 | `version` | `0x01` |
| 5 | 1 | u8 | `flags` | `0x00` |
| 6 | 2 | u16be | `reserved` | `0x0000` |
| 8 | 4 | u32be | `payload_len` | `1..limit` (`limit` defaults to `4096`; `0` or `> 4096` clamps to `4096`) |

Total datagram size is `12 + payload_len` (at most `4108` bytes). Packets shorter than 12 bytes,
with wrong header constants, or whose length does not equal `12 + payload_len` are dropped.

### 1.2. Payload

```text
payload = LP(tenant)
       || LP(bucket_instance)
       || LP(bucket_name)
       || LP(object_name)
       || u8 kind
       || LP(instance)
```

| Field | Rules |
|---|---|
| `tenant` | May be empty. No `0x00` or `0xFF`. |
| `bucket_instance` | Non-empty. No `0x00` or `0xFF`. |
| `bucket_name` | Non-empty. No `0x00` or `0xFF`. |
| `object_name` | Non-empty, valid UTF-8 (RFC 3629). No `0x00` or `0xFF`. |
| `kind` | `'u'` (`0x75`) for unversioned/null; `'v'` (`0x76`) for a non-null version ID. |
| `instance` | Empty for `'u'`; non-empty and not literal `"null"` for `'v'`. No `0x00` or `0xFF`. |

Embedded NUL bytes are rejected on both encode and decode ([ADR 0001](adr/0001-codec-differences-from-go.md)).
Eligible RGW operations are listed in [design/sender.md](design/sender.md#path-of-one-s3-request).

### 1.3. Worked examples

Minimal unversioned datagram (`tenant=""`, `bucket_instance="b"`, `bucket_name="n"`,
`object_name="o"`, `kind='u'`, `instance=""`; `payload_len = 24`, total `36` bytes):

```hex
524757410100000000000018000000000000000162000000016e000000016f7500000000
```

Versioned UTF-8 datagram (`tenant="tenant1"`, `bucket_instance="zone.123.4"`,
`bucket_name="docs"`, `object_name="tài-liệu"`, `kind='v'`, `instance="V1"`; `payload_len = 55`,
total `67` bytes):

```hex
5247574101000000000000370000000774656e616e74310000000a7a6f6e652e3132332e3400000004646f63730000000b74c3a0692d6c69e1bb877576000000025631
```

---

## 2. Transition daemon socket protocol (`RGWT` v1)

Clients talk to [`transitiond`](design/transitiond.md) over an `AF_UNIX` `SOCK_STREAM` socket.
Each connection carries at most one request and one response.

### 2.1. Header (12 bytes)

| Offset | Size | Type | Field | Value / rule |
|---:|---:|---|---|---|
| 0 | 4 | ASCII | `magic` | `"RGWT"` (`52 47 57 54`) |
| 4 | 1 | u8 | `version` | `0x01` |
| 5 | 1 | u8 | `msg_type` | `0x01` `DISCOVER`, `0x02` `TRANSITION`, `0x81` response |
| 6 | 2 | u16be | `reserved` | `0x0000` |
| 8 | 4 | u32be | `payload_len` | `<= 8192` for requests, `<= 4096` for responses |

Minimum valid payloads are 37 bytes (request) and 52 (response). Zero request length counts as
truncation. Incomplete reads and timeouts can close silently. For wire validation errors the
daemon attempts `INVALID_REQUEST` (`-EINVAL`, empty ID). See [diagnostic differences](adr/0001-codec-differences-from-go.md).

### 2.2. Request payload (`0x01` and `0x02`)

```text
payload = LP(job_id)
       || LP(tenant)
       || LP(bucket_instance)
       || LP(bucket_name)
       || LP(storage_key)
       || LP(target_storage_class)
       || u8 request_flags
       || u64be expected_mtime_ns
```

| Field | Rules |
|---|---|
| `job_id` | 1..128 bytes, printable ASCII without spaces (`0x21..0x7E`). |
| `tenant` | 0..256 bytes, no `0x00` or `0xFF`. |
| `bucket_instance` | 1..256 bytes, no `0x00` or `0xFF`. |
| `bucket_name` | 1..255 bytes, no `0x00` or `0xFF`. |
| `storage_key` | 1..4096 bytes, valid storage key `K` (section 3). |
| `target_storage_class` | Empty for `DISCOVER`. For `TRANSITION`: 1..128 bytes, ASCII `0x21..0x7E`. |
| `request_flags` | Bit 0 (`0x01`): `HAS_EXPECTED_MTIME`. Bits 1..7 must be `0`. |
| `expected_mtime_ns` | Must be `0` when bit 0 is clear. For `DISCOVER`, bit 0 and value must both be `0`. |

### 2.3. Response payload (`0x81`)

Fixed 40-byte prefix followed by three length-prefixed strings:

```text
payload = u8 outcome
       || u8 snapshot_flags
       || u16be reserved (0)
       || i32be error_code
       || u64be mtime_ns
       || u64be olh_epoch
       || u64be size
       || u64be duration_us
       || LP(storage_class)
       || LP(job_id)
       || LP(message)
```

| `snapshot_flags` bit | Mask | Meaning |
|---:|---|---|
| 0 | `0x01` | `SNAPSHOT_PRESENT`: `mtime_ns`, `olh_epoch`, `size`, and `storage_class` are valid. |
| 1 | `0x02` | `ID_TAG_REAL`: real head tag verified. A clear bit can also mean verification was skipped or mtime differed. |
| 2 | `0x04` | `IS_CURRENT`: bucket index entry is the current version. |

Bits 3..7 must be `0`. When `SNAPSHOT_PRESENT` is `0`, `mtime_ns`, `olh_epoch`, and `size` must
be `0` and `storage_class` must be empty; `ID_TAG_REAL` and `IS_CURRENT` are ignored and no
snapshot is returned ([ADR 0001](adr/0001-codec-differences-from-go.md)). `job_id` is empty or
1..128 bytes of ASCII `0x21..0x7E`; `message` is 0..512 bytes of ASCII `0x20..0x7E`.
The agent accepts an empty ID only for `OVERLOADED` or `SHUTTING_DOWN`. Snapshot
`storage_class` is length-prefixed bytes limited by remaining payload space.


| Code | Outcome | Meaning |
|---:|---|---|
| 1 | `DISCOVERED` | Snapshot read successfully. |
| 2 | `COMPLETED` | Native return `0` after observing a real tag ([fence limits](design/transitiond.md#known-limits)). |
| 3 | `ALREADY_IN_TARGET` | Daemon saw matching index and head classes before requiring a tag. |
| 4 | `STALE` | Generation mismatch or canceled publication (`-ECANCELED`, `-125`). |
| 5 | `NOT_FOUND` | Missing bucket (`error_code = -2002`), missing object/version, or delete marker (`-2`). |
| 6 | `BUSY` | Same identity is already transitioning in this daemon. |
| 7 | `OVERLOADED` | Daemon accept queue is full. |
| 8 | `RETRYABLE` | Transient failure or resharding (`-2300`). |
| 9 | `UNKNOWN` | Indeterminate result; caller must revalidate with `DISCOVER`. |
| 10 | `INVALID_REQUEST` | Protocol violation, disallowed placement, or disallowed storage class. |
| 11 | `UNSUPPORTED` | Non-current null version, missing/fake ID tag, or cloud tier. |
| 12 | `INTERNAL_ERROR` | Unclassified failure. |
| 13 | `SHUTTING_DOWN` | Daemon is stopping and did not process the request. |

Only on `DISCOVER` does the agent treat `NOT_FOUND` with `-2002` as bucket deletion.
On `TRANSITION` any `NOT_FOUND` produces an object tombstone.

### 2.4. Canonical in-flight key

Used for process-local deduplication and FNV-1a GC day spreading (`core/src/transition_protocol.cc`,
`agent/src/job.cc`):

- `transitiond` / `core` (`canonical_inflight_key`): `LP(tenant) || LP(bucket_instance) || LP(storage_key)`.
  Example `("t", "b.1", "k")` (17 bytes):

  ```hex
  000000017400000003622e31000000016b
  ```

- `agent` (`Job::inflight_key`): `LP(tenant) || LP(bucket_instance) || u64be(shard_version) || u64be(shard) || LP(key)`.

### 2.5. Worked examples

`TRANSITION` request (`job_id="job-1"`, `tenant=""`, `bucket_instance="b.1"`, `bucket_name="bk"`,
`storage_key="report\xffV1"`, `target="COLD"`, `flags=0x01`,
`expected_mtime_ns=1789203252479380042`; `payload_len = 56`, total `68` bytes):

```hex
524757540102000000000038000000056a6f622d310000000000000003622e3100000002626b000000097265706f7274ff563100000004434f4c440118d486e0e701ca4a
```

`DISCOVER` request (`job_id="job-2"`, `tenant="tenant1"`, `bucket_instance="zone.123.4"`,
`bucket_name="docs"`, `storage_key="tài-liệu"`, `target=""`, `flags=0x00`, `expected_mtime_ns=0`;
`payload_len = 70`, total `82` bytes):

```hex
524757540101000000000046000000056a6f622d320000000774656e616e74310000000a7a6f6e652e3132332e3400000004646f63730000000b74c3a0692d6c69e1bb877500000000000000000000000000
```

`COMPLETED` response (`outcome=2`, `flags=0x07`, `error_code=0`,
`mtime_ns=1789203252479380042`, `olh_epoch=0`, `size=1048576`, `duration_us=2500000`,
`storage_class="COLD"`, `job_id="job-1"`, `message=""`; `payload_len = 61`, total `73` bytes):

```hex
52475754018100000000003d020700000000000018d486e0e701ca4a0000000000000000000000000010000000000000002625a000000004434f4c44000000056a6f622d3100000000
```

`STALE` response (`outcome=4`, `flags=0x03`, `error_code=-125`,
`mtime_ns=1789203265966341986`, `olh_epoch=0`, `size=4096`, `duration_us=1200`,
`storage_class="STANDARD"`, `job_id="job-1"`, `message="mtime changed"`; `payload_len = 78`,
total `90` bytes):

```hex
52475754018100000000004e04030000ffffff8318d486e40ae47f620000000000000000000000000000100000000000000004b0000000085354414e44415244000000056a6f622d310000000d6d74696d65206368616e676564
```

---

## 3. Storage key `K`

Every OMAP key in the `counter`, `schedule`, and `state` pools uses the raw byte `0xFF` as the
version delimiter (`core/src/storage_key.cc`):

```text
unversioned / null version: K = object_name
non-null version:           K = object_name || 0xFF || version_id
```

- Valid UTF-8 never contains a solitary `0xFF` byte, so `"reportÿ123"` (`0xC3 0xBF`) and
  `"report.123"` never collide with version `"123"` of `"report"`.
- `object_name` must be non-empty valid UTF-8 with no `0x00` or `0xFF`.
- `version_id` (when present) must be non-empty, not literal `"null"`, and contain no `0x00` or
  `0xFF`. Non-UTF-8 bytes in `version_id` are accepted.
- Keys with more than one `0xFF` are rejected.

Worked examples:

| Input | Hex bytes |
|---|---|
| `("report", 'u', "")` | `7265706f7274` |
| `("report", 'v', "123")` | `7265706f7274ff313233` |
| `("tài-liệu", 'v', "V1")` | `74c3a0692d6c69e1bb8775ff5631` |

---

## 4. Hashing, namespaces, and RADOS object names

All hashes use unsigned 32-bit DJB32 starting from `5381`: `h = (h * 33 + byte) mod 2^32`
(`core/src/rados_names.cc`).

- **Worker routing (ingress memory only):** `worker_id = djb32(T + "." + B + "." + K) % worker_shard_cnt`.
- **Persisted shard:** `S = djb32(K) % num_shards`.
- **Day index:** `D = unix_seconds / day_seconds` (`unix_seconds >= 0`, `day_seconds` in `1..86400`).
- **Effective namespace:** `<base_namespace>-d<day_seconds>` (`base_namespace` matches
  `^[a-z0-9][a-z0-9-]{0,62}$`).

Worked examples (`worker_count = 4`, `num_shards = 65536`, `day = 20717` from
`unix_seconds = 1789948800`, `day_seconds = 86400`):

| `T` | `B` | `K` | `worker_hash` (`id`) | `object_hash` (`S`) | Control / State / Counter / Schedule OIDs |
|---|---|---|---:|---:|---|
| `""` | `bucket-instance` | `report` | `1241032349` (`1`) | `422451489` (`6433`) | *(routing example)* |
| `""` | `bucket-instance` | `report\xff123` | `1300322514` (`2`) | `3346296150` (`27990`) | `.bucket-instance` / `.bucket-instance.0.27990` / `.bucket-instance.0.12.27990` (`I=12`) / `20717..bucket-instance.0.27990` |
| `tenant1` | `zone.123.4` | `tài-liệu\xffV1` | `4251496254` (`2`) | `3444832101` (`63333`) | `tenant1.zone.123.4` / `tenant1.zone.123.4.3.63333` (`V=3`) / `tenant1.zone.123.4.3.7.63333` (`I=7`) / `20717.tenant1.zone.123.4.3.63333` |

`effective_namespace("tiering-v1", 60)` is `"tiering-v1-d60"`.

---

## 5. RADOS OMAP layouts

| Pool | Namespace | OID | Key | Value |
|---|---|---|---|---|
| `state_pool` | `""` (root) | `tiering.mode` | `day_seconds` | Required canonical decimal in `1..86400` (default `86400` only if object absent) |
| `control_pool` | `<base>-d<ds>` | `T.B` | Control keys (5.1) | Byte strings |
| `counter_pool` | `<base>-d<ds>` | `T.B.V.I.S` | `K` | Canonical decimal `int64` in `[0, INT64_MAX]` (no sign, space, or leading zero except `"0"`) |
| `schedule_pool` | `<base>-d<ds>` | `D.T.B.V.S` | `K` | Single ASCII byte `"1"` (`0x31`) |
| `state_pool` | `<base>-d<ds>` | `T.B.V.S` | `K` | Binary `TieringState` v1 (5.2) |

### 5.1. Bucket control (`T.B`)

Schema (`core/src/bucket_control.cc`). The codec checks neither name ASCII nor status
membership. Ingress rejects unknown status, but the worker falls through to normal handling.

| Key | Bootstrap value | Rules |
|---|---|---|
| `bucket_name` | Request bucket name | For ACTIVE, ingress rejects empty, `>1024` bytes, `0x00` or `0xFF`. RGWT caps names at 255 bytes. |
| `shard_version` | `"0"` | Canonical `uint64`. |
| `num_shards` | `"65536"` | Canonical `uint64` in `1..2^32`. |
| `reshard_status` | `"ACTIVE"` | One of `ACTIVE`, `RESHARDING`, `DELETED`, `PURGED`. |
| `target_num_shards` | `"65536"` | Canonical `uint64` in `1..2^32`. |
| `deleted_day` | *(absent)* | Required canonical non-negative `int64` for `DELETED` and `PURGED`; forbidden otherwise. |

Worked `ACTIVE` example: `bucket_name="test-bucket"`, `shard_version="0"`, `num_shards="64"`,
`reshard_status="ACTIVE"`, `target_num_shards="64"`.

Worked `DELETED` example: same five fields with `reshard_status="DELETED"` and
`deleted_day="20000"`.

### 5.2. Object tiering state (`TieringState` v1)

Fixed 44-byte base record (`core/src/tiering_state.cc`), extended when `FLAG_PENDING` (`0x02`) is
set (total `70 + len(target)` bytes):

| Offset | Size | Type | Field | Rules |
|---:|---:|---|---|---|
| 0 | 1 | u8 | `version` | `0x01` |
| 1 | 1 | u8 | `flags` | Bit 0 (`0x01`): `DELETED`; bit 1 (`0x02`): `PENDING` (mutually exclusive). Bits 2..7 must be `0`. |
| 2 | 2 | u16be | `reserved` | `0x0000` |
| 4 | 8 | u64be | `generation` | `>= 1` |
| 12 | 8 | f64be | `score` | Finite, `>= 0.0` (`-0.0` normalizes to `+0.0`). Must be `0.0` if `DELETED`. |
| 20 | 8 | i64be | `last_eval_day` | `>= 0` |
| 28 | 8 | i64be | `next_eval_day` | `-1` or `> last_eval_day`. Must be `-1` if `PENDING`; must be `> last_eval_day` if `DELETED`. |
| 36 | 8 | i64be | `last_cnt` | `>= 0` |
| 44 | 8 | u64be | `lease_until_unix_ms` | *(only if `PENDING`)* |
| 52 | 1 | u8 | `target_len` | *(only if `PENDING`)* `1..128` |
| 53 | `target_len` | ASCII | `target` | *(only if `PENDING`)* printable ASCII `0x21..0x7E` |
| `53+target_len` | 1 | u8 | `job_id_len` | *(only if `PENDING`)* must be `16` |
| `54+target_len` | 16 | ASCII | `job_id` | *(only if `PENDING`)* lowercase hex (`0-9`, `a-f`) |

Worked examples:

- **Steady** (44 bytes: `generation=7`, `score=2.5`, `last_eval_day=20720`, `next_eval_day=20725`,
  `last_cnt=42`, `deleted=false`, `pending=none`):

  ```hex
  010000000000000000000007400400000000000000000000000050f000000000000050f5000000000000002a
  ```

- **Pending** (74 bytes: `generation=8`, `score=0.75`, `last_eval_day=20720`, `next_eval_day=-1`,
  `last_cnt=42`, `lease_until_unix_ms=1790000000000`, `target="COLD"`,
  `job_id="0123456789abcdef"`):

  ```hex
  0102000000000000000000083fe800000000000000000000000050f0ffffffffffffffff000000000000002a000001a0c4506c0004434f4c441030313233343536373839616263646566
  ```

- **Deleted / tombstone** (44 bytes: `generation=9`, `score=0.0`, `last_eval_day=20721`,
  `next_eval_day=20722`, `last_cnt=50`, `deleted=true`):

  ```hex
  010100000000000000000009000000000000000000000000000050f100000000000050f20000000000000032
  ```
