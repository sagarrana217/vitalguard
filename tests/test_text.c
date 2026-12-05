/*
 * VitalGuard - host tests for the command parser and status report.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_text.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define T(cond, ...) do { if (cond) (*pass)++; else { (*fail)++; \
    printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

void test_text_suite(int *pass, int *fail)
{
    printf("[text] command parser + status report\n");
    vg_cmd_t c;
    const char *err;

    T(vg_parse_cmd("start heparin 25 50\n", &c, &err) == 0 && c.code == VG_CMD_START &&
      strcmp(c.drug, "heparin") == 0 && c.rate_ml_h == 25.0f && c.vtbi_ml == 50.0f &&
      c.flags == 0, "start parse");
    T(vg_parse_cmd("start heparin 45 20 confirm", &c, &err) == 0 && (c.flags & VG_CMDF_CONFIRM),
      "confirm flag");
    T(vg_parse_cmd("rate 12.5", &c, &err) == 0 && c.code == VG_CMD_RATE && c.rate_ml_h == 12.5f,
      "rate parse");
    T(vg_parse_cmd("  ACK ", &c, &err) == 0 && c.code == VG_CMD_ACK, "ack case-insensitive");
    T(vg_parse_cmd("fault hang", &c, &err) == 0 && c.code == VG_CMD_FAULT_HANG, "fault hang");
    T(vg_parse_cmd("start heparin 2x5 50", &c, &err) == EINVAL, "bad number rejected");
    T(vg_parse_cmd("start heparin", &c, &err) == EINVAL && err, "usage error");
    T(vg_parse_cmd("", &c, &err) == EINVAL, "empty rejected");
    T(vg_parse_cmd("rm -rf /", &c, &err) == EINVAL, "unknown verb rejected");
    T(vg_parse_cmd("start averyveryverylongdrugnamethatoverflows 1 1", &c, &err) == 0 &&
      c.drug[VG_DRUG_NAME_MAX - 1] == '\0', "drug name truncated safely");

    vg_telem_body_t t;
    vg_plant_body_t p;
    vg_sup_body_t s;
    memset(&t, 0, sizeof(t));
    memset(&p, 0, sizeof(p));
    memset(&s, 0, sizeof(s));
    t.state = VG_ST_ALARM;
    t.alarms = VG_ALM_OCCLUSION | VG_ALM_CTRL_RESTART;
    snprintf(t.drug_name, sizeof(t.drug_name), "heparin");
    s.last_fault_kind = VG_FK_CRASH;
    s.inject_to_safe_us = 212;
    char buf[4096];
    int n = vg_format_status(&t, &p, &s, buf, sizeof(buf));
    T(n > 200 && strstr(buf, "state: ALARM\n"), "state line");
    T(strstr(buf, "alarms: OCCLUSION,CTRL_RESTART\n") != NULL, "alarm list");
    T(strstr(buf, "fault_inject_to_safe_us: 212\n") != NULL, "fault latency line");
    char tiny[32];
    n = vg_format_status(&t, &p, &s, tiny, sizeof(tiny));
    T(n < (int)sizeof(tiny) && tiny[sizeof(tiny) - 1] == '\0', "truncates safely");
}
