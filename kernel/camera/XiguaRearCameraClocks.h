/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_CLOCKS_H
#define XIGUA_REAR_CAMERA_CLOCKS_H

#include "XiguaRearCameraBoard.h"

typedef bool (*XiguaRearCameraClockOperation)(void *context, bool *retain_power);

/* CPAS clocks needed by CCI before the IFE or PHY domains are opened. */
bool xigua_rear_camera_with_cpas_clocks(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

/* Receiver clocks for the selected CSIPHY (phy_index=1 front, 2 rear), CSID0, and IFE0. */
bool xigua_rear_camera_with_receiver_clocks_for_phy(const XiguaRearCameraBoardIo *io,
    unsigned phy_index, XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

bool xigua_rear_camera_with_receiver_clocks(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

#endif
