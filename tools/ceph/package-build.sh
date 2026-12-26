#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Packs what vstart needs from a finished Ceph build into CEPH_ROOT/dist/ceph-run.tar.zst: stripped
# binaries, the scripts and Python code they load, and the list of Ubuntu packages they need at run
# time. Runs on the build machine.
set -euo pipefail

CEPH_ROOT="${CEPH_ROOT:-/scratch/ceph-v21}"
IMAGE="${IMAGE:-ceph-build:v21.2.2}"

docker run --rm --init -u "$(id -u):$(id -g)" -v "$CEPH_ROOT:/ceph" -w /ceph "$IMAGE" bash -euo pipefail -c '
  rm -rf dist/stage
  mkdir -p dist/stage/build
  tar c --exclude="*.a" --exclude="temp.*" build/bin build/lib build/CMakeCache.txt |
    tar x -C dist/stage
  tar c --exclude=node_modules --exclude=frontend --exclude=tests --exclude=__pycache__ \
    src/src/{vstart.sh,stop.sh,ceph-run,pybind,python-common,cephadm} | tar x -C dist/stage

  cd dist/stage
  find build/bin build/lib -type f -print0 | xargs -0 file | grep -E "ELF .*(executable|shared object)" |
    cut -d: -f1 >../elf-files
  # Ask before stripping: ldd resolves libraries by path, the same way as on a test machine.
  { LD_LIBRARY_PATH=/ceph/build/lib xargs -a ../elf-files ldd 2>/dev/null || true; } |
    awk "\$3 ~ /^\\// && \$3 !~ /^\\/ceph/ {print \$3}" | sort -u |
    while read -r lib; do dpkg -S "$(realpath "$lib")" 2>/dev/null || dpkg -S "$lib"; done |
    cut -d: -f1 | sort -u >build/runtime-packages
  xargs -a ../elf-files -n 8 -P "$(nproc)" strip --strip-unneeded
  tar c . | zstd -q -T0 -3 -f -o ../ceph-run.tar.zst
'
rm -rf "$CEPH_ROOT/dist/stage"
ls -lh "$CEPH_ROOT/dist/ceph-run.tar.zst"
