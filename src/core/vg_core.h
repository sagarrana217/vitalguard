/*
 * VitalGuard - infusion pump control core (portable, deterministic).
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * This module holds everything that decides what the motor does:
 *   - drug library with hard/soft rate limits (dose-error reduction)
 *   - closed-loop syringe drive (feed-forward + encoder position trim)
 *   - dual-criteria occlusion detector (absolute pressure OR rate-aware slope)
 *   - post-occlusion pressure back-off (prevents a bolus when the line clears)
 *   - air-in-line detector (single bubble + cumulative window)
 *   - volume-deviation monitor (motor stall / missed steps)
 *   - alarm latching / clinician acknowledge state machine
 *   - A/B crash-safe persistence so a restarted controller resumes accounting
 *
 * It has no OS calls at all: the QNX controller process (src/qnx/vg_ctrl.c)
 * drives it from a pulse-triggered real-time loop, and tests/test_core.c drives
 * it from a host simulation.
 */
#ifndef VG_CORE_H
#define VG_CORE_H

#include <stdint.h>

#define VG_DRUG_NAME_MAX   16
#define VG_STEPS_PER_ML    20000.0   /* lead screw + microstepping resolution */
#define VG_KVO_RATE_ML_H   1.0f      /* keep-vein-open rate after VTBI */
#define VG_OCCL_LIMIT_MMHG 300.0f    /* absolute downstream occlusion limit */
#define VG_NOMINAL_COMPLIANCE_ML_PER_MMHG 0.00046 /* set compliance (spec) */

typedef enum {
    VG_ST_IDLE = 0,
    VG_ST_RUNNING,
    VG_ST_PAUSED,
    VG_ST_KVO,      /* volume to be infused reached; keep vein open */
    VG_ST_ALARM,    /* a stopping alarm is latched; motor held */
    VG_ST__COUNT
} vg_state_t;

enum {
    VG_ALM_OCCLUSION    = 1u << 0,
    VG_ALM_AIR          = 1u << 1,
    VG_ALM_VOLUME_DEV   = 1u << 2,  /* plunger not tracking command (stall) */
    VG_ALM_CTRL_RESTART = 1u << 3,  /* controller recovered after crash/hang */
    VG_ALM_PLANT_LOST   = 1u << 4,  /* lost contact with the pump mechanism */
    VG_ALM_TIMING       = 1u << 5,  /* control-loop overrun budget exceeded */
    VG_ALM_VTBI_DONE    = 1u << 6,  /* informational: infusion complete */
    VG_ALM_SENSOR       = 1u << 7,  /* implausible sensor reading */
};
#define VG_ALM_STOPPING (VG_ALM_OCCLUSION | VG_ALM_AIR | VG_ALM_VOLUME_DEV | \
                         VG_ALM_CTRL_RESTART | VG_ALM_PLANT_LOST | VG_ALM_SENSOR)
#define VG_ALM__COUNT 8

/* Sensor frame produced by the pump mechanism every control cycle. */
enum { VG_SENS_SAFE_LATCHED = 1u << 0, VG_SENS_INTERLOCK = 1u << 1 };
typedef struct {
    int64_t  encoder_steps;  /* plunger position, motor steps since power-on */
    float    pressure_mmhg;  /* downstream force-sensor pressure */
    float    air_ul;         /* air seen by the ultrasonic sensor since last frame */
    uint32_t flags;          /* VG_SENS_* */
    uint64_t t_ns;
} vg_sensors_t;

/* Actuation frame sent to the pump mechanism. */
enum { VG_ACT_CLEAR_SAFE = 1u << 0 };
typedef struct {
    float    rate_ml_h;      /* signed: negative retracts (pressure back-off) */
    uint32_t flags;          /* VG_ACT_* */
} vg_actuation_t;

/* Drug library entry (dose-error reduction). */
typedef struct {
    const char *name;
    float min_rate;      /* hard minimum, mL/h */
    float soft_max;      /* above this needs explicit clinician confirmation */
    float hard_max;      /* never allowed */
    float max_vtbi;      /* mL */
} vg_drug_t;

const vg_drug_t *vg_druglib(int *count);
int vg_drug_find(const char *name);

/* Commands (from the clinician UI via the /dev/vitalguard resource manager). */
typedef enum {
    VG_CMD_START = 1, VG_CMD_RATE, VG_CMD_PAUSE, VG_CMD_RESUME, VG_CMD_STOP,
    VG_CMD_ACK, VG_CMD_FAULT_HANG, VG_CMD_FAULT_CRASH, VG_CMD__COUNT
} vg_cmd_code_t;
enum { VG_CMDF_CONFIRM = 1u << 0 };
typedef struct {
    uint32_t code;
    uint32_t flags;
    char     drug[VG_DRUG_NAME_MAX];
    float    rate_ml_h;
    float    vtbi_ml;
} vg_cmd_t;
typedef struct {
    int32_t status;      /* 0 = accepted, otherwise an errno value */
    char    msg[96];
} vg_cmd_result_t;

typedef struct {
    vg_state_t state;
    uint32_t alarms;          /* latched, cleared only by ACK when safe */
    uint32_t alarms_history;
    int32_t  drug;            /* library index, -1 if none */
    float    rate_ml_h;       /* programmed rate */
    float    vtbi_ml;
    float    active_rate;     /* rate the volume plan follows (rate or KVO) */
    float    cmd_rate;        /* last actuation (telemetry) */
    double   delivered_ml;    /* by encoder, since START */
    double   expected_ml;     /* integral of the programmed rate */
    int64_t  enc_last;
    int      have_enc;
    uint64_t run_ms;

    /* occlusion detector */
    float    p_filt;
    float    p_hist[8];       /* p_filt sampled every 50 ms */
    int      p_hist_n;
    float    p_hist_acc_s;
    float    p_slope;         /* mmHg/s over ~350 ms */
    float    p_base;
    float    blank_s;         /* detector blanking after start/rate change */
    float    rise_s;          /* time slope criterion continuously true */
    uint32_t occl_trigger;    /* 1 = absolute limit, 2 = rate-aware slope */
    float    occl_detect_s;   /* run time at which occlusion was flagged */

    /* back-off */
    int      backoff;
    double   backoff_ml;

    /* air */
    float    air_run_ul;
    float    air_gap_s;
    float    air_window_ul;

    /* misc */
    uint32_t pending_flags;   /* VG_ACT_* to send once */
    uint32_t timing_overruns;
    float    overrun_score;   /* leaky bucket: sustained overruns raise TIMING */
} vg_core_t;

void vg_core_init(vg_core_t *c);
int  vg_core_command(vg_core_t *c, const vg_cmd_t *cmd, vg_cmd_result_t *res);
void vg_core_step(vg_core_t *c, const vg_sensors_t *s, float dt_s, vg_actuation_t *out);
void vg_core_raise(vg_core_t *c, uint32_t alarm);
/* Called by the controller each time a control cycle misses its deadline. */
void vg_core_note_overrun(vg_core_t *c);

const char *vg_state_name(vg_state_t s);
const char *vg_alarm_name(int bit);
/* Writes "OCCLUSION,AIR" style list; returns buf. */
char *vg_alarm_list(uint32_t mask, char *buf, int len);

/* ---- crash-safe A/B persistence ------------------------------------- */
#define VG_PERSIST_MAGIC 0x56475031u /* "VGP1" */
typedef struct {
    uint32_t magic;
    uint32_t seq;
    int32_t  state;
    uint32_t alarms;
    int32_t  drug;
    float    rate_ml_h;
    float    vtbi_ml;
    float    active_rate;
    double   delivered_ml;
    double   expected_ml;
    int64_t  enc_last;
    uint64_t run_ms;
    uint32_t crc;            /* over all preceding bytes */
} vg_persist_slot_t;

typedef struct {
    vg_persist_slot_t slot[2];
} vg_persist_t;

/* Writes the older slot; a crash mid-write leaves the other slot intact. */
void vg_persist_save(vg_persist_t *p, const vg_core_t *c);
/* Restores from the newest valid slot into c. Returns 1 if restored, 0 if
 * no valid slot exists (c is then freshly initialised). After a restore the
 * pump is held in ALARM with VG_ALM_CTRL_RESTART latched. */
int  vg_persist_restore(const vg_persist_t *p, vg_core_t *c);

#endif
