/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_SMMU_READ_H
#define QCOM_SMMU_READ_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {QcomSmmuReadMax=128,QcomSmmuReadTargets=2};
enum {QcomSmmuReadFullComplete=1,QcomSmmuReadOperationalComplete=2};
enum {QcomSmmuReadOk=0,QcomSmmuReadArgument=-1,QcomSmmuReadUnsupported=-2,QcomSmmuReadIoError=-3,QcomSmmuReadChanged=-4};
typedef struct {
    void *context;size_t bytes;
    int (*read32)(void *,uint32_t,uint32_t *);
    int (*read64)(void *,uint32_t,uint64_t *);
} QcomSmmuReadIo;
typedef struct {uint32_t cbar,cba2r,sctlr,fsr,routes;} QcomSmmuReadBank;
typedef struct {
    uint32_t sid,matches,slot,smr,s2cr,bank,type,mask,bank_routes;
    uint64_t ttbr0,ttbr1;
    uint32_t tcr,tcr2,mair0,mair1;
} QcomSmmuReadRoute;
typedef struct {
    uint32_t scr0,id0,id1,id2,global_fault,slots,banks,stage2_banks,page_shift,global_pages,exids;
    uint32_t valid_slots,invalid_slots,unrouted_disabled_hints,reads,complete,failed_offset,failed_width;
    int io_error;
    uint32_t smrs[QcomSmmuReadMax],s2crs[QcomSmmuReadMax];
    QcomSmmuReadBank contexts[QcomSmmuReadMax];
    QcomSmmuReadRoute targets[QcomSmmuReadTargets];
} QcomSmmuReadResult;
/* Standard SMS SMMUv2 snapshot, legacy/EXIDS, through actual guarded reads.
 * No writes, table dereference, allocation, fault clear or ownership claim.
 * Double observations detect changes, not change-and-restore or an unowned
 * writer. Hints never establish a bank/ASID/stream lease or DMA quiescence.
 * Caller supplies powered readonly registers and disjoint immutable I/O/SIDs. */
int qcom_smmu_read_routes(const QcomSmmuReadIo *,const uint16_t sids[2],QcomSmmuReadResult *);
/* Operational read, not an allocation/free-bank survey: freshly double-read
 * every slot validity word and bank SCTLR; full route/context metadata for
 * live/routed or leased resources. Unused invalid-slot route words and
 * disabled/unrouted/unowned context metadata are omitted, never cached.
 * complete is OperationalComplete, never FullComplete. Omitted fields and
 * free-bank hints are zero, never allocation evidence.
 * The caller supplies all leased slot/bank masks under the real shared mutex. */
int qcom_smmu_read_active_routes(const QcomSmmuReadIo *,const uint16_t sids[2],
    const uint8_t owned_slots[QcomSmmuReadMax],const uint8_t owned_banks[QcomSmmuReadMax],QcomSmmuReadResult *);
#ifdef __cplusplus
}
#endif
#endif
