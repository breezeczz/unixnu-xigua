/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_PHY_H
#define XIGUA_REAR_CAMERA_PHY_H

#include "XiguaRearCameraRdi.h"

typedef struct {
    uint16_t offset;
    uint32_t value;
    uint32_t delay_us;
} XiguaRearCameraPhyWrite;

typedef struct {
    uintptr_t phy_base; /* 0x0ace8000 CSIPHY2 rear, 0x0ace6000 CSIPHY1 front */
    bool cphy;          /* true = 3-phase CPHY, false = 2-phase DPHY */
    const XiguaRearCameraPhyWrite *start;
    size_t start_count;
    const XiguaRearCameraPhyWrite *stop;
    size_t stop_count;
    uint8_t lane_enable;
} XiguaRearCameraPhyProgram;

typedef enum {
    XiguaCameraPhyIdle,
    XiguaCameraPhyRunning,
    XiguaCameraPhyUncertain,
} XiguaRearCameraPhyState;

typedef enum {
    XiguaCameraPhyOk,
    XiguaCameraPhyInvalid,
    XiguaCameraPhyBusy,
    XiguaCameraPhyIoError,
} XiguaRearCameraPhyStatus;

XiguaRearCameraPhyStatus xigua_rear_camera_phy_start(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), const XiguaRearCameraPhyProgram *program,
    XiguaRearCameraPhyState *state);
XiguaRearCameraPhyStatus xigua_rear_camera_phy_stop(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), const XiguaRearCameraPhyProgram *program,
    XiguaRearCameraPhyState *state);

#endif
