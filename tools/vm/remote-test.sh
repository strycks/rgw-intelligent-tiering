#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copies the current tree to a test machine, builds one preset and runs its tests.
# Usage: remote-test.sh <host> [preset] [ctest args...]
# Prints a short summary; the full log is saved locally and its path printed.
set -euo pipefail

host="${1:?usage: remote-test.sh <host> [preset] [ctest args...]}"
preset="${2:-debug}"
shift $(($# > 2 ? 2 : $#))

root="$(git rev-parse --show-toplevel)"
name="$(basename "$root")"
log="$(mktemp -t "remote-test-${host}-${preset}-XXXXXX.log")"

rsync -a --delete --filter=':- .gitignore' --exclude=.git "$root/" "$host:work/$name/"
args="$(printf ' %q' "$@")"

rc=0
ssh "$host" "cd work/$name && export CXX=g++-13 CC=gcc-13 TIERING_CXX_LAUNCHER=ccache &&
  cmake --preset $preset && cmake --build --preset $preset && ctest --preset $preset$args" \
  >"$log" 2>&1 || rc=$?

if ((rc == 0)); then
  grep -E 'tests passed|No tests' "$log"
else
  grep -E 'error:|FAILED|\*\*\*|tests passed|No tests' "$log" | head -n 40 || tail -n 20 "$log"
fi
echo "$host $preset exit=$rc log=$log"
exit "$rc"
