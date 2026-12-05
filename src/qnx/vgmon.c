/*
 * vgmon - live terminal dashboard for the VitalGuard pump.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Maps the shared-memory object READ-ONLY and renders at 10 Hz. It can run
 * at the lowest priority and even unprivileged: it can never block, slow or
 * corrupt the controller (seqlock readers, PROT_READ mapping).
 *   vgmon [-i interval_ms] [-1]      (-1: print one plain snapshot and exit)
 */
#include "vg_common.h"
#include "vg_text.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define C_RST  "\033[0m"
#define C_BOLD "\033[1m"
#define C_DIM  "\033[2m"
#define C_RED  "\033[31m"
#define C_GRN  "\033[32m"
#define C_YEL  "\033[33m"
#define C_CYN  "\033[36m"
#define C_INV_RED "\033[1;37;41m"
#define EOL "\033[K\n"

static volatile sig_atomic_t g_quit;
static void on_sig(int s) { (void)s; g_quit = 1; }

static void spark(const float *ring, uint32_t idx, float lo, float hi, char *out, int width)
{
    static const char lv[] = " .:-=+*#%@";
    int nlv = (int)sizeof(lv) - 2;
    for (int i = 0; i < width; i++) {
        uint32_t k = idx >= (uint32_t)(width - i) ? idx - (uint32_t)(width - i) : 0;
        if (idx < (uint32_t)(width - i)) {
            out[i] = ' ';
            continue;
        }
        float v = ring[k % VG_HIST_POINTS];
        float f = hi > lo ? (v - lo) / (hi - lo) : 0.0f;
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        out[i] = lv[(int)(f * nlv + 0.5f)];
    }
    out[width] = '\0';
}

static const char *state_color(int st)
{
    switch (st) {
    case VG_ST_RUNNING: return C_BOLD C_GRN;
    case VG_ST_PAUSED:  return C_BOLD C_YEL;
    case VG_ST_KVO:     return C_BOLD C_CYN;
    case VG_ST_ALARM:   return C_INV_RED;
    default:            return C_BOLD;
    }
}

static void render(const vg_shm_t *shm)
{
    vg_telem_body_t t;
    vg_plant_body_t p;
    vg_sup_body_t s;
    memset(&t, 0, sizeof(t));
    memset(&p, 0, sizeof(p));
    memset(&s, 0, sizeof(s));
    VG_SEQ_SNAPSHOT(shm->telem, &t);
    VG_SEQ_SNAPSHOT(shm->plant, &p);
    VG_SEQ_SNAPSHOT(shm->sup, &s);

    char alm[160], sp[64], bar[32];
    double up = (vg_now_ns() - shm->boot_ns) / 1e9;
    printf("\033[H");
    printf(C_BOLD " VitalGuard" C_RST C_DIM "  real-time infusion pump on QNX Neutrino 8.0"
           "        up %7.1f s" C_RST EOL, up);
    printf(C_DIM " ------------------------------------------------------------------------------" C_RST EOL);

    vg_alarm_list(t.alarms & ~VG_ALM_VTBI_DONE, alm, sizeof(alm));
    printf("  STATE  %s %-8s " C_RST "     ALARMS  %s%s" C_RST EOL, state_color(t.state),
           vg_state_name((vg_state_t)t.state),
           (t.alarms & VG_ALM_STOPPING) ? C_BOLD C_RED : C_DIM, alm);
    printf("  Drug   %-12s       Rate  " C_BOLD "%7.2f" C_RST " mL/h   motor %+8.2f mL/h" EOL,
           t.drug_name[0] ? t.drug_name : "-", t.rate_ml_h, t.cmd_rate);

    double frac = t.vtbi_ml > 0 ? t.delivered_ml / t.vtbi_ml : 0.0;
    if (frac > 1) frac = 1;
    if (frac < 0) frac = 0;
    int fill = (int)(frac * 24 + 0.5);
    for (int i = 0; i < 24; i++) bar[i] = i < fill ? '#' : '.';
    bar[24] = '\0';
    printf("  VTBI   [%s] %8.3f / %.1f mL   (patient truth %.3f mL)" EOL, bar,
           t.delivered_ml, t.vtbi_ml, p.delivered_ml);

    float pmax = 60.0f;
    for (int i = 0; i < VG_HIST_POINTS; i++)
        if (t.hist_p[i] > pmax) pmax = t.hist_p[i];
    spark(t.hist_p, t.hist_idx, 0.0f, pmax, sp, 48);
    printf("  Line   %6.1f mmHg  %+6.1f/s |%s| max %.0f" EOL, t.p_filt, t.p_slope, sp, pmax);
    float rmax = 1.0f;
    for (int i = 0; i < VG_HIST_POINTS; i++)
        if (t.hist_rate[i] > rmax) rmax = t.hist_rate[i];
    spark(t.hist_rate, t.hist_idx, 0.0f, rmax, sp, 48);
    printf("  Motor                     |%s| max %.0f" EOL, sp, rmax);
    printf("  Mech   %s%s%s%s%s   interlock trips %d" EOL,
           p.safe_latched ? C_INV_RED " SAFE-LATCHED " C_RST " " : "",
           p.occluded ? C_YEL "[occluded] " C_RST : "", p.stalled ? C_YEL "[stalled] " C_RST : "",
           p.air_pending_ul > 0 ? C_YEL "[air] " C_RST : "",
           (!p.safe_latched && !p.occluded && !p.stalled && p.air_pending_ul <= 0) ? C_GRN "normal" C_RST : "",
           p.interlock_trips);

    printf(C_DIM " -- real-time control loop -----------------------------------------------------" C_RST EOL);
    double javg = t.jitter.count ? (double)t.jitter.sum_ns / t.jitter.count / 1000.0 : 0;
    double eavg = t.exec.count ? (double)t.exec.sum_ns / t.exec.count / 1000.0 : 0;
    printf("  %u Hz  SCHED_FIFO %d   cycles %llu   overruns %s%u" C_RST "   tick %u ns" EOL,
           t.loop_hz, t.rt_prio, (unsigned long long)t.cycles, t.overruns ? C_YEL : C_GRN,
           t.overruns, s.sys_tick_ns);
    printf("  period jitter  avg %6.1f us   p99 <= %5u us   max %8.1f us" EOL, javg,
           vg_hist_percentile_us(&t.jitter, 99.0), t.jitter.max_ns / 1000.0);
    printf("  cycle exec     avg %6.1f us   p99 <= %5u us   max %8.1f us" EOL, eavg,
           vg_hist_percentile_us(&t.exec, 99.0), t.exec.max_ns / 1000.0);
    /* jitter histogram, buckets 0..11 (<1us .. <2048us) */
    uint64_t total = t.jitter.count ? t.jitter.count : 1;
    printf("  jitter hist ");
    static const char *lab[] = { "<1", "<2", "<4", "<8", "16", "32", "64", "128", "256", "512", "1k", "2k+" };
    for (int b = 0; b < 12; b++) {
        uint64_t v = t.jitter.bucket[b];
        if (b == 11)
            for (int k = 12; k < VG_HIST_BUCKETS; k++) v += t.jitter.bucket[k];
        int h = v ? 1 + (int)(8.0 * v / total) : 0;
        printf("%s%3s%c" C_RST, b >= 9 && v ? C_YEL : "", lab[b], " .:-=+*#%@"[h > 9 ? 9 : h]);
    }
    printf(EOL);

    printf(C_DIM " -- safety supervisor (prio 62) ------------------------------------------------" C_RST EOL);
    printf("  watchdog %u ms   heartbeat gap max %u us   safe-stops %u   restarts ctrl %u ui %u%s" EOL,
           s.wd_ms, s.hb_gap_max_us, s.safe_stops, s.restarts[VG_ROLE_CTRL],
           s.restarts[VG_ROLE_PUMPD], s.degraded ? C_INV_RED " DEGRADED " C_RST : "");
    if (s.last_fault_kind) {
        printf("  last fault: " C_BOLD "%s" C_RST, vg_fault_kind_name(s.last_fault_kind));
        if (s.inject_to_safe_us)
            printf("  -> pump SAFE " C_BOLD C_GRN "%u us" C_RST " after injection", s.inject_to_safe_us);
        else if (s.detect_to_safe_us)
            printf("  -> detect->safe %u us", s.detect_to_safe_us);
        if (s.detect_to_online_us)
            printf(", controller back in " C_BOLD "%.1f ms" C_RST, s.detect_to_online_us / 1000.0);
        printf(EOL);
    } else {
        printf("  last fault: none" EOL);
    }
    printf("  pids  sup %d  plant %d  ctrl %d%s  ui %d" EOL, s.pid[VG_ROLE_SUP], s.pid[VG_ROLE_PLANT],
           s.pid[VG_ROLE_CTRL], t.restored ? C_YEL " (recovered)" C_RST : "", s.pid[VG_ROLE_PUMPD]);

    printf(C_DIM " -- events ---------------------------------------------------------------------" C_RST EOL);
    uint32_t head = atomic_load((atomic_uint *)&shm->events.head);
    int shown = 0;
    for (uint32_t i = head > 9 ? head - 9 : 0; i < head; i++) {
        vg_event_t e;
        if (!vg_event_read(shm, i, &e))
            continue;
        const char *c = e.level == VG_LV_CRIT ? C_RED : e.level == VG_LV_WARN ? C_YEL : C_DIM;
        printf("  %s%8.3f %-5s %.62s" C_RST EOL, c, e.t_ns / 1e9, vg_role_name(e.src), e.text);
        shown++;
    }
    for (; shown < 9; shown++)
        printf(EOL);
    printf(C_DIM "  last cmd: [%d] %.60s" C_RST EOL, t.last_cmd_status, t.last_cmd);
    printf("\033[J");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int interval_ms = 100, once = 0, opt;
    while ((opt = getopt(argc, argv, "i:1")) != -1) {
        if (opt == 'i') interval_ms = atoi(optarg);
        else if (opt == '1') once = 1;
    }
    vg_shm_t *shm = vg_shm_open(VG_SHM_RO, 3000);
    if (!shm) {
        perror("vgmon: shared memory (is vg_sup running?)");
        return 1;
    }
    if (once) {
        vg_telem_body_t t; vg_plant_body_t p; vg_sup_body_t s;
        char buf[4096];
        VG_SEQ_SNAPSHOT(shm->telem, &t);
        VG_SEQ_SNAPSHOT(shm->plant, &p);
        VG_SEQ_SNAPSHOT(shm->sup, &s);
        vg_format_status(&t, &p, &s, buf, sizeof(buf));
        fputs(buf, stdout);
        return 0;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    printf("\033[?25l\033[2J");
    struct timespec ts = { interval_ms / 1000, (long)(interval_ms % 1000) * 1000000L };
    while (!g_quit) {
        render(shm);
        nanosleep(&ts, NULL);
    }
    printf("\033[?25h" C_RST "\n");
    return 0;
}
