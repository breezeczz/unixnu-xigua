/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_BLUETOOTH_SMMU_H
#define XIGUA_BLUETOOTH_SMMU_H
#include "XiguaAppsSmmu.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    XiguaAppsSmmuResource resource;
    unsigned attached, mutation_attempted, poisoned;
    int error;
} XiguaBluetoothSmmuResult;
/* Trusted BT worker callback, always under the existing real AppsSMMU mutex.
 * Re-read actual QUP2/UART/DMA idle, BT_EN low and firmware identity each time.
 * Audit the actual retained DMA/table ownership and cache visibility; do not
 * reenter the broker or start a master. phase0=before allocation,1=context,
 * 2=stream. The config is internal, with the real allocated ASID for phases1/2.
 * No cached caller boolean is an attestation. All arguments/pointed-to objects
 * are disjoint and immutable throughout the call, and remain until reset. */
typedef int (*XiguaBluetoothSmmuGuard)(void *, const ArmSmmu4KContextConfig *, unsigned phase);
/* Combined cellular/WiFi/audio only, after their verified route installation.
 * New client4/SID423; no IPA role alias. Programs an isolated bank before the
 * exact stream. CFIE remains clear as in the qualified BT polling transport.
 * Input cfg must request ASID0; the broker chooses a distinct nonzero ASID.
 * Failure after any write quarantines the controller/resources until reset.
 * This API grants no UART start, radio power-on or buffer release permission. */
int xigua_apps_smmu_bluetooth_attach(const ArmSmmu4KContextConfig *, XiguaBluetoothSmmuGuard,
                                    void *, XiguaBluetoothSmmuResult *);
/* Read-only ordering gate for the worker before it changes GPIO/clocks. */
int xigua_apps_smmu_bluetooth_ready(void);
/* Fresh read-only checks for a previously attached retained lease. */
int xigua_apps_smmu_bluetooth_check(uint32_t handle, XiguaAppsSmmuResource *);
#ifdef __cplusplus
}
#endif
#endif
