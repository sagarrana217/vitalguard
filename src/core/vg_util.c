/*
 * VitalGuard - small portable utilities.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_util.h"
#include <string.h>

uint32_t vg_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

uint32_t vg_rand_u32(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

float vg_rand_sym(uint32_t *s)
{
    return (float)((double)vg_rand_u32(s) / 2147483648.0 - 1.0);
}

void vg_hist_reset(vg_hist_t *h)
{
    memset(h, 0, sizeof(*h));
}

int vg_hist_bucket_of(uint64_t ns)
{
    uint64_t us = ns / 1000u;
    if (us < 1)
        return 0;
    int b = 1;
    while (b < VG_HIST_BUCKETS - 1 && us >= (1ull << b))
        b++;
    return b;
}

uint32_t vg_hist_bucket_upper_us(int bucket)
{
    if (bucket <= 0)
        return 1;
    if (bucket >= VG_HIST_BUCKETS - 1)
        return 0xFFFFFFFFu;
    return 1u << bucket;
}

void vg_hist_add(vg_hist_t *h, uint64_t ns)
{
    h->bucket[vg_hist_bucket_of(ns)]++;
    h->count++;
    h->sum_ns += ns;
    uint32_t n32 = ns > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ns;
    if (n32 > h->max_ns)
        h->max_ns = n32;
    h->last_ns = n32;
}

uint32_t vg_hist_percentile_us(const vg_hist_t *h, double pct)
{
    if (h->count == 0)
        return 0;
    uint64_t want = (uint64_t)((double)h->count * pct / 100.0 + 0.5);
    if (want < 1)
        want = 1;
    uint64_t acc = 0;
    for (int b = 0; b < VG_HIST_BUCKETS; b++) {
        acc += h->bucket[b];
        if (acc >= want)
            return vg_hist_bucket_upper_us(b);
    }
    return vg_hist_bucket_upper_us(VG_HIST_BUCKETS - 1);
}
