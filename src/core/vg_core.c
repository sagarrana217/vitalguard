/*
 * VitalGuard - infusion pump control core (portable, deterministic).
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_core.h"
#include "vg_util.h"

#include <errno.h>
#include <stdarg.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Generic drug names only; limits are illustrative, NOT clinical guidance. */
static const vg_drug_t g_lib[] = {
    /* name        min    soft    hard    max_vtbi */
    { "saline",    1.0f,  500.f,  999.f,  1000.f },
    { "heparin",   0.5f,  40.0f,  50.0f,   100.f },
    { "insulin",   0.1f,  10.0f,  15.0f,    50.f },
    { "dopamine",  1.0f,  80.0f, 100.0f,   250.f },
    { "morphine",  0.5f,  10.0f,  20.0f,    50.f },
    { "antibiotic",10.f, 200.0f, 300.0f,   500.f },
};

const vg_drug_t *vg_druglib(int *count)
{
    if (count)
        *count = (int)(sizeof(g_lib) / sizeof(g_lib[0]));
    return g_lib;
}

int vg_drug_find(const char *name)
{
    int n;
    const vg_drug_t *lib = vg_druglib(&n);
    for (int i = 0; i < n; i++)
        if (strncasecmp(lib[i].name, name, VG_DRUG_NAME_MAX) == 0)
            return i;
    return -1;
}

static const char *g_state_names[VG_ST__COUNT] = {
    "IDLE", "RUNNING", "PAUSED", "KVO", "ALARM"
};
static const char *g_alarm_names[VG_ALM__COUNT] = {
    "OCCLUSION", "AIR_IN_LINE", "VOLUME_DEVIATION", "CTRL_RESTART",
    "PUMP_LOST", "TIMING", "VTBI_DONE", "SENSOR"
};

const char *vg_state_name(vg_state_t s)
{
    return (s >= 0 && s < VG_ST__COUNT) ? g_state_names[s] : "?";
}

const char *vg_alarm_name(int bit)
{
    return (bit >= 0 && bit < VG_ALM__COUNT) ? g_alarm_names[bit] : "?";
}

char *vg_alarm_list(uint32_t mask, char *buf, int len)
{
    int off = 0;
    if (len <= 0)
        return buf;
    buf[0] = '\0';
    for (int b = 0; b < VG_ALM__COUNT; b++) {
        if (!(mask & (1u << b)))
            continue;
        int w = snprintf(buf + off, (size_t)(len - off), "%s%s",
                         off ? "," : "", g_alarm_names[b]);
        if (w < 0 || w >= len - off)
            break;
        off += w;
    }
    if (off == 0)
        snprintf(buf, (size_t)len, "none");
    return buf;
}

void vg_core_init(vg_core_t *c)
{
    memset(c, 0, sizeof(*c));
    c->state = VG_ST_IDLE;
    c->drug = -1;
}

static int result(vg_cmd_result_t *r, int status, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int result(vg_cmd_result_t *r, int status, const char *fmt, ...)
{
    if (r) {
        va_list ap;
        va_start(ap, fmt);
        r->status = status;
        vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
        va_end(ap);
    }
    return status;
}

static void blank_detector(vg_core_t *c)
{
    c->blank_s = 3.0f;   /* ~6 line time-constants for pressure to settle */
    c->rise_s = 0.0f;
}

static int check_rate(const vg_drug_t *d, float rate, uint32_t flags,
                      vg_cmd_result_t *res)
{
    if (!(rate > 0.0f) || rate < d->min_rate || rate > d->hard_max)
        return result(res, ERANGE, "HARD LIMIT %s: %.1f-%.1f mL/h (asked %.2f)",
                      d->name, d->min_rate, d->hard_max, rate);
    if (rate > d->soft_max && !(flags & VG_CMDF_CONFIRM))
        return result(res, EAGAIN,
                      "SOFT LIMIT %s: %.2f > %.1f mL/h, re-send with 'confirm'",
                      d->name, rate, d->soft_max);
    return 0;
}

int vg_core_command(vg_core_t *c, const vg_cmd_t *cmd, vg_cmd_result_t *res)
{
    int n;
    const vg_drug_t *lib = vg_druglib(&n);

    switch (cmd->code) {
    case VG_CMD_START: {
        if (c->alarms & VG_ALM_STOPPING)
            return result(res, EPERM, "alarm active: acknowledge first");
        if (c->state == VG_ST_RUNNING || c->state == VG_ST_PAUSED)
            return result(res, EBUSY, "infusion in progress: stop first");
        char name[VG_DRUG_NAME_MAX + 1];
        memcpy(name, cmd->drug, VG_DRUG_NAME_MAX);
        name[VG_DRUG_NAME_MAX] = '\0';
        int idx = vg_drug_find(name);
        if (idx < 0)
            return result(res, ENOENT, "unknown drug '%s'", name);
        int rc = check_rate(&lib[idx], cmd->rate_ml_h, cmd->flags, res);
        if (rc)
            return rc;
        if (!(cmd->vtbi_ml > 0.0f) || cmd->vtbi_ml > lib[idx].max_vtbi)
            return result(res, ERANGE, "VTBI %s: 0-%.0f mL (asked %.1f)",
                          lib[idx].name, lib[idx].max_vtbi, cmd->vtbi_ml);
        c->drug = idx;
        c->rate_ml_h = cmd->rate_ml_h;
        c->active_rate = cmd->rate_ml_h;
        c->vtbi_ml = cmd->vtbi_ml;
        c->delivered_ml = 0.0;
        c->expected_ml = 0.0;
        c->run_ms = 0;
        c->backoff = 0;
        c->occl_trigger = 0;
        c->alarms &= ~(VG_ALM_VTBI_DONE | VG_ALM_TIMING);
        c->state = VG_ST_RUNNING;
        blank_detector(c);
        return result(res, 0, "started %s %.2f mL/h VTBI %.1f mL",
                      lib[idx].name, c->rate_ml_h, c->vtbi_ml);
    }
    case VG_CMD_RATE: {
        if (c->state != VG_ST_RUNNING && c->state != VG_ST_PAUSED)
            return result(res, EPERM, "rate change only while running/paused");
        int rc = check_rate(&lib[c->drug], cmd->rate_ml_h, cmd->flags, res);
        if (rc)
            return rc;
        c->rate_ml_h = cmd->rate_ml_h;
        c->active_rate = cmd->rate_ml_h;
        blank_detector(c);
        return result(res, 0, "rate %.2f mL/h", c->rate_ml_h);
    }
    case VG_CMD_PAUSE:
        if (c->state != VG_ST_RUNNING && c->state != VG_ST_KVO)
            return result(res, EPERM, "not running");
        c->state = VG_ST_PAUSED;
        return result(res, 0, "paused");
    case VG_CMD_RESUME:
        if (c->alarms & VG_ALM_STOPPING)
            return result(res, EPERM, "alarm active: acknowledge first");
        if (c->state != VG_ST_PAUSED)
            return result(res, EPERM, "not paused");
        if (c->delivered_ml >= c->vtbi_ml) {
            c->state = VG_ST_KVO;
            c->active_rate = fminf(VG_KVO_RATE_ML_H, c->rate_ml_h);
        } else {
            c->state = VG_ST_RUNNING;
            c->active_rate = c->rate_ml_h;
        }
        /* re-baseline the volume plan: a back-off retraction only pulled
         * back fluid that was compressed in the line, it was never delivered */
        c->expected_ml = c->delivered_ml;
        blank_detector(c);
        return result(res, 0, "resumed (%s)", vg_state_name(c->state));
    case VG_CMD_STOP:
        /* infusion abandoned; latched alarms still need an ACK */
        c->state = (c->alarms & VG_ALM_STOPPING) ? VG_ST_ALARM : VG_ST_IDLE;
        c->active_rate = 0.0f;
        c->drug = -1;
        return result(res, 0, "stopped");
    case VG_CMD_ACK: {
        uint32_t want = c->alarms;
        if (!want)
            return result(res, 0, "nothing to acknowledge");
        uint32_t clear = want;
        if ((want & VG_ALM_OCCLUSION) && c->p_filt >= 50.0f)
            clear &= ~VG_ALM_OCCLUSION;
        if ((want & VG_ALM_AIR) && c->air_run_ul > 0.0f)
            clear &= ~VG_ALM_AIR;
        c->alarms &= ~clear;
        if (c->alarms & VG_ALM_OCCLUSION)
            return result(res, EAGAIN, "occlusion still present (%.0f mmHg)",
                          (double)c->p_filt);
        if (c->alarms & VG_ALM_AIR)
            return result(res, EAGAIN, "air still in line");
        if (c->air_window_ul > 0.0f && (clear & VG_ALM_AIR))
            c->air_window_ul = 0.0f; /* clinician primed / removed the air */
        if (c->state == VG_ST_ALARM && !(c->alarms & VG_ALM_STOPPING)) {
            c->state = (c->drug >= 0) ? VG_ST_PAUSED : VG_ST_IDLE;
            c->backoff = 0;
        }
        c->pending_flags |= VG_ACT_CLEAR_SAFE;
        return result(res, 0, "acknowledged; %s", vg_state_name(c->state));
    }
    case VG_CMD_FAULT_HANG:
    case VG_CMD_FAULT_CRASH:
        return result(res, 0, "fault accepted");
    default:
        return result(res, ENOSYS, "unknown command %u", cmd->code);
    }
}

void vg_core_raise(vg_core_t *c, uint32_t alarm)
{
    uint32_t fresh = alarm & ~c->alarms;
    c->alarms |= alarm;
    c->alarms_history |= alarm;
    if (alarm & VG_ALM_STOPPING) {
        c->state = VG_ST_ALARM;
        if (fresh & VG_ALM_OCCLUSION) {
            c->backoff = 1;
            c->backoff_ml = 0.0;
        }
    }
}

void vg_core_note_overrun(vg_core_t *c)
{
    c->timing_overruns++;
    c->overrun_score += 1.0f;
    if (c->overrun_score > 10.0f)
        vg_core_raise(c, VG_ALM_TIMING);
}

void vg_core_step(vg_core_t *c, const vg_sensors_t *s, float dt, vg_actuation_t *out)
{
    if (!(dt > 0.0f))
        dt = 0.0f;
    if (dt > 0.1f)
        dt = 0.1f;

    /* --- encoder -> delivered volume -------------------------------- */
    if (!c->have_enc) {
        c->enc_last = s->encoder_steps;
        c->have_enc = 1;
    }
    int64_t d = s->encoder_steps - c->enc_last;
    c->enc_last = s->encoder_steps;
    double dml = (double)d / VG_STEPS_PER_ML;
    if (c->state != VG_ST_IDLE)
        c->delivered_ml += dml;
    if (c->backoff && dml < 0.0)
        c->backoff_ml += -dml;

    /* --- sensor plausibility --------------------------------------- */
    float p = s->pressure_mmhg;
    if (!(p >= -50.0f && p <= 2000.0f)) {
        vg_core_raise(c, VG_ALM_SENSOR);
        p = c->p_filt;
    }

    /* --- pressure filter + slope ----------------------------------- */
    float a = dt / (0.05f + dt);
    c->p_filt += a * (p - c->p_filt);
    c->p_hist_acc_s += dt;
    while (c->p_hist_acc_s >= 0.05f) {
        c->p_hist_acc_s -= 0.05f;
        memmove(&c->p_hist[0], &c->p_hist[1], sizeof(c->p_hist) - sizeof(float));
        c->p_hist[7] = c->p_filt;
        if (c->p_hist_n < 8)
            c->p_hist_n++;
    }
    c->p_slope = (c->p_hist_n >= 8) ? (c->p_hist[7] - c->p_hist[0]) / 0.35f : 0.0f;

    /* leaky bucket for timing overruns */
    c->overrun_score -= dt * 2.0f;
    if (c->overrun_score < 0.0f)
        c->overrun_score = 0.0f;

    int forward = (c->state == VG_ST_RUNNING || c->state == VG_ST_KVO);
    if (forward) {
        c->run_ms += (uint64_t)(dt * 1000.0f + 0.5f);
        c->expected_ml += (double)c->active_rate * dt / 3600.0;

        /* volume deviation (stall / missed steps) */
        double err = c->expected_ml - c->delivered_ml;
        double tol = 0.02 + 0.005 * c->expected_ml;
        if (err > tol)
            vg_core_raise(c, VG_ALM_VOLUME_DEV);

        /* dual-criteria occlusion detection */
        if (c->blank_s > 0.0f) {
            c->blank_s -= dt;
            c->p_base = c->p_filt;
            c->rise_s = 0.0f;
        } else {
            uint32_t trig = 0;
            if (c->p_filt > VG_OCCL_LIMIT_MMHG)
                trig = 1;
            /* full-occlusion pressure rise for this rate: Q / C_line */
            float full_rise = (float)((double)c->active_rate / 3600.0 /
                                      VG_NOMINAL_COMPLIANCE_ML_PER_MMHG);
            float slope_thr = fmaxf(0.2f, 0.4f * full_rise);
            float delta_thr = fmaxf(8.0f, 0.25f * c->p_base);
            if (c->p_slope > slope_thr)
                c->rise_s += dt;
            else
                c->rise_s = 0.0f;
            if (!trig && c->rise_s >= 1.5f && (c->p_filt - c->p_base) > delta_thr)
                trig = 2;
            if (c->rise_s == 0.0f)
                c->p_base += (dt / 30.0f) * (c->p_filt - c->p_base);
            if (trig) {
                c->occl_trigger = trig;
                c->occl_detect_s = (float)c->run_ms / 1000.0f;
                vg_core_raise(c, VG_ALM_OCCLUSION);
            }
        }

        /* volume to be infused reached -> keep vein open */
        if (c->state == VG_ST_RUNNING && c->delivered_ml >= c->vtbi_ml) {
            c->state = VG_ST_KVO;
            c->active_rate = fminf(VG_KVO_RATE_ML_H, c->rate_ml_h);
            vg_core_raise(c, VG_ALM_VTBI_DONE);
            blank_detector(c);
        }
    }

    /* --- air-in-line ------------------------------------------------ */
    if (s->air_ul > 0.0f) {
        c->air_run_ul += s->air_ul;
        c->air_gap_s = 0.0f;
    } else {
        c->air_gap_s += dt;
        if (c->air_gap_s > 0.02f)
            c->air_run_ul = 0.0f;
    }
    c->air_window_ul = c->air_window_ul * (1.0f - dt / 900.0f) + s->air_ul;
    if (forward && (c->air_run_ul >= 50.0f || c->air_window_ul >= 500.0f))
        vg_core_raise(c, VG_ALM_AIR);

    /* --- actuation --------------------------------------------------- */
    float cmd = 0.0f;
    if (c->state == VG_ST_RUNNING || c->state == VG_ST_KVO) {
        float trim = (float)((c->expected_ml - c->delivered_ml) * 3600.0); /* Kp = 1/s */
        float lim = fmaxf(0.05f, 0.10f * c->active_rate);
        if (trim > lim) trim = lim;
        if (trim < -lim) trim = -lim;
        cmd = c->active_rate + trim;
        if (cmd < 0.0f)
            cmd = 0.0f;
    } else if (c->state == VG_ST_ALARM && c->backoff) {
        /* relieve trapped pressure so clearing the occlusion gives no bolus */
        if (c->p_filt > 15.0f && c->backoff_ml < 0.3)
            cmd = -300.0f;   /* short, fast plunger pull-back */
        else
            c->backoff = 0;
    }
    c->cmd_rate = cmd;
    out->rate_ml_h = cmd;
    out->flags = c->pending_flags;
    c->pending_flags = 0;
}

/* ---- persistence ----------------------------------------------------- */

static int slot_valid(const vg_persist_slot_t *s)
{
    return s->magic == VG_PERSIST_MAGIC &&
           s->crc == vg_crc32(s, offsetof(vg_persist_slot_t, crc));
}

void vg_persist_save(vg_persist_t *p, const vg_core_t *c)
{
    int v0 = slot_valid(&p->slot[0]), v1 = slot_valid(&p->slot[1]);
    uint32_t newest = 0;
    int target;
    if (!v0) {
        target = 0;
        newest = v1 ? p->slot[1].seq : 0;
    } else if (!v1) {
        target = 1;
        newest = p->slot[0].seq;
    } else if ((int32_t)(p->slot[0].seq - p->slot[1].seq) <= 0) {
        target = 0;
        newest = p->slot[1].seq;
    } else {
        target = 1;
        newest = p->slot[0].seq;
    }

    vg_persist_slot_t s;
    memset(&s, 0, sizeof(s));
    s.magic = VG_PERSIST_MAGIC;
    s.seq = newest + 1;
    s.state = (int32_t)c->state;
    s.alarms = c->alarms;
    s.drug = c->drug;
    s.rate_ml_h = c->rate_ml_h;
    s.vtbi_ml = c->vtbi_ml;
    s.active_rate = c->active_rate;
    s.delivered_ml = c->delivered_ml;
    s.expected_ml = c->expected_ml;
    s.enc_last = c->enc_last;
    s.run_ms = c->run_ms;
    s.crc = vg_crc32(&s, offsetof(vg_persist_slot_t, crc));
    memcpy(&p->slot[target], &s, sizeof(s));
}

int vg_persist_restore(const vg_persist_t *p, vg_core_t *c)
{
    int v0 = slot_valid(&p->slot[0]), v1 = slot_valid(&p->slot[1]);
    const vg_persist_slot_t *s = NULL;
    if (v0 && v1)
        s = ((int32_t)(p->slot[0].seq - p->slot[1].seq) > 0) ? &p->slot[0] : &p->slot[1];
    else if (v0)
        s = &p->slot[0];
    else if (v1)
        s = &p->slot[1];

    vg_core_init(c);
    if (!s)
        return 0;
    int n;
    vg_druglib(&n);
    c->drug = (s->drug >= 0 && s->drug < n) ? s->drug : -1;
    c->rate_ml_h = s->rate_ml_h;
    c->vtbi_ml = s->vtbi_ml;
    c->active_rate = s->active_rate;
    c->delivered_ml = s->delivered_ml;
    c->expected_ml = s->expected_ml;
    c->enc_last = s->enc_last;
    c->have_enc = 1;   /* keep counting steps that happened during the gap */
    c->run_ms = s->run_ms;
    c->alarms = s->alarms & ~VG_ALM_TIMING;
    c->alarms_history = c->alarms;
    if (s->state == VG_ST_IDLE && !(s->alarms & VG_ALM_STOPPING))
        c->drug = -1;
    vg_core_raise(c, VG_ALM_CTRL_RESTART);
    blank_detector(c);
    return 1;
}
