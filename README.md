# VitalGuard: a fault-tolerant infusion pump controller on QNX 8.0

**QNX Global Hackathon 2026 · Category: Robotics & Medical** · Author: **Sagar Rana** · License: MIT

**Demo video (2:36, recorded live on QNX 8.0 in QEMU):** https://youtu.be/vyKQazPoPp4

VitalGuard is a syringe infusion pump controller built for the QNX Neutrino 8.0
microkernel. Each part of the pump is its own process: the real-time control loop,
the pump mechanism driver, the clinician-facing resource manager and a safety
supervisor. They communicate only through QNX message passing, pulses and
seqlocked shared memory. When software fails, VitalGuard does what an infusion
pump must do: **it stops delivering drug within microseconds, keeps exact count of
what was delivered, restarts the failed component, and waits for a clinician
before it resumes.**

> Not a medical device. The drug limits are illustrative only; this is a research
> and demo project.

---

## Why QNX, and why this problem

Infusion pumps are among the medical devices most often linked to serious
adverse events. Recurring root causes include software faults, missed
occlusions at low flow rates, and the bolus delivered when a blocked line
suddenly clears. A monolithic firmware loop handles a software defect badly:
one wild pointer in the UI code can take down the motor control with it.

QNX makes a different architecture practical:

| Need | QNX mechanism used | Where |
|---|---|---|
| Deterministic control loop | `timer_create()` + `SIGEV_PULSE_INIT` periodic pulse, `MsgReceivePulse()`, `SCHED_FIFO` 60, `mlockall()` | `src/qnx/vg_ctrl.c` `rt_main()` |
| Isolation: a crashing UI cannot touch motor control | separate processes, separate address spaces; the UI is a **resource manager** | `src/qnx/vg_pumpd.c` |
| Instant crash detection without polling | fault-signal handler sends a `VG_PULSE_FATAL` pulse (sub-millisecond, even while `dumper` holds the process), backed by the kernel's `_PULSE_CODE_DISCONNECT` when any child dies | `src/qnx/vg_ctrl.c` `on_fatal_signal()`, `src/qnx/vg_sup.c` |
| Hang / deadline detection | heartbeat pulses (`MsgSendPulse`) checked against a 1 kHz supervisor timer pulse at prio 62 | `vg_sup.c` main loop, `vg_ctrl.c` |
| No priority inversion in the sensor/actuator path | synchronous `MsgSend()`: the low-priority mechanism server runs at the controller's priority while it serves the request | `vg_ctrl.c` → `vg_plant.c` |
| UI commands never block the RT loop | the command thread only queues; the RT thread applies commands at a cycle boundary and `MsgReply()`s from the RT thread | `vg_ctrl.c` `cmd_server()` / `process_mailbox()` |
| Standard POSIX access to the device | `/dev/vitalguard/status` (cat it) and `/dev/vitalguard/ctl` (echo commands, or `devctl()` with `DCMD_VG_*`) | `vg_pumpd.c` (`resmgr_attach`, `iofunc_*`, `io_devctl`) |
| Authorisation | kernel-verified client credentials (`ConnectClientInfo`) on every command path; supervisor trusts only a `HELLO` from a pid it spawned; heartbeats are accepted only on the registered `scoid` | `vg_common.c`, `vg_sup.c`, `vg_plant.c` |
| State that survives a crash | POSIX shm (`shm_open`/`mmap`), owned by the supervisor; A/B CRC-protected slots, so a crash mid-write cannot corrupt it | `src/core/vg_core.c` `vg_persist_*()`, `src/qnx/vg_shm.h` |
| Post-mortem logging | `slog2` buffers (view with `slog2info`) plus a lock-free shared event ring | `vg_common.c` `vg_log()` |
| Timer resolution | optional `ClockPeriod()` tuning (`vg_sup -t <us>`) | `vg_sup.c` |

## Architecture

```
            clinician / scripts                          monitoring (read-only)
   echo "start heparin 25 50" > /dev/vitalguard/ctl        vgmon  (PROT_READ shm, prio 10)
   cat /dev/vitalguard/status    vgctl (devctl)                    ^
                 |                                                 |
                 v                                                 |
   +---------------------------+   MsgSend(CTRL_CMD)   +-----------+--------------+
   | vg_pumpd   (prio 20)      | --------------------> | vg_ctrl                  |
   | QNX resource manager      |                       |  cmd thread (prio 25)    |
   | /dev/vitalguard/{status,  |                       |     | mailbox            |
   |  ctl}, devctl DCMD_VG_*   |                       |  RT thread (FIFO 60)     |
   +---------------------------+                       |   timer pulse @ 1 kHz    |
          ^ restart on crash                           |   core: control+safety   |
          |                                            +----+--------------+------+
   +------+--------------------+    HELLO / heartbeat       |  MsgSend     | seqlock
   | vg_sup   (FIFO 62)        | <--------------------------+  PLANT_IO    v  telemetry,
   | spawns + supervises all   |    _PULSE_CODE_DISCONNECT  |              A/B persist
   | 1 kHz watchdog pulse      |    (kernel, on any death)  v              (shm)
   | owns /vitalguard shm      | --- MsgSend(PLANT_SAFE) -> +--------------------------+
   +---------------------------+                            | vg_plant  (base prio 10) |
                                                            | stepper, encoder, force  |
                                                            | & air sensors, clamp     |
                                                            | own 20 ms motor interlock|
                                                            +--------------------------+
```

`src/core/` is a portable, deterministic C core: control law, safety state
machine, drug library, physical model and persistence. It contains no OS calls,
so the exact code that runs on QNX is also unit-tested on a host.

## Safety features

* **Dose-error reduction**: a drug library with hard limits (always rejected) and soft limits (need an explicit `confirm`) for rate and VTBI.
* **Closed-loop delivery**: feed-forward rate plus a trim from the plunger encoder; volume accounting accurate to 0.5% in tests.
* **Dual-criteria occlusion detection**: an absolute pressure limit (300 mmHg) *or* a slope criterion that scales with the flow rate (expected rise for a full blockage = Q / C<sub>line</sub>). It detects low-rate occlusions **33–36× faster** than a plain threshold (see results).
* **Post-occlusion back-off**: after an occlusion alarm the plunger retracts until the trapped pressure is released, so clearing the blockage delivers no bolus.
* **Air-in-line**: catches both a single large bubble and the cumulative air volume.
* **Motor stall / missed steps**: flagged as a volume deviation between the planned and encoder-measured volume.
* **Latched alarms with clinician ACK**: an ACK is refused while the cause is still present; after an ACK the pump goes to PAUSED, never straight back to RUNNING.
* **Controller crash or hang**: the supervisor latches the mechanism into a safe state first (motor off, clamp closed), then restarts the controller with `-R`. The new controller restores accounting from the persisted slots, including steps taken during the outage, and holds in `ALARM/CTRL_RESTART`.
* **Restart budget**: more than 3 controller failures in 60 s leaves the pump DEGRADED and held safe ("service required").
* **Defence in depth**: the mechanism process has its own 20 ms motor-driver interlock, independent of the supervisor.
* **Timing budget**: cycle-to-cycle jitter and compute-time histograms; sustained overruns raise a `TIMING` alarm.

## Results

### Verified on host (simulated time, exact production control code), `make host-test`

```
[accuracy]   heparin 25 mL/h for 120 s: encoder 0.8333 mL (exact), patient 0.8299 mL
[vtbi]       VTBI reached after 4.001 s (ideal 4.000 s) -> KVO
[occlusion]  120.0 mL/h: detected in  1.70 s; threshold-only would need ~4 s    ->  2x faster
              25.0 mL/h: detected in  1.70 s; threshold-only would need ~19 s   -> 11x faster
               5.0 mL/h: detected in  2.75 s; threshold-only would need ~99 s   -> 36x faster
               1.0 mL/h: detected in 15.15 s; threshold-only would need ~496 s  -> 33x faster
[robustness] no false alarms: 220 s titration sequence, 10 min at 0.5 mL/h
[back-off]   307 mmHg -> 5.5 mmHg; bolus when occlusion clears: 0.0025 mL
[air]        100 uL bubble -> alarm after 0.25 s
[stall]      volume-deviation alarm after 0.63 s at 120 mL/h
[persist]    torn write -> restored from older slot; crash-gap steps accounted
72 checks passed, 0 failed
```

### Measured on the QNX 8.0 target, `scripts/vg_selftest.sh`: **59/59 pass**

QNX Neutrino 8.0.0 on QEMU x86_64 (2 vCPU, 1 GB, KVM), built with SDP 8.0 `qcc`
(gcc 12.2.0). Full log: [`docs/selftest-qnx800-qemu.log`](docs/selftest-qnx800-qemu.log).
The test drives the real processes through `/dev/vitalguard/*` and fault injection:

| Scenario | Result on QNX 8.0 |
|---|---|
| Controller **crash** (real NULL dereference) | pump latched safe **190–900 µs** after the fault (supervisor detect → safe-stop **4–35 µs**); controller back online in **~30 ms** with the dose count intact |
| Controller **hang** (infinite loop at RT prio 60) | caught by the 20 ms heartbeat watchdog; pump safe **~20 ms** after the fault, controller back in **3–15 ms** |
| UI resource manager killed | infusion keeps RUNNING; supervisor restarts the UI server |
| 4th controller failure within 60 s | supervisor stops restarting it: **DEGRADED**, pump held safe ("service required") |
| Occlusion at 25 mL/h | detected **1.72 s** after the line blocks (rate-aware slope criterion); back-off releases the trapped pressure to about 5 mmHg |
| Air bubble / motor stall | AIR_IN_LINE in about 0.25 s; VOLUME_DEVIATION alarm |
| Dose-error reduction | hard limit rejected; soft limit needs `confirm`; unknown drug rejected |
| 1 kHz loop, SCHED_FIFO 60 | period jitter avg **~32 µs**, p99 ≤ 256 µs |
| FIFO-40 CPU hog on every vCPU for 5 s | loop keeps its rate (about 5,000 cycles in 5 s); overruns 13/4,995 vs 2/5,014 at idle |

Two notes on these numbers. First, the occasional multi-millisecond jitter
spikes come from the *host*: this is QEMU/KVM inside WSL2's Hyper-V VM on
Windows, so busy vCPUs can be descheduled by two hypervisor layers. Inside QNX
the priority-40 hog can't preempt the priority-60 loop. That's why the
self-test requires the loop to keep its rate and caps overruns at 5% rather
than zero. Second, QNX's `dumper` holds a crashed process while it writes the
core, so the kernel's disconnect pulse arrives late. VitalGuard's controller
therefore installs a fault-signal handler that sends the supervisor a
`VG_PULSE_FATAL` pulse at once. This took crash-to-safe from about 20 ms
(watchdog) down to under 1 ms.

## Build & run

| Item | Value |
|---|---|
| OS | **QNX Neutrino 8.0** (QNX Software Development Platform 8.0, "QNX Everywhere" free non-commercial licence) |
| Target | **QEMU x86_64** virtual machine built with `mkqnximage` (also builds for `aarch64le`, e.g. Raspberry Pi) |
| Toolchain | `qcc` from SDP 8.0 (`-Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le`), GNU make |
| Host used | Ubuntu/Debian-family Linux (here: Kali on WSL2 with `/dev/kvm`) |

### 1. Install QNX SDP 8.0 (once)

1. Create a free myQNX account and get a QNX Everywhere licence:
   <https://qnx.software/en/developers/get-started/qnx-everywhere>
2. Install the QNX Software Center, then install **QNX SDP 8.0**. The default location is `~/qnx800`.
3. Load the environment in each shell:
   ```sh
   source ~/qnx800/qnxsdp-env.sh
   qcc -V        # should list gcc_ntox86_64 / gcc_ntoaarch64le
   ```

### 2. Build

```sh
git clone <this repo> && cd vitalguard
make                 # -> build/x86_64/bin/{vg_sup,vg_ctrl,vg_plant,vg_pumpd,vgctl,vgmon,vg_hog}
make host-test       # optional: portable core + parser tests with host gcc
```

### 3. Create and boot a QNX 8.0 QEMU target (Linux / WSL2 host)

One-time host setup (root). It installs QEMU and creates the `br0` bridge with
DHCP that `mkqnximage` uses:

```sh
sudo apt install qemu-system-x86 qemu-utils bridge-utils net-tools dnsmasq-base
sudo usermod -aG kvm $USER                     # KVM acceleration (re-login)
ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519   # if you have no key yet
sudo ~/qnx800/host/common/mkqnximage/qemu/net.sh \
     /usr/lib/qemu/qemu-bridge-helper /etc/qemu/bridge.conf nat br0
# On WSL2, if dnsmasq reports "Address already in use", start DHCP-only:
sudo dnsmasq --port=0 --interface=br0 --bind-interfaces --except-interface=lo \
     --dhcp-range=172.31.1.2,172.31.1.254
```

Build the image and boot it. The script calls `mkqnximage --type=qemu --arch=x86_64`
with your SSH key installed for root, and keeps the QNX console in that terminal:

```sh
scripts/qemu_boot.sh                    # image in ~/vg-target
cat /var/lib/misc/dnsmasq*.leases       # or: mkqnximage --getip  (in ~/vg-target)
```

### 4. Deploy and run

```sh
scripts/deploy.sh <vm-ip>               # stops any old instance, copies, starts vg_sup
ssh root@<vm-ip>
cd /data/home/root/vitalguard
./bin/vgmon                             # live dashboard
./vg_selftest.sh                        # full on-target acceptance test (59 checks)
```

Drive it:

```sh
cat /dev/vitalguard/status
echo "start heparin 25 50" > /dev/vitalguard/ctl
./bin/vgctl rate 45 confirm        # above the soft limit: needs confirm
./bin/vgctl fault crash            # NULL dereference in the controller
./bin/vgctl ack ; ./bin/vgctl resume
./bin/vgctl fault hang             # infinite loop at RT priority -> watchdog
./bin/vgctl fault occlude          # also: unocclude | air | stall | unstall | clear
./bin/vgctl fault kill-ui          # resource manager dies; infusion carries on
./bin/vg_hog -p 40 -s 10           # saturate every CPU below the RT loop
./bin/vgctl log 30                 # shared event ring
slog2info | grep vg_               # QNX system log
./run_demo.sh stop
```

### vg_sup options

```
vg_sup [-w watchdog_ms=20] [-r loop_hz=1000] [-p ctrl_prio=60] [-i interlock_ms=20]
       [-b restart_budget=3] [-t tick_us] [-d bindir]
```

## Repository layout

```
src/core/           portable, OS-free: control + safety core, plant model, utils
src/qnx/            QNX processes and protocol
  vg_sup.c          safety supervisor (spawn, watchdog, disconnect pulses, safe-stop)
  vg_ctrl.c         real-time controller (timer pulses, RT thread, mailbox)
  vg_plant.c        pump mechanism server (sensors, motor, clamp, interlock)
  vg_pumpd.c        resource manager: /dev/vitalguard/{status,ctl}, devctl
  vgctl.c vgmon.c   CLI and live dashboard
  vg_hog.c          CPU-overload generator
  vg_proto.h        message types, pulse codes, devctl commands, priorities
  vg_shm.h          shared-memory layout + seqlock
tests/              host tests (72 checks) for the core and the text protocol
scripts/            qemu_boot.sh, deploy.sh (host); run_demo.sh, vg_selftest.sh (on target)
docs/               DEVPOST.md, VIDEO_SCRIPT.md, selftest-qnx800-qemu.log (on-target run)
```

## Verification status

* ✅ Built with **QNX SDP 8.0 `qcc` 12.2.0** (`gcc_ntox86_64`), 0 warnings: 7 QNX ELF executables.
* ✅ Runs on **QNX Neutrino 8.0.0** on QEMU x86_64: `vg_selftest.sh` **59/59** (log in `docs/`).
* ✅ Portable core and text protocol: 72/72 host checks (`make host-test`).
* ⏳ Not yet run on real hardware (Raspberry Pi). `make ARCH=aarch64le` builds for it.

## License

MIT © 2026 Sagar Rana. See [LICENSE](LICENSE).
