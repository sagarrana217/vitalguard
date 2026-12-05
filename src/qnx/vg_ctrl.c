/*
 * vg_ctrl - the real-time infusion controller.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Two threads:
 *   RT thread  (SCHED_FIFO, default prio 60) blocks in MsgReceivePulse() on a
 *              private channel fed by a periodic timer pulse (default 1 kHz).
 *              Each cycle: drain the command mailbox, one MsgSend() round trip
 *              to vg_plant (actuate + sample), run the control core, publish
 *              telemetry + A/B persistent state to shared memory, and send a
 *              heartbeat pulse to the supervisor. It never blocks on a client.
 *   cmd thread (prio 25) is the name_attach("vg_ctrl") server. It only queues
 *              requests into a mailbox; the RT thread applies them at a cycle
 *              boundary and MsgReply()s directly, so commands are applied
 *              deterministically and a slow client can't delay the loop.
 *
 * Started with -R by the supervisor after a crash/hang: it restores infusion
 * accounting from shared memory, counts the encoder steps that happened during
 * the outage, and holds the pump in ALARM (CTRL_RESTART) until a clinician ACKs.
 */
#include "vg_common.h"
#include "vg_core.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#define MB_SIZE 8
typedef struct { rcvid_t rcvid; vg_cmd_t cmd; } mb_entry_t;

static pthread_mutex_t g_mb_lock = PTHREAD_MUTEX_INITIALIZER; /* QNX mutexes use priority inheritance */
static mb_entry_t g_mb[MB_SIZE];
static int        g_mb_count;

static vg_shm_t  *g_shm;
static vg_core_t  g_core;
static int        g_rt_prio = VG_PRIO_CTRL_RT;
static int        g_cmd_prio = VG_PRIO_CTRL_CMD;
static unsigned   g_hz = 1000;
static int        g_recover;
static int        g_restored;
static int        g_plant_coid = -1;
static int        g_sup_coid = -1;
static volatile uintptr_t g_fault_addr; /* 0: dereferenced by the crash fault */

/* A crashed QNX process is held while dumper writes its core, so the kernel's
 * disconnect pulse can arrive late. Tell the supervisor immediately (a pulse is
 * a non-blocking kernel call), then let the default action proceed. */
static void on_fatal_signal(int sig)
{
    if (g_sup_coid != -1)
        MsgSendPulse(g_sup_coid, VG_PRIO_SUP, VG_PULSE_FATAL, sig);
}

static void install_fatal_handlers(void)
{
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fatal_signal;
    sa.sa_flags = SA_RESETHAND;     /* re-fault -> default action (core dump) */
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
        sigaction(sigs[i], &sa, NULL);
}

typedef union {
    struct _pulse     pulse;
    vg_msghdr_t       hdr;
    vg_ctrl_cmd_msg_t cmd;
} rx_t;

/* ------------------------------------------------------------------ */
/* command thread: queue only                                          */
/* ------------------------------------------------------------------ */
static void cmd_server(name_attach_t *att)
{
    for (;;) {
        rx_t rx;
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(att->chid, &rx, sizeof(rx), &info);
        if (rcvid == -1) {
            if (errno == EINTR)
                continue;
            vg_log(VG_LV_CRIT, "cmd MsgReceive: %s", strerror(errno));
            return;
        }
        if (rcvid == 0) {
            if (rx.pulse.code == _PULSE_CODE_DISCONNECT)
                ConnectDetach(rx.pulse.scoid);
            continue;
        }
        if (vg_handle_sys_msg(rcvid, &rx.hdr))
            continue;
        if (rx.hdr.type != VG_MSG_CTRL_CMD || (size_t)info.msglen < sizeof(vg_ctrl_cmd_msg_t)) {
            MsgError(rcvid, rx.hdr.type == VG_MSG_CTRL_CMD ? EBADMSG : ENOSYS);
            continue;
        }
        if (!vg_client_is_root(info.scoid)) {
            MsgError(rcvid, EPERM);
            continue;
        }
        pthread_mutex_lock(&g_mb_lock);
        int ok = g_mb_count < MB_SIZE;
        if (ok) {
            g_mb[g_mb_count].rcvid = rcvid;
            g_mb[g_mb_count].cmd = rx.cmd.cmd;
            g_mb_count++;
        }
        pthread_mutex_unlock(&g_mb_lock);
        if (!ok)
            MsgError(rcvid, EBUSY);
    }
}

/* ------------------------------------------------------------------ */
/* RT thread                                                            */
/* ------------------------------------------------------------------ */
static vg_telem_body_t g_tel;

static void fill_telem(uint64_t now)
{
    vg_core_t *c = &g_core;
    int n;
    const vg_drug_t *lib = vg_druglib(&n);
    g_tel.state = c->state;
    g_tel.alarms = c->alarms;
    g_tel.alarms_history = c->alarms_history;
    g_tel.drug = c->drug;
    snprintf(g_tel.drug_name, sizeof(g_tel.drug_name), "%s",
             (c->drug >= 0 && c->drug < n) ? lib[c->drug].name : "");
    g_tel.rate_ml_h = c->rate_ml_h;
    g_tel.vtbi_ml = c->vtbi_ml;
    g_tel.active_rate = c->active_rate;
    g_tel.cmd_rate = c->cmd_rate;
    g_tel.delivered_ml = c->delivered_ml;
    g_tel.expected_ml = c->expected_ml;
    g_tel.p_filt = c->p_filt;
    g_tel.p_slope = c->p_slope;
    g_tel.p_base = c->p_base;
    g_tel.occl_trigger = c->occl_trigger;
    g_tel.occl_detect_s = c->occl_detect_s;
    g_tel.air_window_ul = c->air_window_ul;
    g_tel.run_ms = c->run_ms;
    g_tel.loop_hz = g_hz;
    g_tel.rt_prio = g_rt_prio;
    g_tel.pid = (int32_t)getpid();
    g_tel.restored = (uint32_t)g_restored;
    g_tel.t_ns = now;
}

static void process_mailbox(void)
{
    mb_entry_t local[MB_SIZE];
    int n = 0;
    /* never block the RT loop: if the cmd thread holds the lock, try next cycle */
    if (pthread_mutex_trylock(&g_mb_lock) != EOK)
        return;
    n = g_mb_count;
    memcpy(local, g_mb, sizeof(mb_entry_t) * (size_t)n);
    g_mb_count = 0;
    pthread_mutex_unlock(&g_mb_lock);

    for (int i = 0; i < n; i++) {
        vg_cmd_result_t res;
        memset(&res, 0, sizeof(res));
        vg_core_command(&g_core, &local[i].cmd, &res);
        MsgReply(local[i].rcvid, EOK, &res, sizeof(res));
        g_tel.last_cmd_status = res.status;
        snprintf(g_tel.last_cmd, sizeof(g_tel.last_cmd), "%s", res.msg);
        vg_log((res.status ? VG_LV_WARN : VG_LV_INFO) | VG_LOG_NOSTDIO,
               "cmd %u -> %s%s", local[i].cmd.code, res.status ? "REJECTED: " : "", res.msg);

        if (local[i].cmd.code == VG_CMD_FAULT_HANG) {
            vg_log(VG_LV_CRIT | VG_LOG_NOSTDIO, "FAULT: RT thread entering infinite loop at prio %d",
                   g_rt_prio);
            for (;;)
                __asm__ __volatile__("" ::: "memory");
        }
        if (local[i].cmd.code == VG_CMD_FAULT_CRASH) {
            vg_log(VG_LV_CRIT | VG_LOG_NOSTDIO, "FAULT: dereferencing NULL (simulated software defect)");
            *(volatile int *)g_fault_addr = 0xDEAD;
        }
    }
}

static void log_transitions(vg_state_t old_state, uint32_t old_alarms)
{
    uint32_t fresh = g_core.alarms & ~old_alarms;
    for (int b = 0; b < VG_ALM__COUNT; b++) {
        if (!(fresh & (1u << b)))
            continue;
        if ((1u << b) == VG_ALM_OCCLUSION)
            vg_log(VG_LV_CRIT | VG_LOG_NOSTDIO, "ALARM %s (%s criterion, %.0f mmHg, slope %.1f mmHg/s)",
                   vg_alarm_name(b), g_core.occl_trigger == 2 ? "slope" : "limit",
                   (double)g_core.p_filt, (double)g_core.p_slope);
        else
            vg_log(((1u << b) & VG_ALM_STOPPING ? VG_LV_CRIT : VG_LV_WARN) | VG_LOG_NOSTDIO,
                   "ALARM %s", vg_alarm_name(b));
    }
    if (g_core.state != old_state)
        vg_log(VG_LV_INFO | VG_LOG_NOSTDIO, "state %s -> %s", vg_state_name(old_state),
               vg_state_name(g_core.state));
}

static void *rt_main(void *arg)
{
    (void)arg;
    int rc = vg_set_prio(g_rt_prio);
    if (rc != EOK)
        vg_log(VG_LV_WARN, "cannot set RT priority %d: %s", g_rt_prio, strerror(rc));

    int flags = 0;
#ifdef _NTO_CHF_PRIVATE
    flags |= _NTO_CHF_PRIVATE;       /* nobody else can connect to the tick channel */
#endif
    int chid = ChannelCreate(flags);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) {
        vg_log(VG_LV_CRIT, "tick channel: %s", strerror(errno));
        exit(1);
    }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, g_rt_prio, VG_PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        vg_log(VG_LV_CRIT, "timer_create: %s", strerror(errno));
        exit(1);
    }
    const uint64_t period = 1000000000ull / g_hz;
    struct itimerspec its;
    its.it_value.tv_sec = (time_t)(period / 1000000000ull);
    its.it_value.tv_nsec = (long)(period % 1000000000ull);
    its.it_interval = its.it_value;
    timer_settime(tid, 0, &its, NULL);

    vg_log(VG_LV_INFO, "RT loop %u Hz at SCHED_FIFO %d%s", g_hz, g_rt_prio,
           g_restored ? " (recovered state, holding in ALARM)" : "");

    vg_actuation_t act = { 0.0f, 0 };
    uint64_t prev = 0;
    uint32_t consecutive_plant_err = 0;
    uint32_t hist_div = g_hz / 10 ? g_hz / 10 : 1;
    vg_persist_save(&g_shm->persist, &g_core);

    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof(p), NULL) == -1) {
            if (errno == EINTR)
                continue;
            vg_log(VG_LV_CRIT, "MsgReceivePulse: %s", strerror(errno));
            exit(1);
        }
        if (p.code != VG_PULSE_TICK)
            continue;

        uint64_t now = vg_now_ns();
        uint64_t c0 = ClockCycles();
        float dt = (float)period * 1e-9f;
        if (prev) {
            uint64_t interval = now - prev;
            uint64_t jitter = interval > period ? interval - period : period - interval;
            vg_hist_add(&g_tel.jitter, jitter);
            if (interval > period + period / 2) {
                g_tel.overruns++;
                vg_core_note_overrun(&g_core);
            }
            dt = (float)interval * 1e-9f;
        }
        prev = now;

        vg_state_t old_state = g_core.state;
        uint32_t old_alarms = g_core.alarms;

        process_mailbox();

        /* one round trip: send last actuation, receive this cycle's sensors */
        vg_sensors_t sens;
        vg_plant_io_t m;
        memset(&m, 0, sizeof(m));
        m.hdr.type = VG_MSG_PLANT_IO;
        m.seq = (uint32_t)g_tel.cycles;
        m.act = act;
        int io_ok = g_plant_coid != -1 &&
                    MsgSend(g_plant_coid, &m, sizeof(m), &sens, sizeof(sens)) != -1;
        if (io_ok) {
            consecutive_plant_err = 0;
            vg_core_step(&g_core, &sens, dt, &act);
        } else {
            g_tel.plant_errors++;
            if (++consecutive_plant_err >= 3)
                vg_core_raise(&g_core, VG_ALM_PLANT_LOST);
            if (consecutive_plant_err % 500 == 0) {
                if (g_plant_coid != -1)
                    name_close(g_plant_coid);
                g_plant_coid = name_open(VG_NAME_PLANT, 0);
            }
            act.rate_ml_h = 0.0f;
        }
        g_tel.pressure_mmhg = io_ok ? sens.pressure_mmhg : g_tel.pressure_mmhg;

        log_transitions(old_state, old_alarms);

        vg_persist_save(&g_shm->persist, &g_core);
        g_tel.cycles++;
        if (g_tel.cycles % hist_div == 0) {
            uint32_t i = g_tel.hist_idx % VG_HIST_POINTS;
            g_tel.hist_p[i] = g_core.p_filt;
            g_tel.hist_rate[i] = g_core.cmd_rate;
            g_tel.hist_idx++;
        }
        fill_telem(now);
        vg_hist_add(&g_tel.exec, vg_cycles_to_ns(ClockCycles() - c0));
        VG_SEQ_PUBLISH(g_shm->telem, &g_tel);

        if (g_sup_coid != -1)
            MsgSendPulse(g_sup_coid, g_rt_prio, VG_PULSE_HB, (int)(g_tel.cycles & 0x7fffffff));
    }
    return NULL;
}

static void usage(void)
{
    fprintf(stderr, "usage: vg_ctrl [-p rt_prio] [-c cmd_prio] [-r loop_hz] [-R]\n"
                    "  -R  recover state after a crash (used by vg_sup)\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "p:c:r:R")) != -1) {
        switch (opt) {
        case 'p': g_rt_prio = atoi(optarg); break;
        case 'c': g_cmd_prio = atoi(optarg); break;
        case 'r': g_hz = (unsigned)atoi(optarg); break;
        case 'R': g_recover = 1; break;
        default: usage();
        }
    }
    if (g_hz < 10 || g_hz > 10000)
        usage();

    g_shm = vg_shm_open(VG_SHM_RW, 3000);
    if (!g_shm) {
        perror("vg_ctrl: shm");
        return 1;
    }
    vg_log_init("vg_ctrl", g_shm, VG_ROLE_CTRL);
    vg_lock_memory();

    if (g_recover) {
        g_restored = vg_persist_restore(&g_shm->persist, &g_core);
        if (g_restored)
            vg_log(VG_LV_WARN, "recovered infusion state: %.4f mL delivered, holding for ACK",
                   g_core.delivered_ml);
        else
            vg_log(VG_LV_WARN, "no valid persisted state; starting IDLE with CTRL_RESTART");
        if (!g_restored)
            vg_core_raise(&g_core, VG_ALM_CTRL_RESTART);
    } else {
        vg_core_init(&g_core);
        memset(&g_shm->persist, 0, sizeof(g_shm->persist));
    }
    /* keep cumulative loop statistics across restarts for the monitor */
    VG_SEQ_SNAPSHOT(g_shm->telem, &g_tel);
    if (!g_recover)
        memset(&g_tel, 0, sizeof(g_tel));
    g_tel.restored = (uint32_t)g_restored;
    snprintf(g_tel.last_cmd, sizeof(g_tel.last_cmd), "%s",
             g_recover ? "controller restarted by supervisor" : "controller started");

    g_plant_coid = vg_name_open_wait(VG_NAME_PLANT, 3000);
    if (g_plant_coid == -1)
        vg_log(VG_LV_CRIT, "pump mechanism not found");
    g_sup_coid = vg_name_open_wait(VG_NAME_SUP, 3000);
    if (g_sup_coid == -1 || vg_hello(g_sup_coid, VG_ROLE_CTRL) == -1) {
        vg_log(VG_LV_WARN, "running without supervisor (no watchdog!)");
        g_sup_coid = -1;
    }

    install_fatal_handlers();

    name_attach_t *att = name_attach(NULL, VG_NAME_CTRL, 0);
    if (!att) {
        vg_log(VG_LV_CRIT, "name_attach(%s): %s", VG_NAME_CTRL, strerror(errno));
        return 1;
    }

    pthread_attr_t pa;
    struct sched_param sp;
    pthread_attr_init(&pa);
    pthread_attr_setinheritsched(&pa, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&pa, SCHED_FIFO);
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = g_rt_prio;
    pthread_attr_setschedparam(&pa, &sp);
    pthread_t rt;
    int rc = pthread_create(&rt, &pa, rt_main, NULL);
    if (rc != EOK) {
        vg_log(VG_LV_CRIT, "pthread_create(RT): %s", strerror(rc));
        return 1;
    }
    pthread_setname_np(rt, "vg_rt_loop");
    pthread_setname_np(pthread_self(), "vg_cmd");

    vg_set_prio(g_cmd_prio);
    cmd_server(att);
    return 1;
}
