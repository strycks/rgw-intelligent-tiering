# 0007. Simulator manifest v4

Status: accepted

## Context

The Go simulator recorded `go_version` and an embedded `agentsnap_snapshot` inside
`rgw-tiering-algo/manifest/v3`. In Go, the simulator kept a separate copy of the agent's policy
code and used `agentsnap_snapshot` to prove which agent commit and files were copied.

## Decision

The C++ simulator uses schema `rgw-tiering-algo/manifest/v4`:

- `go_version` is replaced by `compiler`, recording the compiler ID and version from the build.
- `agentsnap_snapshot` is dropped because both the agent and the simulator link the same `core`
  library directly; `simulator_revision` already identifies the policy code.
- `simulator_revision` and `vcs_modified` come from `git` at build time through a generated header
  that is rewritten only when its content changes. Without git metadata, they are `"unknown"` and
  `null`.
- All other manifest fields, their order, and their validation checks stay unchanged.
- A `manifest/v3` document is rejected with `read manifest.json: field "compiler" is missing`,
  because required v4 fields are decoded before comparing schemas.
- In `report.md`, the metadata line `Go Version` becomes `Compiler`. Nothing else in the report
  changes.

In `proposed_policy.json`, `also_matches` is `[]` where Go wrote `null` because the base policy had
left it out. Our policy reader rejects `null`, so the agent can load a proposed policy as it is.

On the command line, filesystem errors may use the platform's wording for the operating system
reason, and control bytes or invalid UTF-8 in quoted arguments use JSON escaping instead of Go's
`%q` byte escapes.
