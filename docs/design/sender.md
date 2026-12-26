# Access sender (`sender/`)

The sender captures successful S3 access events inside Ceph Object Gateway (RGW) and emits one
non-blocking `RGWA` v1 datagram per event to [`ingress`](ingress.md). It consists of a short Lua
adapter (`sender/postrequest.lua`) loaded in RGW's `postrequest` context and a C11 native module
(`sender/rgw_tiering_sender.so`, built from `sender/rgw_tiering_sender.c` and
`sender/access_wire.c`).

## Path of one S3 request

```mermaid
flowchart LR
    rgw["RGW request end<br/>(postrequest context)"] --> lua["postrequest.lua<br/>(pcall fail-open)"]
    lua --> gate["eligible()<br/>(rgw_tiering_sender.c)"]
    gate -- "match" --> id["read_identity()<br/>(rgw_tiering_sender.c)"]
    id --> enc["encode_packet()<br/>(access_wire.c)"]
    enc --> send["sendto MSG_DONTWAIT<br/>(AF_UNIX SOCK_DGRAM)"]
    send --> ing["ingress socket"]
```

1. **Fail-open Lua wrapper (`sender/postrequest.lua`).** The script configures `enabled`,
   `native_module_path`, `socket_path` and `max_identity_bytes`. Inside `pcall` it skips loading
   when disabled or the module path is missing or `"CHANGE-ME"`. Loader and field access errors
   leave the S3 response unchanged.
2. **Placement and operation gate (`eligible()` in `sender/rgw_tiering_sender.c`).** Checks
   `Request.Bucket.PlacementRule.Name == "intelligent-tiering"` first so traffic on all other
   buckets exits immediately. Then checks byte-exact `RGWOp`, ASCII case-insensitive HTTP method,
   and HTTP status code:

   | `Request.RGWOp` | `HTTP.Method` | `Response.HTTPStatusCode` | Extra rule |
   |---|---|---|---|
   | `get_obj` | `GET` | `200` or `206` | — |
   | `put_obj` | `PUT` | `200` | no `uploadId` query parameter |
   | `copy_obj` | `PUT` | `200` | destination object only |
   | `complete_multipart` | `POST` | `200` | — |

   Every other request is skipped, including `HEAD`, `upload_part`, `upload_part_copy`,
   `post_obj`, `delete_obj`, `multi_object_delete`, SelectObjectContent, 304, and 4xx/5xx errors.
   `Response.RGWCode` is not read.
3. **Identity extraction (`read_identity()`).** Reads `Bucket.Tenant` (nil treated as `""`),
   `Bucket.Id` (fallback `Bucket.Marker`), `Bucket.Name`, `Object.Name`, and `Object.Instance`
   (empty or literal `"null"` normalized to `""` with `kind = 'u'`; otherwise `kind = 'v'`).
   Strings stay rooted on the Lua stack until encoding finishes because RGW fields may come from
   metamethods with no other references.
4. **Socket path check and encoding (`record()`, `access_wire.c`).** Rejects `socket_path` if
   empty, relative, containing an embedded NUL byte (see [ADR 0006](../adr/0006-sender-socket-path.md)),
   or `>= sizeof(sockaddr_un.sun_path)` (108 bytes, so max 107 bytes). `encode_packet()` validates
   required fields, rejects raw `0xFF` bytes in all five fields, validates UTF-8 on `object_name`
   (RFC 3629: no overlongs, surrogates, or values above `U+10FFFF`), rejects embedded NUL bytes,
   validates `kind` and `instance`, and checks payload size against `min(limit, 4096)` (values
   `<= 0` use `4096`). Errors are reported in the same order as `core/src/access_event.cc`.
5. **Non-blocking dispatch (`dispatch()`).** Opens an `AF_UNIX` `SOCK_DGRAM | SOCK_CLOEXEC |
   SOCK_NONBLOCK` socket, calls `sendto(..., MSG_DONTWAIT, ...)`, closes the socket, and returns
   `(ok, code, errno)` to Lua. No Lua API calls happen inside `dispatch()` so a Lua error cannot
   jump past `close()`.

## Threads, queues, and memory

- The sender creates no threads and keeps no global mutable state or queues. Every call runs
  synchronously on the RGW worker thread that served the request.
- The stack packet holds a 4108-byte array and a `size_t` length. See the [Lua memory
  measurements](../../sender/README.md#verify).

## Crash and failure behavior

- **Missing ingress socket, full kernel datagram queue, invalid identity, or Lua error.** The
  event is dropped without retry and without failing or blocking the S3 request.
- **No durable buffering.** If ingress is stopped or restarted, events sent during the gap are
  lost. Losing the only access can leave an object unevaluated indefinitely.
- **Return codes for diagnostics.** `record_access(Request, cfg)` returns `(bool, code, errno)`
  where `code` is `"sent"`, `"skipped"`, `"invalid_arguments"`, `"invalid_socket_path"`,
  `"socket_path_too_long"`, `"encode_error"`, `"socket_error"`, or `"send_error"`. `encode_error`
  sets `errno` to the `enum wire_status` value (`access_wire.h`).

## Design choices and alternatives rejected

- **C11 native module.** The module encodes into a fixed buffer and calls Unix `sendto`.
- **Unix datagram socket instead of linking `librados` into RGW.** Keeps S3 latency insulated from
  OSD/MON stalls and avoids adding a RADOS connection per RGW Lua state.
- **Placement gate.** After module loading, the sender reads Bucket, PlacementRule and Name
  before checking operation and identity.
- **Reject embedded NUL in `socket_path`.** Copying raw Lua bytes into `sockaddr_un.sun_path`
  would otherwise let the kernel truncate at the first NUL and deliver to a different path.
- **No persistent socket descriptor.** Opening and closing a datagram fd per call avoids global
  mutable state and handles ingress restarts (new socket inode) automatically.

## Known limits

- **CopyObject source is not counted.** `copy_obj` records only the destination object;
  `upload_part_copy` records nothing, because RGW's Lua `Request.CopyFrom` does not expose the
  source bucket instance ID.
- **Browser-form POST uploads are not counted.** RGW does not expose the new object's version ID
  to Lua for `post_obj`. Such objects enter tiering on their first later counted access.
- **Deletes are not events.** `delete_obj`, `multi_object_delete`, and delete markers emit no
  datagram; the agent discovers deletions during evaluation via `transitiond` `NOT_FOUND`.
- **Late CopyObject failures can be counted.** With `rgw_copy_obj_progress`, RGW can emit HTTP
  `200` before the copy fails; `postrequest` still sees status `200`.
- **Identity size limit.** Total encoded payload is capped at `4096` bytes (`MAX_IDENTITY`).
- **Hardcoded placement target name.** Only buckets whose placement rule name is literally
  `"intelligent-tiering"` are tracked (`rgw_tiering_sender.c:30`).
- **Async script reload in RGW.** Installing or removing `postrequest` scripts via
  `radosgw-admin` takes effect asynchronously in RGW's background bytecode loader.
- **Per-call cost.** Dispatch opens and closes a fresh socket for each encoded event.
