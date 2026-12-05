/*
 * vg_pumpd - QNX resource manager exposing the pump as files:
 *
 *   /dev/vitalguard/status  (0444)  cat it: live "key: value" report
 *   /dev/vitalguard/ctl     (0600)  echo "start heparin 25 50" > ...
 *                                   devctl(DCMD_VG_GET_STATUS / DCMD_VG_COMMAND)
 *
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 * This is the only process that talks to untrusted/UI clients. It reads the
 * telemetry from shared memory (never blocking the controller) and forwards
 * validated commands to vg_ctrl by message passing. If it crashes, the
 * supervisor restarts it and the infusion is not affected at all - the
 * microkernel isolates it from the control loop.
 */
/* sys/iofunc.h must precede sys/dispatch.h so RESMGR_OCB_T is iofunc_ocb_t */
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "vg_common.h"
#include "vg_text.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <unistd.h>

static vg_shm_t *g_shm;
static int g_ctrl_coid = -1;
static iofunc_attr_t g_attr_status, g_attr_ctl;
static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t g_io_funcs;
static char g_report[4096];
static int  g_report_len;
static char g_last_result[160] = "no command yet\n";

static void snapshot(vg_dev_status_t *st)
{
    memset(st, 0, sizeof(*st));
    VG_SEQ_SNAPSHOT(g_shm->telem, &st->telem);
    VG_SEQ_SNAPSHOT(g_shm->plant, &st->plant);
    VG_SEQ_SNAPSHOT(g_shm->sup, &st->sup);
}

/* Forward to the controller; reconnects transparently after a ctrl restart. */
static int forward(const vg_cmd_t *cmd, vg_cmd_result_t *res)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_ctrl_coid == -1)
            g_ctrl_coid = name_open(VG_NAME_CTRL, 0);
        if (g_ctrl_coid == -1)
            break;
        vg_ctrl_cmd_msg_t m;
        memset(&m, 0, sizeof(m));
        m.hdr.type = VG_MSG_CTRL_CMD;
        m.cmd = *cmd;
        if (MsgSend(g_ctrl_coid, &m, sizeof(m), res, sizeof(*res)) != -1) {
            snprintf(g_last_result, sizeof(g_last_result), "[%d] %s\n", res->status, res->msg);
            return res->status;
        }
        name_close(g_ctrl_coid);
        g_ctrl_coid = -1;
    }
    res->status = EAGAIN;
    snprintf(res->msg, sizeof(res->msg), "controller unavailable (restarting?)");
    snprintf(g_last_result, sizeof(g_last_result), "[%d] %s\n", res->status, res->msg);
    return res->status;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    /* regenerate the snapshot at the start of each read sequence */
    if (ocb->offset == 0) {
        if (ocb->attr == &g_attr_status) {
            vg_dev_status_t st;
            snapshot(&st);
            g_report_len = vg_format_status(&st.telem, &st.plant, &st.sup,
                                            g_report, sizeof(g_report));
        } else {
            g_report_len = snprintf(g_report, sizeof(g_report), "%s", g_last_result);
        }
    }
    off_t remaining = g_report_len - ocb->offset;
    if (remaining < 0)
        remaining = 0;
    size_t nbytes = (size_t)remaining < msg->i.nbytes ? (size_t)remaining : msg->i.nbytes;
    if (nbytes) {
        MsgReply(ctp->rcvid, (long)nbytes, g_report + ocb->offset, nbytes);
        ocb->attr->flags |= IOFUNC_ATTR_ATIME;
        ocb->offset += (off_t)nbytes;
    } else {
        MsgReply(ctp->rcvid, 0, NULL, 0);
    }
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (ocb->attr != &g_attr_ctl)
        return EBADF;

    char line[160];
    size_t n = msg->i.nbytes < sizeof(line) - 1 ? msg->i.nbytes : sizeof(line) - 1;
    if (MsgRead(ctp->rcvid, line, n, sizeof(msg->i)) == -1)
        return errno;
    line[n] = '\0';

    vg_cmd_t cmd;
    const char *err = NULL;
    int rc = vg_parse_cmd(line, &cmd, &err);
    if (rc != 0) {
        snprintf(g_last_result, sizeof(g_last_result), "[%d] %s\n", rc, err);
        return rc;
    }
    if (cmd.code == VG_CMD_FAULT_HANG || cmd.code == VG_CMD_FAULT_CRASH) {
        atomic_store(&g_shm->inject.kind, cmd.code == VG_CMD_FAULT_HANG ? VG_FK_HANG : VG_FK_CRASH);
        atomic_store(&g_shm->inject.t_ns, vg_now_ns());
    }
    vg_cmd_result_t res;
    rc = forward(&cmd, &res);
    if (rc != 0)
        return rc;      /* write() fails with the controller's errno */

    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    if (msg->i.nbytes > 0)
        ocb->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return _RESMGR_NPARTS(0);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;
    if (ocb->attr != &g_attr_ctl)
        return ENOTTY;

    void *data = _DEVCTL_DATA(msg->i);
    size_t nbytes = 0;
    switch (msg->i.dcmd) {
    case DCMD_VG_GET_STATUS:
        snapshot((vg_dev_status_t *)data);
        nbytes = sizeof(vg_dev_status_t);
        break;
    case DCMD_VG_COMMAND: {
        if ((ocb->ioflag & _IO_FLAG_WR) == 0)
            return EBADF;      /* commands need the device opened for writing */
        vg_dev_cmd_t *u = (vg_dev_cmd_t *)data;
        vg_cmd_t cmd = u->cmd;
        vg_cmd_result_t res;
        memset(&res, 0, sizeof(res));
        /* vgctl stamps the fault-injection time itself before this devctl */
        forward(&cmd, &res);
        u->res = res;
        nbytes = sizeof(vg_dev_cmd_t);
        break;
    }
    default:
        return ENOTTY;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = (int)nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

int main(int argc, char **argv)
{
    int prio = VG_PRIO_PUMPD;
    int opt;
    while ((opt = getopt(argc, argv, "p:")) != -1) {
        if (opt == 'p')
            prio = atoi(optarg);
    }

    g_shm = vg_shm_open(VG_SHM_RW, 3000);
    if (!g_shm) {
        perror("vg_pumpd: shm");
        return 1;
    }
    vg_log_init("vg_pumpd", g_shm, VG_ROLE_PUMPD);
    vg_set_prio(prio);

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        vg_log(VG_LV_CRIT, "dispatch_create: %s", strerror(errno));
        return 1;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 8192;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs, _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read = io_read;
    g_io_funcs.write = io_write;
    g_io_funcs.devctl = io_devctl;

    iofunc_attr_init(&g_attr_status, S_IFNAM | 0444, NULL, NULL);
    iofunc_attr_init(&g_attr_ctl, S_IFNAM | 0600, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, VG_PATH_STATUS, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr_status) == -1 ||
        resmgr_attach(dpp, &rattr, VG_PATH_CTL, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr_ctl) == -1) {
        vg_log(VG_LV_CRIT, "resmgr_attach: %s", strerror(errno));
        return 1;
    }

    int sup = vg_name_open_wait(VG_NAME_SUP, 3000);
    if (sup == -1 || vg_hello(sup, VG_ROLE_PUMPD) == -1)
        vg_log(VG_LV_WARN, "running without supervisor");
    vg_log(VG_LV_INFO, "resource manager up: %s, %s", VG_PATH_STATUS, VG_PATH_CTL);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        dispatch_context_t *n = dispatch_block(ctp);
        if (!n) {
            if (errno == EINTR)
                continue;
            vg_log(VG_LV_CRIT, "dispatch_block: %s", strerror(errno));
            return 1;
        }
        ctp = n;
        dispatch_handler(ctp);
    }
}
