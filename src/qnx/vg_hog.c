/*
 * vg_hog - CPU load generator for the determinism demo.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 *   vg_hog [-p prio] [-t threads] [-s seconds]
 *
 * Spins one SCHED_FIFO thread per CPU (default prio 40, i.e. above every
 * shell and UI process but below the pump's RT loop at 60 and supervisor at 62).
 * Watch vgmon: the infusion loop's jitter does not move, while the shell
 * freezes until the hog exits. That is the QNX priority-preemptive scheduler.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int g_stop;
static double g_secs = 10.0;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *spin(void *arg)
{
    (void)arg;
    double end = now_s() + g_secs;
    volatile unsigned long x = 0;
    while (!g_stop && now_s() < end)
        for (int i = 0; i < 100000; i++)
            x += (unsigned long)i;
    (void)x;
    return NULL;
}

int main(int argc, char **argv)
{
    int prio = 40, threads = (int)sysconf(_SC_NPROCESSORS_ONLN), opt;
    while ((opt = getopt(argc, argv, "p:t:s:")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 't': threads = atoi(optarg); break;
        case 's': g_secs = atof(optarg); break;
        default:
            fprintf(stderr, "usage: vg_hog [-p prio] [-t threads] [-s seconds]\n");
            return 2;
        }
    }
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;
    printf("vg_hog: %d thread(s) spinning at SCHED_FIFO %d for %.1f s\n", threads, prio, g_secs);
    fflush(stdout);

    pthread_t tid[64];
    pthread_attr_t a;
    struct sched_param sp;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    pthread_attr_setschedparam(&a, &sp);
    for (int i = 0; i < threads; i++) {
        int rc = pthread_create(&tid[i], &a, spin, NULL);
        if (rc) {
            fprintf(stderr, "pthread_create: %s\n", strerror(rc));
            return 1;
        }
    }
    for (int i = 0; i < threads; i++)
        pthread_join(tid[i], NULL);
    printf("vg_hog: done\n");
    return 0;
}
