/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_DMA_H
#define XIGUA_REAR_CAMERA_DMA_H

#include "ArmSmmu4K.h"
#include "XiguaRearCameraRdi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XiguaRearCameraCpuPageBytes = 16384 };

typedef struct {
    size_t ranges;
    ArmSmmu4KResult table;
} XiguaRearCameraDmaTable;

/*
 * Build the inactive APPS SMMU mapping for the RAW10 frame slots. Each physical
 * page must come from the wired frame buffer's actual kernel descriptor.
 * The 16 KiB CPU pages may be physically disjoint. The camera master
 * receives a contiguous IOVA range with 4 KiB leaves.
 *
 * Before connecting the stream, the platform must audit the real table,
 * maintain caches as required, and hold the SMMU lease through bus drain.
 * The caller retains table and buffer memory throughout the DMA operation.
 */
ArmSmmu4KStatus xigua_rear_camera_dma_build(const ArmSmmu4KConfig *config,
    uint64_t iova, const uint64_t *physical_pages, size_t page_count,
    ArmSmmu4KRange *ranges, size_t range_capacity, uint64_t *tables,
    size_t table_capacity, XiguaRearCameraDmaTable *result);

#ifdef __cplusplus
}
#endif

#endif
