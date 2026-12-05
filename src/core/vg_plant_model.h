/*
 * VitalGuard - physical model of a syringe pump + IV line + patient.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Stepper-driven plunger pushes fluid into a compliant line (compliance C)
 * that drains into the patient through resistance R. Downstream pressure is
 * buffered_volume / C. An occlusion multiplies R by ~200, so pressure ramps at
 * Q/C - fast at high rates, painfully slow at low rates (the classic low-rate
 * occlusion-detection problem the core's slope detector addresses).
 *
 * The model also provides fault injection (occlusion, air bubble, motor stall)
 * and a latched "safe state" (motor de-energised, line clamped) that only the
 * supervisor can engage and only an acknowledged controller can release.
 */
#ifndef VG_PLANT_MODEL_H
#define VG_PLANT_MODEL_H

#include "vg_core.h"
#include <stdint.h>

enum {
    VG_FAULT_CLEAR = 0,
    VG_FAULT_OCCLUDE,
    VG_FAULT_UNOCCLUDE,
    VG_FAULT_AIR,        /* 100 uL bubble passes the sensor */
    VG_FAULT_STALL,
    VG_FAULT_UNSTALL,
    VG_FAULT__COUNT
};

typedef struct {
    /* line physics */
    double C;            /* mL / mmHg */
    double R_normal;     /* mmHg*s / mL */
    double R_occluded;
    /* state */
    double plunger_ml;
    double buffered_ml;
    double delivered_ml; /* ground truth into the patient */
    double rate_cmd_ml_h;
    int    safe_latched;
    int    occluded;
    int    stalled;
    float  air_pending_ul;
    float  air_out_ul;   /* accumulated since last sample */
    double air_total_ul;
    uint64_t t_ns;
    uint32_t rng;
} vg_plant_t;

void vg_plant_init(vg_plant_t *p, uint64_t t_ns, uint32_t seed);
/* Integrate physics up to t_ns in <= 100 us sub-steps. */
void vg_plant_advance(vg_plant_t *p, uint64_t t_ns);
void vg_plant_command(vg_plant_t *p, const vg_actuation_t *a);
void vg_plant_safe_stop(vg_plant_t *p);
void vg_plant_sample(vg_plant_t *p, vg_sensors_t *s);
void vg_plant_fault(vg_plant_t *p, int fault);
double vg_plant_pressure(const vg_plant_t *p);
const char *vg_fault_name(int fault);
int vg_fault_find(const char *name);

#endif
