#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
docker run --rm --init -u "$(id -u):$(id -g)" \
  -v "${CEPH_ROOT:-/scratch/ceph-v21}:/ceph" \
  -v "$root/core:/tiering/core:ro" \
  -v "$root/transitiond:/tiering/transitiond:ro" \
  -e HOME=/ceph/home -e CCACHE_DIR=/ceph/ccache -e CCACHE_MAXSIZE=25G \
  -w /ceph "${IMAGE:-ceph-build:v21.2.2}" bash -euc '
    # The external source mount disappears when this container exits.
    trap "cmake -S src -B build -U CMAKE_PROJECT_ceph_INCLUDE" EXIT
    cmake -S src -B build -DCMAKE_PROJECT_ceph_INCLUDE=/tiering/transitiond/cmake/InjectIntoCeph.cmake
    ninja -C build -j4 "$@"
  ' bash "${@:-rgw-tier-transitiond}"
