/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_IRIS3_APPS_SMMU_H
#define XIGUA_IRIS3_APPS_SMMU_H

#include "XiguaAppsSmmu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XiguaIris3NonPixel = 0, XiguaIris3Pixel = 1, XiguaIris3RouteCount = 2 };

int xigua_apps_smmu_reserve_iris3(XiguaAppsSmmuResource routes[XiguaIris3RouteCount]);
int xigua_apps_smmu_check_iris3(const uint32_t handles[XiguaIris3RouteCount],
    XiguaAppsSmmuResource routes[XiguaIris3RouteCount], unsigned active);
int xigua_apps_smmu_program_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *, XiguaAppsSmmuContextResult *);
int xigua_apps_smmu_disable_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *, XiguaAppsSmmuContextResult *);
int xigua_apps_smmu_stream_iris3(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *, XiguaAppsSmmuContextGuard, void *,
    ArmSmmu4KStreamState *, XiguaAppsSmmuStreamResult *, unsigned faulting);

#ifdef __cplusplus
}
#endif
#endif
