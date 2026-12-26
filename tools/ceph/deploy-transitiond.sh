#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copies stripped transitiond binaries from the build machine's Ceph tree to /ceph/build/bin
# on a test machine without modifying the build tree.
# Usage: deploy-transitiond.sh <build-host> <test-host>
set -euo pipefail

build_host="${1:?usage: deploy-transitiond.sh <build-host> <test-host>}"
test_host="${2:?usage: deploy-transitiond.sh <build-host> <test-host>}"
ceph_bin="${CEPH_ROOT:-/scratch/ceph-v21}/build/bin"
dest_bin="/ceph/build/bin"
bins="rgw-tier-transitiond rgw-tier-transitiond-testhooks rgw-tier-index-pending-tool"

ssh "$build_host" "set -euo pipefail
  stage=\$(mktemp -d); trap 'rm -rf \"\$stage\"' EXIT
  for b in $bins; do strip --strip-unneeded -o \"\$stage/\$b\" '$ceph_bin/'\"\$b\"; chmod 0755 \"\$stage/\$b\"; done
  tar -C \"\$stage\" -cf - . | gzip -1" |
  ssh "$test_host" "set -euo pipefail
    stage=\$(mktemp -d '$dest_bin/.transitiond.XXXXXX'); trap 'rm -rf \"\$stage\"' EXIT
    gzip -dc | tar -C \"\$stage\" -xf -
    for b in $bins; do mv -f \"\$stage/\$b\" '$dest_bin/'\"\$b\"; done
    ls -lh $dest_bin/rgw-tier-transitiond $dest_bin/rgw-tier-transitiond-testhooks $dest_bin/rgw-tier-index-pending-tool"
