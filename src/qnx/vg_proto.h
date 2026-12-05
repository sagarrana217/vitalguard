/*
 * VitalGuard - QNX message-passing protocol between the pump processes.
 * Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
 *
 *   vgctl / echo > /dev/vitalguard/ctl
 *        |  (open/write/devctl - QNX resource-manager messages)
 *        v
 *   vg_pumpd ---- MsgSend(VG_MSG_CTRL_CMD) ---->  vg_ctrl  (cmd thread -> RT mailbox)
 *                                                   |  RT thread, timer pulse @ loop_hz
 *                                                   |  MsgSend(VG_MSG_PLANT_IO)  -> vg_plant
 *                                                   |  MsgSendPulse(VG_PULSE_HB) -> vg_sup
 *   vg_sup  ---- MsgSend(VG_MSG_PLANT_SAFE) ------------------------------>  vg_plant
 *   vg_sup  <--- _PULSE_CODE_DISCONNECT from the kernel when any child dies
 */
#ifndef VG_PROTO_H
#define VG_PROTO_H

#include <devctl.h>
#include <stdint.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "vg_core.h"
#include "vg_shm.h"

/* name_attach() names (visible under /dev/name/local/) */
#define VG_NAME_SUP   "vg_sup"
#define VG_NAME_PLANT "vg_plant"
#define VG_NAME_CTRL  "vg_ctrl"

/* resource-manager paths */
#define VG_PATH_STATUS "/dev/vitalguard/status"
#define VG_PATH_CTL    "/dev/vitalguard/ctl"

/* default scheduling (SCHED_FIFO). Supervisor outranks everything it guards. */
#define VG_PRIO_SUP        62
#define VG_PRIO_CTRL_RT    60
#define VG_PRIO_INTERLOCK  55
#define VG_PRIO_CTRL_CMD   25
#define VG_PRIO_PUMPD      20
#define VG_PRIO_PLANT_BASE 10

/* private message types: above the _IO_* range used by the OS */
#define VG_MSG_BASE (_IO_MAX + 0x40)
enum {
    VG_MSG_HELLO = VG_MSG_BASE,  /* child -> sup: register role */
    VG_MSG_PLANT_IO,             /* ctrl -> plant: actuate + sample */
    VG_MSG_PLANT_SAFE,           /* sup -> plant: engage safe state */
    VG_MSG_PLANT_FAULT,          /* vgctl -> plant: inject mechanism fault */
    VG_MSG_CTRL_CMD,             /* pumpd -> ctrl: clinician command */
};

/* pulse codes */
#define VG_PULSE_TICK      (_PULSE_CODE_MINAVAIL + 1)
#define VG_PULSE_HB        (_PULSE_CODE_MINAVAIL + 2)
#define VG_PULSE_WD        (_PULSE_CODE_MINAVAIL + 3)
#define VG_PULSE_INTERLOCK (_PULSE_CODE_MINAVAIL + 4)
#define VG_PULSE_FATAL     (_PULSE_CODE_MINAVAIL + 5)  /* ctrl -> sup from its fault-signal handler */

typedef struct {
    uint16_t type;
    uint16_t subtype;
} vg_msghdr_t;

typedef struct { vg_msghdr_t hdr; int32_t role; int32_t pid; } vg_hello_t;
typedef struct { vg_msghdr_t hdr; uint32_t seq; vg_actuation_t act; } vg_plant_io_t;
typedef struct { vg_msghdr_t hdr; int32_t reason; } vg_plant_safe_t;
typedef struct { vg_msghdr_t hdr; int32_t fault; } vg_plant_fault_t;
typedef struct { vg_msghdr_t hdr; vg_cmd_t cmd; } vg_ctrl_cmd_msg_t;

/* devctl() API on /dev/vitalguard/ctl */
typedef struct {
    vg_telem_body_t telem;
    vg_plant_body_t plant;
    vg_sup_body_t   sup;
} vg_dev_status_t;

typedef union {
    vg_cmd_t        cmd;   /* in  */
    vg_cmd_result_t res;   /* out */
} vg_dev_cmd_t;

#define DCMD_VG_GET_STATUS __DIOF(_DCMD_MISC, 0x51, vg_dev_status_t)
#define DCMD_VG_COMMAND    __DIOTF(_DCMD_MISC, 0x52, vg_dev_cmd_t)

#endif
