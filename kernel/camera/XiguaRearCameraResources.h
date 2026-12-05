/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_RESOURCES_H
#define XIGUA_REAR_CAMERA_RESOURCES_H

#include "QcomRpmhTransaction.h"
#include "XiguaRearCameraClocks.h"

enum { XiguaCameraParentCount = 3 };

typedef struct {
    uint32_t mode;
    uint32_t voltage;
    uint32_t enable;
    bool active;
} XiguaRearCameraVrmLease;

bool xigua_rear_camera_phy_supply(const QcomRpmhIo *io, uint32_t drv_id, uint32_t address,
    unsigned millivolts, unsigned maximum, XiguaRearCameraVrmLease *lease, bool enable);

/* The platform serializes the active ARC votes for MMCX, MXA and MXC. */
bool xigua_rear_camera_with_parent_votes(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomRpmhResource resources[XiguaCameraParentCount],
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power);

#endif
