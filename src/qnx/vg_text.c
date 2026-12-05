/*
 * VitalGuard - text status report + command parser (portable).
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_text.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *g_roles[VG_ROLE__COUNT] = { "sup", "plant", "ctrl", "pumpd", "cli" };

const char *vg_role_name(int r)
{
    return (r >= 0 && r < VG_ROLE__COUNT) ? g_roles[r] : "?";
}

const char *vg_fault_kind_name(int k)
{
    switch (k) {
    case VG_FK_CRASH:      return "controller crash";
    case VG_FK_HANG:       return "controller hang";
    case VG_FK_UI_CRASH:   return "UI server crash";
    case VG_FK_PLANT_LOST: return "pump mechanism lost";
    default:               return "none";
    }
}

typedef struct { char *buf; size_t len, off; } sb_t;

static void sb(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb(sb_t *b, const char *fmt, ...)
{
    if (b->off >= b->len)
        return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(b->buf + b->off, b->len - b->off, fmt, ap);
    va_end(ap);
    if (w > 0)
        b->off += (size_t)w;
    if (b->off >= b->len)
        b->off = b->len - 1;
}

int vg_format_status(const vg_telem_body_t *t, const vg_plant_body_t *p,
                     const vg_sup_body_t *s, char *buf, size_t len)
{
    sb_t b = { buf, len, 0 };
    char alm[160];
    if (len == 0)
        return 0;
    buf[0] = '\0';

    double jit_avg = t->jitter.count ? (double)t->jitter.sum_ns / t->jitter.count / 1000.0 : 0.0;
    double exe_avg = t->exec.count ? (double)t->exec.sum_ns / t->exec.count / 1000.0 : 0.0;

    sb(&b, "device: VitalGuard syringe pump (QNX Neutrino 8.0)\n");
    sb(&b, "state: %s\n", vg_state_name((vg_state_t)t->state));
    sb(&b, "alarms: %s\n", vg_alarm_list(t->alarms, alm, sizeof(alm)));
    sb(&b, "drug: %s\n", t->drug_name[0] ? t->drug_name : "-");
    sb(&b, "rate_ml_h: %.2f\n", t->rate_ml_h);
    sb(&b, "motor_cmd_ml_h: %.2f\n", t->cmd_rate);
    sb(&b, "vtbi_ml: %.2f\n", t->vtbi_ml);
    sb(&b, "delivered_ml: %.4f\n", t->delivered_ml);
    sb(&b, "patient_ml_truth: %.4f\n", p->delivered_ml);
    sb(&b, "pressure_mmhg: %.1f\n", t->p_filt);
    sb(&b, "pressure_slope_mmhg_s: %.2f\n", t->p_slope);
    if (t->occl_trigger)
        sb(&b, "last_occlusion: %s criterion at t=%.2f s\n",
           t->occl_trigger == 2 ? "rate-aware slope" : "absolute limit",
           t->occl_detect_s);
    sb(&b, "loop_hz: %u\n", t->loop_hz);
    sb(&b, "rt_priority: %d\n", t->rt_prio);
    sb(&b, "cycles: %llu\n", (unsigned long long)t->cycles);
    sb(&b, "jitter_us: avg %.1f p99<=%u max %.1f\n", jit_avg,
       vg_hist_percentile_us(&t->jitter, 99.0), t->jitter.max_ns / 1000.0);
    sb(&b, "exec_us: avg %.1f p99<=%u max %.1f\n", exe_avg,
       vg_hist_percentile_us(&t->exec, 99.0), t->exec.max_ns / 1000.0);
    sb(&b, "overruns: %u\n", t->overruns);
    sb(&b, "controller_restored: %s\n", t->restored ? "yes" : "no");
    sb(&b, "watchdog_ms: %u\n", s->wd_ms);
    sb(&b, "heartbeat_gap_max_us: %u\n", s->hb_gap_max_us);
    sb(&b, "safe_stops: %u\n", s->safe_stops);
    sb(&b, "supervisor: %s\n", s->degraded ? "DEGRADED (restart budget exhausted)" : "ok");
    sb(&b, "restarts: ctrl %u pumpd %u\n", s->restarts[VG_ROLE_CTRL], s->restarts[VG_ROLE_PUMPD]);
    sb(&b, "pids: sup %d plant %d ctrl %d pumpd %d\n", s->pid[VG_ROLE_SUP],
       s->pid[VG_ROLE_PLANT], s->pid[VG_ROLE_CTRL], s->pid[VG_ROLE_PUMPD]);
    if (s->last_fault_kind) {
        sb(&b, "last_fault: %s\n", vg_fault_kind_name(s->last_fault_kind));
        if (s->inject_to_safe_us)
            sb(&b, "fault_inject_to_safe_us: %u\n", s->inject_to_safe_us);
        sb(&b, "fault_detect_to_safe_us: %u\n", s->detect_to_safe_us);
        if (s->detect_to_online_us)
            sb(&b, "fault_detect_to_ctrl_online_us: %u\n", s->detect_to_online_us);
    }
    sb(&b, "mechanism: %s%s%s%s\n", p->safe_latched ? "SAFE-LATCHED " : "",
       p->occluded ? "[occluded] " : "", p->stalled ? "[stalled] " : "",
       (!p->safe_latched && !p->occluded && !p->stalled) ? "normal" : "");
    sb(&b, "interlock_trips: %d\n", p->interlock_trips);
    sb(&b, "last_cmd: [%d] %s\n", t->last_cmd_status, t->last_cmd[0] ? t->last_cmd : "-");
    return (int)b.off;
}

int vg_parse_cmd(const char *line, vg_cmd_t *cmd, const char **err)
{
    char tmp[160];
    char *tok[8];
    int n = 0;
    char *save = NULL;

    memset(cmd, 0, sizeof(*cmd));
    *err = NULL;
    snprintf(tmp, sizeof(tmp), "%s", line);
    for (char *p = strtok_r(tmp, " \t\r\n", &save); p && n < 8; p = strtok_r(NULL, " \t\r\n", &save))
        tok[n++] = p;
    if (n == 0) {
        *err = "empty command";
        return EINVAL;
    }
    for (int i = 1; i < n; i++)
        if (strcasecmp(tok[i], "confirm") == 0)
            cmd->flags |= VG_CMDF_CONFIRM;

    const char *verb = tok[0];
    char *end;
    if (strcasecmp(verb, "start") == 0) {
        if (n < 4) {
            *err = "usage: start <drug> <rate_ml_h> <vtbi_ml> [confirm]";
            return EINVAL;
        }
        cmd->code = VG_CMD_START;
        snprintf(cmd->drug, sizeof(cmd->drug), "%s", tok[1]);
        cmd->rate_ml_h = strtof(tok[2], &end);
        if (*end) { *err = "bad rate"; return EINVAL; }
        cmd->vtbi_ml = strtof(tok[3], &end);
        if (*end) { *err = "bad vtbi"; return EINVAL; }
    } else if (strcasecmp(verb, "rate") == 0) {
        if (n < 2) {
            *err = "usage: rate <rate_ml_h> [confirm]";
            return EINVAL;
        }
        cmd->code = VG_CMD_RATE;
        cmd->rate_ml_h = strtof(tok[1], &end);
        if (*end) { *err = "bad rate"; return EINVAL; }
    } else if (strcasecmp(verb, "pause") == 0) {
        cmd->code = VG_CMD_PAUSE;
    } else if (strcasecmp(verb, "resume") == 0) {
        cmd->code = VG_CMD_RESUME;
    } else if (strcasecmp(verb, "stop") == 0) {
        cmd->code = VG_CMD_STOP;
    } else if (strcasecmp(verb, "ack") == 0) {
        cmd->code = VG_CMD_ACK;
    } else if (strcasecmp(verb, "fault") == 0 && n >= 2 && strcasecmp(tok[1], "hang") == 0) {
        cmd->code = VG_CMD_FAULT_HANG;
    } else if (strcasecmp(verb, "fault") == 0 && n >= 2 && strcasecmp(tok[1], "crash") == 0) {
        cmd->code = VG_CMD_FAULT_CRASH;
    } else {
        *err = "unknown command (start|rate|pause|resume|stop|ack|fault hang|fault crash)";
        return EINVAL;
    }
    return 0;
}
