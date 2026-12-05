#!/bin/sh
# VitalGuard - on-target acceptance test (QNX 8.0, run as root).
# Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
#
# Drives the real processes through the resource manager and fault injection,
# and checks every safety reaction via /dev/vitalguard/status. Exit code 0 = pass.

D=$(cd "$(dirname "$0")" && pwd)
BIN=$D/bin
CTL=/dev/vitalguard/ctl
ST=/dev/vitalguard/status
PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS  $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; }
field() { grep "^$1:" $ST | sed "s/^$1: //"; }
# lt <a> <b>: float a < b (awk if present, else integer part)
lt() {
    if command -v awk >/dev/null 2>&1; then awk "BEGIN{exit !($1 < $2)}"
    else [ "${1%%.*}" -lt "${2%%.*}" ]; fi
}
has()  { field "$1" | grep -q -- "$2"; }

# wait_for <key> <substring> <seconds> <description>
wait_for() {
    n=0
    while [ $n -lt "$3" ]; do
        if has "$1" "$2"; then ok "$4"; return 0; fi
        sleep 1
        n=$((n + 1))
    done
    if has "$1" "$2"; then ok "$4"; return 0; fi
    bad "$4 ($1 = '$(field "$1")')"
    return 1
}

expect_ok()   { if "$@" >/dev/null 2>&1; then ok "accepted: $*"; else bad "should accept: $*"; fi; }
expect_fail() { if "$@" >/dev/null 2>&1; then bad "should reject: $*"; else ok "rejected: $*"; fi; }

echo "== VitalGuard self-test on $(uname -a)"
# always start from a fresh stack (restart budget and counters reset)
"$D/run_demo.sh" stop >/dev/null 2>&1
sleep 1
"$D/run_demo.sh" >/dev/null || { echo "cannot start"; exit 1; }

echo "-- bring-up"
wait_for state IDLE 5 "pump idle after boot"
wait_for supervisor ok 1 "supervisor healthy"

echo "-- dose-error reduction"
expect_fail $BIN/vgctl start heparin 75 50
expect_fail $BIN/vgctl start heparin 45 50
expect_fail $BIN/vgctl start unobtainium 5 5
expect_ok   sh -c "echo 'start heparin 25 50' > $CTL"
wait_for state RUNNING 2 "infusion running"
expect_fail $BIN/vgctl rate 60
expect_ok   $BIN/vgctl rate 45 confirm
expect_ok   $BIN/vgctl rate 25
sleep 3
D1=$(field delivered_ml)
case "$D1" in 0.0000|"") bad "volume delivered ($D1)";; *) ok "volume delivered: $D1 mL";; esac

echo "-- UI server crash must not affect the infusion"
expect_ok $BIN/vgctl fault kill-ui
sleep 2
wait_for state RUNNING 1 "still RUNNING after UI crash"
wait_for restarts "pumpd 1" 3 "UI server restarted"

echo "-- controller crash (NULL dereference)"
expect_ok $BIN/vgctl fault crash
wait_for state ALARM 3 "pump held in ALARM"
wait_for alarms CTRL_RESTART 1 "CTRL_RESTART alarm latched"
wait_for mechanism SAFE-LATCHED 1 "mechanism safe-latched"
wait_for controller_restored yes 2 "controller restored its state"
echo "        inject->safe: $(field fault_inject_to_safe_us) us," \
     "ctrl back online: $(field fault_detect_to_ctrl_online_us) us"
D2=$(field delivered_ml)
! lt "$D2" "$D1" && ok "accounting preserved ($D1 -> $D2 mL)" || bad "accounting lost ($D1 -> $D2)"
expect_ok $BIN/vgctl ack
wait_for state PAUSED 2 "ack -> PAUSED"
expect_ok $BIN/vgctl resume
wait_for state RUNNING 2 "resumed"
wait_for mechanism normal 2 "safe latch released"

echo "-- controller hang (infinite loop at RT priority)"
expect_ok $BIN/vgctl fault hang
wait_for last_fault "controller hang" 3 "watchdog caught the hang"
wait_for state ALARM 3 "pump held in ALARM"
echo "        inject->safe: $(field fault_inject_to_safe_us) us (watchdog $(field watchdog_ms) ms)"
expect_ok $BIN/vgctl ack
expect_ok $BIN/vgctl resume
wait_for state RUNNING 2 "resumed after hang"

echo "-- downstream occlusion"
sleep 4                               # let the line reach steady state first
expect_ok $BIN/vgctl fault occlude
wait_for alarms OCCLUSION 6 "occlusion detected"
echo "        $(field last_occlusion)"
sleep 3
P=$(field pressure_mmhg)
lt "$P" 20 && ok "trapped pressure relieved by back-off ($P mmHg)" || bad "pressure not relieved ($P)"
expect_ok $BIN/vgctl fault unocclude
expect_ok $BIN/vgctl ack
expect_ok $BIN/vgctl resume
wait_for state RUNNING 2 "resumed after occlusion"

echo "-- air in line"
expect_ok $BIN/vgctl fault air
wait_for alarms AIR_IN_LINE 3 "air bubble detected"
expect_ok $BIN/vgctl fault clear      # clinician removes the remaining air
expect_ok $BIN/vgctl ack
expect_ok $BIN/vgctl resume

echo "-- motor stall"
expect_ok $BIN/vgctl fault stall
wait_for alarms VOLUME_DEVIATION 4 "stall detected as volume deviation"
expect_ok $BIN/vgctl fault unstall
expect_ok $BIN/vgctl ack
expect_ok $BIN/vgctl resume
wait_for state RUNNING 2 "resumed after stall"

echo "-- determinism under CPU overload (SCHED_FIFO 40 hog on every CPU, 5 s)"
# baseline: same window without load
O0=$(field overruns); C0=$(field cycles); sleep 5
O1=$(field overruns); C1=$(field cycles)
$BIN/vg_hog -p 40 -s 5 >/dev/null
O2=$(field overruns); C2=$(field cycles)
NB=$((C1 - C0)); DB=$((O1 - O0)); N=$((C2 - C1)); DO=$((O2 - O1))
echo "        baseline: $DB overruns / $NB cycles;  overload: $DO overruns / $N cycles"
echo "        jitter: $(field jitter_us)"
# The RT loop (FIFO 60) cannot be preempted by the hog (FIFO 40) inside QNX.
# On a VM the host hypervisor can still deschedule busy vCPUs, so the hard
# requirement is that the loop keeps its rate; the overrun rate is reported.
[ "$N" -ge 4500 ] && ok "control loop kept its rate under overload ($N cycles in ~5 s)"                   || bad "control loop starved under overload ($N cycles)"
[ $((DO * 20)) -le "$N" ] && ok "overruns under overload below 5% ($DO/$N)"                          || bad "overruns under overload above 5% ($DO/$N)"
wait_for state RUNNING 1 "infusion unaffected by overload"

expect_ok $BIN/vgctl stop

echo "-- restart budget (3 controller failures per 60 s)"
expect_ok $BIN/vgctl fault crash            # 3rd failure: still restarted
wait_for restarts "ctrl 3" 3 "third failure restarted"
wait_for controller_restored yes 2 "controller back after third failure"
expect_ok $BIN/vgctl fault crash            # 4th failure inside 60 s
wait_for supervisor DEGRADED 3 "4th failure: supervisor refuses further restarts"
wait_for mechanism SAFE-LATCHED 1 "pump held in safe state, service required"
"$D/run_demo.sh" stop >/dev/null
echo
echo "== $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
