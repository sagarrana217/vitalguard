# Demo video script: VitalGuard (target length 2:45, hard limit under 3:00)

**Rules check:** no music, or only self-made or royalty-free audio. No third-party
logos or trademarks on screen apart from QNX (the sponsor). Show it running on
the QNX 8.0 target (QEMU) itself. Upload to YouTube as **Public**.

**Setup before recording**

* Terminal A (large, top): `scripts/qemu_boot.sh` (QNX console), then `scripts/deploy.sh <ip>`, `ssh root@<ip>`, `cd /data/home/root/vitalguard`, `./bin/vgmon`
* Terminal B (bottom, about 8 lines tall): a second `ssh root@<ip>` in the same folder, for commands
* Font 16–18 pt, 100×40 terminal, dark theme. Record with OBS at 1080p.
* Do one dry run of `./vg_selftest.sh`, then restart (`./run_demo.sh stop; ./run_demo.sh`) so the counters start clean.

| Time | Screen | Voice-over (roughly 150 words/min) |
|---|---|---|
| 0:00–0:15 | Title card: "VitalGuard: fault-tolerant infusion pump on QNX 8.0", by Sagar Rana | "Infusion pumps deliver drugs like insulin and heparin, and software faults in pumps can harm patients. VitalGuard is a pump controller built so that when its software fails, the patient stays safe." |
| 0:15–0:35 | Architecture diagram from the README | "It runs on QNX Neutrino 8.0, here in QEMU. The pump is split into isolated processes: a 1 kHz real-time controller, the mechanism driver, a resource manager for the UI, and a top-priority safety supervisor. They talk only through QNX message passing and pulses." |
| 0:35–0:55 | B: `cat /dev/vitalguard/status`, then `echo "start heparin 25 50" > /dev/vitalguard/ctl`. A: state turns green RUNNING | "The pump is just a file. I start a heparin infusion with echo. The dashboard shows the control loop running at a thousand hertz, with jitter in microseconds." |
| 0:55–1:05 | B: `./bin/vgctl rate 75` (rejected), `./bin/vgctl rate 45` (soft limit), `./bin/vgctl rate 45 confirm` | "The drug library blocks an unsafe rate outright, and makes me confirm a high one." |
| 1:05–1:30 | B: `./bin/vgctl fault crash`. A: red ALARM, SAFE-LATCHED, "pump SAFE N µs after injection", controller back in N ms, delivered volume unchanged | "Now a real software defect: a NULL pointer dereference inside the controller. The kernel tells the supervisor the instant the process dies. The pump is latched safe in microseconds, the controller restarts with its exact dose count, and it holds until a nurse acknowledges." |
| 1:30–1:40 | B: `./bin/vgctl ack`, then `./bin/vgctl resume`. A: PAUSED, then RUNNING | "Acknowledge, resume, and the delivered volume carries on from where it was." |
| 1:40–1:58 | B: `./bin/vgctl fault hang`. A: "controller hang" detected, recovery | "Worse: the controller is stuck in an infinite loop at real-time priority. The supervisor runs at a higher priority, its heartbeat watchdog fires, and the pump is safe again." |
| 1:58–2:08 | B: `./bin/vgctl fault kill-ui`. A: stays RUNNING, UI restarts counter goes up | "Kill the UI server, and the infusion doesn't even notice. That's microkernel isolation." |
| 2:08–2:28 | B: `./bin/vgctl fault occlude`. A: line-pressure trend climbs, OCCLUSION alarm (slope criterion), pressure drops as it backs off | "A blocked line: the slope detector, scaled to the flow rate, catches it long before the pressure limit. Then the pump backs off, so clearing the line won't push a bolus into the patient. In simulation that's up to 36 times faster at low rates." |
| 2:28–2:40 | B: `./bin/vg_hog -p 40 -s 8`. A: jitter and overruns stay steady | "Finally, every CPU flooded with high-priority load. The control loop's timing doesn't move." |
| 2:40–2:50 | `./vg_selftest.sh` summary line, plus the repo URL | "Everything is automated in an on-target self-test. The source is MIT-licensed on GitHub. Thanks for watching." |

**Recording tips**

* If QEMU numbers are noisy, still state the measured values on screen; don't claim more than the screen shows.
* Keep one continuous take per scene, and cut between scenes in the editor.
* Add captions (YouTube auto-captions are fine) for judges watching muted.
