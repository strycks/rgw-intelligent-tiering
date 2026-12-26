#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Starts or stops a throwaway cluster on a test machine: 1 mon, 1 mgr, 3 OSDs and one RGW on port
# 8000. Starting always creates a new, empty cluster.
# Usage: vstart.sh start|stop
set -euo pipefail

cd /ceph/build
case "${1:-}" in
  start)
    ../src/src/stop.sh >/dev/null 2>&1 || true
    MON=1 MGR=1 OSD=3 MDS=0 FS=0 NFS=0 RGW=1 \
      ../src/src/vstart.sh --new --localhost --without-dashboard --bluestore
    ;;
  stop) ../src/src/stop.sh ;;
  *)
    echo "usage: vstart.sh start|stop" >&2
    exit 2
    ;;
esac
