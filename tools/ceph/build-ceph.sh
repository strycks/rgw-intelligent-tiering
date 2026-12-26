#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Configures and builds the parts of Ceph needed to link transitiond and to run vstart.
# Source, build tree and ccache live under CEPH_ROOT and appear as /ceph in the
# container. Test machines use the same /ceph path, so the binaries' paths stay valid.
set -euo pipefail

CEPH_ROOT="${CEPH_ROOT:-/scratch/ceph-v21}"
IMAGE="${IMAGE:-ceph-build:v21.2.2}"
TARGETS="${*:-vstart}"

mkdir -p "$CEPH_ROOT/home" "$CEPH_ROOT/ccache"
docker run --rm --init -u "$(id -u):$(id -g)" \
  -v "$CEPH_ROOT:/ceph" -e HOME=/ceph/home -e CCACHE_DIR=/ceph/ccache \
  -e CCACHE_MAXSIZE=25G -e TARGETS="$TARGETS" -w /ceph "$IMAGE" bash -euc '
  if [ ! -f build/build.ninja ]; then
    cmake -S src -B build -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O2 -g1" \
      -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O2 -g1" \
      -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
      -DWITH_CCACHE=ON -DWITH_PYTHON3=3.12 -DWITH_TESTS=OFF \
      -DWITH_MGR_DASHBOARD_FRONTEND=OFF -DWITH_MANPAGE=OFF \
      -DWITH_JAEGER=OFF -DWITH_LTTNG=OFF -DWITH_BABELTRACE=OFF \
      -DWITH_RADOSGW_AMQP_ENDPOINT=OFF -DWITH_RADOSGW_KAFKA_ENDPOINT=OFF \
      -DWITH_KRBD=OFF -DWITH_FUSE=OFF -DWITH_XFS=OFF -DWITH_RDMA=OFF \
      -DWITH_LIBRADOSSTRIPER=OFF -DWITH_SYSTEMD=OFF \
      -DWITH_NVMEOF_GATEWAY_MONITOR_CLIENT=OFF
    printf "[global]\nplugin dir = lib\nerasure code dir = lib\n" > build/ceph.conf
  fi
  ninja -C build $TARGETS
'
