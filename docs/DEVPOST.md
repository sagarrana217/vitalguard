# Devpost submission draft: VitalGuard

**Project name:** VitalGuard: a fault-tolerant infusion pump controller on QNX 8.0
**Tagline:** If the pump's software crashes, the drug stops in microseconds, the dose count stays exact, and the pump waits for a nurse. Built on the QNX microkernel.
**Category:** Robotics & Medical
**Also eligible for:** Best Use of QNX-specific Technologies (bonus)
**Built with:** C11, QNX Neutrino 8.0, QNX SDP 8.0 (qcc), QEMU, message passing, pulses, resource managers, slog2, POSIX shm
**Repo:** https://github.com/sagarrana217/vitalguard  ·  **Video:** https://youtu.be/vyKQazPoPp4

---

## Inspiration

Infusion pumps deliver insulin, heparin, opioids and chemotherapy, and they are
among the medical devices most often linked to serious adverse events. The
failure modes recur: software defects, occlusions missed at low flow rates, and
the bolus that rushes into the patient when a blocked line clears. In a
monolithic firmware loop, one bad pointer in the UI code can take the motor
control down with it.

QNX is built for this kind of problem: a microkernel where every driver and
service is an isolated process, with message passing that carries real-time
priority. I wanted to show what a pump looks like when it is designed around
those primitives from the start.

## What it does

VitalGuard runs a simulated syringe pump on QNX 8.0 as four cooperating processes:

* **vg_ctrl**: a 1 kHz SCHED_FIFO control loop driven by a kernel timer pulse. It runs closed-loop delivery and all safety detection.
* **vg_plant**: the pump mechanism server (stepper, encoder, force and air sensors, clamp), with its own motor-driver interlock.
* **vg_pumpd**: a QNX resource manager. The pump appears as `/dev/vitalguard/status` and `/dev/vitalguard/ctl`, so `cat`, `echo` and `devctl()` all work.
* **vg_sup**: the highest-priority safety supervisor. It spawns and watches everything else.

Clinical features:

* A drug library with hard and soft limits.
* Volume-to-be-infused, then keep-vein-open.
* Dual-criteria occlusion detection: absolute pressure or a slope that scales with the flow rate. In the host simulation it caught a 5 mL/h occlusion in 2.75 s, about 36× faster than a plain pressure threshold.
* Pressure back-off, which kept the bolus to 0.0025 mL when the line cleared.
* Air-in-line and motor-stall detection.
* Latched alarms that need a clinician ACK.

Measured on QNX 8.0 (QEMU x86_64): the on-target self-test passes **59/59**.
* Controller crash → pump safe in **under 1 ms**.
* Controller hang → caught by the **20 ms** watchdog.
* The restarted controller is back in **~30 ms** with the dose count exact.
* The 1 kHz loop runs with **~32 µs** average jitter.

Fault tolerance (the core of the demo):

* **Crash** the controller with a real NULL dereference. Its fault-signal handler sends the supervisor a pulse within microseconds (backed by the kernel's disconnect pulse). The supervisor latches the pump safe 190–900 µs after the fault, then respawns the controller. The new controller restores exact volume accounting from A/B CRC-protected shared memory, including steps taken during the outage, and holds in ALARM until ACK.
* **Hang** the controller in an infinite loop at real-time priority. The 1 kHz heartbeat watchdog catches it, makes the pump safe, kills the controller and recovers it.
* **Kill** the UI server. The infusion does not change; the supervisor quietly restarts the UI server.
* **Overload** every CPU with SCHED_FIFO 40 hogs. The priority-60 loop keeps its 1 kHz rate. The few extra overruns on the VM come from the host hypervisor, and I report them as measured.
* Fail **four times in a minute** and the supervisor stops restarting: the pump is held safe and flagged for service.

## How I built it: QNX-specific files and APIs (for reviewers)

| What | File / function |
|---|---|
| Periodic timer pulse + RT loop (`timer_create`, `SIGEV_PULSE_INIT`, `MsgReceivePulse`, `ChannelCreate(_NTO_CHF_PRIVATE)`, `ClockCycles`, `mlockall`) | `src/qnx/vg_ctrl.c` `rt_main()` |
| Mailbox: command thread queues, RT thread `MsgReply()`s at a cycle boundary | `vg_ctrl.c` `cmd_server()`, `process_mailbox()` |
| Synchronous `MsgSend` actuate+sample round trip (the server inherits the client's priority) | `vg_ctrl.c` → `src/qnx/vg_plant.c` |
| Crash detection: fault-signal handler → `VG_PULSE_FATAL`, plus `_PULSE_CODE_DISCONNECT` on a `name_attach()` channel and `_PULSE_CODE_COIDDEATH` | `src/qnx/vg_ctrl.c` `on_fatal_signal()`, `src/qnx/vg_sup.c` `on_disconnect()` |
| Heartbeat watchdog (`MsgSendPulse`, 1 kHz supervisor timer pulse at prio 62), `posix_spawn` recovery, restart budget | `vg_sup.c` main loop, `ctrl_failed()`, `respawn_ctrl()` |
| Resource manager: `resmgr_attach`, `iofunc_*`, custom `io_read`/`io_write`/`io_devctl`, `DCMD_VG_GET_STATUS` / `DCMD_VG_COMMAND` | `src/qnx/vg_pumpd.c`, `src/qnx/vg_proto.h` |
| Kernel-verified client credentials (`ConnectClientInfo`); `HELLO` checked against the spawned pid; heartbeats checked against the registered `scoid` | `src/qnx/vg_common.c`, `vg_sup.c`, `vg_plant.c` |
| System-tick tuning (`ClockPeriod`) | `vg_sup.c` (`-t`) |
| `slog2` logging | `vg_common.c` `vg_log_init()` / `vg_log()` |
| qcc build for x86_64 and aarch64le | `Makefile` |
| On-target acceptance test (59 checks) and a recorded run | `scripts/vg_selftest.sh`, `docs/selftest-qnx800-qemu.log` |
| QEMU target image (`mkqnximage`) and deployment | `scripts/qemu_boot.sh`, `scripts/deploy.sh` |

The control and safety logic lives in an OS-free C core (`src/core/`) that is
unit-tested on a host with the same code that ships on QNX: 72 checks covering
accuracy, occlusion at four flow rates, no false alarms over 10-minute runs,
bolus prevention, air, stall, the drug library, torn-write persistence and
controller-restart accounting.

## Challenges I ran into

* **Priority inheritance cuts both ways.** A QNX server takes on its client's priority. That is exactly right for the controller-to-mechanism path, but if the RT thread itself served UI messages it would drop to UI priority. So the RT loop has its own private pulse channel, and UI commands reach it through a mailbox that the RT thread drains with `pthread_mutex_trylock`. It never blocks.
* **Measuring jitter honestly.** Comparing wake times against a nominal schedule drifts when the clock tick is not an exact divisor of the period. VitalGuard measures cycle-to-cycle period error instead.
* **Low-rate occlusion.** At 1 mL/h a blocked line takes about 8 minutes to reach a 300 mmHg alarm. Making the slope threshold proportional to Q/C<sub>line</sub>, with blanking after rate changes, got that to about 15 s with no false alarms.
* **The crash that looked like a hang.** On the first target run, a NULL dereference was caught only by the 20 ms watchdog. QNX's `dumper` holds a crashed process while it writes the core file, so the kernel's disconnect pulse arrives late. Sending a pulse from the controller's fault-signal handler cut crash-to-safe to under 1 ms.
* **Crash-consistent state.** The controller can die halfway through writing its state, so the state uses two CRC-protected slots and the newest valid one wins. The restored controller also counts the encoder steps taken during the outage, so the dose record stays exact.

## Accomplishments I'm proud of

* A crash or hang never leaves the motor running, and the dose count survives it.
* The UI server is a disposable process; killing it does not change the infusion.
* The whole pump is reachable with `cat` and `echo`. That is the power of QNX resource managers.

## What I learned

How far the QNX primitives go when you design around them: pulses as the
universal event, the disconnect pulse as a free and immediate death
notification, priority-carrying message passing, and the resource manager
framework.

## What's next

* Run the mechanism process against a real stepper driver and force sensor through a QNX DDK driver on a Raspberry Pi 5.
* Adaptive partitioning, so the UI gets a guaranteed CPU budget that it cannot exceed.
* A QNX security policy (secpol) that gives each process only the abilities it needs.
* A hazard analysis (ISO 14971 style) mapped to each detector.

## Run it yourself

QNX SDP 8.0 · target: QEMU x86_64 (`mkqnximage`) · toolchain: qcc. Full steps
are in the README: `make`, `make deploy TARGET_IP=…`, `./run_demo.sh`,
`./vg_selftest.sh`.
