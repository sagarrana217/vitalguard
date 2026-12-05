/*
 * VitalGuard - physical model of a syringe pump + IV line + patient.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_plant_model.h"
#include "vg_util.h"

#include <math.h>
#include <string.h>
#include <strings.h>

static const char *g_fault_names[VG_FAULT__COUNT] = {
    "clear", "occlude", "unocclude", "air", "stall", "unstall"
};

const char *vg_fault_name(int f)
{
    return (f >= 0 && f < VG_FAULT__COUNT) ? g_fault_names[f] : "?";
}

int vg_fault_find(const char *name)
{
    for (int i = 0; i < VG_FAULT__COUNT; i++)
        if (strcasecmp(g_fault_names[i], name) == 0)
            return i;
    return -1;
}

void vg_plant_init(vg_plant_t *p, uint64_t t_ns, uint32_t seed)
{
    memset(p, 0, sizeof(*p));
    p->C = VG_NOMINAL_COMPLIANCE_ML_PER_MMHG;  /* tau = R*C = 0.5 s */
    p->R_normal = 1080.0;                      /* ~30 mmHg at 100 mL/h */
    p->R_occluded = p->R_normal * 200.0;
    p->t_ns = t_ns;
    p->rng = seed ? seed : 0xC0FFEEu;
}

double vg_plant_pressure(const vg_plant_t *p)
{
    return p->buffered_ml / p->C;
}

static void substep(vg_plant_t *p, double dt)
{
    double q_pump = 0.0;  /* mL/s */
    if (!p->safe_latched && !p->stalled)
        q_pump = p->rate_cmd_ml_h / 3600.0;
    p->plunger_ml += q_pump * dt;

    double pr = vg_plant_pressure(p);
    double R = p->occluded ? p->R_occluded : p->R_normal;
    double q_out = (pr > 0.0) ? pr / R : 0.0;
    if (p->safe_latched)
        q_out = 0.0;  /* clamp closed */

    p->buffered_ml += (q_pump - q_out) * dt;
    if (p->buffered_ml < 0.0)
        p->buffered_ml = 0.0;
    p->delivered_ml += q_out * dt;

    /* a pending bubble is pushed past the sensor at ~200 uL/s while the
     * plunger advances; with the motor stopped it stays put */
    if (p->air_pending_ul > 0.0f && q_pump > 0.0) {
        float a = (float)(200.0 * dt);
        if (a > p->air_pending_ul)
            a = p->air_pending_ul;
        p->air_pending_ul -= a;
        p->air_out_ul += a;
        p->air_total_ul += a;
    }
}

void vg_plant_advance(vg_plant_t *p, uint64_t t_ns)
{
    if (t_ns <= p->t_ns)
        return;
    uint64_t span = t_ns - p->t_ns;
    if (span > 1000000000ull)          /* cap catch-up at 1 s */
        span = 1000000000ull;
    const uint64_t step = 100000ull;   /* 100 us */
    while (span > 0) {
        uint64_t h = span < step ? span : step;
        substep(p, (double)h * 1e-9);
        span -= h;
    }
    p->t_ns = t_ns;
}

void vg_plant_command(vg_plant_t *p, const vg_actuation_t *a)
{
    if (a->flags & VG_ACT_CLEAR_SAFE)
        p->safe_latched = 0;
    double r = a->rate_ml_h;
    if (r > 1200.0) r = 1200.0;        /* mechanical limit */
    if (r < -600.0) r = -600.0;
    p->rate_cmd_ml_h = r;
}

void vg_plant_safe_stop(vg_plant_t *p)
{
    p->safe_latched = 1;
    p->rate_cmd_ml_h = 0.0;
}

void vg_plant_sample(vg_plant_t *p, vg_sensors_t *s)
{
    s->encoder_steps = llround(p->plunger_ml * VG_STEPS_PER_ML);
    double pr = vg_plant_pressure(p) + 0.5 * vg_rand_sym(&p->rng);
    s->pressure_mmhg = (float)(floor(pr * 10.0 + 0.5) / 10.0);
    s->air_ul = p->air_out_ul;
    p->air_out_ul = 0.0f;
    s->flags = p->safe_latched ? VG_SENS_SAFE_LATCHED : 0;
    s->t_ns = p->t_ns;
}

void vg_plant_fault(vg_plant_t *p, int fault)
{
    switch (fault) {
    case VG_FAULT_CLEAR:
        p->occluded = 0;
        p->stalled = 0;
        p->air_pending_ul = 0.0f;
        break;
    case VG_FAULT_OCCLUDE:   p->occluded = 1; break;
    case VG_FAULT_UNOCCLUDE: p->occluded = 0; break;
    case VG_FAULT_AIR:       p->air_pending_ul += 100.0f; break;
    case VG_FAULT_STALL:     p->stalled = 1; break;
    case VG_FAULT_UNSTALL:   p->stalled = 0; break;
    default: break;
    }
}
