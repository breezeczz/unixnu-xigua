/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraDmaNative.h"
#include "XiguaRearCameraDma.h"
#include "XiguaRearCameraCpas.h"
#include "XiguaCameraAppsSmmu.h"
#include "ArmSmmu4KAudit.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <sys/errno.h>
#include <vm/memory_types.h>
#include <vm/pmap.h>
#include <arm/memory_types.h>

extern "C" ppnum_t pmap_find_phys(pmap_t, addr64_t);
extern "C" unsigned pmap_cache_attributes(ppnum_t);

namespace {
constexpr size_t kCpuPageBytes = XiguaRearCameraCpuPageBytes;
constexpr size_t kFrameBytes = XiguaRearCameraRaw10Bytes;
constexpr size_t kFramePages = kFrameBytes / kCpuPageBytes;
constexpr size_t kStreamTableBytes = 12 * kCpuPageBytes;
constexpr size_t kMaxTablePages = kStreamTableBytes / 4096;
constexpr size_t kStreamBytes = XiguaRearCameraStreamSlots * kFrameBytes;
constexpr size_t kStreamPages = XiguaRearCameraStreamSlots * kFramePages;
constexpr uint64_t kPaLimit = UINT64_C(1) << 36;
constexpr unsigned kRoles = 2;
}

struct XiguaRearCameraDmaNative {
    XiguaRearCameraRdiIo mmio;
    unsigned phy_index;
    void (*delay_us)(void *, unsigned);
    uint64_t iova;
    size_t mapped_bytes;
    size_t table_bytes;
    IOBufferMemoryDescriptor *frame;
    IOBufferMemoryDescriptor *tables;
    uint8_t *frame_data;
    uint64_t *table_data;
    uint64_t physical_pages[kStreamPages];
    ArmSmmu4KRange ranges[kStreamPages];
    unsigned char visited[kMaxTablePages];
    ArmSmmu4KConfig config;
    XiguaRearCameraDmaTable table;
    XiguaAppsSmmuResource routes[kRoles];
    ArmSmmu4KContextConfig contexts[kRoles];
    ArmSmmu4KStreamState streams[kRoles];
    bool prepared_frame;
    bool prepared_tables;
    bool attempted;
    bool stopped;
    bool drained;
    bool retired;
    bool frame_completed;
};

static void cache_lines(const void *data, size_t bytes, bool clean)
{
    uintptr_t address = reinterpret_cast<uintptr_t>(data);
    for (size_t offset = 0; offset < bytes; offset += 64) {
        if (clean)
            __asm__ volatile("dc civac, %0" :: "r"(address + offset) : "memory");
        else
            __asm__ volatile("dc ivac, %0" :: "r"(address + offset) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool owns_page(const void *mapping, uint64_t pa)
{
    if (!pa || pa >= kPaLimit || (pa & (kCpuPageBytes - 1)))
        return false;
    ppnum_t ppn = pmap_find_phys(kernel_pmap, reinterpret_cast<addr64_t>(mapping));
    return ((uint64_t)ppn << PAGE_SHIFT) == pa &&
        (pmap_cache_attributes(ppn) & VM_WIMG_MASK) == VM_WIMG_DEFAULT;
}

static int table_read(void *context, uint64_t physical, uint64_t *value)
{
    auto *dma = static_cast<XiguaRearCameraDmaNative *>(context);
    const uint64_t base = dma->config.table_physical;
    if (!value || (physical & 7) || physical < base || physical - base > dma->table_bytes - 8)
        return EINVAL;
    const uint64_t offset = physical - base;
    const uintptr_t table_page = (reinterpret_cast<uintptr_t>(dma->table_data) + offset) &
        ~(uintptr_t)(kCpuPageBytes - 1);
    if (!owns_page(reinterpret_cast<const void *>(table_page), physical & ~(uint64_t)(kCpuPageBytes - 1)))
        return EFAULT;
    *value = static_cast<volatile uint64_t *>(dma->table_data)[offset / sizeof(uint64_t)];
    return 0;
}

static int guard(void *context, unsigned role, const XiguaAppsSmmuResource *resource,
    unsigned disabling)
{
    auto *dma = static_cast<XiguaRearCameraDmaNative *>(context);
    if (role >= kRoles || resource->handle != dma->routes[role].handle ||
        resource->slot != dma->routes[role].slot || resource->bank != dma->routes[role].bank ||
        resource->asid != dma->routes[role].asid)
        return EBUSY;
    if (disabling ? !dma->drained : !xigua_rear_camera_receiver_stopped_for_phy(&dma->mmio, dma->phy_index))
        return EBUSY;

    const ArmSmmu4KTableIo table_io = {dma, table_read};
    const size_t table_pages = dma->table_bytes / 4096;
    const ArmSmmu4KAuditRegion audit_input = {dma->ranges, dma->table.ranges,
        table_pages, table_pages * 512, dma->visited, sizeof(dma->visited)};
    ArmSmmu4KTableAuditResult audit = {};
    return ArmSmmu4KAuditTables(&table_io, &dma->config, &dma->table.table,
        &audit_input, dma->table.table.root_physical, &audit) == ArmSmmu4KSuccess &&
        audit.complete && audit.leaf_pages == dma->mapped_bytes / 4096 ? 0 : EIO;
}

static int prepare_memory(XiguaRearCameraDmaNative *dma, void *external_frame)
{
    constexpr IOOptionBits tableOptions = static_cast<IOOptionBits>(kIODirectionInOut) |
        kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone;
    if (!external_frame)
        return EINVAL;
    dma->frame = static_cast<IOBufferMemoryDescriptor *>(external_frame);
    dma->frame->retain();
    dma->tables = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, tableOptions,
        dma->table_bytes, kPaLimit - 1);
    if (!dma->frame || !dma->tables || dma->frame->getLength() < dma->mapped_bytes)
        return ENOMEM;
    if (dma->frame->prepare(kIODirectionIn) != kIOReturnSuccess)
        return EIO;
    dma->prepared_frame = true;
    if (dma->tables->prepare(kIODirectionInOut) != kIOReturnSuccess)
        return EIO;
    dma->prepared_tables = true;

    dma->frame_data = static_cast<uint8_t *>(dma->frame->getBytesNoCopy());
    dma->table_data = static_cast<uint64_t *>(dma->tables->getBytesNoCopy());
    if (!dma->frame_data || !dma->table_data ||
        (reinterpret_cast<uintptr_t>(dma->frame_data) & (kCpuPageBytes - 1)) ||
        (reinterpret_cast<uintptr_t>(dma->table_data) & (kCpuPageBytes - 1)))
        return EFAULT;
    const size_t page_count = dma->mapped_bytes / kCpuPageBytes;
    for (size_t index = 0; index < page_count; ++index) {
        const size_t offset = index * kCpuPageBytes;
        IOByteCount span = 0;
        const uint64_t pa = dma->frame->getPhysicalSegment(offset, &span, kIOMemoryMapperNone);
        if (span < kCpuPageBytes || !owns_page(dma->frame_data + offset, pa))
            return EFAULT;
        dma->physical_pages[index] = pa;
    }
    IOByteCount span = 0;
    const uint64_t pool = dma->tables->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    if (span < dma->table_bytes || !pool || pool > kPaLimit - dma->table_bytes)
        return EFAULT;
    for (size_t offset = 0; offset < dma->table_bytes; offset += kCpuPageBytes) {
        auto *mapping = reinterpret_cast<uint8_t *>(dma->table_data) + offset;
        if (!owns_page(mapping, pool + offset))
            return EFAULT;
    }
    dma->config = {36, 36, pool, dma->mapped_bytes / 4096};
    bzero(dma->table_data, dma->table_bytes);
    if (xigua_rear_camera_dma_build(&dma->config, dma->iova, dma->physical_pages,
        page_count, dma->ranges, kStreamPages, dma->table_data, dma->table_bytes / 4096,
        &dma->table) != ArmSmmu4KSuccess)
        return EINVAL;
    cache_lines(dma->table_data, dma->table_bytes, true);
    cache_lines(dma->frame_data, dma->mapped_bytes, true);
    return 0;
}

extern "C" int xigua_rear_camera_dma_acquire_for_phy(const XiguaRearCameraRdiIo *mmio,
    unsigned phy_index, void (*delay_us)(void *, unsigned), uint64_t iova,
    size_t mapped_bytes, void *external_frame, XiguaRearCameraDmaNative **out)
{
    if (!out)
        return EINVAL;
    *out = nullptr;
    if (!mmio || !mmio->read || !mmio->write || !delay_us || PAGE_SIZE != kCpuPageBytes ||
        mapped_bytes != kStreamBytes)
        return EINVAL;
    auto *dma = static_cast<XiguaRearCameraDmaNative *>(IOMallocData(sizeof(XiguaRearCameraDmaNative)));
    if (!dma)
        return ENOMEM;
    bzero(dma, sizeof(*dma));
    dma->iova = iova;
    dma->mapped_bytes = mapped_bytes;
    dma->table_bytes = kStreamTableBytes;
    dma->mmio = *mmio;
    dma->phy_index = phy_index;
    dma->delay_us = delay_us;
    int error = prepare_memory(dma, external_frame);
    if (!error)
        error = xigua_apps_smmu_reserve_camera(dma->routes);
    if (error) {
        xigua_rear_camera_dma_destroy(dma);
        return error;
    }

    *out = dma;
    dma->attempted = true;
    for (unsigned role = 0; role < kRoles; ++role) {
        dma->contexts[role] = {&dma->config, nullptr, &dma->table.table, nullptr,
            0, 0, dma->routes[role].asid, 1, 0, 0};
        XiguaAppsSmmuContextResult context = {};
        error = xigua_apps_smmu_program_camera(role, dma->routes[role].handle,
            &dma->contexts[role], guard, dma, &context);
        if (error || !context.hardware.enabled || !context.hardware.tlb_synchronized)
            return error ? error : EIO;
        XiguaAppsSmmuStreamResult stream = {};
        error = xigua_apps_smmu_stream_camera(role, dma->routes[role].handle,
            &dma->contexts[role], guard, dma, &dma->streams[role], &stream, 0);
        if (error || stream.hardware.streams_verified != 1)
            return error ? error : EIO;
    }
    const uint32_t handles[] = {dma->routes[0].handle, dma->routes[1].handle};
    XiguaAppsSmmuResource checked[2];
    return xigua_apps_smmu_check_camera(handles, checked, 1);
}

#ifndef XIGUA27_MODEM_RUNTIME
extern "C" int xigua_rear_camera_dma_acquire(const XiguaRearCameraRdiIo *mmio,
    void (*delay_us)(void *, unsigned), uint64_t iova, size_t mapped_bytes,
    XiguaRearCameraDmaNative **out)
{
    return xigua_rear_camera_dma_acquire_for_phy(mmio, 2, delay_us, iova, mapped_bytes, nullptr, out);
}
#endif

extern "C" const void *xigua_rear_camera_dma_stream_bytes(XiguaRearCameraDmaNative *dma,
    const XiguaRearCameraRdi *receiver)
{
    if (!dma || !receiver || !dma->attempted || dma->stopped ||
        dma->mapped_bytes != kStreamBytes || receiver->mapping_iova != dma->iova ||
        receiver->mapping_bytes != dma->mapped_bytes || receiver->state != XiguaCameraRdiRunning ||
        receiver->programmed_address == receiver->consumed_address ||
        receiver->queued_address == receiver->consumed_address)
        return nullptr;
    const uint64_t consumed = (uint64_t)receiver->consumed_address << 8;
    if (consumed < dma->iova || (consumed - dma->iova) % kFrameBytes ||
        consumed - dma->iova > dma->mapped_bytes - kFrameBytes)
        return nullptr;
    const void *slot = dma->frame_data + (consumed - dma->iova);
    cache_lines(slot, receiver->frame_bytes, false);
    return slot;
}

extern "C" int xigua_rear_camera_dma_mark_stopped(XiguaRearCameraDmaNative *dma, bool frame_completed)
{
    if (!dma || !dma->attempted || dma->stopped)
        return EINVAL;
    if (!xigua_rear_camera_receiver_stopped_for_phy(&dma->mmio, dma->phy_index))
        return EBUSY;
    dma->stopped = true;
    dma->frame_completed = frame_completed;
    return 0;
}

extern "C" int xigua_rear_camera_dma_reuse_for_phy(XiguaRearCameraDmaNative *dma,
    const XiguaRearCameraRdiIo *mmio, unsigned phy_index, void (*delay_us)(void *, unsigned))
{
    if (!dma || !mmio || !mmio->read || !mmio->write || !delay_us ||
        !dma->attempted || dma->retired || !dma->stopped || !dma->drained)
        return EINVAL;
    if (!xigua_rear_camera_receiver_stopped_for_phy(mmio, phy_index))
        return EBUSY;
    dma->mmio = *mmio;
    dma->phy_index = phy_index;
    dma->delay_us = delay_us;
    dma->stopped = false;
    dma->drained = false;
    dma->frame_completed = false;
    return 0;
}

extern "C" int xigua_rear_camera_dma_drain_only(XiguaRearCameraDmaNative *dma)
{
    if (!dma || !dma->stopped || dma->drained)
        return EINVAL;
    if (!xigua_rear_camera_cpas_finish(&dma->mmio, dma->delay_us))
        return EBUSY;
    dma->drained = true;
    return 0;
}

extern "C" int xigua_rear_camera_dma_retire_drained(XiguaRearCameraDmaNative *dma)
{
    if (!dma || !dma->attempted || !dma->stopped || !dma->drained || dma->retired)
        return EINVAL;
    for (unsigned role = 0; role < kRoles; ++role) {
        XiguaAppsSmmuStreamResult stream = {};
        int error = xigua_apps_smmu_stream_camera(role, dma->routes[role].handle,
            &dma->contexts[role], guard, dma, &dma->streams[role], &stream, 1);
        if (error || stream.hardware.streams_faulted != 1)
            return error ? error : EIO;
        XiguaAppsSmmuContextResult context_result = {};
        error = xigua_apps_smmu_disable_camera(role, dma->routes[role].handle,
            &dma->contexts[role], guard, dma, &context_result);
        if (error || !context_result.hardware.disabled_verified || !context_result.hardware.tlb_synchronized)
            return error ? error : EIO;
    }
    cache_lines(dma->frame_data, dma->mapped_bytes, false);
    dma->retired = true;
    return 0;
}

extern "C" int xigua_rear_camera_dma_retire(XiguaRearCameraDmaNative *dma)
{
    int error = xigua_rear_camera_dma_drain_only(dma);
    if (error)
        return error;
    return xigua_rear_camera_dma_retire_drained(dma);
}

#ifndef XIGUA27_MODEM_RUNTIME
extern "C" const void *xigua_rear_camera_dma_bytes(const XiguaRearCameraDmaNative *dma)
{
    return dma && dma->retired && dma->frame_completed ? dma->frame_data : nullptr;
}
#endif

extern "C" bool xigua_rear_camera_dma_destroy(XiguaRearCameraDmaNative *dma)
{
    if (!dma || (dma->attempted && !dma->retired))
        return false;
    if (dma->prepared_tables)
        dma->tables->complete(kIODirectionInOut);
    if (dma->prepared_frame)
        dma->frame->complete(kIODirectionIn);
    if (dma->tables)
        dma->tables->release();
    if (dma->frame)
        dma->frame->release();
    IOFreeData(dma, sizeof(*dma));
    return true;
}
