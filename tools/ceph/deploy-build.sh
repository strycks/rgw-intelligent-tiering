#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Installs the archive made by package-build.sh on a test machine, under the same /ceph path.
# Runs on the workstation, because the machines may not reach each other.
# Usage: deploy-build.sh <build-host> <test-host>
set -euo pipefail

build_host="${1:?usage: deploy-build.sh <build-host> <test-host>}"
test_host="${2:?usage: deploy-build.sh <build-host> <test-host>}"
archive="${CEPH_ROOT:-/scratch/ceph-v21}/dist/ceph-run.tar.zst"

ssh "$test_host" 'rm -rf /ceph/build/bin /ceph/build/lib /ceph/src'
ssh "$build_host" "cat '$archive'" | ssh "$test_host" 'zstd -dcq | tar x -C /ceph'
ssh "$test_host" 'export DEBIAN_FRONTEND=noninteractive
  sudo apt-get install -yq --no-install-recommends $(cat /ceph/build/runtime-packages) \
    python3-yaml python3-prettytable python3-dateutil python3-requests python3-jinja2 \
    python3-bcrypt python3-jwt python3-cherrypy3 python3-packaging >/tmp/ceph-deploy.log 2>&1 ||
    { tail -n 20 /tmp/ceph-deploy.log; exit 1; }
  LD_LIBRARY_PATH=/ceph/build/lib /ceph/build/bin/ceph-osd --version'
