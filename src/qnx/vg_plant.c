/*
 * vg_plant - the pump mechanism (stepper, plunger encoder, pressure and air
 * sensors, line clamp) as a QNX server process.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * On real hardware this process would be the driver for the motor controller
 * and sensors; here it wraps the physical model from src/core. It is a
 * name_attach() server that:
 *   - serves VG_MSG_PLANT_IO from the controller at the controller's priority
 *     (QNX message passing gives the server the client's priority, so a
 *     low-priority mechanism process cannot cause a priority inversion);
 *   - serves VG_MSG_PLANT_SAFE from the supervisor (latched safe state);
 *   - runs an independent motor-driver interlock on its own timer pulse:
 *     if the controller stops commanding for interlock_ms, the motor is
 *     de-energised even if the supervisor were also gone (defence in depth);
 *   - only accepts commands from root clients (kernel-verified credentials).
 */
#include "vg_common.h"
#include "vg_plant_model.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

typedef union {
    struct _pulse      pulse;
    vg_msghdr_t        hdr;
    vg_plant_io_t      io;
    vg_plant_safe_t    safe;
    vg_plant_fault_t   fault;
} rx_t;

static vg_shm_t  *g_shm;
static vg_plant_t g_model;
static vg_plant_body_t g_pub;

static void publish(void)
{
    g_pub.delivered_ml = g_model.delivered_ml;
    g_pub.plunger_ml = g_model.plunger_ml;
    g_pub.pressure_mmhg = vg_plant_pressure(&g_model);
    g_pub.rate_ml_h = g_model.safe_latched || g_model.stalled ? 0.0 : g_model.rate_cmd_ml_h;
    g_pub.air_total_ul = g_model.air_total_ul;
    g_pub.safe_latched = g_model.safe_latched;
    g_pub.occluded = g_model.occluded;
    g_pub.stalled = g_model.stalled;
    g_pub.air_pending_ul = g_model.air_pending_ul;
    g_pub.pid = (int32_t)getpid();
    g_pub.t_ns = g_model.t_ns;
    VG_SEQ_PUBLISH(g_shm->plant, &g_pub);
}

static void usage(void)
{
    fprintf(stderr, "usage: vg_plant [-p base_prio] [-i interlock_ms]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int base_prio = VG_PRIO_PLANT_BASE;
    int interlock_ms = 20;
    int opt;
    while ((opt = getopt(argc, argv, "p:i:")) != -1) {
        switch (opt) {
        case 'p': base_prio = atoi(optarg); break;
        case 'i': interlock_ms = atoi(optarg); break;
        default: usage();
        }
    }

    g_shm = vg_shm_open(VG_SHM_RW, 3000);
    if (!g_shm) {
        perror("vg_plant: shm");
        return 1;
    }
    vg_log_init("vg_plant", g_shm, VG_ROLE_PLANT);
    vg_set_prio(base_prio);
    vg_lock_memory();

    name_attach_t *att = name_attach(NULL, VG_NAME_PLANT, 0);
    if (!att) {
        vg_log(VG_LV_CRIT, "name_attach(%s) failed: %s", VG_NAME_PLANT, strerror(errno));
        return 1;
    }

    vg_plant_init(&g_model, vg_now_ns(), (uint32_t)getpid() * 2654435761u);
    publish();

    /* independent motor-driver interlock: its own periodic pulse */
    int self_coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self_coid, VG_PRIO_INTERLOCK, VG_PULSE_INTERLOCK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        vg_log(VG_LV_CRIT, "timer_create failed: %s", strerror(errno));
        return 1;
    }
    struct itimerspec its = { { 0, 5000000 }, { 0, 5000000 } };   /* 5 ms */
    timer_settime(tid, 0, &its, NULL);

    int sup = vg_name_open_wait(VG_NAME_SUP, 3000);
    if (sup == -1 || vg_hello(sup, VG_ROLE_PLANT) == -1)
        vg_log(VG_LV_WARN, "running without supervisor");

    vg_log(VG_LV_INFO, "pump mechanism online (interlock %d ms, base prio %d)",
           interlock_ms, base_prio);

    const uint64_t interlock_ns = (uint64_t)interlock_ms * 1000000ull;
    uint64_t last_cmd_ns = vg_now_ns();
    int tripped = 0;
    int trusted_scoid = -1;   /* cache of the last root-verified connection */

    for (;;) {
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
            case VG_PULSE_INTERLOCK:
                vg_plant_advance(&g_model, now);
                if (g_model.rate_cmd_ml_h != 0.0 && now - last_cmd_ns > interlock_ns) {
                    g_model.rate_cmd_ml_h = 0.0;
                    g_pub.interlock_trips++;
                    if (!tripped)
                        vg_log(VG_LV_WARN | VG_LOG_NOSTDIO,
                               "motor-driver interlock: no command for %d ms, motor de-energised",
                               interlock_ms);
                    tripped = 1;
                }
                publish();
                break;
            case _PULSE_CODE_DISCONNECT:
                if (rx.pulse.scoid == trusted_scoid)
                    trusted_scoid = -1;
                ConnectDetach(rx.pulse.scoid);
                break;
            default:
                break;
            }
            continue;
        }

        if (vg_handle_sys_msg(rcvid, &rx.hdr))
            continue;

        if (info.scoid != trusted_scoid) {
            if (!vg_client_is_root(info.scoid)) {
                MsgError(rcvid, EPERM);
                continue;
            }
            trusted_scoid = info.scoid;
        }

        switch (rx.hdr.type) {
        case VG_MSG_PLANT_IO: {
            if ((size_t)info.msglen < sizeof(vg_plant_io_t)) {
                MsgError(rcvid, EBADMSG);
                break;
            }
            vg_sensors_t s;
            vg_plant_advance(&g_model, now);
            int was_latched = g_model.safe_latched;
            vg_plant_command(&g_model, &rx.io.act);
            if (was_latched && !g_model.safe_latched)
                vg_log(VG_LV_INFO | VG_LOG_NOSTDIO, "safe state released by acknowledged controller");
            vg_plant_sample(&g_model, &s);
            last_cmd_ns = now;
            tripped = 0;
            g_pub.ios++;
            MsgReply(rcvid, EOK, &s, sizeof(s));
            if ((g_pub.ios & 7u) == 0)
                publish();
            break;
        }
        case VG_MSG_PLANT_SAFE: {
            vg_plant_advance(&g_model, now);
            vg_plant_safe_stop(&g_model);
            uint64_t t = vg_now_ns();
            MsgReply(rcvid, EOK, &t, sizeof(t));
            publish();
            vg_log(VG_LV_CRIT, "SAFE STATE engaged: motor off, line clamped (reason %d)",
                   rx.safe.reason);
            break;
        }
        case VG_MSG_PLANT_FAULT: {
            int f = rx.fault.fault;
            if ((size_t)info.msglen < sizeof(vg_plant_fault_t) || f < 0 || f >= VG_FAULT__COUNT) {
                MsgError(rcvid, EINVAL);
                break;
            }
            vg_plant_advance(&g_model, now);
            vg_plant_fault(&g_model, f);
            MsgReply(rcvid, EOK, NULL, 0);
            publish();
            vg_log(VG_LV_WARN, "mechanism fault injected: %s", vg_fault_name(f));
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
            break;
        }
    }
    return 1;
}
