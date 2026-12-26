#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Stops the guest from sending disk flushes. For disposable test machines on slow shared disks,
# where each flush can take over a second. Data may be lost if the host loses power.
set -euo pipefail
echo 'ACTION=="add|change", SUBSYSTEM=="block", KERNEL=="vd[a-z]", ATTR{queue/write_cache}="write through"' |
  sudo tee /etc/udev/rules.d/60-test-no-flush.rules >/dev/null
for f in /sys/block/vd*/queue/write_cache; do
  echo 'write through' | sudo tee "$f" >/dev/null
  echo "$f: $(cat "$f")"
done
