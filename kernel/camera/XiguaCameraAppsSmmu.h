/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_CAMERA_APPS_SMMU_H
#define XIGUA_CAMERA_APPS_SMMU_H

#include "XiguaAppsSmmu.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The PJA110 FDT's IFE route 0x800/mask 0x20 covers two SIDs. Reserve two
 * exact routes under the same APPS controller mutex as Wi-Fi and IPA.
 * A reserved route has no translation until its bank and stream are armed.
 */
int xigua_apps_smmu_camera_ready(void);
int xigua_apps_smmu_reserve_camera(XiguaAppsSmmuResource routes[2]);
int xigua_apps_smmu_check_camera(const uint32_t handles[2],
    XiguaAppsSmmuResource routes[2], unsigned active);
int xigua_apps_smmu_program_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *,
    XiguaAppsSmmuContextResult *);
int xigua_apps_smmu_disable_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *,
    XiguaAppsSmmuContextResult *);
int xigua_apps_smmu_stream_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *,
    ArmSmmu4KStreamState *, XiguaAppsSmmuStreamResult *, unsigned faulting);

#ifdef __cplusplus
}
#endif
#endif
