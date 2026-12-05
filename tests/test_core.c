/*
 * VitalGuard - host unit/scenario tests for the portable control core.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Runs the exact controller code that ships on QNX against the plant model in
 * simulated time (1 kHz), so safety behaviour is verified deterministically
 * before it ever reaches the target.   make host-test
 */
#include "vg_core.h"
#include "vg_plant_model.h"
#include "vg_util.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fail, g_pass;
#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } else { g_fail++; \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

typedef struct {
    vg_plant_t p;
    vg_core_t c;
    vg_actuation_t act;
    uint64_t t;
} sim_t;

static void sim_init(sim_t *s)
{
    memset(s, 0, sizeof(*s));
    vg_plant_init(&s->p, 0, 1234);
    vg_core_init(&s->c);
}

static void sim_step(sim_t *s)
{
    vg_sensors_t sens;
    s->t += 1000000ull;               /* 1 ms */
    vg_plant_advance(&s->p, s->t);
    vg_plant_command(&s->p, &s->act);
    vg_plant_sample(&s->p, &sens);
    vg_core_step(&s->c, &sens, 0.001f, &s->act);
}

static void sim_run(sim_t *s, double seconds)
{
    long n = (long)(seconds * 1000.0 + 0.5);
    for (long i = 0; i < n; i++)
        sim_step(s);
}

/* run until predicate or timeout; returns elapsed seconds or -1 */
static double sim_until_alarm(sim_t *s, uint32_t alarm, double timeout)
{
    long n = (long)(timeout * 1000.0);
    for (long i = 0; i < n; i++) {
        sim_step(s);
        if (s->c.alarms & alarm)
            return (i + 1) / 1000.0;
    }
    return -1.0;
}

static int cmd(sim_t *s, uint32_t code, const char *drug, float rate, float vtbi,
               uint32_t flags, vg_cmd_result_t *r)
{
    vg_cmd_t c;
    vg_cmd_result_t tmp;
    memset(&c, 0, sizeof(c));
    c.code = code;
    c.flags = flags;
    if (drug)
        strncpy(c.drug, drug, sizeof(c.drug));
    c.rate_ml_h = rate;
    c.vtbi_ml = vtbi;
    return vg_core_command(&s->c, &c, r ? r : &tmp);
}

static void test_accuracy(void)
{
    printf("[accuracy] heparin 25 mL/h for 120 s\n");
    sim_t s;
    sim_init(&s);
    CHECK(cmd(&s, VG_CMD_START, "heparin", 25.0f, 50.0f, 0, NULL) == 0, "start");
    sim_run(&s, 120.0);
    double want = 25.0 * 120.0 / 3600.0;
    double est = s.c.delivered_ml, truth = s.p.delivered_ml;
    printf("  expected %.4f mL  encoder %.4f mL  patient(truth) %.4f mL\n", want, est, truth);
    CHECK(fabs(est - want) / want < 0.005, "encoder volume within 0.5%% (%.4f)", est);
    CHECK(fabs(truth - want) / want < 0.02, "patient volume within 2%% (%.4f)", truth);
    CHECK(s.c.alarms == 0, "no alarms (0x%x)", s.c.alarms);
    CHECK(s.c.state == VG_ST_RUNNING, "still running");
}

static void test_vtbi_kvo(void)
{
    printf("[vtbi] saline 900 mL/h, VTBI 1 mL -> KVO\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 900.0f, 1.0f, VG_CMDF_CONFIRM, NULL);
    double t = sim_until_alarm(&s, VG_ALM_VTBI_DONE, 10.0);
    printf("  VTBI reached after %.3f s (ideal 4.000 s), delivered %.4f mL\n", t, s.c.delivered_ml);
    CHECK(t > 3.9 && t < 4.2, "vtbi timing %.3f", t);
    CHECK(s.c.state == VG_ST_KVO, "state KVO");
    sim_run(&s, 1.0);
    CHECK(fabs(s.c.cmd_rate - VG_KVO_RATE_ML_H) < 0.2f, "KVO rate %.2f", s.c.cmd_rate);
}

static double occlusion_case(float rate, double settle, double timeout, uint32_t *trig,
                             double *p_at)
{
    sim_t s;
    sim_init(&s);
    const char *drug = rate > 100 ? "antibiotic" : "heparin";
    if (rate < 0.5f) drug = "insulin";
    cmd(&s, VG_CMD_START, drug, rate, 50.0f, VG_CMDF_CONFIRM, NULL);
    sim_run(&s, settle);
    CHECK(s.c.alarms == 0, "no alarm before occlusion at %.1f mL/h (0x%x)", rate, s.c.alarms);
    vg_plant_fault(&s.p, VG_FAULT_OCCLUDE);
    double t = sim_until_alarm(&s, VG_ALM_OCCLUSION, timeout);
    *trig = s.c.occl_trigger;
    *p_at = vg_plant_pressure(&s.p);
    return t;
}

static void test_occlusion(void)
{
    printf("[occlusion] dual-criteria detector vs. 300 mmHg threshold\n");
    const float rates[] = { 120.0f, 25.0f, 5.0f, 1.0f };
    const double limits[] = { 2.5, 4.0, 8.0, 25.0 };
    for (int i = 0; i < 4; i++) {
        uint32_t trig;
        double p_at;
        double t = occlusion_case(rates[i], 30.0, 600.0, &trig, &p_at);
        /* time a pure threshold detector would need: from steady state p_ss to 300 */
        double C = VG_NOMINAL_COMPLIANCE_ML_PER_MMHG;
        double q = rates[i] / 3600.0, pss = q * 1080.0;
        double t_thr = (300.0 - pss) * C / q;
        printf("  %6.1f mL/h: detected in %6.2f s (trigger=%s, line %.0f mmHg); "
               "threshold-only would need ~%.0f s  -> %.0fx faster\n",
               rates[i], t, trig == 2 ? "slope" : "limit", p_at, t_thr, t_thr / t);
        CHECK(t > 0 && t < limits[i], "%.1f mL/h detection %.2f s < %.1f s", rates[i], t, limits[i]);
    }
}

static void test_no_false_alarms(void)
{
    printf("[robustness] no false alarms over long runs and titrations\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "dopamine", 60.0f, 250.0f, 0, NULL);
    sim_run(&s, 60.0);
    cmd(&s, VG_CMD_RATE, NULL, 10.0f, 0, 0, NULL);
    sim_run(&s, 60.0);
    cmd(&s, VG_CMD_RATE, NULL, 75.0f, 0, 0, NULL);
    sim_run(&s, 30.0);
    cmd(&s, VG_CMD_PAUSE, NULL, 0, 0, 0, NULL);
    sim_run(&s, 10.0);
    cmd(&s, VG_CMD_RESUME, NULL, 0, 0, 0, NULL);
    sim_run(&s, 60.0);
    CHECK(s.c.alarms == 0, "no alarms after 220 s titration (0x%x)", s.c.alarms);

    sim_init(&s);
    cmd(&s, VG_CMD_START, "insulin", 0.5f, 10.0f, 0, NULL);
    sim_run(&s, 600.0);
    CHECK(s.c.alarms == 0, "no alarms at 0.5 mL/h over 10 min (0x%x)", s.c.alarms);
}

static void test_backoff_bolus(void)
{
    printf("[back-off] post-occlusion bolus prevention\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "antibiotic", 250.0f, 400.0f, VG_CMDF_CONFIRM, NULL);
    sim_run(&s, 20.0);
    vg_plant_fault(&s.p, VG_FAULT_OCCLUDE);
    double t = sim_until_alarm(&s, VG_ALM_OCCLUSION, 20.0);
    double p_alarm = vg_plant_pressure(&s.p);
    sim_run(&s, 3.0);
    double p_after = vg_plant_pressure(&s.p);
    printf("  alarm at %.2f s, line %.0f mmHg -> %.1f mmHg after back-off (retracted %.3f mL)\n",
           t, p_alarm, p_after, s.c.backoff_ml);
    CHECK(p_after < 20.0, "pressure relieved (%.1f)", p_after);
    CHECK(s.c.state == VG_ST_ALARM, "held in alarm");
    vg_cmd_result_t r;
    double before = s.p.delivered_ml;
    vg_plant_fault(&s.p, VG_FAULT_UNOCCLUDE);
    sim_run(&s, 3.0);
    double bolus = s.p.delivered_ml - before;
    printf("  bolus delivered when occlusion cleared: %.4f mL\n", bolus);
    CHECK(bolus < 0.01, "bolus %.4f mL < 0.01 mL", bolus);
    CHECK(cmd(&s, VG_CMD_ACK, NULL, 0, 0, 0, &r) == 0, "ack: %s", r.msg);
    CHECK(s.c.state == VG_ST_PAUSED, "paused after ack");
    CHECK(cmd(&s, VG_CMD_RESUME, NULL, 0, 0, 0, &r) == 0, "resume: %s", r.msg);
    sim_run(&s, 10.0);
    CHECK(s.c.alarms == 0, "clean after resume (0x%x)", s.c.alarms);
}

static void test_ack_rules(void)
{
    printf("[alarms] ack refused while occlusion persists\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 300.0f, 500.0f, 0, NULL);
    sim_run(&s, 10.0);
    vg_plant_fault(&s.p, VG_FAULT_OCCLUDE);
    sim_until_alarm(&s, VG_ALM_OCCLUSION, 10.0);
    /* force pressure high by stopping back-off scenario: keep occluded, no retraction */
    s.c.backoff = 0;
    s.p.buffered_ml = 200.0 * s.p.C;  /* 200 mmHg trapped */
    sim_run(&s, 0.5);
    vg_cmd_result_t r;
    int rc = cmd(&s, VG_CMD_ACK, NULL, 0, 0, 0, &r);
    CHECK(rc == EAGAIN, "ack refused (%d: %s)", rc, r.msg);
    CHECK(cmd(&s, VG_CMD_START, "saline", 100.0f, 10.0f, 0, NULL) == EPERM, "start blocked in alarm");
}

static void test_air(void)
{
    printf("[air] 100 uL bubble\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 120.0f, 500.0f, 0, NULL);
    sim_run(&s, 5.0);
    vg_plant_fault(&s.p, VG_FAULT_AIR);
    double t = sim_until_alarm(&s, VG_ALM_AIR, 5.0);
    printf("  air alarm after %.3f s\n", t);
    CHECK(t > 0 && t < 0.5, "air detection %.3f s", t);
    CHECK(s.c.state == VG_ST_ALARM && s.act.rate_ml_h == 0.0f, "motor stopped");
    sim_run(&s, 1.0);
    vg_cmd_result_t r;
    CHECK(cmd(&s, VG_CMD_ACK, NULL, 0, 0, 0, &r) == 0, "ack after bubble: %s", r.msg);
}

static void test_stall(void)
{
    printf("[stall] motor stall -> volume deviation\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 120.0f, 500.0f, 0, NULL);
    sim_run(&s, 5.0);
    vg_plant_fault(&s.p, VG_FAULT_STALL);
    double t = sim_until_alarm(&s, VG_ALM_VOLUME_DEV, 10.0);
    printf("  volume-deviation alarm after %.3f s\n", t);
    CHECK(t > 0 && t < 1.5, "stall detection %.3f s", t);
}

static void test_druglib(void)
{
    printf("[druglib] dose-error reduction\n");
    sim_t s;
    sim_init(&s);
    vg_cmd_result_t r;
    CHECK(cmd(&s, VG_CMD_START, "heparin", 75.0f, 20.0f, 0, &r) == ERANGE, "hard max: %s", r.msg);
    printf("  -> %s\n", r.msg);
    CHECK(cmd(&s, VG_CMD_START, "heparin", 45.0f, 20.0f, 0, &r) == EAGAIN, "soft max: %s", r.msg);
    printf("  -> %s\n", r.msg);
    CHECK(cmd(&s, VG_CMD_START, "heparin", 45.0f, 20.0f, VG_CMDF_CONFIRM, &r) == 0, "confirm: %s", r.msg);
    CHECK(cmd(&s, VG_CMD_START, "unobtainium", 5.0f, 5.0f, 0, &r) == EBUSY ||
          cmd(&s, VG_CMD_START, "unobtainium", 5.0f, 5.0f, 0, &r) == ENOENT, "unknown/busy");
    sim_init(&s);
    CHECK(cmd(&s, VG_CMD_START, "unobtainium", 5.0f, 5.0f, 0, &r) == ENOENT, "unknown drug");
    CHECK(cmd(&s, VG_CMD_START, "insulin", 5.0f, 500.0f, 0, &r) == ERANGE, "vtbi limit");
    CHECK(cmd(&s, VG_CMD_RATE, NULL, 5.0f, 0, 0, &r) == EPERM, "rate when idle");
}

static void test_persistence(void)
{
    printf("[persistence] A/B slots, torn write, controller restart\n");
    sim_t s;
    sim_init(&s);
    vg_persist_t store;
    memset(&store, 0, sizeof(store));
    cmd(&s, VG_CMD_START, "morphine", 6.0f, 20.0f, 0, NULL);
    for (int i = 0; i < 30000; i++) {
        sim_step(&s);
        vg_persist_save(&store, &s.c);
    }
    double delivered = s.c.delivered_ml;

    /* simulate a crash mid-write: corrupt the newest slot */
    int newest = (int32_t)(store.slot[0].seq - store.slot[1].seq) > 0 ? 0 : 1;
    vg_persist_t torn = store;
    ((uint8_t *)&torn.slot[newest])[20] ^= 0x5A;

    vg_core_t c2;
    CHECK(vg_persist_restore(&torn, &c2) == 1, "restore from older slot");
    CHECK(fabs(c2.delivered_ml - delivered) < 1e-5, "accounting within one cycle (%.6f vs %.6f)",
          c2.delivered_ml, delivered);

    vg_persist_t dead;
    memset(&dead, 0xAB, sizeof(dead));
    CHECK(vg_persist_restore(&dead, &c2) == 0 && c2.state == VG_ST_IDLE, "no valid slot -> fresh");

    /* controller crash: plant keeps running 3 ms until supervisor safe-stop */
    sim_run(&s, 0.003);
    vg_plant_safe_stop(&s.p);
    double plunger_at_stop = s.p.plunger_ml;
    vg_core_t restored;
    CHECK(vg_persist_restore(&store, &restored) == 1, "restore");
    s.c = restored;
    CHECK(s.c.state == VG_ST_ALARM && (s.c.alarms & VG_ALM_CTRL_RESTART), "held with CTRL_RESTART");
    sim_run(&s, 1.0);
    CHECK(s.act.rate_ml_h == 0.0f, "motor held after restart");
    CHECK(fabs(s.c.delivered_ml - plunger_at_stop) < 1e-4,
          "steps during crash gap accounted (%.6f vs %.6f)", s.c.delivered_ml, plunger_at_stop);
    vg_cmd_result_t r;
    CHECK(cmd(&s, VG_CMD_ACK, NULL, 0, 0, 0, &r) == 0 && s.c.state == VG_ST_PAUSED, "ack -> paused");
    CHECK(cmd(&s, VG_CMD_RESUME, NULL, 0, 0, 0, &r) == 0, "resume: %s", r.msg);
    sim_run(&s, 0.01);
    CHECK(!s.p.safe_latched, "plant safe latch released by ack");
    sim_run(&s, 30.0);
    double want = 6.0 * 60.0 / 3600.0;   /* 30 s + 30 s of infusion */
    CHECK(fabs(s.c.delivered_ml - want) / want < 0.01, "total %.4f vs %.4f mL", s.c.delivered_ml, want);
    CHECK(s.c.alarms == 0, "clean (0x%x)", s.c.alarms);
}

static void test_sensor_timing(void)
{
    printf("[sensor/timing] implausible pressure, overrun budget\n");
    sim_t s;
    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 100.0f, 100.0f, 0, NULL);
    sim_run(&s, 2.0);
    vg_sensors_t bad = { .encoder_steps = s.c.enc_last, .pressure_mmhg = 5000.0f };
    vg_core_step(&s.c, &bad, 0.001f, &s.act);
    CHECK(s.c.alarms & VG_ALM_SENSOR, "sensor alarm");

    sim_init(&s);
    cmd(&s, VG_CMD_START, "saline", 100.0f, 100.0f, 0, NULL);
    for (int i = 0; i < 5; i++) { vg_core_note_overrun(&s.c); sim_run(&s, 1.0); }
    CHECK(!(s.c.alarms & VG_ALM_TIMING), "sporadic overruns tolerated");
    for (int i = 0; i < 12; i++) vg_core_note_overrun(&s.c);
    CHECK(s.c.alarms & VG_ALM_TIMING, "burst of overruns raises TIMING");
    CHECK(s.c.state == VG_ST_RUNNING, "TIMING is non-stopping");
}

static void test_util(void)
{
    printf("[util] crc32 + histogram\n");
    CHECK(vg_crc32("123456789", 9) == 0xCBF43926u, "crc32 check value");
    vg_hist_t h;
    vg_hist_reset(&h);
    for (int i = 0; i < 99; i++) vg_hist_add(&h, 3000);   /* 3 us */
    vg_hist_add(&h, 900000);                             /* 900 us */
    CHECK(vg_hist_percentile_us(&h, 50) == 4, "p50 bucket 4 us (%u)", vg_hist_percentile_us(&h, 50));
    CHECK(vg_hist_percentile_us(&h, 100) == 1024, "p100 bucket 1024 us");
    CHECK(h.max_ns == 900000, "max");
}

void test_text_suite(int *pass, int *fail);

int main(void)
{
    test_util();
    test_text_suite(&g_pass, &g_fail);
    test_druglib();
    test_accuracy();
    test_vtbi_kvo();
    test_occlusion();
    test_no_false_alarms();
    test_backoff_bolus();
    test_ack_rules();
    test_air();
    test_stall();
    test_persistence();
    test_sensor_timing();
    printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
