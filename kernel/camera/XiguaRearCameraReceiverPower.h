/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_RECEIVER_POWER_H
#define XIGUA_REAR_CAMERA_RECEIVER_POWER_H

#include "XiguaRearCameraClocks.h"

/* The caller holds Titan, GCC AHB/XO and the receiver's parent votes, and
 * has exclusive ownership of the camera hardware and PHY supply votes. */
bool xigua_rear_camera_with_receiver_power_for_phy(const XiguaRearCameraBoardIo *io,
    unsigned phy_index, XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

bool xigua_rear_camera_with_receiver_power(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

#endif
