/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_STREAM_H
#define XIGUA_REAR_CAMERA_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    XiguaCameraFrameContinue,
    XiguaCameraFrameStop,
    XiguaCameraFrameReject,
} XiguaRearCameraFrameAction;

/* Copy the borrowed DMA slot before publishing it to another process. */
typedef XiguaRearCameraFrameAction (*XiguaRearCameraNativeFrameOperation)(void *context,
    const void *frame, size_t bytes, uint64_t slot_iova);

typedef struct {
    XiguaRearCameraNativeFrameOperation on_frame;
    int (*pick_next_slot)(void *context, uint32_t consumed_slot);
    bool (*stop_requested)(void *context);
    bool (*poll_ae)(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256);
    bool (*poll_focus)(void *context, uint32_t *lens_dac);
    void *dma_storage; /* Optional shared IOBufferMemoryDescriptor for zero-copy DMA */
    void **cached_dma; /* Optional persistent XiguaRearCameraDmaNative * across switches */
    void *context;
    uint32_t camera_id; /* 0 = rear IMX890, 1 = front S5K3P9, 2 = ultrawide IMX355 */
} XiguaRearCameraStreamRequest;

/* The service owns an exclusive session for the duration of this call.
 * A retained session leaves the service faulted through platform reset. */
int xigua27_rear_camera_stream(const XiguaRearCameraStreamRequest *stream, bool *retained);
int xigua27_camera_native_stream(const XiguaRearCameraStreamRequest *stream, bool *retained);

int xigua27_rear_camera_publish(void);
int xigua27_camera_set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms);

#ifdef __cplusplus
}
#endif

#endif
