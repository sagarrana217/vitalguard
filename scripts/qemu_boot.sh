#!/bin/bash
# Boot the VitalGuard QNX 8.0 QEMU target (Linux/WSL host).
# Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
# One-time root network setup (bridge br0 + DHCP) is described in README.
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
mkdir -p "${VG_TARGET_DIR:-$HOME/vg-target}" && cd "${VG_TARGET_DIR:-$HOME/vg-target}"
exec mkqnximage --type=qemu --arch=x86_64 --hostname=vitalguard --cpu=2 --ram=1G \
     --ssh-ident="$HOME/.ssh/id_ed25519.pub" --noprompt --run "$@"
