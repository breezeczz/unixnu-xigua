// SPDX-License-Identifier: BSD-2-Clause-Patent
// Explicit-call, read-only XNU8796 adapter over qualified xigua ShengUfs code.
#if !defined(XIGUA_FULL_INLINE_FUA) || XIGUA_FULL_INLINE_FUA != 1 ||     !defined(XIGUA_HFS_EXPLICIT_INIT) || XIGUA_HFS_EXPLICIT_INIT != 1
#error "ABI2 requires explicit opt-in candidate and explicit initialization"
#endif
#if defined(NATIVE_UFS_CAPTURE_LOG_ONLY) && NATIVE_UFS_CAPTURE_LOG_ONLY
#error "Root ABI2 cannot admit diagnostic tail-log writes"
#endif
#define XIGUA_UFS_BOUND_WRITE_GATE 1
#define XIGUA_UFS_PERSISTENCE_GATE 1
#define XIGUA_PANIC_STORAGE 0
#define NATIVE_UFS_MEDIA_READ_ONLY 1
#define NATIVE_UFS_PRESERVE_SMMU 1
#define NATIVE_UFS_BOARD_COMPATIBLE "oneplus,xigua"

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <vm/pmap.h>
#include <vm/memory_types.h>
#include <arm/memory_types.h>
extern "C" ppnum_t pmap_find_phys(pmap_t,addr64_t);
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <sys/errno.h>
#include <sys/random.h>
#include "XiguaUfs27RomWritePolicy.h"
#include "XiguaUfs27RomIdentity.h"
#include "XiguaUfs27RomRead.h"
extern "C" uint32_t system_inshutdown;
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include "XiguaUfsTransport.h" // frozen internal readonly status/GPT types
#include "XiguaUfs27.h"
#include "XiguaHfsUfsV3.h"
#include <libkern/crypto/sha2.h>
#define xhfs_guarded_write xhfs3_guarded_write
#include "HfsTransfer.h"
#include "TransportPolicy.h"
#include "GccUfs.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "FirmwareSmmu.h"
#include "ReadOnlyCommands.h"
#include "PanicLogPolicy.h"
#include "XiguaRecovery.h"
#include "XiguaPanicStorage.h"
extern "C" int xigua_panic_try_mutex(void *);

// A log-only candidate defines the same strong symbol; linking both fails.
extern "C" const uint32_t xigua_ufs_8796_single_owner_guard = 0x524f4f54;

static_assert(sizeof(xigua_ufs_capacity) == 24, "capacity C ABI");
static_assert(sizeof(xigua_ufs_gpt_partition) == 208, "GPT C ABI");
static_assert(sizeof(xigua_ufs_health) == 248, "health C ABI");

namespace {
static UfsRootDiagnostics gRootDiagnostic;
static bool gRootDiagnosticEnabled;
#include "board_compatible.inc"
#include "read32.inc"
#include "write32.inc"
#include "RootTransportLayout.h"

// Raw retained pointers deliberately have no module constructors/destructors.
// This builtin adapter is not unloadable; mappings/DMA live until system reset.
struct UfsHost {
    IOMemoryMap *hcMap, *smmuMap;
    uintptr_t hc;
    IOBufferMemoryDescriptor *dma;
    uint8_t *virt;
    uint64_t phys;
    IOLock *lock;
    bool ready, poisoned;
    uintptr_t smmu, cb;
};
static UfsHost gHost = {};
static bool gHostNonCached;
static uint64_t gHostAllocationBytes;
static unsigned gHostVerifiedPages,gHostCacheMask;
static uint32_t gState = XIGUA_UFS_COLD;
static IOLock *gApiLock;
static IOMemoryMap *gGccMap, *gMemMap;
static bool gQueueAdopted;
static uint64_t gCapacityBlocks;
static const char *gReason = "not initialized";
static xhfs_window gRootWindow = {};
static xhfs_fua_receipts gFuaReceipts = {};
[[maybe_unused]] static uint32_t gAuthorizationState = XIGUA_HFS_V2_UNBOUND;
[[maybe_unused]] static xigua_hfs_v2_binding gBinding = {};
[[maybe_unused]] static uint32_t gPrepareTaken;
[[maybe_unused]] static bool gInlineFuaVerified;
[[maybe_unused]] static unsigned gWriteScope; // 0 none, 1 internal qualification only, 2 root prefix only
static xhfs_fua_receipts gQualificationReceipts = {};
[[maybe_unused]] static uint64_t gQualificationFirst;
[[maybe_unused]] static uint8_t gQualificationNonce[32];
[[maybe_unused]] static xigua_hfs_v3_root_proof gFullProof = {};
[[maybe_unused]] static uint32_t gPanicArmed,gPanicTaken;
[[maybe_unused]] static bool gPanicMode;
[[maybe_unused]] static bool gFuaWireEmulating,gFlushPending,gPersistenceEmulation;
static uint64_t persist_report[12];
[[maybe_unused]] static xhfs_fua_receipts gPanicReceipts = {};
[[maybe_unused]] static PanicLogEnvelope gPanicEnvelope;
static uint64_t panicCounter() {
    uint64_t value; __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(value)); return value;
}
#include "XiguaUfs27RomWriteGate.inc"
static bool hostAuthorizedFlush(uint8_t lun,const uint8_t*cdb,unsigned length,unsigned direction,uint32_t bytes){
    if(romWriteState()!=kRomWritable || !x27_ufs_rom_ready())return false;
    if(!gFlushPending||!gQueueAdopted||!gHost.ready||gHost.poisoned||lun||!cdb||length!=10||direction||bytes||cdb[0]!=0x35)return false;
    for(unsigned i=1;i<10;i++)if(cdb[i])return false; // IMMED stays clear.
    return true;
}

static uintptr_t mapPhys(uint64_t physical, uint64_t bytes, IOMemoryMap *&keep) {
    IODeviceMemory *memory = IODeviceMemory::withRange(physical, bytes);
    if (!memory) return 0;
    keep = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    return keep ? uintptr_t(keep->getVirtualAddress()) : 0;
}

#include "record_transport.inc"
#include "cache_civac.inc"
#include "cache_invalidate.inc"
#include "host_write.inc"
#include "RootQueue.h"
#include "XiguaUfs27ModemReadGate.h"
static x27_modem_read_receipt gModemReadReceipt;
#include "RootCommands.h"
#include "UfsStableFlush.inc"
#include "ExpectedHfsBinding.h"
[[maybe_unused]] static XiguaHfsBindingScratch gBindingScratch;

static uint32_t state() { return __atomic_load_n(&gState, __ATOMIC_ACQUIRE); }
static void publish(uint32_t value) { __atomic_store_n(&gState, value, __ATOMIC_RELEASE); }
static int32_t translate(IOReturn value) {
    if (gHost.poisoned) {
        gHost.ready = false; gReason = "DMA/controller quarantined";
        xhfs_poison(&gRootWindow); gRootWindow.writes_enabled = false;
        gFuaReceipts.failed = true; gQualificationReceipts.failed = true; gWriteScope=0;
        gAuthorizationState = XIGUA_HFS_V2_AUTHORIZATION_POISONED;
        publish(XIGUA_UFS_QUARANTINED); return XIGUA_UFS_E_QUARANTINED;
    }
    switch (value) {
        case kIOReturnSuccess: return XIGUA_UFS_OK;
        case kIOReturnBadArgument: return XIGUA_UFS_E_ARGUMENT;
        case kIOReturnTimeout: return XIGUA_UFS_E_TIMEOUT;
        case kIOReturnBusy: return XIGUA_UFS_E_BUSY;
        case kIOReturnNotWritable: return XIGUA_UFS_E_READ_ONLY;
        case kIOReturnNoMemory: return XIGUA_UFS_E_MEMORY;
        case kIOReturnNotReady: return XIGUA_UFS_E_NOT_READY;
        default: return XIGUA_UFS_E_IO;
    }
}
static int32_t requireReady() {
    return state() == XIGUA_UFS_READY ? XIGUA_UFS_OK :
           state() == XIGUA_UFS_QUARANTINED ? XIGUA_UFS_E_QUARANTINED : XIGUA_UFS_E_NOT_READY;
}

static bool preserveFirmwareSmmu(const char **why) {
    gHost.smmu = mapPhys(0x15000000ULL, 0xd0000, gHost.smmuMap);
    if (!gHost.smmu) { *why = "SMMU map"; return false; }
    UfsFirmwareMapping mapping = inspectUfsFirmwareMapping(0x60, gHost.phys, kDmaBytes,
        [](unsigned offset) { return read32(gHost.smmu, offset); });
    if (mapping.error) { *why = mapping.error; return false; }
    gHost.cb = gHost.smmu + (mapping.pages + mapping.bank) * 4096;
    gRootDiagnostic.smmuSlot = mapping.slot;
    gRootDiagnostic.smmuId1 = read32(gHost.smmu, 0x24);
    gRootDiagnostic.smmuId2 = read32(gHost.smmu, 0x28);
    gRootDiagnostic.smr = mapping.smr; gRootDiagnostic.s2cr = mapping.s2cr;
    gRootDiagnostic.cbar = mapping.cbar; gRootDiagnostic.cba2r = mapping.cba2r;
    gRootDiagnostic.sctlr = mapping.sctlr;
    return true;
}

static bool bringUp(const char **why, bool &queueTouched) {
    gRootDiagnostic.stage = "firmware clocks";
    uintptr_t gcc = mapPhys(GCC_BASE + 0x77000, 0x1000, gGccMap);
    uintptr_t mem = mapPhys(GCC_BASE + 0x9e000, 0x1000, gMemMap);
    if (!gcc || !mem) { *why = "GCC map"; return false; }
    if (!xiguaUfsFirmwareClocks(read32(gcc, 4), read32(mem, 0),
        read32(gcc, 0x18), read32(gcc, 0x24), read32(gcc, 0x68))) {
        *why = "firmware UFS clocks/power not ready"; return false;
    }
    gRootDiagnostic.stage = "controller map";
    gHost.hc = mapPhys(UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
    if (!gHost.hc) { *why = "controller map"; return false; }
    gRootDiagnosticEnabled = true;
    gRootDiagnostic.cap = read32(gHost.hc, 0);
    gRootDiagnostic.version = read32(gHost.hc, 8);
    gRootDiagnostic.hcs = read32(gHost.hc, 0x30);
    gRootDiagnostic.hce = read32(gHost.hc, 0x34);
    gRootDiagnostic.stage = "DMA allocation";
    // Fresh, exclusively owned full CPU pages; never retype an existingalias.
    const uint64_t allocation=(kDmaBytes+PAGE_SIZE-1)&~uint64_t(PAGE_SIZE-1);
    const uint64_t limit=UINT64_C(1)<<((gRootDiagnostic.cap&0x01000000)?36:32);
    IOByteCount contiguous=0;
    // The SM8550 UFS master is IO-coherent (dma-coherent, apps_smmu stream
    // 0x60). Its snooped reads of a Normal-NC buffer can return a stale cached
    // line instead of the bytes the CPU stored through the NC alias; on the
    // ROM this wrote the previous payload's line into APFS metadata at the
    // same offset. Allocate only the cacheable buffer and keep the explicit
    // clean/invalidate path around every command (attempt 0 was WCOMB).
    for(unsigned attempt=1;attempt<2&&!gHost.dma;attempt++){
        IOOptionBits options=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryHostPhysicallyContiguous)|IOOptionBits(kIOMemoryMapperNone);
        if(!attempt)options|=kIOMapWriteCombineCache;
        auto candidate=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,allocation,limit-1);
        if(!candidate)continue;
        if(candidate->prepare(kIODirectionInOut)!=kIOReturnSuccess){candidate->release();continue;}
        uint64_t pa=candidate->getPhysicalSegment(0,&contiguous,kIOMemoryMapperNone);
        uintptr_t va=(uintptr_t)candidate->getBytesNoCopy();unsigned pages=0,attributes=0;
        bool valid=pa&&va&&va<=UINTPTR_MAX-allocation&&!(pa&(PAGE_SIZE-1))&&!(va&(PAGE_SIZE-1))&&contiguous>=allocation&&pa<limit&&allocation<=limit-pa;
        for(uint64_t offset=0;valid&&offset<allocation;offset+=PAGE_SIZE){
            ppnum_t page=pmap_find_phys(kernel_pmap,va+offset);if(!page){valid=false;break;}unsigned cache=pmap_cache_attributes(page)&VM_WIMG_MASK;
            if(((uint64_t)page<<PAGE_SHIFT)!=pa+offset||cache!=unsigned(attempt?VM_WIMG_DEFAULT:VM_WIMG_WCOMB))valid=false;
            else{pages++;attributes|=1u<<cache;}
        }
        if(!valid){(void)candidate->complete(kIODirectionInOut);candidate->release();continue;}
        gHost.dma=candidate;gHost.virt=(uint8_t*)va;gHost.phys=pa;
        gHostNonCached=!attempt;gHostAllocationBytes=allocation;gHostVerifiedPages=pages;gHostCacheMask=attributes;
    }
    gHost.lock=IOLockAlloc();
    if(!gHost.dma||!gHost.lock){*why="verified DMA buffer/lock allocation";return false;}
    gRootDiagnostic.dma=gHost.phys;gRootDiagnostic.contiguous=contiguous;
    bzero(gHost.virt, kDmaBytes); cacheCivac(gHost.virt, kDmaBytes);
    gRootDiagnostic.stage = "SMMU and request list";
    // A conservative latch: any failure once queue admission begins requires
    // reset, even when that failure occurred before the first register write.
    queueTouched = true;
    if (!hostStopQueue(why) || !preserveFirmwareSmmu(why) || !hostStartQueue(why)) return false;
    gQueueAdopted = true;
    gRootDiagnostic.stage = "NOP OUT";
    if (hostNop() != kIOReturnSuccess) { *why = "NOP OUT"; return false; }
    uint32_t power = 0;
    gRootDiagnostic.stage = "power mode query";
    if (hostQueryRead(3, 2, &power) != kIOReturnSuccess) { *why = "power mode query"; return false; }
    gRootDiagnostic.power = power;
    if ((power & 0xff) != 0x11) {
        gRootDiagnostic.stage = "device ACTIVE request";
        uint8_t active[6] = {0x1b, 0, 0, 0, 0x10, 0}; uint32_t scsi;
        if (hostScsi(0xd0, active, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
            *why = "device ACTIVE request"; return false;
        }
        IOSleep(50);
    }
    gRootDiagnostic.stage = "LUN ready";
    for (unsigned attempt = 0; attempt < 20; ++attempt) {
        uint8_t ready[6] = {}; uint32_t scsi;
        if (hostScsi(0, ready, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
            gHost.ready=true;return true;
        }
        if (gHost.poisoned) break;
        IOSleep(10);
    }
    *why = "LUN 0 not ready"; return false;
}
}


static int32_t initializeReadOnly(uint32_t abi) {
    if (abi != XIGUA_HFS_UFS_V3_ABI) return XIGUA_UFS_E_ARGUMENT;
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xigua-ufs-readonly", &enabled, sizeof(enabled)) || enabled != 1)
        return XIGUA_UFS_E_DISABLED;
    if (!selectedBoardCompatible()) return XIGUA_UFS_E_BOARD;
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency != 19200000) return XIGUA_UFS_E_UNSUPPORTED;
    uint32_t expected = XIGUA_UFS_COLD;
    if (!__atomic_compare_exchange_n(&gState, &expected, XIGUA_UFS_INITIALIZING, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == XIGUA_UFS_READY ? XIGUA_UFS_OK :
               expected == XIGUA_UFS_INITIALIZING ? XIGUA_UFS_E_BUSY : XIGUA_UFS_E_ALREADY_ATTEMPTED;
    gApiLock = IOLockAlloc();
    if (!gApiLock) { gReason = "API mutex allocation"; publish(XIGUA_UFS_FAILED); return XIGUA_UFS_E_MEMORY; }
    IOLockLock(gApiLock);
    const char *why = "initialization failed"; bool touched = false;
    bool ok = bringUp(&why, touched);
    if (ok) {
        gRootDiagnostic.stage = "READ CAPACITY(10)";
        uint8_t capacity[10] = {0x25}; uint32_t scsi;
        IOReturn kr = hostScsi(0, capacity, 10, true, 8, 1000000, &scsi);
        uint32_t last = kr == kIOReturnSuccess ? loadBe32(gHost.virt + kDataOffset) : 0;
        uint32_t block_bytes = kr == kIOReturnSuccess ? loadBe32(gHost.virt + kDataOffset + 4) : 0;
        ok = kr == kIOReturnSuccess && last && last != UINT32_MAX && block_bytes == 4096;
        if (ok) gCapacityBlocks = uint64_t(last) + 1;
        else why = "unsupported/failed LUN capacity";
    }
    if (!ok) {
        gReason = why; gHost.ready = false;
        if (touched || gHost.poisoned) gHost.poisoned = true;
        publish(gHost.poisoned ? XIGUA_UFS_QUARANTINED : XIGUA_UFS_FAILED);
        IOLockUnlock(gApiLock);
        return gHost.poisoned ? XIGUA_UFS_E_QUARANTINED : XIGUA_UFS_E_IO;
    }
    gReason = "ready; read only"; gRootDiagnostic.stage = "ready";
    publish(XIGUA_UFS_READY); IOLockUnlock(gApiLock); return XIGUA_UFS_OK;
}

namespace {
#include "XiguaUfsParallel.inc"
}

extern "C" int32_t xigua_hfs_ufs_v3_read4k(uint64_t lba, uint32_t count, void *dst, uint32_t bytes) {
    int32_t result = requireReady(); if (result) return result;
    xp_exclusive_lock(); result = requireReady();
    if (!result) {
        if (!xiguaUfsReadRange(gCapacityBlocks, lba, count, dst, bytes)) result = XIGUA_UFS_E_ARGUMENT;
        else { gRootDiagnostic.stage = "read4k"; result = translate(hostRead4k(0, lba, count, dst)); }
    }
    xp_exclusive_unlock(); return result;
}

#if 0 /* Legacy HFS binding, write qualification and panic-storage API are not part of initial iOS27 media admission. */
static_assert(sizeof(xigua_hfs_v2_binding) == 328, "binding ABI2");
static_assert(sizeof(xigua_hfs_v2_authorize) == 112, "authorization ABI2");
static_assert(sizeof(xigua_hfs_v2_health) == 256, "health ABI2");
static_assert(sizeof(xigua_hfs_v3_health)==256,"health ABI3");
static_assert(sizeof(xigua_hfs_v3_root_proof)==440,"root proof ABI3");

namespace {
static void bindingHash(const void *bytes, size_t length, uint8_t output[32]) {
    SHA256_CTX hash;
    SHA256_Init(&hash); SHA256_Update(&hash, bytes, length); SHA256_Final(output, &hash);
}
static int32_t verifyBindingLocked() {
    xigua_hfs_v2_binding proof = {};
    xhfs_window window = {};
    gRootDiagnostic.stage = "GPT/HFS binding";
    const char *why = xiguaVerifyHfsBinding(gCapacityBlocks,
        [](uint64_t lba, uint32_t blocks, void *destination) -> int32_t {
            return translate(hostRead4k(0, lba, blocks, destination));
        }, bindingHash, kExpectedBinding, &gBindingScratch, &proof, &window);
    if (why) {
        bzero(&gBinding, sizeof(gBinding));
        bzero(&gRootWindow, sizeof(gRootWindow));
        if (gHost.poisoned) {
            xhfs_poison(&gRootWindow);
            gAuthorizationState = XIGUA_HFS_V2_AUTHORIZATION_POISONED;
            return XIGUA_HFS_V2_E_QUARANTINED;
        }
        gReason = why; gAuthorizationState = XIGUA_HFS_V2_UNBOUND;
        return XIGUA_HFS_V2_E_BINDING;
    }
    gBinding = proof; gRootWindow = window;
    gAuthorizationState = XIGUA_HFS_V2_BOUND_READ_ONLY;
    gReason = "binding verified; writes disabled";
    gRootDiagnostic.stage = "binding verified";
    return XIGUA_HFS_V2_OK;
}

#include "UfsCleanWriteCache.h"
static UfsCleanWriteCache write_cache={};
static uint64_t largest_fua_verified=4096,large_fua_checks;
#include "UfsDmaCompare.h"
static bool write_owned(void*){const char*why=nullptr;return gHost.ready&&!gHost.poisoned&&hostOwnedQueueReady(&why)&&hostQueueStillIdle(&why);}
static void write_cache_prepare(){} // Regressed comparison cache is disabled.


// Called only by the shared portable receipt gate with API+command locks held.
// The core SCSI entry revalidates opcode/FUA/range/ledger BEFORE clearing the
// UCD or copying data into DMA. This callback never stages DMA itself.
static int admittedRootWrite(void *, const uint8_t *cdb, unsigned length,
                              const void *source, uint32_t bytes) {
    if (!gHost.ready || gHost.poisoned) return XIGUA_HFS_V2_E_QUARANTINED;
    uint32_t scsi;
    gRootDiagnostic.lba = xhfs_be32(cdb + 2);
    if(hostStableWrite(cdb,length,bytes,2000000,&scsi,source)!=kIOReturnSuccess)return 1;
    if(bytes>largest_fua_verified){
        uint8_t read_cdb[10];memcpy(read_cdb,cdb,10);read_cdb[0]=0x28;read_cdb[1]=0;
        // The frontend's private transaction bounce remains immutable here.
        // Poison the DMA destination first so an incomplete read cannot match.
        for(uint32_t i=0;i<bytes;i+=8){uint64_t word;__builtin_memcpy(&word,(const uint8_t*)source+i,8);*(volatile uint64_t*)(gHost.virt+kDataOffset+i)=~word;}
        if(hostScsiDir(0,read_cdb,10,2,bytes,1000000,&scsi)!=kIOReturnSuccess||!ufsDmaEqual(source,gHost.virt+kDataOffset,bytes))return 1;
        largest_fua_verified=bytes;large_fua_checks++;
    }
    return 0;
}
static void poisonWritePath(const char *why) {
    gHost.poisoned = true; gHost.ready = false;
    xhfs_poison(&gRootWindow); gRootWindow.writes_enabled = false;
    gFuaReceipts.failed = true; gQualificationReceipts.failed = true; gWriteScope=0;
    gAuthorizationState = XIGUA_HFS_V2_AUTHORIZATION_POISONED;
    gReason = why; publish(XIGUA_UFS_QUARANTINED);
}
}





extern "C" int32_t xigua_hfs_ufs_v3_write_root_fua(uint64_t lba, uint32_t blocks,
                                                  const void *source, uint32_t bytes) {
    if (!source || !blocks || blocks > XIGUA_HFS_V2_MAX_BLOCKS || bytes != blocks * 4096)
        return XIGUA_HFS_V2_E_ARGUMENT;
    int32_t status = requireReady(); if (status) return status;
    xp_exclusive_lock(); status = requireReady();
    if (!status) {
        uint8_t cdb[10];
        if (gAuthorizationState != XIGUA_HFS_V2_WRITE_AUTHORIZED ||
            !xhfs_build_write_cdb(&gRootWindow, cdb, lba, blocks)) status = XIGUA_HFS_V2_E_READ_ONLY;
        else {
            IOLockLock(gHost.lock);
            gRootDiagnostic.stage = "root WRITE10 FUA";
            // This is the unchanged portable policy/receipt implementation,
            // provided once by the shared HfsTransfer object at final linkage.
            int result=ufsCleanWrite(&gRootWindow,lba,blocks,source,&write_cache,
                &gFuaReceipts,admittedRootWrite,nullptr,write_owned,gHost.virt+kDataOffset);
            if (result == XHFS_OK) status = XIGUA_HFS_V2_OK;
            else if (result == XHFS_READ_ONLY) status = XIGUA_HFS_V2_E_READ_ONLY;
            else {
                poisonWritePath("FUA write/receipt failure");
                status = XIGUA_HFS_V2_E_QUARANTINED;
            }
            IOLockUnlock(gHost.lock);
        }
    }
    xp_exclusive_unlock(); return status;
}

extern "C" int32_t xigua_hfs_ufs_v3_fua_barrier(void) {
    int32_t status = requireReady(); if (status) return status;
    xp_exclusive_lock(); status = requireReady();
    if (!status) {
        if (gAuthorizationState != XIGUA_HFS_V2_WRITE_AUTHORIZED || !gRootWindow.writes_enabled)
            status = XIGUA_HFS_V2_E_READ_ONLY;
        else {
            IOLockLock(gHost.lock);
            const char *why = "FUA receipt mismatch";
            if (!xhfs_window_valid(&gRootWindow) || !xhfs_receipts_complete(&gFuaReceipts) ||
                !hostOwnedQueueReady(&why) || !hostQueueStillIdle(&why)) {
                poisonWritePath(why); status = XIGUA_HFS_V2_E_QUARANTINED;
            }
            IOLockUnlock(gHost.lock);
        }
    }
    xp_exclusive_unlock(); return status;
}

extern "C" int32_t xigua_hfs_ufs_v3_get_health(xigua_hfs_v3_health *out) {
    if (!out) return XIGUA_HFS_V2_E_ARGUMENT;
    bzero(out, sizeof(*out)); out->abi_version = 3; out->struct_bytes = sizeof(*out);
    out->state = state(); out->read_only = 1;
    out->inline_fua_verified = gInlineFuaVerified;
    if (out->state == XIGUA_UFS_COLD || out->state == XIGUA_UFS_INITIALIZING) return XIGUA_HFS_V2_OK;
    if (gApiLock) IOLockLock(gApiLock);
    out->state = state(); out->authorization_state = gAuthorizationState;
    out->dma_quarantined = gHost.poisoned; out->queue_adopted = gQueueAdopted;
    out->read_only = !gRootWindow.writes_enabled;
    out->fua_issued = gFuaReceipts.issued; out->fua_completed = gFuaReceipts.completed;
    out->fua_pending = gFuaReceipts.pending; out->fua_failed = gFuaReceipts.failed;
    out->last_ioreturn = gRootDiagnostic.result; out->ocs = gRootDiagnostic.ocs;
    out->scsi = gRootDiagnostic.scsi; out->protocol = gRootDiagnostic.protocol;
    out->sense = gRootDiagnostic.sense; out->command_count = gRootDiagnostic.command;
    out->doorbell = gRootDiagnostic.doorbell; out->interrupt_status = gRootDiagnostic.interrupt;
    out->last_lba = gRootDiagnostic.lba;
    snprintf(out->stage, sizeof(out->stage), "%s", gRootDiagnostic.stage);
    snprintf(out->reason, sizeof(out->reason), "%s", gReason);
    if (gApiLock) IOLockUnlock(gApiLock);
    return XIGUA_HFS_V2_OK;
}

namespace {
struct InlineFuaRecord {
    char magic[8];
    uint32_t version, header_bytes, status, block_bytes;
    uint64_t log_first_lba;
    uint8_t nonce[32], binding_id[32], image_sha256[32], pattern_sha256[32];
    uint8_t primary_gpt_sha256[32], backup_gpt_sha256[32];
    uint64_t completed_before_commit, counter_hz, started_ticks, finished_ticks;
    uint8_t reserved[3808], header_sha256[32];
};
static_assert(sizeof(InlineFuaRecord)==4096,"inline FUA record block");
static_assert(offsetof(InlineFuaRecord,nonce)==32,"inline FUA nonce offset");
static_assert(offsetof(InlineFuaRecord,header_sha256)==4064,"commit digest offset");
static InlineFuaRecord gQualificationRecord;
static uint8_t gQualificationPattern[4096],gQualificationReadback[4096];
static uint64_t physicalCounter() {
    uint64_t value;__asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(value));return value;
}
static bool requiredBootFlag(const char *name) {
    unsigned value=0;return PE_parse_boot_argn(name,&value,sizeof(value)) && value==1;
}
static bool readQualificationNonce() {
    DTEntry chosen=nullptr;const void *bytes=nullptr;unsigned length=0;
    if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)!=kSuccess ||
       SecureDTGetProperty(chosen,"xigua-inline-fua-nonce",&bytes,&length)!=kSuccess ||
       !bytes || length!=sizeof(gQualificationNonce)) return false;
    memcpy(gQualificationNonce,bytes,sizeof(gQualificationNonce));
    return xiguaNonzeroID(gQualificationNonce);
}
static bool qualificationWrite(uint64_t lba,const void *source) {
    uint8_t cdb[10]={0x2a,8,0,0,0,0,0,0,1,0};putBe32(cdb+2,uint32_t(lba));
    if(!source || gWriteScope!=1 || !qualificationCdb(0,cdb,10,1,4096) ||
       !xhfs_receipts_complete(&gQualificationReceipts) || gQualificationReceipts.issued==UINT64_MAX)
        return false;
    ++gQualificationReceipts.issued;gQualificationReceipts.pending=true;
    IOLockLock(gHost.lock);
    uint32_t scsi;
    IOReturn result=hostStableWrite(cdb,10,4096,2000000,&scsi,source);
    IOLockUnlock(gHost.lock);
    gQualificationReceipts.pending=false;
    if(result!=kIOReturnSuccess){gQualificationReceipts.failed=true;return false;}
    gQualificationReceipts.completed=gQualificationReceipts.issued;
    return true;
}
static bool qualificationReadback(uint64_t lba,const void *expected) {
    return hostRead4k(0,lba,1,gQualificationReadback)==kIOReturnSuccess &&
        !memcmp(gQualificationReadback,expected,4096);
}
static int32_t inlineQualificationLocked() {
    gQualificationFirst=XHFS_PARTITION_FIRST+XHFS_PARTITION_BLOCKS-XHFS_RESERVED_LOG_BLOCKS;
    gRootDiagnostic.stage="inline FUA nonce";
    if(hostRead4k(0,gQualificationFirst,1,gQualificationReadback)!=kIOReturnSuccess)
        return XIGUA_HFS_V2_E_IO;
    if(!memcmp(gQualificationReadback,"XU3FUA",6) &&
       !memcmp(gQualificationReadback+32,gQualificationNonce,32)) {
        gReason="inline FUA nonce already used";return XIGUA_HFS_V2_E_ALREADY_ATTEMPTED;
    }
    bzero(&gQualificationRecord,sizeof(gQualificationRecord));
    for(unsigned i=0;i<4096;++i)gQualificationPattern[i]=gQualificationNonce[i%32]^uint8_t(i/32);
    memcpy(gQualificationRecord.magic,"XU3FUAP",8);
    gQualificationRecord.version=1;gQualificationRecord.header_bytes=4096;
    gQualificationRecord.status=1;gQualificationRecord.block_bytes=4096;
    gQualificationRecord.log_first_lba=gQualificationFirst;
    memcpy(gQualificationRecord.nonce,gQualificationNonce,32);
    memcpy(gQualificationRecord.binding_id,gBinding.binding_id,32);
    memcpy(gQualificationRecord.image_sha256,gBinding.initial_image_sha256,32);
    memcpy(gQualificationRecord.primary_gpt_sha256,gBinding.primary_gpt_sha256,32);
    memcpy(gQualificationRecord.backup_gpt_sha256,gBinding.backup_gpt_sha256,32);
    bindingHash(gQualificationPattern,4096,gQualificationRecord.pattern_sha256);
    gQualificationRecord.counter_hz=19200000;gQualificationRecord.started_ticks=physicalCounter();
    gWriteScope=1;
    gRootDiagnostic.stage="inline FUA pending record";
    if(!qualificationWrite(gQualificationFirst,&gQualificationRecord) ||
       !qualificationReadback(gQualificationFirst,&gQualificationRecord)) return XIGUA_HFS_V2_E_IO;
    gRootDiagnostic.stage="inline FUA pattern";
    if(!qualificationWrite(gQualificationFirst+1,gQualificationPattern) ||
       !qualificationReadback(gQualificationFirst+1,gQualificationPattern)) return XIGUA_HFS_V2_E_IO;
    if(!xhfs_receipts_complete(&gQualificationReceipts) || gQualificationReceipts.completed!=2)
        return XIGUA_HFS_V2_E_IO;
    gQualificationRecord.status=0;gQualificationRecord.completed_before_commit=2;
    gQualificationRecord.finished_ticks=physicalCounter();
    memcpy(gQualificationRecord.magic,"XU3FUAC",8);
    bindingHash(&gQualificationRecord,offsetof(InlineFuaRecord,header_sha256),gQualificationRecord.header_sha256);
    gRootDiagnostic.stage="inline FUA committed record";
    if(!qualificationWrite(gQualificationFirst,&gQualificationRecord) ||
       !qualificationReadback(gQualificationFirst,&gQualificationRecord) ||
       !xhfs_receipts_complete(&gQualificationReceipts) || gQualificationReceipts.completed!=3)
        return XIGUA_HFS_V2_E_IO;
    // Log capability is relinquished before any root capability is considered.
    gWriteScope=0;
    return XIGUA_HFS_V2_OK;
}
}

extern "C" int32_t xigua_hfs_ufs_v3_prepare_root(uint32_t abi,xigua_hfs_v3_root_proof *out) {
    if(!out || abi!=3)return XIGUA_HFS_V2_E_ARGUMENT;
    bzero(out,sizeof(*out));
    if(!requiredBootFlag("xigua-full-boot") || !requiredBootFlag("xigua-hfs-inline-fua") ||
       !requiredBootFlag("xigua-hfs-root-write"))return XIGUA_HFS_V2_E_DISABLED;
    if(!readQualificationNonce())return XIGUA_HFS_V2_E_ARGUMENT;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&gPrepareTaken,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        return XIGUA_HFS_V2_E_ALREADY_ATTEMPTED;
    int32_t result=initializeReadOnly(3);if(result)return result;
    IOLockLock(gApiLock);
    result=requireReady();
    if(!result)result=verifyBindingLocked();
    if(!result)result=inlineQualificationLocked();
    if(!result)result=verifyBindingLocked(); // Real GPT/HFS re-read after the bounded writes.
    if(!result && (gHost.poisoned || !xhfs_receipts_complete(&gQualificationReceipts) ||
                   gQualificationReceipts.completed!=3 || gFuaReceipts.issued || gFuaReceipts.failed))
        result=XIGUA_HFS_V2_E_QUARANTINED;
    if(result) {
        const char *reason=gReason;
        if(result!=XIGUA_HFS_V2_E_ALREADY_ATTEMPTED)reason="inline FUA or binding verification failed";
        poisonWritePath(reason);IOLockUnlock(gApiLock);return result;
    }
    gInlineFuaVerified=true;
    gRootWindow.writes_enabled=true;gAuthorizationState=XIGUA_HFS_V2_WRITE_AUTHORIZED;gWriteScope=2;
    gReason="actual inline FUA passed; root authorized";gRootDiagnostic.stage="root authorized";
    gFullProof.abi_version=3;gFullProof.struct_bytes=sizeof(gFullProof);
    gFullProof.inline_fua_verified=1;gFullProof.root_writes_enabled=1;
    gFullProof.log_first_lba=gQualificationFirst;gFullProof.pattern_lba=gQualificationFirst+1;
    gFullProof.qualification_issued=gQualificationReceipts.issued;
    gFullProof.qualification_completed=gQualificationReceipts.completed;
    memcpy(gFullProof.qualification_nonce,gQualificationNonce,32);
    bindingHash(&gQualificationRecord,sizeof(gQualificationRecord),gFullProof.qualification_record_sha256);
    gFullProof.binding=gBinding;*out=gFullProof;
    __atomic_store_n(&gPanicArmed,1,__ATOMIC_RELEASE);
    write_cache_prepare();
    IOLockUnlock(gApiLock);return XIGUA_HFS_V2_OK;
}

namespace {
static bool panicBindingAuthorized() {
    return __atomic_load_n(&gPanicArmed,__ATOMIC_ACQUIRE)==1 && state()==XIGUA_UFS_READY &&
        gInlineFuaVerified && gQueueAdopted && gHost.ready && !gHost.poisoned &&
        gHost.hc && gHost.virt && gHost.phys && gHost.lock && gApiLock &&
        gAuthorizationState==XIGUA_HFS_V2_WRITE_AUTHORIZED && xhfs_window_valid(&gRootWindow) &&
        gRootWindow.writes_enabled && gCapacityBlocks==XHFS_DEVICE_BLOCKS &&
        gBinding.abi_version==2 && gBinding.struct_bytes==sizeof(gBinding) &&
        gBinding.proof_flags==kXiguaHfsAllProof && gBinding.block_bytes==4096 &&
        gBinding.device_blocks==XHFS_DEVICE_BLOCKS && gBinding.partition_first==XHFS_PARTITION_FIRST &&
        gBinding.partition_blocks==XHFS_PARTITION_BLOCKS && gBinding.root_blocks==XHFS_ROOT_BLOCKS &&
        gBinding.volume_id==XHFS_VOLUME_ID && xhfs_exact_name(gBinding.name_utf16le,72) &&
        !memcmp(gBinding.binding_id,kExpectedBinding.binding_id,32) &&
        !memcmp(gBinding.primary_gpt_sha256,kExpectedBinding.primary_gpt_sha256,32) &&
        !memcmp(gBinding.backup_gpt_sha256,kExpectedBinding.backup_gpt_sha256,32) &&
        gQualificationFirst==kPanicLogFirst && xhfs_receipts_complete(&gQualificationReceipts) &&
        gQualificationReceipts.completed==3 && xhfs_receipts_complete(&gFuaReceipts) &&
        gFullProof.abi_version==3 && gFullProof.struct_bytes==sizeof(gFullProof) &&
        gFullProof.inline_fua_verified==1 && gFullProof.root_writes_enabled==1 &&
        gFullProof.log_first_lba==kPanicLogFirst && gFullProof.pattern_lba==kPanicLogFirst+1 &&
        gFullProof.qualification_completed==3 && gFullProof.qualification_issued==3 &&
        xiguaNonzeroID(gQualificationNonce) &&
        !memcmp(gFullProof.qualification_nonce,gQualificationNonce,32) &&
        !memcmp(&gFullProof.binding,&gBinding,sizeof(gBinding));
}
}

extern "C" int xigua_hfs_ufs_v3_panic_record(const void *record,uint32_t bytes,uint32_t reason) {
    // Optional sink: NO initialization, allocation, filesystem, sleep, retry,
    // diagnostics printf, health API, mutex unlock, or queue takeover.
    // Acquired mutexes deliberately remain held until the mandatory reset.
    static_assert(sizeof(xigua_recovery_record)<=1536,"bounded panic payload");
    if(!record || bytes!=sizeof(xigua_recovery_record) || !reason || reason>5 ||
       __atomic_load_n(&gPanicArmed,__ATOMIC_ACQUIRE)!=1) return 1;
    const xigua_recovery_record *input=static_cast<const xigua_recovery_record *>(record);
    if(memcmp(input->magic,"XIGPAN1",8) || input->abi!=XIGUA_RECOVERY_RECORD_ABI ||
       input->bytes!=bytes || input->complete!=1 || input->reason!=reason ||
       input->text_bytes>XIGUA_RECOVERY_TEXT_BYTES) return 1;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&gPanicTaken,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 2;
    if(!xigua_panic_try_mutex(gApiLock)) return 2;
    if(!xigua_panic_try_mutex(gHost.lock)) return 2;
    if(!panicBindingAuthorized() || gWriteScope!=2) return 3;
    uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(frequency!=19200000)return 3;
    const char *why=nullptr;
    if(!hostOwnedQueueReady(&why) || !hostQueueStillIdle(&why) ||
       (read32(gHost.hc,0x30)&0x0f)!=0x0f || read32(gHost.smmu,0x48) ||
       (read32(gHost.cb,0x58)&0xc00001feu)) return 3;
    bzero(&gPanicEnvelope,sizeof(gPanicEnvelope));
    memcpy(gPanicEnvelope.magic,"XU3PAN1",8);
    gPanicEnvelope.version=1;gPanicEnvelope.header_bytes=offsetof(PanicLogEnvelope,payload);
    gPanicEnvelope.reason=reason;gPanicEnvelope.payload_bytes=bytes;
    gPanicEnvelope.record_lba=kPanicRecordLba;
    memcpy(gPanicEnvelope.nonce,gQualificationNonce,32);
    memcpy(gPanicEnvelope.binding_id,gBinding.binding_id,32);
    memcpy(gPanicEnvelope.initial_image_sha256,gBinding.initial_image_sha256,32);
    memcpy(gPanicEnvelope.qualification_record_sha256,gFullProof.qualification_record_sha256,32);
    gPanicEnvelope.counter=panicCounter();gPanicEnvelope.root_first=XHFS_PARTITION_FIRST;
    gPanicEnvelope.root_blocks=XHFS_ROOT_BLOCKS;gPanicEnvelope.partition_blocks=XHFS_PARTITION_BLOCKS;
    memcpy(gPanicEnvelope.payload,record,bytes);
    gPanicEnvelope.crc32=panicRecordCrc32(&gPanicEnvelope,offsetof(PanicLogEnvelope,crc32));
    gPanicReceipts.issued=1;gPanicReceipts.pending=true;
    gPanicMode=true;gWriteScope=3;
    uint8_t cdb[10]={0x2a,8,0,0,0,0,0,0,1,0};putBe32(cdb+2,uint32_t(kPanicRecordLba));
    uint32_t scsi=0xffff;
    IOReturn result=hostStableWrite(cdb,10,4096,50000,&scsi,&gPanicEnvelope);
    gPanicReceipts.pending=false;
    if(result!=kIOReturnSuccess || scsi){gPanicReceipts.failed=true;return 4;}
    gPanicReceipts.completed=1;return 0;
}

// Normal-context, read-only pre-reset diagnostics. This is deliberately NOT
// called from the panic sink and does not change any panic admission guard.
extern "C" int xigua_hfs_ufs_v3_panic_status(xigua_panic_storage_status *out,uint32_t bytes) {
    static_assert(sizeof(xigua_panic_storage_status)==184,"panic status ABI1");
    if(!out || bytes!=sizeof(*out))return XIGUA_HFS_V2_E_ARGUMENT;
    bzero(out,sizeof(*out));out->abi_version=1;out->struct_bytes=sizeof(*out);
    out->armed=__atomic_load_n(&gPanicArmed,__ATOMIC_ACQUIRE);
    out->taken=__atomic_load_n(&gPanicTaken,__ATOMIC_ACQUIRE);
    out->driver_state=state();
    __asm__ volatile("mrs %0, cntfrq_el0":"=r"(out->counter_frequency));
    xigua_panic_mutex_observation caller={};xigua_panic_inspect_mutex(nullptr,&caller);out->current_ctid=caller.current_ctid;
    out->authorization_state=out->write_scope=out->inline_fua=out->host_ready=out->host_poisoned=out->queue_adopted=UINT32_MAX;
    out->binding_ok=out->nonce_ok=out->proof_flags=UINT32_MAX;
    if(out->driver_state==XIGUA_UFS_COLD || out->driver_state==XIGUA_UFS_INITIALIZING)return 0;
    xigua_panic_inspect_mutex(gApiLock,&out->api_before);
    xigua_panic_inspect_mutex(gHost.lock,&out->command_before);
    // Generic kernel lock API is allowed here in normal thread context only.
    if(gApiLock && IOLockTryLock(gApiLock)) {
        out->locked_snapshot=1;out->driver_state=state();out->authorization_state=gAuthorizationState;
        out->write_scope=gWriteScope;out->inline_fua=gInlineFuaVerified;
        out->host_ready=gHost.ready;out->host_poisoned=gHost.poisoned;out->queue_adopted=gQueueAdopted;
        out->binding_ok=panicBindingAuthorized();out->nonce_ok=xiguaNonzeroID(gQualificationNonce);out->proof_flags=gBinding.proof_flags;
        out->root_issued=gFuaReceipts.issued;out->root_completed=gFuaReceipts.completed;
        out->qualification_issued=gQualificationReceipts.issued;out->qualification_completed=gQualificationReceipts.completed;
        out->root_pending=gFuaReceipts.pending;out->root_failed=gFuaReceipts.failed;
        out->qualification_pending=gQualificationReceipts.pending;out->qualification_failed=gQualificationReceipts.failed;
        IOLockUnlock(gApiLock);
    }
    xigua_panic_inspect_mutex(gApiLock,&out->api_after);
    xigua_panic_inspect_mutex(gHost.lock,&out->command_after);
    return 0;
}

#endif
extern "C" int xigua_ufs_parallel_snapshot(uint64_t*out,uint32_t bytes){
 if(!out||bytes!=10*sizeof(uint64_t)||((uintptr_t)out&7)||!gApiLock)return EINVAL;
 if(!IOLockTryLock(gApiLock))return EAGAIN;
 out[0]=xp_state;out[1]=xp_qualified;out[2]=xp_peak;out[3]=xp_commands;out[4]=xp_bytes;out[5]=xp_wait_ns;out[6]=xp_wait_max;out[7]=xp_claims;out[8]=xp_faults;out[9]=xp_mask;
 IOLockUnlock(gApiLock);return 0;
}

extern "C" int xigua_ufs_writebooster_snapshot(uint64_t*out,uint32_t bytes){
 if(!out||bytes!=sizeof(wb_report)||((uintptr_t)out&7)||!gApiLock)return EINVAL;
 if(!IOLockTryLock(gApiLock))return EAGAIN;
 memcpy(out,wb_report,sizeof(wb_report));IOLockUnlock(gApiLock);return 0;
}

extern "C" int xigua_ufs_dma_cache_snapshot(uint64_t*out,uint32_t bytes){
 if(!out||bytes!=4*sizeof(uint64_t)||((uintptr_t)out&7))return EINVAL;
 out[0]=gHostNonCached;out[1]=gHostVerifiedPages;out[2]=gHostAllocationBytes;out[3]=gHostCacheMask;return 0;
}

#if 0 /* Legacy write-cache snapshot is outside the read-only admission build. */
extern "C" int xigua_ufs_write_cache_snapshot(uint64_t*out,uint32_t bytes){
 if(!out||bytes!=10*sizeof(uint64_t)||((uintptr_t)out&7)||!gApiLock)return EINVAL;
 if(!IOLockTryLock(gApiLock))return EAGAIN;
 out[0]=write_cache.data!=nullptr;out[1]=uint64_t(write_cache.slots)*4096;out[2]=write_cache.logical_bytes;out[3]=write_cache.physical_bytes;out[4]=write_cache.requests;out[5]=write_cache.commands;out[6]=write_cache.compares;out[7]=write_cache.elided;out[8]=largest_fua_verified;out[9]=large_fua_checks;
 IOLockUnlock(gApiLock);return 0;
}

#endif
extern "C" int xigua_ufs_persist_snapshot(uint64_t*out,uint32_t bytes){
 if(!out||bytes!=sizeof(persist_report)||((uintptr_t)out&7)||!gApiLock)return EINVAL;
 if(!IOLockTryLock(gApiLock))return EAGAIN;
 memcpy(out,persist_report,sizeof(persist_report));IOLockUnlock(gApiLock);return 0;
}

extern "C" int32_t xigua27_ufs_initialize_readonly(uint32_t abi) {
    if (abi != XIGUA27_UFS_ABI) return XIGUA_UFS_E_ARGUMENT;
    return initializeReadOnly(XIGUA_HFS_UFS_V3_ABI);
}
extern "C" int32_t xigua27_ufs_capacity(struct xigua27_ufs_capacity *out) {
    if (!out) return XIGUA_UFS_E_ARGUMENT;
    int32_t status = requireReady();
    if (status) return status;
    *out = {XIGUA27_UFS_ABI, sizeof(*out), gCapacityBlocks, XIGUA27_UFS_BLOCK_BYTES, XIGUA_UFS_MAX_READ_BLOCKS};
    return XIGUA_UFS_OK;
}
extern "C" int32_t xigua27_ufs_read4k(uint64_t lba,uint32_t count,void *dst,uint32_t bytes) {
    const int32_t status = requireReady();
    if (status) return status;
    x27_rom_range range;
    if (xiguaUfsReadRange(gCapacityBlocks, lba, count, dst, bytes) &&
        xp_rom_read_range(lba, count, range)) {
        constexpr uint32_t kMaxBlocks = XP_DATA_MAX / 4096u;
        uint8_t *out = static_cast<uint8_t *>(dst);
        uint32_t done = 0;
        int error = 0;
        while (done < count) {
            const uint32_t chunk = (count - done) < kMaxBlocks ? (count - done) : kMaxBlocks;
            error = xp_read_chunk(range, lba + done, chunk * 4096u, out + uint64_t(done) * 4096u);
            if (error) break;
            done += chunk;
        }
        if (!error) return XIGUA_UFS_OK;
        if (error != ENOTSUP) {
            const int32_t current = requireReady();
            return current ? current : XIGUA_UFS_E_IO;
        }
    }
    return xigua_hfs_ufs_v3_read4k(lba,count,dst,bytes);
}

extern "C" int32_t xigua27_ufs_health(xigua_ufs_health *out) {
    if (!out) return XIGUA_UFS_E_ARGUMENT;
    bzero(out,sizeof(*out));out->abi_version=1;out->struct_bytes=sizeof(*out);
    out->state=state();out->read_only=!xigua27_ufs_rom_data_ready();out->dma_quarantined=gHost.poisoned;
    out->queue_adopted=gQueueAdopted;
    strlcpy(out->reason,gReason,sizeof(out->reason));
    return XIGUA_UFS_OK;
}

#include "XiguaUfs27RomWrite.inc"

#include "XiguaUfs27ModemMedia.inc"
