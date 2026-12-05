/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_NATIVE_CAPTURE_H
#define XIGUA_REAR_CAMERA_NATIVE_CAPTURE_H

#include "XiguaRearCameraCapture.h"
#include "XiguaRearCameraDmaNative.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    XiguaCameraSurveyDmaAcquiring = 1,
    XiguaCameraSurveyReceiverStopped,
    XiguaCameraSurveyDmaRetired,
};

typedef struct {
    const XiguaRearCameraBoardIo *board;
    const XiguaRearCameraRdiIo *receiver;
    void (*receiver_delay_us)(void *, unsigned);
    uint32_t camera_id;
    unsigned phy_index; /* 2 = CSIPHY2 rear, 1 = CSIPHY1 front */
    const XiguaRearCameraMode *mode;
    const XiguaRearCameraPhyProgram *phy;
    const XiguaRearCameraRdiInput *rdi;
    unsigned frame_polls;
    XiguaRearCameraNativeFrameOperation on_frame;
    int (*pick_next_slot)(void *context, uint32_t consumed_slot);
    bool (*stop_requested)(void *context);
    bool (*poll_ae)(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256);
    bool (*poll_focus)(void *context, uint32_t *lens_dac);
    void *dma_storage;
    XiguaRearCameraDmaNative **cached_dma;
    void *stream_context;
    void (*survey_progress)(unsigned milestone);
} XiguaRearCameraNativeCaptureInput;

typedef struct {
    XiguaRearCameraBoardResult board;
    XiguaRearCameraCaptureResult capture;
    XiguaRearCameraDmaNative *frame;
    uint32_t csid_version;
    uint32_t ife_version;
    int dma_error;
    bool receiver_ready;
    bool cpas_closed;
    bool retain_power;
} XiguaRearCameraNativeCaptureResult;

/* The caller holds GCC AHB/XO, Titan, CPAS clocks and shared power votes.
 * Keep the DMA lease through IFE, PHY and sensor release, then close CPAS
 * and retire DMA. cpas_closed hands off completion to the outer owner.
 * Use a one-shot frame when frame_bytes is nonzero. Retain failed leases
 * through reset. */
XiguaRearCameraNativeCaptureResult xigua_rear_camera_native_capture(
    const XiguaRearCameraNativeCaptureInput *input);

#ifdef __cplusplus
}
#endif

#endif
