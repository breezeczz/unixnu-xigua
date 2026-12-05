/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraDma.h"

ArmSmmu4KStatus xigua_rear_camera_dma_build(const ArmSmmu4KConfig *config,
    uint64_t iova, const uint64_t *physical_pages, size_t page_count,
    ArmSmmu4KRange *ranges, size_t range_capacity, uint64_t *tables,
    size_t table_capacity, XiguaRearCameraDmaTable *result)
{
    if (!result)
        return ArmSmmu4KArgument;
    *result = (XiguaRearCameraDmaTable){0};
    const uint64_t page_bytes = XiguaRearCameraCpuPageBytes;
    const size_t frame_pages = XiguaRearCameraRaw10Bytes / XiguaRearCameraCpuPageBytes;
    if (!config || !physical_pages || !ranges || !tables || !iova ||
        config->input_bits < 32 || config->input_bits > 36 ||
        (iova & (page_bytes - 1)) ||
        (page_count != XiguaRearCameraStreamSlots * frame_pages
#ifndef XIGUA27_MODEM_RUNTIME
            && page_count != frame_pages
#endif
        ) ||
        iova > (UINT64_C(1) << config->input_bits) - page_count * page_bytes)
        return ArmSmmu4KArgument;

    size_t needed = 1;
    for (size_t i = 0; i < page_count; ++i) {
        uint64_t physical = physical_pages[i];
        if (!physical || (physical & (page_bytes - 1)) ||
            physical > UINT64_MAX - page_bytes)
            return ArmSmmu4KBadRange;
        for (size_t j = 0; j < i; ++j)
            if (physical_pages[j] == physical)
                return ArmSmmu4KOverlap;
        if (i && physical != physical_pages[i - 1] + page_bytes)
            ++needed;
    }
    if (needed > range_capacity)
        return ArmSmmu4KCapacity;

    size_t n = 0;
    for (size_t i = 0; i < page_count; ++i) {
        if (n && physical_pages[i] == ranges[n - 1].physical + ranges[n - 1].bytes) {
            ranges[n - 1].bytes += page_bytes;
            continue;
        }
        ranges[n++] = (ArmSmmu4KRange){
            .iova = iova + i * page_bytes,
            .physical = physical_pages[i],
            .bytes = page_bytes,
            .permissions = ArmSmmu4KRead | ArmSmmu4KWrite,
            .writeback = 1,
            .shareability = 3,
        };
    }

    ArmSmmu4KStatus status = ArmSmmu4KBuild(config, ranges, n, tables,
        table_capacity, &result->table);
    if (status == ArmSmmu4KSuccess)
        result->ranges = n;
    return status;
}
