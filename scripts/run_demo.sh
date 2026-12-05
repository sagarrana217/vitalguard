#!/bin/sh
# VitalGuard - start the pump stack on the QNX 8.0 target (run as root).
# Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
#
#   ./run_demo.sh            start supervisor (+ mechanism, controller, UI server)
#   ./run_demo.sh stop       stop everything (pump safe-stopped first)
# Extra arguments are passed to vg_sup, e.g. ./run_demo.sh -w 10 -r 2000

D=$(cd "$(dirname "$0")" && pwd)
BIN=$D/bin
PIDF=/tmp/vitalguard.pid
LOG=/tmp/vitalguard.log

if [ "$1" = "stop" ]; then
    if [ -f $PIDF ]; then
        kill "$(cat $PIDF)" 2>/dev/null
        rm -f $PIDF
        echo "VitalGuard stopped (see $LOG)"
    else
        echo "not running"
    fi
    exit 0
fi

if [ -f $PIDF ] && kill -0 "$(cat $PIDF)" 2>/dev/null; then
    echo "already running (pid $(cat $PIDF))"
    exit 0
fi

"$BIN/vg_sup" "$@" >$LOG 2>&1 &
echo $! >$PIDF

i=0
while [ ! -e /dev/vitalguard/status ] && [ $i -lt 10 ]; do
    sleep 1
    i=$((i + 1))
done
if [ ! -e /dev/vitalguard/status ]; then
    echo "VitalGuard failed to start:"
    cat $LOG
    exit 1
fi

echo "VitalGuard running (supervisor pid $(cat $PIDF)); log: $LOG"
echo
echo "  live dashboard : $BIN/vgmon"
echo "  status         : cat /dev/vitalguard/status"
echo "  start infusion : echo 'start heparin 25 50' > /dev/vitalguard/ctl"
echo "  CLI            : $BIN/vgctl help"
echo "  self-test      : $D/vg_selftest.sh"
echo "  system logs    : slog2info | grep vg_"
