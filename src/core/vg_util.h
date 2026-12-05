/*
 * VitalGuard - small portable utilities (CRC32, latency histogram, PRNG).
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * Nothing in src/core/ depends on QNX: it is the deterministic, unit-testable
 * heart of the pump. The QNX-specific process architecture lives in src/qnx/.
 */
#ifndef VG_UTIL_H
#define VG_UTIL_H

#include <stddef.h>
#include <stdint.h>

uint32_t vg_crc32(const void *data, size_t len);

/* Deterministic xorshift32 PRNG (sensor noise must be reproducible). */
uint32_t vg_rand_u32(uint32_t *state);
/* Uniform float in [-1, 1). */
float vg_rand_sym(uint32_t *state);

/* Log2 latency histogram in microseconds.
 * bucket 0: < 1 us, bucket k (1..14): [2^(k-1), 2^k) us, bucket 15: >= 16384 us */
#define VG_HIST_BUCKETS 16
typedef struct {
    uint32_t bucket[VG_HIST_BUCKETS];
    uint64_t count;
    uint64_t sum_ns;
    uint32_t max_ns;
    uint32_t last_ns;
} vg_hist_t;

void     vg_hist_reset(vg_hist_t *h);
void     vg_hist_add(vg_hist_t *h, uint64_t ns);
int      vg_hist_bucket_of(uint64_t ns);
/* Upper bound (us) of the bucket containing the given percentile (0..100). */
uint32_t vg_hist_percentile_us(const vg_hist_t *h, double pct);
uint32_t vg_hist_bucket_upper_us(int bucket);

#endif
