/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_DMA_NATIVE_H
#define XIGUA_REAR_CAMERA_DMA_NATIVE_H

#include "XiguaRearCameraRdi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XiguaRearCameraDmaNative XiguaRearCameraDmaNative;

/*
 * Acquire the wired frame and both exact IFE SIDs through the shared
 * APPS broker. A failure may return a retained object through out.
 * The camera worker keeps it owned until platform reset if destroy
 * refuses it.
 */
int xigua_rear_camera_dma_acquire_for_phy(const XiguaRearCameraRdiIo *mmio,
    unsigned phy_index, void (*delay_us)(void *, unsigned), uint64_t iova,
    size_t mapped_bytes, void *external_frame, XiguaRearCameraDmaNative **out);
int xigua_rear_camera_dma_acquire(const XiguaRearCameraRdiIo *mmio,
    void (*delay_us)(void *, unsigned), uint64_t iova, size_t mapped_bytes,
    XiguaRearCameraDmaNative **out);

/* Publish the identified, retired slot to a synchronous CPU consumer while
 * the other slot is owned by IFE. The consumer completes before requeue. */
const void *xigua_rear_camera_dma_stream_bytes(XiguaRearCameraDmaNative *dma,
    const XiguaRearCameraRdi *receiver);

/* Verify the stopped receiver with its clocks held and keep the DMA lease
 * through the release of the local receiver and sensor resources. */
int xigua_rear_camera_dma_mark_stopped(XiguaRearCameraDmaNative *dma, bool frame_completed);

/* With local resources restored, close CAMNOC under the remaining CPAS
 * clock vote. Then fault both streams and invalidate the completed frame. */
int xigua_rear_camera_dma_retire(XiguaRearCameraDmaNative *dma);
int xigua_rear_camera_dma_reuse_for_phy(XiguaRearCameraDmaNative *dma,
    const XiguaRearCameraRdiIo *mmio, unsigned phy_index, void (*delay_us)(void *, unsigned));
int xigua_rear_camera_dma_drain_only(XiguaRearCameraDmaNative *dma);
int xigua_rear_camera_dma_retire_drained(XiguaRearCameraDmaNative *dma);
const void *xigua_rear_camera_dma_bytes(const XiguaRearCameraDmaNative *dma);
bool xigua_rear_camera_dma_destroy(XiguaRearCameraDmaNative *dma);

#ifdef __cplusplus
}
#endif
#endif
