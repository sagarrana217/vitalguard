/*
 * VitalGuard - shared-memory layout (POSIX shm_open object "/vitalguard").
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * The supervisor creates the object, so it outlives any controller crash.
 * Each section has exactly one writer and is published with a seqlock, so
 * readers (monitor, resource manager) never block the real-time loop:
 *   telem    - written by vg_ctrl  (RT thread, every cycle)
 *   plant    - written by vg_plant (mechanism ground truth)
 *   sup      - written by vg_sup   (process health, fault-recovery timing)
 *   persist  - written by vg_ctrl  (A/B crash-safe infusion state)
 *   inject   - written by vgctl    (fault-injection timestamp for latency)
 *   events   - multi-writer lock-free event ring
 */
#ifndef VG_SHM_H
#define VG_SHM_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "vg_core.h"
#include "vg_util.h"

#define VG_SHM_NAME    "/vitalguard"
#define VG_SHM_MAGIC   0x56475348u   /* "VGSH" */
#define VG_SHM_VERSION 1u

enum {
    VG_ROLE_SUP = 0,
    VG_ROLE_PLANT,
    VG_ROLE_CTRL,
    VG_ROLE_PUMPD,
    VG_ROLE_CLI,
    VG_ROLE__COUNT
};

#define VG_HIST_POINTS 64

typedef struct {
    int32_t  state;
    uint32_t alarms;
    uint32_t alarms_history;
    int32_t  drug;
    char     drug_name[VG_DRUG_NAME_MAX];
    float    rate_ml_h;
    float    vtbi_ml;
    float    active_rate;
    float    cmd_rate;
    double   delivered_ml;
    double   expected_ml;
    float    pressure_mmhg;
    float    p_filt;
    float    p_slope;
    float    p_base;
    uint32_t occl_trigger;
    float    occl_detect_s;
    float    air_window_ul;
    uint64_t run_ms;
    /* real-time loop health */
    uint32_t loop_hz;
    int32_t  rt_prio;
    uint64_t cycles;
    vg_hist_t jitter;        /* |actual period - nominal period| */
    vg_hist_t exec;          /* wake-up to end-of-cycle compute time */
    uint32_t overruns;
    uint32_t plant_errors;
    int32_t  pid;
    uint32_t restored;       /* 1 if this controller instance recovered state */
    uint64_t t_ns;
    /* 10 Hz history for the monitor's trend lines */
    uint32_t hist_idx;
    float    hist_p[VG_HIST_POINTS];
    float    hist_rate[VG_HIST_POINTS];
    /* last clinician command */
    int32_t  last_cmd_status;
    char     last_cmd[96];
} vg_telem_body_t;

typedef struct {
    double   delivered_ml;   /* ground truth into the (simulated) patient */
    double   plunger_ml;
    double   pressure_mmhg;
    double   rate_ml_h;
    double   air_total_ul;
    int32_t  safe_latched;
    int32_t  occluded;
    int32_t  stalled;
    int32_t  interlock_trips;
    float    air_pending_ul;
    int32_t  pid;
    uint64_t ios;
    uint64_t t_ns;
} vg_plant_body_t;

enum { VG_FK_NONE = 0, VG_FK_CRASH, VG_FK_HANG, VG_FK_UI_CRASH, VG_FK_PLANT_LOST };

typedef struct {
    int32_t  pid[VG_ROLE__COUNT];
    int32_t  alive[VG_ROLE__COUNT];
    uint32_t restarts[VG_ROLE__COUNT];
    uint32_t wd_ms;
    uint32_t sys_tick_ns;
    uint64_t hb_count;
    uint32_t hb_gap_max_us;      /* worst gap between controller heartbeats */
    uint32_t safe_stops;
    int32_t  degraded;           /* restart budget exhausted: held safe */
    int32_t  last_fault_kind;    /* VG_FK_* */
    uint64_t last_fault_t_ns;
    uint32_t inject_to_detect_us;
    uint32_t detect_to_safe_us;
    uint32_t inject_to_safe_us;
    uint32_t detect_to_online_us;
} vg_sup_body_t;

typedef struct { atomic_uint seq; vg_telem_body_t b; } vg_telem_t;
typedef struct { atomic_uint seq; vg_plant_body_t b; } vg_plant_shm_t;
typedef struct { atomic_uint seq; vg_sup_body_t   b; } vg_sup_shm_t;

typedef struct {
    atomic_ullong t_ns;      /* CLOCK_MONOTONIC when the fault was injected */
    atomic_uint   kind;      /* VG_FK_* */
} vg_inject_t;

enum { VG_LV_INFO = 0, VG_LV_WARN, VG_LV_CRIT };
#define VG_EVENTS 128
typedef struct {
    atomic_uint seq;         /* index+1 when entry complete, 0 while writing */
    uint8_t  src;
    uint8_t  level;
    uint16_t pad;
    uint64_t t_ns;           /* since shm creation */
    char     text[112];
} vg_event_t;
typedef struct {
    atomic_uint head;
    vg_event_t  ev[VG_EVENTS];
} vg_evring_t;

typedef struct {
    uint32_t       magic;
    uint32_t       version;
    uint64_t       boot_ns;
    vg_telem_t     telem;
    vg_plant_shm_t plant;
    vg_sup_shm_t   sup;
    vg_inject_t    inject;
    vg_persist_t   persist;
    vg_evring_t    events;
} vg_shm_t;

/* ---- seqlock helpers (single writer, many lock-free readers) ---------- */
static inline void vg_seq_write(atomic_uint *seq, void *dst, const void *src, size_t n)
{
    unsigned s = atomic_load_explicit(seq, memory_order_relaxed);
    atomic_store_explicit(seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(dst, src, n);
    atomic_store_explicit(seq, s + 2, memory_order_release);
}

static inline int vg_seq_read(const atomic_uint *seq, void *dst, const void *src, size_t n)
{
    for (int tries = 0; tries < 1000; tries++) {
        unsigned s1 = atomic_load_explicit((atomic_uint *)seq, memory_order_acquire);
        if (s1 & 1u)
            continue;
        memcpy(dst, src, n);
        atomic_thread_fence(memory_order_acquire);
        unsigned s2 = atomic_load_explicit((atomic_uint *)seq, memory_order_relaxed);
        if (s1 == s2)
            return 1;
    }
    return 0;
}

#define VG_SEQ_PUBLISH(sec, body) vg_seq_write(&(sec).seq, &(sec).b, (body), sizeof((sec).b))
#define VG_SEQ_SNAPSHOT(sec, body) vg_seq_read(&(sec).seq, (body), &(sec).b, sizeof((sec).b))

#endif
