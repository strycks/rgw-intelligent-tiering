#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Installs the compiler, test tools and Ceph client headers on an Ubuntu 24.04 test machine.
# Safe to run again.
set -euo pipefail

CEPH_VERSION="${CEPH_VERSION:-21.2.2}"
export DEBIAN_FRONTEND=noninteractive

sudo install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://download.ceph.com/keys/release.asc |
  sudo tee /etc/apt/keyrings/ceph.asc >/dev/null
echo "deb [signed-by=/etc/apt/keyrings/ceph.asc] https://download.ceph.com/debian-${CEPH_VERSION}/ noble main" |
  sudo tee /etc/apt/sources.list.d/ceph.list >/dev/null

sudo apt-get update -q
sudo apt-get install -yq --no-install-recommends \
  g++-13 cmake ninja-build ccache gdb rsync jq pkg-config \
  clang-19 clang-format-19 clang-tidy-19 \
  libgtest-dev libgmock-dev nlohmann-json3-dev zlib1g-dev libssl-dev \
  lua5.4 liblua5.4-dev python3-pytest python3-boto3 \
  librados-dev libradospp-dev
# ThreadSanitizer cannot start with more than 28 bits of mmap randomization.
echo 'vm.mmap_rnd_bits = 28' | sudo tee /etc/sysctl.d/60-tsan.conf >/dev/null
sudo sysctl -q -p /etc/sysctl.d/60-tsan.conf
sudo install -d -o "$(id -un)" -g "$(id -gn)" /ceph "$HOME/work"
echo "setup ok: $(g++-13 -dumpfullversion), librados $(dpkg-query -W -f '${Version}' librados-dev)"
