/*
 * VitalGuard - text status report + command parser (portable).
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Shared by the resource manager (cat /dev/vitalguard/status,
 * echo "..." > /dev/vitalguard/ctl), vgctl and the host tests.
 */
#ifndef VG_TEXT_H
#define VG_TEXT_H

#include <stddef.h>
#include "vg_shm.h"

/* Renders "key: value" lines, stable for scripts (grep '^state:'). */
int vg_format_status(const vg_telem_body_t *t, const vg_plant_body_t *p,
                     const vg_sup_body_t *s, char *buf, size_t len);

/* Parses a clinician command line, e.g.
 *   start heparin 25 50 [confirm] | rate 30 [confirm] | pause | resume |
 *   stop | ack | fault hang | fault crash
 * Returns 0 on success, otherwise an errno value with *err set. */
int vg_parse_cmd(const char *line, vg_cmd_t *cmd, const char **err);

const char *vg_role_name(int role);
const char *vg_fault_kind_name(int kind);

#endif
