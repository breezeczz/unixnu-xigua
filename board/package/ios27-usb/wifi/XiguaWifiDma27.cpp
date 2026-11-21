/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Upstream SMMU slot planner + ArmSmmu4K tables, with xigua-owned NC memory.
 * The PCI endpoint has not received any descriptors when this runs. Existing
 * UFS/display streams and global SMMU policy are never reconfigured.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <vm/pmap.h>
#include <vm/memory_types.h>
#include <arm/memory_types.h>
#include <sys/errno.h>
#include "ArmSmmu4KProgram.h"
#include "ArmSmmu4KAudit.h"
#include "SmmuTakeover.h"
#include "XiguaWifi.h"
#include "XiguaAppsSmmu.h"
extern "C" ppnum_t pmap_find_phys(pmap_t, addr64_t);
extern "C" unsigned pmap_cache_attributes(ppnum_t);
extern "C" uint8_t *native_ufs_extra_va;
extern "C" volatile uint32_t native_ufs_extra_stream, native_ufs_extra_uncached;
extern "C" volatile uint32_t native_ufs_extra_iova, native_ufs_extra_bytes, native_ufs_extra_atos[8];
static IOBufferMemoryDescriptor *buffer, *tables;
static IOMemoryMap *mapping;
static volatile uint8_t *registers;
static uint64_t contextOffset;
static unsigned attempted;
static int rd32(void *, size_t o, uint32_t *v) {*v = *(volatile uint32_t *)(registers + o); return 0;}
static int rd64(void *, size_t o, uint64_t *v) {*v = *(volatile uint64_t *)(registers + o); return 0;}
static int wr32(void *, size_t o, uint32_t v) {*(volatile uint32_t *)(registers + o) = v; return 0;}
static int wr64(void *, size_t o, uint64_t v) {*(volatile uint64_t *)(registers + o) = v; return 0;}
static int barrier(void *) {__asm__ volatile("dsb sy; isb" ::: "memory"); return 0;}
static uint32_t read(unsigned offset) {uint32_t v; rd32(nullptr, offset, &v); return v;}
static void logResult(const char *step, int result) {
    char text[128]; snprintf(text, sizeof text, "wifi-dma: %s result=%d", step, result); xigua_wifi_log(6, text);
}
struct TableMapping {uint64_t physical; const uint8_t *virtualAddress; size_t bytes;};
static int readDescriptor(void *cookie, uint64_t physical, uint64_t *value) {
    const auto *map = (const TableMapping *)cookie;
    if (!value || (physical & 7) || physical < map->physical ||
        physical - map->physical > map->bytes - sizeof(*value)) return EINVAL;
    *value = *(const volatile uint64_t *)(map->virtualAddress + physical - map->physical);
    return 0;
}
constexpr size_t kArenaBytes = 48u << 20;
constexpr size_t kCpuPage = 16384;
constexpr size_t kTableBytes = 128u << 10;
constexpr uint64_t kDmaLimit = 1ULL << 36;
constexpr uint64_t kIova = 0x10000000;
static_assert(PAGE_SIZE == kCpuPage);
ArmSmmu4KRange arenaRanges[kArenaBytes / kCpuPage];

static IOBufferMemoryDescriptor *allocate(size_t bytes, bool contiguous, uint8_t *&va)
{
    const IOOptionBits options = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone |
                                 kIOMapWriteCombineCache;
    auto memory = contiguous
        ? IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            options | kIOMemoryHostPhysicallyContiguous, bytes, (kDmaLimit - 1) & ~(kCpuPage - 1))
        : IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, bytes, kCpuPage);
    if (!memory) {
        logResult(contiguous ? "table allocation" : "scattered arena allocation", ENOMEM);
        return nullptr;
    }
    if (const IOReturn error = memory->prepare(kIODirectionInOut)) {
        logResult(contiguous ? "table wire" : "arena wire", error);
        memory->release();
        return nullptr;
    }
    va = static_cast<uint8_t *>(memory->getBytesNoCopy());
    if (!va || (reinterpret_cast<uintptr_t>(va) & (kCpuPage - 1))) {
        logResult(contiguous ? "table VA alignment" : "arena VA alignment", EINVAL);
        memory->complete(kIODirectionInOut);
        memory->release();
        return nullptr;
    }
    return memory;
}

static uint64_t pageAddress(IOBufferMemoryDescriptor *memory, uint8_t *va,
                            size_t offset, const char *owner)
{
    IOByteCount span = 0;
    const uint64_t pa = memory->getPhysicalSegment(offset, &span, kIOMemoryMapperNone);
    const ppnum_t page = pmap_find_phys(kernel_pmap, reinterpret_cast<uintptr_t>(va) + offset);
    const unsigned attributes = page ? pmap_cache_attributes(page) & VM_WIMG_MASK : 0;
    if (pa && span >= kCpuPage && pa <= kDmaLimit - kCpuPage && !(pa & (kCpuPage - 1)) &&
        (uint64_t(page) << PAGE_SHIFT) == pa && attributes == VM_WIMG_WCOMB) return pa;
    char line[152];
    snprintf(line, sizeof line, "wifi-dma: %s page rejected offset=%zu span=%llu cache=%x expected=%x pmap_match=%u",
             owner, offset, (unsigned long long)span, attributes, VM_WIMG_WCOMB,
             (uint64_t(page) << PAGE_SHIFT) == pa);
    xigua_wifi_log(3, line);
    return 0;
}

static size_t buildRanges(uint8_t *va)
{
    size_t count = 0;
    for (size_t offset = 0; offset < kArenaBytes; offset += kCpuPage) {
        const uint64_t pa = pageAddress(buffer, va, offset, "arena");
        if (!pa) return 0;
        if (count && arenaRanges[count - 1].physical + arenaRanges[count - 1].bytes == pa) {
            arenaRanges[count - 1].bytes += kCpuPage;
        } else {
            arenaRanges[count++] = {kIova + offset, pa, kCpuPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 3};
        }
    }
    return count;
}
extern "C" int native_ufs_extra_fault(uint32_t *out) {
    if (!out || !registers || !contextOffset) return ENXIO;
    out[0] = read(0x48); out[1] = read(0x50);
    out[2] = read(contextOffset + 0x58); out[3] = read(contextOffset + 0x60);
    out[4] = read(contextOffset + 0x64); out[5] = read(contextOffset + 0x68);
    out[6] = read(contextOffset);
    return 0;
}
extern "C" int xigua_wifi_dma_prepare(void) {
    if (__atomic_exchange_n(&attempted, 1u, __ATOMIC_ACQ_REL)) return EBUSY;
    constexpr uint32_t sid = 0x1401;
    uint8_t *virtualAddress = nullptr;
    uint8_t *tableVirtual = nullptr;
    tables = allocate(kTableBytes, true, tableVirtual);
    if (!tables) return ENOMEM;
    const uint64_t tablePhysical = pageAddress(tables, tableVirtual, 0, "table");
    if (!tablePhysical) return EIO;
    for (size_t offset = kCpuPage; offset < kTableBytes; offset += kCpuPage) {
        if (pageAddress(tables, tableVirtual, offset, "table") != tablePhysical + offset) {
            logResult("table physical continuity", EIO);
            return EIO;
        }
    }
    buffer = allocate(kArenaBytes, false, virtualAddress);
    if (!buffer) return ENOMEM;
    const size_t rangeCount = buildRanges(virtualAddress);
    if (!rangeCount) return EIO;
    char arenaLine[108];
    snprintf(arenaLine, sizeof arenaLine, "wifi-dma: checked arena cpu_page=%zu ranges=%zu bytes=%zu",
             kCpuPage, rangeCount, kArenaBytes);
    xigua_wifi_log(6, arenaLine);
    XiguaAppsSmmuWifiScope shared;
    if (shared.error) {
        logResult("shared controller", shared.error);
        return shared.error;
    }
    auto memory = IODeviceMemory::withRange(0x15000000, 0x100000);
    mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!mapping) return ENOMEM;
    registers = (volatile uint8_t *)mapping->getVirtualAddress();
    xigua_wifi_log(6, "wifi-dma: reading apps SMMU stream ownership");
    UfsSmmuPlan plan = planUfsSmmu(sid, arenaRanges[0].physical, kCpuPage, read);
    if (plan.error || plan.reuse) {xigua_wifi_log(3, plan.error ? plan.error : "wifi-dma: preexisting route refused"); return EBUSY;}
    int lease_error=shared.reserve(plan.slot,plan.bank,plan.bank,sid);
    if(lease_error){logResult("shared reservation",lease_error);return lease_error;}
    contextOffset = (plan.pages + plan.bank) * 4096;
    ArmSmmu4KConfig config = {32, 36, tablePhysical, kArenaBytes / 4096};
    ArmSmmu4KResult built = {};
    auto error = ArmSmmu4KBuild(&config, arenaRanges, rangeCount, (uint64_t *)tableVirtual, kTableBytes / 4096, &built);
    logResult("native 4K tables", error); if (error) return EIO;
    ArmSmmu4KContextConfig context = {&config, nullptr, &built, nullptr, read(0x20), read(0x28), plan.bank, 0, 0, 0};
    ArmSmmu4KIo io = {nullptr, 0x100000, rd32, rd64, wr32, wr64, barrier};
    // Quiescent new exact-match route only. Retain memory and bank on every
    // outcome after this point; no retry can recycle live device addresses.
    if(shared.willWrite())return EBUSY;
    wr32(nullptr, 0xc00 + plan.slot * 4, 2u << 16); barrier(nullptr);
    if (read(0xc00 + plan.slot * 4) != (2u << 16)) return EIO;
    ArmSmmu4KContextImage image = {};
    error = ArmSmmu4KEncodeContext(&context, &image);
    if (error) {logResult("context encode", error); return EIO;}
    // This port polls the owned context's fault status. CFIE stays clear until
    // its GIC fault handler is integrated; CFRE still reports failed DMA.
    image.sctlr &= ~(1u << 6);
    if (read(contextOffset) & 1) return EBUSY;
    wr32(nullptr, 0x1000 + 4 * plan.bank, image.cbar);
    wr32(nullptr, 0x1800 + 4 * plan.bank, image.cba2r);
    wr64(nullptr, contextOffset + 0x20, image.ttbr0);
    wr64(nullptr, contextOffset + 0x28, image.ttbr1);
    wr32(nullptr, contextOffset + 0x30, image.tcr);
    wr32(nullptr, contextOffset + 0x10, image.tcr2);
    wr32(nullptr, contextOffset + 0x38, image.mair0);
    wr32(nullptr, contextOffset + 0x3c, image.mair1);
    barrier(nullptr);
    uint64_t ttbr0 = 0, ttbr1 = 0;
    rd64(nullptr, contextOffset + 0x20, &ttbr0); rd64(nullptr, contextOffset + 0x28, &ttbr1);
    if (read(0x1000 + 4 * plan.bank) != image.cbar || read(0x1800 + 4 * plan.bank) != image.cba2r ||
        ttbr0 != image.ttbr0 || ttbr1 != image.ttbr1 || read(contextOffset + 0x30) != image.tcr ||
        (read(contextOffset + 0x10) & ~0x60u) != image.tcr2 ||
        read(contextOffset + 0x38) != image.mair0 || read(contextOffset + 0x3c) != image.mair1) {
        logResult("context register readback", EIO); return EIO;
    }
    ArmSmmu4KProgramResult synchronized = {};
    error = ArmSmmu4KSyncContextTlb(&io, contextOffset, plan.bank, 1, 100000, &synchronized);
    logResult("context TLB synchronization", error); if (error) return EIO;
    wr32(nullptr, contextOffset, image.sctlr); barrier(nullptr);
    if ((read(contextOffset) & ~0x1000u) != (image.sctlr & ~0x1000u)) return EIO;
    char diagnostic[160];
    snprintf(diagnostic, sizeof diagnostic, "wifi-dma: slot=%u bank=%u PA=%llx tables=%llx pages=%zu CR0=%x",
             plan.slot, plan.bank, arenaRanges[0].physical, tablePhysical, built.table_pages, read(0));
    xigua_wifi_log(6, diagnostic);
    snprintf(diagnostic, sizeof diagnostic, "wifi-dma: CBAR=%x CBA2R=%x SCTLR=%x TCR=%x TCR2=%x MAIR=%x TTBR=%llx",
             read(0x1000 + 4 * plan.bank), read(0x1800 + 4 * plan.bank), read(contextOffset),
             read(contextOffset + 0x30), read(contextOffset + 0x10), read(contextOffset + 0x38), ttbr0);
    xigua_wifi_log(6, diagnostic);
    const uint64_t rootEntry = ((uint64_t *)tableVirtual)[kIova >> 30];
    snprintf(diagnostic, sizeof diagnostic, "wifi-dma: root[%u]=%llx leaf_pages=%zu", unsigned(kIova >> 30), rootEntry, built.leaf_pages);
    xigua_wifi_log(6, diagnostic);
    // Linux arm-smmu.c enables TRANS_OPS only when ID0.ATOSNS is clear.
    // The xigua Apps SMMU reports 0x4c017e69: ATOS is NOT implemented.
    // Walk the actual TTBR's owned tables instead, and qualify real DMA with
    // the MHI round trip. A software walk is not hardware DMA evidence.
    const bool hardwareTranslation = !(read(0x20) & (1u << 26));
    TableMapping tableMapping = {tablePhysical, tableVirtual, kTableBytes};
    ArmSmmu4KTableIo tableIo = {&tableMapping, readDescriptor};
    unsigned char visited[kTableBytes / 4096] = {};
    ArmSmmu4KAuditRegion auditRegion = {arenaRanges, rangeCount, kTableBytes / 4096,
                                       kTableBytes / sizeof(uint64_t), visited, sizeof visited};
    ArmSmmu4KTableAuditResult audited = {};
    error = ArmSmmu4KAuditTables(&tableIo, &config, &built, &auditRegion,
                                 ttbr0 & 0x0000fffffffff000ULL, &audited);
    logResult("actual TTBR table audit", error);
    if (error || !audited.complete || audited.leaf_pages != kArenaBytes / 4096) return EIO;
    if (!hardwareTranslation) {
        native_ufs_extra_atos[2] = 0x80000000u;
        xigua_wifi_log(6, "wifi-dma: ID0.ATOSNS set; hardware ATOS unsupported, checking actual TTBR tables");
    }
    if (!hardwareTranslation) {
        native_ufs_extra_atos[0] = static_cast<uint32_t>(audited.leaf_pages);
    } else {
        for (size_t i = 0; i < rangeCount; ++i) {
            const auto &range = arenaRanges[i];
            for (size_t offset = 0; offset < range.bytes; offset += 4096) {
                wr64(nullptr, contextOffset + 0x800, range.iova + offset);
                barrier(nullptr);
                unsigned polls = 0;
                while ((read(contextOffset + 0x8f0) & 1) && ++polls < 100000) {}
                uint64_t translated = 0;
                rd64(nullptr, contextOffset + 0x50, &translated);
                if (polls == 100000 || (translated & 1) ||
                    (translated & 0x0000fffffffff000ULL) != range.physical + offset) {
                    logResult("ATOS physical translation", EIO);
                    return EIO;
                }
                native_ufs_extra_atos[0] = native_ufs_extra_atos[0] + 1;
            }
        }
    }
    wr32(nullptr, 0xc00 + plan.slot * 4, plan.bank); barrier(nullptr);
    wr32(nullptr, 0x800 + plan.slot * 4, 0x80000000u | sid); barrier(nullptr);
    if (read(0xc00 + plan.slot * 4) != plan.bank || read(0x800 + plan.slot * 4) != (0x80000000u | sid)) return EIO;
    native_ufs_extra_stream = 0x80000000u | plan.slot | (plan.bank << 16);
    native_ufs_extra_iova = kIova; native_ufs_extra_bytes = kArenaBytes;
    native_ufs_extra_uncached = 1; native_ufs_extra_va = virtualAddress;
    char line[128]; snprintf(line, sizeof line, "wifi-dma: ready slot=%u bank=%u iova=%x bytes=%zu verified_pages=%u",
                             plan.slot, plan.bank, unsigned(kIova), kArenaBytes, native_ufs_extra_atos[0]);
    xigua_wifi_log(6, line);
    int shared_result=shared.finish();
    logResult("shared controller commit",shared_result);
    return shared_result;
}
