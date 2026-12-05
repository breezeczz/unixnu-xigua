/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_APPS_SMMU_H
#define XIGUA_APPS_SMMU_H
#include <stdint.h>
#include "ArmSmmu4KProgram.h"
#include "ArmSmmu4KStreams.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {uint32_t handle,active,mutated;} XiguaAppsSmmuWifi;
typedef struct {uint32_t handle,slot,bank,asid;} XiguaAppsSmmuResource;
typedef struct {
    uint32_t requested,wifi_settled,wifi_active,poisoned,count,checked_ap,checked_uc;
    int error;
    XiguaAppsSmmuResource ap,uc;
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
    uint32_t wifi_unselected_attested;
#endif
} XiguaAppsSmmuStatus;
/* Worker context only. One real shared mutex covers the existing WiFi SMMU
 * transaction and new reservations. No new-client SMMU programming API is
 * exposed. Reservations do not establish master quiescence or DMA readiness. */
int xigua_apps_smmu_expect_wifi(void);
int xigua_apps_smmu_wifi_begin(XiguaAppsSmmuWifi *);
int xigua_apps_smmu_wifi_reserve(XiguaAppsSmmuWifi *,unsigned slot,unsigned bank,unsigned asid,unsigned sid);
int xigua_apps_smmu_wifi_will_write(XiguaAppsSmmuWifi *);
int xigua_apps_smmu_wifi_finish(XiguaAppsSmmuWifi *,unsigned success);
int xigua_apps_smmu_reserve_ipa(XiguaAppsSmmuStatus *);
/* Fresh worker-only verification. role0=AP/SID4a0, role1=UC/SID4a2.
 * No allocation, release or programming; handles remain owned until reset. */
int xigua_apps_smmu_check_ipa(unsigned role,uint32_t handle,XiguaAppsSmmuResource *);
int xigua_apps_smmu_check_ipa_pair(const uint32_t handles[2],XiguaAppsSmmuResource results[2]);
int xigua_apps_smmu_check_ipa_runtime_pair(const uint32_t handles[2],XiguaAppsSmmuResource results[2]);
typedef struct {
    XiguaAppsSmmuResource resource;
    uint32_t sid,scr0,id0,id1,id2,reads,observed;
    uint32_t unmatched_fault,matching_routes,bank_routes,bank_enabled;
    int error;
} XiguaAppsSmmuFaultObservation;
/* Observe both actual AP/UC reserved handles under one real mutex hold.
 * Read-only momentary routing facts; returned data grants no programming,
 * stop/drain or DMA permission after this function releases the mutex.
 * Input leases and two output records must be disjoint and remain alive. */
int xigua_apps_smmu_observe_ipa_faults(const XiguaAppsSmmuStatus *,XiguaAppsSmmuFaultObservation [2]);
typedef int (*XiguaAppsSmmuContextGuard)(void *,unsigned role,const XiguaAppsSmmuResource *,unsigned disabling);
typedef struct {
    XiguaAppsSmmuResource resource;
    ArmSmmu4KProgramResult hardware;
    uint32_t state,actlr_before,actlr_after,mutation_attempted;
    int error,program_status;
} XiguaAppsSmmuContextResult;
/* Actual isolated bank transaction. The guard is a trusted board callback,
 * invoked UNDER the real controller lock; it must verify current IRQ/platform
 * and actual table ownership/cache/audit, and must not reenter broker APIs.
 * The bank must remain unreachable by any stream; no SMR/S2CR write exists.
 * Result/inputs/table metadata are disjoint and retained until platform reset.
 * Disable preserves the owned image and retires the lease without recycling. */
int xigua_apps_smmu_program_ipa(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *,
    XiguaAppsSmmuContextGuard,void *,XiguaAppsSmmuContextResult *);
int xigua_apps_smmu_disable_ipa(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *,
    XiguaAppsSmmuContextGuard,void *,XiguaAppsSmmuContextResult *);
typedef struct {
    XiguaAppsSmmuResource resource;
    ArmSmmu4KStreamResult hardware;
    uint32_t state,mutation_attempted,preparation_writes;
    int error,stream_status;
} XiguaAppsSmmuStreamResult;
/* Trusted guard executes under the controller mutex and must not reenter it.
 * It establishes fresh actual initial-master stop, IRQ and table ownership;
 * success must not be synthesized from a cached snapshot or caller boolean.
 * Only the exact leased SMR/S2CR is writable. Fault leaves the SID blocked;
 * the caller must establish stop/drain before later context disable/free. */
int xigua_apps_smmu_stream_ipa(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *,
    XiguaAppsSmmuContextGuard,void *,ArmSmmu4KStreamState *,XiguaAppsSmmuStreamResult *,unsigned faulting);
#ifdef __cplusplus
}
struct XiguaAppsSmmuWifiScope {
    XiguaAppsSmmuWifi state={};int error;
    XiguaAppsSmmuWifiScope():error(xigua_apps_smmu_wifi_begin(&state)){}
    XiguaAppsSmmuWifiScope(const XiguaAppsSmmuWifiScope &)=delete;
    XiguaAppsSmmuWifiScope &operator=(const XiguaAppsSmmuWifiScope &)=delete;
    ~XiguaAppsSmmuWifiScope(){if(state.active)(void)xigua_apps_smmu_wifi_finish(&state,0);}
    int reserve(unsigned slot,unsigned bank,unsigned asid,unsigned sid){return xigua_apps_smmu_wifi_reserve(&state,slot,bank,asid,sid);}
    int willWrite(){return xigua_apps_smmu_wifi_will_write(&state);}
    int finish(){return xigua_apps_smmu_wifi_finish(&state,1);}
};
#endif
#endif
