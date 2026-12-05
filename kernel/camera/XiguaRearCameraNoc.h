/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_NOC_H
#define XIGUA_REAR_CAMERA_NOC_H

#include <stdbool.h>
#include "QcomCmdDbBcm.h"

typedef struct {
    uint32_t addresses[2];
    uint32_t commands[2];
} XiguaRearCameraNocPlan;

/* The live FDT's Titan GDSC vote runs on the HLOS MM0 and MM1 BCMs. */
bool xigua_rear_camera_noc_plan(const QcomBcmResource *mm0,
    const QcomBcmResource *mm1, XiguaRearCameraNocPlan *plan);

typedef enum {
    XiguaCameraBcmMM0,
    XiguaCameraBcmMM1,
    XiguaCameraBcmSH0,
    XiguaCameraBcmSH1,
    XiguaCameraBcmMC0,
    XiguaCameraBcmACV,
    XiguaCameraBcmCount,
} XiguaRearCameraBcm;

typedef struct {
    uint32_t addresses[XiguaCameraBcmCount];
    uint32_t acquire[XiguaCameraBcmCount];
    uint32_t release[XiguaCameraBcmCount];
    uint8_t batch_size[XiguaCameraBcmCount];
    uint8_t batches;
} XiguaRearCameraStreamVotes;

/* Snapshot the same HLOS voter under the RPMh owner before planning. The
 * returned batches keep each VCD together within the four-command transport. */
bool xigua_rear_camera_stream_votes(const QcomBcmResource resources[XiguaCameraBcmCount],
    const uint32_t existing[XiguaCameraBcmCount], XiguaRearCameraStreamVotes *plan);

/* APSS to CAMERA_CFG traverses the SH1 and CN0 enable-only BCMs. */
bool xigua_rear_camera_ahb_votes(const QcomBcmResource resources[2],
    const uint32_t existing[2], XiguaRearCameraStreamVotes *plan);

#endif
