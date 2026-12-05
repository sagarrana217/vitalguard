/*
 * VitalGuard - QNX helpers shared by all processes.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#ifndef VG_COMMON_H
#define VG_COMMON_H

#include <stdint.h>
#include "vg_proto.h"
#include "vg_shm.h"

enum { VG_SHM_CREATE, VG_SHM_RW, VG_SHM_RO };

uint64_t  vg_now_ns(void);
/* ClockCycles() based duration in ns (uses the system page cycles/sec). */
uint64_t  vg_cycles_to_ns(uint64_t cycles);

vg_shm_t *vg_shm_open(int mode, int wait_ms);

/* SCHED_FIFO priority for the calling thread; returns 0 or errno. */
int       vg_set_prio(int prio);
/* Lock all current and future pages (no page faults in the RT path). */
void      vg_lock_memory(void);

/* name_open() with retry while the server starts. */
int       vg_name_open_wait(const char *name, int timeout_ms);
/* Register with the supervisor (it trusts only processes it spawned). */
int       vg_hello(int sup_coid, int role);
/* Kernel-verified credentials of the client behind a server connection. */
int       vg_client_is_root(int scoid);

/* Reply to the bookkeeping messages every name_attach() server receives.
 * Returns 1 if the message was consumed. */
int       vg_handle_sys_msg(rcvid_t rcvid, const vg_msghdr_t *hdr);

/* Logging: event ring in shm + slog2 (when built with VG_SLOG2) + stderr. */
void      vg_log_init(const char *prog, vg_shm_t *shm, int role);
#define   VG_LOG_NOSTDIO 0x100   /* OR into level from the RT thread */
void      vg_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int       vg_event_read(const vg_shm_t *shm, uint32_t idx, vg_event_t *out);

#endif
