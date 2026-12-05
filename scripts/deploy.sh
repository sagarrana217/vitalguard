#!/bin/bash
# VitalGuard - copy the QNX build to a target over SSH and (re)start it.
# Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
#
#   scripts/deploy.sh <target-ip> [arch]          (default arch: x86_64)
#
# Stops a running instance first (a running executable cannot be overwritten),
# copies to temporary names and renames them into place.
set -e
IP=${1:?usage: deploy.sh <target-ip> [x86_64|aarch64le]}
ARCH=${2:-x86_64}
USER_AT=${VG_SSH_USER:-root}@$IP
D=${VG_DEST:-/data/home/root/vitalguard}
SSHO="-o StrictHostKeyChecking=accept-new -o UserKnownHostsFile=$HOME/.ssh/known_hosts_vg -o ConnectTimeout=10 -o LogLevel=ERROR"
cd "$(dirname "$0")/.."

ssh $SSHO "$USER_AT" "mkdir -p $D/bin $D/.incoming; [ -x $D/run_demo.sh ] && $D/run_demo.sh stop || true"
scp -q $SSHO build/$ARCH/bin/* scripts/run_demo.sh scripts/vg_selftest.sh "$USER_AT:$D/.incoming/"
ssh $SSHO "$USER_AT" "cd $D && chmod +x .incoming/* && \
  for f in .incoming/*; do b=\$(basename \$f); case \$b in *.sh) mv -f \$f ./\$b;; *) mv -f \$f bin/\$b;; esac; done && \
  ls -la bin && ./run_demo.sh"
