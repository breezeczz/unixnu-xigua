/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_BANDWIDTH_H
#define XIGUA_REAR_CAMERA_BANDWIDTH_H

#include "QcomRpmhTransaction.h"
#include "XiguaRearCameraClocks.h"
#include "XiguaRearCameraNoc.h"

/* Use the APPS DRV2 TCS2 while the platform owns the HLOS voter. Read the
 * active votes, add the camera request, and restore the captured votes only
 * after the operation confirms that the receiver no longer uses the path. */
bool xigua_rear_camera_with_stream_bandwidth(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomBcmResource resources[XiguaCameraBcmCount],
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power);
bool xigua_rear_camera_with_cpas_ahb(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomBcmResource resources[2], XiguaRearCameraClockOperation operation,
    void *context, bool *retain_power, bool *vote_submitted);

#endif
