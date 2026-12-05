/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_SMMU_LEASE_H
#define QCOM_SMMU_LEASE_H
#include "QcomSmmuRead.h"
#ifdef __cplusplus
extern "C" {
#endif
enum {QcomSmmuLeaseMax=16,QcomSmmuLeaseOk=0,QcomSmmuLeaseArgument=-1,
      QcomSmmuLeaseLock=-2,QcomSmmuLeaseBusy=-3,QcomSmmuLeaseChanged=-4,
      QcomSmmuLeaseIoError=-5,QcomSmmuLeasePoisoned=-6};
enum {QcomSmmuLeaseReserved=1,QcomSmmuLeaseLegacyActive=2,
      QcomSmmuLeaseProgramming=3,QcomSmmuLeaseIsolatedActive=4,
      QcomSmmuLeaseFailed=5,QcomSmmuLeaseDisabling=6,QcomSmmuLeaseDormant=7,
      QcomSmmuLeaseStreamAttaching=8,QcomSmmuLeaseStreamActive=9,
      QcomSmmuLeaseStreamFaulting=10,QcomSmmuLeaseStreamFaulted=11};
/* Same defined context-fault bits as the pinned qcom v500 driver and
 * ArmSmmu4KProgram. Raw nonfault bits (observed0x400) are preserved, not
 * cleared or interpreted as a translation fault. */
#define QCOM_SMMU_CONTEXT_FAULT_MASK UINT32_C(0xc00001fe)
typedef struct {
    uint64_t ttbr0,ttbr1;
    uint32_t cbar,cba2r,sctlr,tcr,tcr2,mair0,mair1,actlr;
} QcomSmmuLeaseContext;
typedef struct {
    QcomSmmuReadIo registers;
    /* Must test the actual shared mutex's current thread owner. All APIs
     * require it, including legacy initialization and status transitions. */
    int (*locked)(void *);
} QcomSmmuLeaseIo;
typedef struct {
    uint32_t handle,client,sid,slot,bank,asid,state,prior_smr,prior_s2cr;
    QcomSmmuReadBank prior_bank;
    uint64_t ttbr0,ttbr1;
    uint32_t prior_actlr,mutation_attempted,route_mode;
    QcomSmmuLeaseContext isolated;
} QcomSmmuLease;
typedef struct {
    uintptr_t binding;
    uint32_t magic,next_handle,required,settled,running,poisoned,count;
    uint32_t id0,id1,id2,scr0;
    QcomSmmuLease leases[QcomSmmuLeaseMax];
    /* Serialized scratch, never an automatic4KiB object on a kernel stack. */
    QcomSmmuReadResult snapshot;
} QcomSmmuLeaseController;
/* Real shared software resource accounting. The OS adapter supplies one
 * controller instance and a real mutex used by every mutable HLOS client.
 * Existing firmware routes/enabled banks are observed and excluded. This
 * API has NO MMIO-write callbacks and does NOT grant programming readiness:
 * master quiescence, fault IRQs, platform/security and table ownership are
 * independent requirements. An unrouted M0 hint alone is not a lease.
 * client IDs1..7 and handles are private kernel integration identifiers.
 * All arguments/results must be disjoint; controller starts zeroed and lives
 * until platform reset. A reserved or failed-after-write lease is not reused. */
int qcom_smmu_lease_expect(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client);
int qcom_smmu_lease_legacy_begin(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client);
int qcom_smmu_lease_reserve_exact(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    unsigned client,uint16_t sid,unsigned slot,unsigned bank,unsigned asid,uint32_t *handle);
/* Adopts only the exact route and enabled AArch64 Stage1 bank just configured
 * by the serialized existing client. Does not qualify that client's DMA. */
int qcom_smmu_lease_legacy_finish(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    unsigned client,uint32_t handle,unsigned success,unsigned mutation_attempted);
/* New clients wait for every expected legacy initializer to settle. Chooses
 * actual free slots/banks and unused8-bit ASIDs under the shared mutex.
 * Returned leases remain RESERVED: no context/stream has been programmed. */
int qcom_smmu_lease_reserve(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    unsigned client,uint16_t sid,uint32_t *handle);
int qcom_smmu_lease_check(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    unsigned client,uint32_t handle,QcomSmmuLease *result);
/* Checks two distinct leases against one fresh double-read route snapshot
 * while holding the same real mutex. Each context and ASID check is retained.
 * No cache survives this call; failure publishes neither result and poisons
 * hardware uncertainty exactly as the single-lease check does. */
int qcom_smmu_lease_check_pair(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    const unsigned clients[2],const uint32_t handles[2],QcomSmmuLease results[2]);
/* Fresh operational check for two already active stream leases. Keeps all
 * route-alias, owned context/fault and ASID checks; omitted unused metadata
 * cannot influence these checks. Allocation/transition APIs still read the
 * full snapshot and may never infer free resources from this observation. */
int qcom_smmu_lease_check_active_pair(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,
    const unsigned clients[2],const uint32_t handles[2],QcomSmmuLease results[2]);
typedef struct {
    QcomSmmuLease lease;
    uint32_t observed,scr0,id0,id1,id2,reads;
    uint32_t unmatched_fault,matching_routes,bank_routes,bank_enabled;
} QcomSmmuLeaseFaultObservation;
/* Fresh, read-only observation under the real shared controller mutex: the
 * reserved stream has no matching SMR, CLIENTPD=0 and USFCFG=1, and its bank
 * remains disabled/unreferenced. This is a momentary architectural routing
 * fact, not proof of AP/uC stop, outstanding-transaction drain, IRQ/platform
 * setup, table ownership or programming permission. It expires when the
 * mutex is released or hardware changes; never persist it as authorization.
 * No global register, stream route, bank or fault status is changed. */
int qcom_smmu_lease_observe_default_fault(const QcomSmmuLeaseIo *,
    QcomSmmuLeaseController *,unsigned client,uint32_t handle,
    QcomSmmuLeaseFaultObservation *);
/* Accounting around an actual isolated-context transaction. Caller holds the
 * same real mutex across begin, each real write, hardware programming/TLBSYNC
 * and finish. Begin freshly verifies unmatched-fault streams, unused bank and
 * ASID; it does not establish IRQ/table/platform permission. mark_write MUST
 * precede every attempted register store, including a potentially failed one.
 * Finish compares actual native AArch64 stage1 hardware with the verified
 * programming readback, preserves ACTLR and requires no route to this bank.
 * No MMIO-write callback is exposed. Failed transactions quarantine all held
 * resources until reset; even a disabled/dormant lease is never recycled. */
int qcom_smmu_lease_isolated_begin(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,QcomSmmuLease *);
int qcom_smmu_lease_mark_write(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle);
int qcom_smmu_lease_isolated_finish(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,unsigned success,const QcomSmmuLeaseContext *verified_readback);
int qcom_smmu_lease_disable_begin(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,QcomSmmuLease *);
int qcom_smmu_lease_disable_finish(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,unsigned success);
/* Stream transactions keep the same live lock from admission through actual
 * writes/readback and commit. They grant no master/IRQ/table permission.
 * Attaching is one-shot from IsolatedActive; faulting is from StreamActive.
 * Faulted routes remain exact owned SID matches and are never recycled.
 * A faulted stream may then disable its owned context. Any uncertain result
 * poisons the registry and retains every resource until platform reset. */
int qcom_smmu_lease_stream_begin(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,unsigned faulting,QcomSmmuLease *);
int qcom_smmu_lease_stream_finish(const QcomSmmuLeaseIo *,QcomSmmuLeaseController *,unsigned client,uint32_t handle,unsigned success,unsigned faulting);
#ifdef __cplusplus
}
#endif
#endif
