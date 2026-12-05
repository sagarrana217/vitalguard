/*
 * vg_sup - safety supervisor for the VitalGuard pump.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Highest-priority process in the system (SCHED_FIFO 62). It:
 *   - creates the shared-memory object (so state survives controller crashes)
 *   - spawns vg_plant, vg_ctrl and vg_pumpd and verifies each one's HELLO
 *     against the pid it spawned
 *   - detects a controller CRASH the instant the kernel delivers
 *     _PULSE_CODE_DISCONNECT for its connection (no polling)
 *   - detects a controller HANG / deadline failure with a heartbeat watchdog
 *     driven by its own 1 kHz timer pulse
 *   - on either: commands the mechanism into its latched safe state FIRST,
 *     then kills/respawns the controller with -R (state recovery), measuring
 *     inject->detect->safe->back-online latencies with CLOCK_MONOTONIC
 *   - restarts the UI resource manager on crash without touching the infusion
 *   - stops restarting (holds safe) if the restart budget is exhausted
 */
#include "vg_common.h"
#include "vg_text.h"

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef union {
    struct _pulse pulse;
    vg_msghdr_t   hdr;
    vg_hello_t    hello;
} rx_t;

static vg_shm_t *g_shm;
static vg_sup_body_t g_pub;
static char g_bindir[PATH_MAX];
static int  g_wd_ms = 20;
static int  g_hz = 1000;
static int  g_ctrl_prio = VG_PRIO_CTRL_RT;
static int  g_interlock_ms = 20;
static int  g_budget = 3;              /* controller restarts per 60 s */
static volatile sig_atomic_t g_quit;

static pid_t    g_pid[VG_ROLE__COUNT];
static int      g_scoid[VG_ROLE__COUNT] = { -1, -1, -1, -1, -1 };
static int      g_plant_coid = -1;
static uint64_t g_hb_last;
static uint64_t g_restart_t[8];
static int      g_restart_n;

/* current controller incident */
static int      g_incident;            /* 0 none, else VG_FK_* */
static uint64_t g_incident_detect;
static int      g_respawn_pending;

static const char *g_prog[VG_ROLE__COUNT] = { NULL, "vg_plant", "vg_ctrl", "vg_pumpd", NULL };

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static void publish(void)
{
    for (int r = 0; r < VG_ROLE__COUNT; r++) {
        g_pub.pid[r] = (int32_t)g_pid[r];
        g_pub.alive[r] = g_scoid[r] != -1 || r == VG_ROLE_SUP;
    }
    VG_SEQ_PUBLISH(g_shm->sup, &g_pub);
}

static pid_t spawn_role(int role, int recover)
{
    char path[PATH_MAX + 32], a_prio[16], a_hz[16], a_il[16];
    char *argv[8];
    int n = 0;
    snprintf(path, sizeof(path), "%s/%s", g_bindir, g_prog[role]);
    argv[n++] = path;
    if (role == VG_ROLE_CTRL) {
        snprintf(a_prio, sizeof(a_prio), "%d", g_ctrl_prio);
        snprintf(a_hz, sizeof(a_hz), "%d", g_hz);
        argv[n++] = "-p"; argv[n++] = a_prio;
        argv[n++] = "-r"; argv[n++] = a_hz;
        if (recover)
            argv[n++] = "-R";
    } else if (role == VG_ROLE_PLANT) {
        snprintf(a_il, sizeof(a_il), "%d", g_interlock_ms);
        argv[n++] = "-i"; argv[n++] = a_il;
    }
    argv[n] = NULL;

    pid_t pid = -1;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        vg_log(VG_LV_CRIT, "spawn %s failed: %s", path, strerror(rc));
        return -1;
    }
    g_pid[role] = pid;
    vg_log(VG_LV_INFO, "spawned %s pid %d%s", g_prog[role], (int)pid, recover ? " (recover)" : "");
    publish();
    return pid;
}

static uint64_t safe_stop(int reason)
{
    vg_plant_safe_t m;
    uint64_t t_plant = 0;
    memset(&m, 0, sizeof(m));
    m.hdr.type = VG_MSG_PLANT_SAFE;
    m.reason = reason;
    if (g_plant_coid == -1 ||
        MsgSend(g_plant_coid, &m, sizeof(m), &t_plant, sizeof(t_plant)) == -1) {
        vg_log(VG_LV_CRIT, "SAFE-STOP FAILED: mechanism unreachable (%s)", strerror(errno));
        return 0;
    }
    g_pub.safe_stops++;
    return vg_now_ns();
}

/* Detection of a controller failure: make the pump safe before anything else. */
static void ctrl_failed(int kind)
{
    if (g_incident)
        return;             /* already handling (e.g. hang kill -> disconnect) */
    uint64_t t_detect = vg_now_ns();
    uint64_t t_safe = safe_stop(kind);

    uint64_t t_inj = atomic_exchange(&g_shm->inject.t_ns, 0);
    g_incident = kind;
    g_incident_detect = t_detect;
    g_pub.last_fault_kind = kind;
    g_pub.last_fault_t_ns = t_detect;
    g_pub.detect_to_safe_us = t_safe ? (uint32_t)((t_safe - t_detect) / 1000u) : 0;
    g_pub.detect_to_online_us = 0;
    if (t_inj && t_inj <= t_detect && t_detect - t_inj < 10000000000ull) {
        g_pub.inject_to_detect_us = (uint32_t)((t_detect - t_inj) / 1000u);
        g_pub.inject_to_safe_us = t_safe ? (uint32_t)((t_safe - t_inj) / 1000u) : 0;
    } else {
        g_pub.inject_to_detect_us = 0;
        g_pub.inject_to_safe_us = 0;
    }
    publish();
    if (g_pub.inject_to_safe_us)
        vg_log(VG_LV_CRIT, "%s detected: pump SAFE %u us after fault injection (detect->safe %u us)",
               vg_fault_kind_name(kind), g_pub.inject_to_safe_us, g_pub.detect_to_safe_us);
    else
        vg_log(VG_LV_CRIT, "%s detected: pump SAFE (detect->safe %u us)",
               vg_fault_kind_name(kind), g_pub.detect_to_safe_us);
}

static int restart_allowed(void)
{
    uint64_t now = vg_now_ns();
    int recent = 0;
    for (int i = 0; i < g_restart_n && i < 8; i++)
        if (now - g_restart_t[i] < 60000000000ull)
            recent++;
    if (recent >= g_budget)
        return 0;
    g_restart_t[g_restart_n % 8] = now;
    g_restart_n++;
    return 1;
}

static void respawn_ctrl(void)
{
    g_respawn_pending = 0;
    if (g_quit)
        return;
    if (!restart_allowed()) {
        g_pub.degraded = 1;
        publish();
        vg_log(VG_LV_CRIT, "restart budget exhausted (%d/60 s): pump held in SAFE state, "
               "service required", g_budget);
        return;
    }
    g_pub.restarts[VG_ROLE_CTRL]++;
    spawn_role(VG_ROLE_CTRL, 1);
}

static int role_of_scoid(int scoid)
{
    for (int r = 0; r < VG_ROLE__COUNT; r++)
        if (g_scoid[r] == scoid)
            return r;
    return -1;
}

static void on_disconnect(int scoid)
{
    int role = role_of_scoid(scoid);
    ConnectDetach(scoid);
    if (role < 0)
        return;
    g_scoid[role] = -1;
    pid_t dead = g_pid[role];
    publish();

    switch (role) {
    case VG_ROLE_CTRL:
        ctrl_failed(VG_FK_CRASH);   /* no-op if a hang was already handled */
        vg_log(VG_LV_WARN, "controller pid %d gone; respawning with state recovery", (int)dead);
        g_respawn_pending = 1;
        break;
    case VG_ROLE_PUMPD:
        g_pub.last_fault_kind = VG_FK_UI_CRASH;
        g_pub.inject_to_detect_us = g_pub.inject_to_safe_us = 0;
        g_pub.detect_to_safe_us = g_pub.detect_to_online_us = 0;
        atomic_store(&g_shm->inject.t_ns, 0);
        vg_log(VG_LV_WARN, "UI server pid %d died: infusion unaffected, restarting it", (int)dead);
        g_pub.restarts[VG_ROLE_PUMPD]++;
        if (!g_quit)
            spawn_role(VG_ROLE_PUMPD, 0);
        break;
    case VG_ROLE_PLANT:
        g_pub.last_fault_kind = VG_FK_PLANT_LOST;
        vg_log(VG_LV_CRIT, "pump mechanism pid %d lost: hardware fault, not restartable", (int)dead);
        if (g_plant_coid != -1) {
            ConnectDetach(g_plant_coid);
            g_plant_coid = -1;
        }
        break;
    default:
        break;
    }
}

static void on_hello(rcvid_t rcvid, const struct _msg_info *info, const vg_hello_t *h)
{
    int role = h->role;
    if ((size_t)info->msglen < sizeof(*h) || role <= VG_ROLE_SUP || role >= VG_ROLE_CLI) {
        MsgError(rcvid, EINVAL);
        return;
    }
    if (g_pid[role] != info->pid) {
        vg_log(VG_LV_WARN, "rejected HELLO for %s from unexpected pid %d", vg_role_name(role),
               (int)info->pid);
        MsgError(rcvid, EPERM);
        return;
    }
    g_scoid[role] = info->scoid;
    MsgReply(rcvid, EOK, NULL, 0);

    if (role == VG_ROLE_CTRL) {
        uint64_t now = vg_now_ns();
        g_hb_last = now;
        if (g_incident) {
            g_pub.detect_to_online_us = (uint32_t)((now - g_incident_detect) / 1000u);
            vg_log(VG_LV_INFO, "controller back online %.1f ms after detection; "
                   "infusion held until clinician ACK", g_pub.detect_to_online_us / 1000.0);
            g_incident = 0;
        }
    }
    publish();
}

static void shutdown_all(void)
{
    vg_log(VG_LV_INFO, "shutting down: safe-stopping pump");
    safe_stop(0);
    const int order[] = { VG_ROLE_PUMPD, VG_ROLE_CTRL, VG_ROLE_PLANT };
    for (int i = 0; i < 3; i++)
        if (g_pid[order[i]] > 0)
            kill(g_pid[order[i]], SIGTERM);
}

static void usage(void)
{
    fprintf(stderr,
        "usage: vg_sup [-d bindir] [-w watchdog_ms] [-r loop_hz] [-p ctrl_prio]\n"
        "              [-i interlock_ms] [-b restart_budget] [-t tick_us]\n"
        "  -t  set the system clock period (ClockPeriod) in microseconds\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int tick_us = 0, opt;
    {
        char self[PATH_MAX];
        snprintf(self, sizeof(self), "%s", argv[0]);
        snprintf(g_bindir, sizeof(g_bindir), "%s", dirname(self));
    }

    while ((opt = getopt(argc, argv, "d:w:r:p:i:b:t:")) != -1) {
        switch (opt) {
        case 'd': snprintf(g_bindir, sizeof(g_bindir), "%s", optarg); break;
        case 'w': g_wd_ms = atoi(optarg); break;
        case 'r': g_hz = atoi(optarg); break;
        case 'p': g_ctrl_prio = atoi(optarg); break;
        case 'i': g_interlock_ms = atoi(optarg); break;
        case 'b': g_budget = atoi(optarg); break;
        case 't': tick_us = atoi(optarg); break;
        default: usage();
        }
    }
    if (g_wd_ms < 2 || g_budget < 1)
        usage();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);   /* children are reaped automatically */
    signal(SIGPIPE, SIG_IGN);

    g_shm = vg_shm_open(VG_SHM_CREATE, 0);
    if (!g_shm) {
        perror("vg_sup: shm_open");
        return 1;
    }
    vg_log_init("vg_sup", g_shm, VG_ROLE_SUP);
    vg_set_prio(VG_PRIO_SUP);
    vg_lock_memory();

    if (tick_us > 0) {
        struct _clockperiod cp;
        memset(&cp, 0, sizeof(cp));
        cp.nsec = (unsigned long)tick_us * 1000ul;
        if (ClockPeriod(CLOCK_REALTIME, &cp, NULL, 0) == -1)
            vg_log(VG_LV_WARN, "ClockPeriod(%d us) failed: %s", tick_us, strerror(errno));
    }
    {
        struct _clockperiod cur;
        memset(&cur, 0, sizeof(cur));
        if (ClockPeriod(CLOCK_REALTIME, NULL, &cur, 0) != -1)
            g_pub.sys_tick_ns = (uint32_t)cur.nsec;
    }
    g_pub.wd_ms = (uint32_t)g_wd_ms;
    g_pid[VG_ROLE_SUP] = getpid();

    name_attach_t *att = name_attach(NULL, VG_NAME_SUP, 0);
    if (!att) {
        vg_log(VG_LV_CRIT, "name_attach(%s): %s", VG_NAME_SUP, strerror(errno));
        return 1;
    }
    vg_log(VG_LV_INFO, "supervisor up: watchdog %d ms, loop %d Hz, system tick %u ns, bin %s",
           g_wd_ms, g_hz, g_pub.sys_tick_ns, g_bindir);

    /* 1 kHz watchdog pulse on our own channel, at our own priority */
    int self_coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self_coid, VG_PRIO_SUP, VG_PULSE_WD, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        vg_log(VG_LV_CRIT, "timer_create: %s", strerror(errno));
        return 1;
    }
    struct itimerspec its = { { 0, 1000000 }, { 0, 1000000 } };

    /* bring-up order: mechanism, then controller, then UI server */
    if (spawn_role(VG_ROLE_PLANT, 0) < 0)
        return 1;
    g_plant_coid = vg_name_open_wait(VG_NAME_PLANT, 3000);
    if (g_plant_coid == -1) {
        vg_log(VG_LV_CRIT, "pump mechanism did not come up");
        return 1;
    }
    spawn_role(VG_ROLE_CTRL, 0);
    spawn_role(VG_ROLE_PUMPD, 0);
    timer_settime(tid, 0, &its, NULL);
    publish();

    uint64_t ticks = 0, hb_prev = 0;
    while (!g_quit) {
        rx_t rx;
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(att->chid, &rx, sizeof(rx), &info);
        if (rcvid == -1) {
            if (errno == EINTR)
                continue;
            vg_log(VG_LV_CRIT, "MsgReceive: %s", strerror(errno));
            break;
        }
        uint64_t now = vg_now_ns();

        if (rcvid == 0) {
            switch (rx.pulse.code) {
            case VG_PULSE_HB:
                if (rx.pulse.scoid == g_scoid[VG_ROLE_CTRL] && g_scoid[VG_ROLE_CTRL] != -1) {
                    if (hb_prev) {
                        uint32_t gap = (uint32_t)((now - hb_prev) / 1000u);
                        if (gap > g_pub.hb_gap_max_us && g_pub.hb_count > 100)
                            g_pub.hb_gap_max_us = gap;
                    }
                    hb_prev = now;
                    g_hb_last = now;
                    g_pub.hb_count++;
                }
                break;
            case VG_PULSE_WD:
                ticks++;
                if (g_scoid[VG_ROLE_CTRL] != -1 && !g_incident &&
                    now - g_hb_last > (uint64_t)g_wd_ms * 1000000ull) {
                    ctrl_failed(VG_FK_HANG);
                    vg_log(VG_LV_CRIT, "controller missed heartbeat for %d ms: killing pid %d",
                           g_wd_ms, (int)g_pid[VG_ROLE_CTRL]);
                    kill(g_pid[VG_ROLE_CTRL], SIGKILL);
                    hb_prev = 0;
                    /* its disconnect pulse triggers the respawn */
                }
                if (g_respawn_pending) {
                    hb_prev = 0;
                    respawn_ctrl();
                }
                if (ticks % 10 == 0)
                    publish();
                break;
            case VG_PULSE_FATAL:
                if (rx.pulse.scoid == g_scoid[VG_ROLE_CTRL] && g_scoid[VG_ROLE_CTRL] != -1 &&
                    !g_incident) {
                    ctrl_failed(VG_FK_CRASH);
                    vg_log(VG_LV_CRIT, "controller took fatal signal %d: killing pid %d "
                           "(not waiting for the core dump)", rx.pulse.value.sival_int,
                           (int)g_pid[VG_ROLE_CTRL]);
                    kill(g_pid[VG_ROLE_CTRL], SIGKILL);
                    hb_prev = 0;
                }
                break;
            case _PULSE_CODE_DISCONNECT:
                on_disconnect(rx.pulse.scoid);
                break;
            case _PULSE_CODE_COIDDEATH:
                if (rx.pulse.value.sival_int == g_plant_coid) {
                    vg_log(VG_LV_CRIT, "connection to pump mechanism died");
                    ConnectDetach(g_plant_coid);
                    g_plant_coid = -1;
                }
                break;
            default:
                break;
            }
            continue;
        }

        if (vg_handle_sys_msg(rcvid, &rx.hdr))
            continue;
        if (rx.hdr.type == VG_MSG_HELLO)
            on_hello(rcvid, &info, &rx.hello);
        else
            MsgError(rcvid, ENOSYS);
    }

    shutdown_all();
    publish();
    return 0;
}
