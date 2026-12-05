/*
 * vgctl - clinician / test CLI for the VitalGuard pump.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 *   vgctl status                       devctl(DCMD_VG_GET_STATUS)
 *   vgctl start <drug> <rate> <vtbi> [confirm]
 *   vgctl rate <rate> [confirm] | pause | resume | stop | ack
 *   vgctl drugs                        print the drug library
 *   vgctl log [n]                      last n events from the shared event ring
 *   vgctl fault crash|hang             software faults inside the controller
 *   vgctl fault kill                   SIGKILL the controller from outside
 *   vgctl fault kill-ui                SIGKILL the resource manager
 *   vgctl fault occlude|unocclude|air|stall|unstall|clear   mechanism faults
 */
#include "vg_common.h"
#include "vg_plant_model.h"
#include "vg_text.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <unistd.h>

static void usage_to(FILE *f, int code)
{
    fprintf(f,
        "usage: vgctl status | drugs | log [n]\n"
        "       vgctl start <drug> <rate_ml_h> <vtbi_ml> [confirm]\n"
        "       vgctl rate <rate_ml_h> [confirm] | pause | resume | stop | ack\n"
        "       vgctl fault crash|hang|kill|kill-ui\n"
        "       vgctl fault occlude|unocclude|air|stall|unstall|clear\n");
    exit(code);
}

static void usage(void)
{
    usage_to(stderr, 2);
}

static int cmd_status(void)
{
    int fd = open(VG_PATH_CTL, O_RDONLY);
    if (fd == -1) {
        perror(VG_PATH_CTL);
        return 1;
    }
    static vg_dev_status_t st;
    int rc = devctl(fd, DCMD_VG_GET_STATUS, &st, sizeof(st), NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "devctl: %s\n", strerror(rc));
        return 1;
    }
    char buf[4096];
    vg_format_status(&st.telem, &st.plant, &st.sup, buf, sizeof(buf));
    fputs(buf, stdout);
    return 0;
}

static int send_cmd(const vg_cmd_t *cmd)
{
    int fd = open(VG_PATH_CTL, O_RDWR);
    if (fd == -1) {
        perror(VG_PATH_CTL);
        return 1;
    }
    vg_dev_cmd_t u;
    memset(&u, 0, sizeof(u));
    u.cmd = *cmd;
    int rc = devctl(fd, DCMD_VG_COMMAND, &u, sizeof(u), NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "devctl: %s\n", strerror(rc));
        return 1;
    }
    printf("%s: %s\n", u.res.status ? "REJECTED" : "OK", u.res.msg);
    return u.res.status ? 1 : 0;
}

static void mark_inject(vg_shm_t *shm, int kind)
{
    atomic_store(&shm->inject.kind, (unsigned)kind);
    atomic_store(&shm->inject.t_ns, vg_now_ns());
}

static int cmd_fault(const char *what)
{
    vg_shm_t *shm = vg_shm_open(VG_SHM_RW, 500);
    if (!shm) {
        perror("shm (is vg_sup running? are you root?)");
        return 1;
    }
    vg_sup_body_t sup;
    VG_SEQ_SNAPSHOT(shm->sup, &sup);

    if (strcasecmp(what, "kill") == 0 || strcasecmp(what, "kill-ui") == 0) {
        int role = strcasecmp(what, "kill") == 0 ? VG_ROLE_CTRL : VG_ROLE_PUMPD;
        pid_t pid = sup.pid[role];
        if (pid <= 0) {
            fprintf(stderr, "no %s pid\n", vg_role_name(role));
            return 1;
        }
        if (role == VG_ROLE_CTRL)
            mark_inject(shm, VG_FK_CRASH);
        if (kill(pid, SIGKILL) == -1) {
            perror("kill");
            return 1;
        }
        printf("OK: SIGKILL sent to %s (pid %d)\n", vg_role_name(role), (int)pid);
        return 0;
    }

    int f = vg_fault_find(what);
    if (f >= 0) {
        int coid = name_open(VG_NAME_PLANT, 0);
        if (coid == -1) {
            perror("name_open(vg_plant)");
            return 1;
        }
        vg_plant_fault_t m;
        memset(&m, 0, sizeof(m));
        m.hdr.type = VG_MSG_PLANT_FAULT;
        m.fault = f;
        int rc = MsgSend(coid, &m, sizeof(m), NULL, 0);
        name_close(coid);
        if (rc == -1) {
            perror("MsgSend(vg_plant)");
            return 1;
        }
        printf("OK: mechanism fault '%s' injected\n", vg_fault_name(f));
        return 0;
    }

    vg_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    if (strcasecmp(what, "crash") == 0)
        cmd.code = VG_CMD_FAULT_CRASH;
    else if (strcasecmp(what, "hang") == 0)
        cmd.code = VG_CMD_FAULT_HANG;
    else
        usage();
    mark_inject(shm, cmd.code == VG_CMD_FAULT_HANG ? VG_FK_HANG : VG_FK_CRASH);
    return send_cmd(&cmd);
}

static int cmd_log(int n)
{
    vg_shm_t *shm = vg_shm_open(VG_SHM_RO, 500);
    if (!shm) {
        perror("shm");
        return 1;
    }
    static const char *lv[] = { "INFO", "WARN", "CRIT" };
    uint32_t head = atomic_load(&shm->events.head);
    if (n > VG_EVENTS) n = VG_EVENTS;
    uint32_t start = head > (uint32_t)n ? head - (uint32_t)n : 0;
    for (uint32_t i = start; i < head; i++) {
        vg_event_t e;
        if (!vg_event_read(shm, i, &e))
            continue;
        printf("%10.3f  %-5s %-4s %s\n", e.t_ns / 1e9, vg_role_name(e.src),
               lv[e.level < 3 ? e.level : 0], e.text);
    }
    return 0;
}

static int cmd_drugs(void)
{
    int n;
    const vg_drug_t *lib = vg_druglib(&n);
    printf("%-12s %8s %10s %10s %10s\n", "drug", "min", "soft_max", "hard_max", "max_vtbi");
    for (int i = 0; i < n; i++)
        printf("%-12s %8.1f %10.1f %10.1f %10.0f\n", lib[i].name, lib[i].min_rate,
               lib[i].soft_max, lib[i].hard_max, lib[i].max_vtbi);
    printf("(rates in mL/h, volumes in mL; illustrative limits, not clinical guidance)\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        usage();
    const char *verb = argv[1];
    if (strcmp(verb, "help") == 0 || strcmp(verb, "-h") == 0)
        usage_to(stdout, 0);
    if (strcmp(verb, "status") == 0)
        return cmd_status();
    if (strcmp(verb, "drugs") == 0)
        return cmd_drugs();
    if (strcmp(verb, "log") == 0)
        return cmd_log(argc > 2 ? atoi(argv[2]) : 20);
    if (strcmp(verb, "fault") == 0) {
        if (argc < 3)
            usage();
        return cmd_fault(argv[2]);
    }

    char line[160] = "";
    size_t off = 0;
    for (int i = 1; i < argc && off < sizeof(line) - 1; i++) {
        int w = snprintf(line + off, sizeof(line) - off, "%s%s", i > 1 ? " " : "", argv[i]);
        if (w < 0)
            break;
        off += (size_t)w;
    }
    vg_cmd_t cmd;
    const char *err;
    if (vg_parse_cmd(line, &cmd, &err) != 0) {
        fprintf(stderr, "%s\n", err);
        return 2;
    }
    return send_cmd(&cmd);
}
