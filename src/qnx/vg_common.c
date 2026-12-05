/*
 * VitalGuard - QNX helpers shared by all processes.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 */
#include "vg_common.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#ifdef VG_SLOG2
#include <sys/slog2.h>
static slog2_buffer_t g_slog;
static int g_slog_ok;
#endif

static vg_shm_t   *g_log_shm;
static int         g_log_role;
static const char *g_log_prog = "vg";

uint64_t vg_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t vg_cycles_to_ns(uint64_t cycles)
{
    static uint64_t cps;
    if (!cps)
        cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (!cps)
        return 0;
    return (uint64_t)((long double)cycles * 1e9L / (long double)cps);
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

vg_shm_t *vg_shm_open(int mode, int wait_ms)
{
    const size_t sz = sizeof(vg_shm_t);
    int fd = -1;

    if (mode == VG_SHM_CREATE) {
        shm_unlink(VG_SHM_NAME);
        /* 0644: monitors may map it read-only without privileges */
        fd = shm_open(VG_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0644);
        if (fd == -1)
            return NULL;
        if (ftruncate(fd, (off_t)sz) == -1) {
            close(fd);
            return NULL;
        }
    } else {
        int flags = (mode == VG_SHM_RO) ? O_RDONLY : O_RDWR;
        for (int waited = 0;; waited += 20) {
            fd = shm_open(VG_SHM_NAME, flags, 0);
            if (fd != -1 || waited >= wait_ms)
                break;
            sleep_ms(20);
        }
        if (fd == -1)
            return NULL;
    }

    int prot = PROT_READ | (mode == VG_SHM_RO ? 0 : PROT_WRITE);
    void *p = mmap(NULL, sz, prot, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return NULL;

    vg_shm_t *shm = (vg_shm_t *)p;
    if (mode == VG_SHM_CREATE) {
        memset(shm, 0, sz);
        shm->version = VG_SHM_VERSION;
        shm->boot_ns = vg_now_ns();
        atomic_thread_fence(memory_order_release);
        shm->magic = VG_SHM_MAGIC;
    } else {
        for (int waited = 0; shm->magic != VG_SHM_MAGIC; waited += 20) {
            if (waited >= wait_ms) {
                munmap(p, sz);
                errno = ENODEV;
                return NULL;
            }
            sleep_ms(20);
        }
        if (shm->version != VG_SHM_VERSION) {
            munmap(p, sz);
            errno = EPROTO;
            return NULL;
        }
    }
    return shm;
}

int vg_set_prio(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

void vg_lock_memory(void)
{
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1)
        vg_log(VG_LV_WARN, "mlockall failed: %s (continuing)", strerror(errno));
}

int vg_name_open_wait(const char *name, int timeout_ms)
{
    for (int waited = 0;; waited += 10) {
        int coid = name_open(name, 0);
        if (coid != -1 || waited >= timeout_ms)
            return coid;
        sleep_ms(10);
    }
}

int vg_hello(int sup_coid, int role)
{
    vg_hello_t m;
    memset(&m, 0, sizeof(m));
    m.hdr.type = VG_MSG_HELLO;
    m.role = role;
    m.pid = (int32_t)getpid();
    return MsgSend(sup_coid, &m, sizeof(m), NULL, 0) == -1 ? -1 : 0;
}

int vg_client_is_root(int scoid)
{
    struct _client_info ci;
    memset(&ci, 0, sizeof(ci));
    if (ConnectClientInfo(scoid, &ci, 0) == -1)
        return 0;
    return ci.cred.euid == 0;
}

int vg_handle_sys_msg(rcvid_t rcvid, const vg_msghdr_t *hdr)
{
    if (hdr->type == _IO_CONNECT) {       /* sent by name_open() */
        MsgReply(rcvid, EOK, NULL, 0);
        return 1;
    }
    if (hdr->type > _IO_BASE && hdr->type <= _IO_MAX) {
        MsgError(rcvid, ENOSYS);
        return 1;
    }
    return 0;
}

void vg_log_init(const char *prog, vg_shm_t *shm, int role)
{
    g_log_prog = prog;
    g_log_shm = shm;
    g_log_role = role;
#ifdef VG_SLOG2
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.buffer_set_name = prog;
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "events";
    cfg.buffer_config[0].num_pages = 4;
    g_slog_ok = (slog2_register(&cfg, &g_slog, 0) == 0);
#endif
}

static void event_push(int level, const char *text)
{
    vg_shm_t *shm = g_log_shm;
    if (!shm || shm->magic != VG_SHM_MAGIC)
        return;
    uint32_t idx = atomic_fetch_add_explicit(&shm->events.head, 1, memory_order_relaxed);
    vg_event_t *e = &shm->events.ev[idx % VG_EVENTS];
    atomic_store_explicit(&e->seq, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    e->src = (uint8_t)g_log_role;
    e->level = (uint8_t)level;
    e->t_ns = vg_now_ns() - shm->boot_ns;
    size_t n = strlen(text);
    if (n > sizeof(e->text) - 1)
        n = sizeof(e->text) - 1;
    memcpy(e->text, text, n);
    e->text[n] = 0;
    atomic_store_explicit(&e->seq, idx + 1, memory_order_release);
}

int vg_event_read(const vg_shm_t *shm, uint32_t idx, vg_event_t *out)
{
    const vg_event_t *e = &shm->events.ev[idx % VG_EVENTS];
    unsigned s1 = atomic_load_explicit((atomic_uint *)&e->seq, memory_order_acquire);
    if (s1 != idx + 1)
        return 0;
    memcpy(out, e, sizeof(*out));
    atomic_thread_fence(memory_order_acquire);
    unsigned s2 = atomic_load_explicit((atomic_uint *)&e->seq, memory_order_relaxed);
    out->text[sizeof(out->text) - 1] = '\0';
    return s1 == s2;
}

void vg_log(int level, const char *fmt, ...)
{
    char text[160];
    va_list ap;
    int nostdio = level & VG_LOG_NOSTDIO;
    level &= 0xff;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    event_push(level, text);
#ifdef VG_SLOG2
    if (g_slog_ok) {
        uint8_t sev = level == VG_LV_CRIT ? SLOG2_CRITICAL
                    : level == VG_LV_WARN ? SLOG2_WARNING : SLOG2_INFO;
        slog2c(g_slog, 0, sev, text);
    }
#endif
    if (!nostdio) {
        static const char *lv[] = { "INFO", "WARN", "CRIT" };
        fprintf(stderr, "[%s] %s: %s\n", g_log_prog, lv[level < 3 ? level : 0], text);
    }
}
