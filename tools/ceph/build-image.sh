#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Creates the Ubuntu 24.04 image that holds every Ceph build dependency.
# Runs on the build machine. CEPH_ROOT must contain the Ceph source in src/.
set -euo pipefail

CEPH_ROOT="${CEPH_ROOT:-/scratch/ceph-v21}"
IMAGE="${IMAGE:-ceph-build:v21.2.2}"
NAME="ceph-build-deps-$$"

trap 'docker rm -f "$NAME" >/dev/null 2>&1 || true' EXIT

docker run --name "$NAME" -v "$CEPH_ROOT/src:/ceph/src:ro" ubuntu:24.04 bash -euxc '
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -q
  apt-get install -yq --no-install-recommends \
    sudo git curl ca-certificates ccache cmake ninja-build pkg-config \
    python3-dev python3-venv python3-pip g++-13 gdb jq lua5.4 liblua5.4-dev
  # install-deps.sh writes next to the source, so work on a copy of what it reads.
  mkdir -p /tmp/deps/src/script
  cp /ceph/src/install-deps.sh /tmp/deps/
  cp -r /ceph/src/debian /tmp/deps/
  cp /ceph/src/src/script/lib-build.sh /tmp/deps/src/script/
  cd /tmp/deps
  NO_BOOST_PKGS=1 FOR_MAKE_CHECK=0 ./install-deps.sh
  rm -rf /tmp/deps /var/lib/apt/lists/*
'
docker commit "$NAME" "$IMAGE" >/dev/null
echo "image $IMAGE ready"
