/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_CAPTURE_H
#define XIGUA_REAR_CAMERA_CAPTURE_H

#include "XiguaRearCameraBoard.h"
#include "XiguaRearCameraPhy.h"
#include "XiguaRearCameraRdi.h"
#include "XiguaRearCameraStream.h"

typedef enum {
    XiguaCameraCaptureOk,
    XiguaCameraCaptureInvalid,
    XiguaCameraCaptureConfigure,
    XiguaCameraCapturePhy,
    XiguaCameraCaptureReceiver,
    XiguaCameraCaptureStream,
    XiguaCameraCaptureTimeout,
    XiguaCameraCaptureConsumer,
    XiguaCameraCaptureCleanup,
} XiguaRearCameraCaptureStatus;

typedef XiguaRearCameraFrameAction (*XiguaRearCameraRdiFrameOperation)(void *context,
    const XiguaRearCameraRdi *receiver);

typedef struct {
    const XiguaRearCameraCciIo *cci;
    uint32_t cci_version;
    const XiguaRearCameraMode *mode;
    const XiguaRearCameraRdiIo *mmio;
    void (*delay_us)(void *context, unsigned microseconds);
    const XiguaRearCameraPhyProgram *phy;
    const XiguaRearCameraRdiInput *rdi;
    bool (*receiver_stopped)(void *context, uint64_t iova, size_t bytes, bool frame_completed);
    void *dma_context;
    unsigned frame_polls;
    uint32_t camera_id;
    XiguaRearCameraRdiFrameOperation on_frame;
    int (*pick_next_slot)(void *context, uint32_t consumed_slot);
    bool (*stop_requested)(void *context);
    bool (*poll_ae)(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256);
    bool (*poll_focus)(void *context, uint32_t *lens_dac);
    void *stream_context;
} XiguaRearCameraCaptureInput;

typedef struct {
    XiguaRearCameraCaptureStatus status;
    XiguaRearCameraCciResult sensor;
    XiguaRearCameraCciResult stream_start;
    XiguaRearCameraCciResult stream_stop;
    XiguaRearCameraPhyState phy;
    XiguaRearCameraRdi rdi;
    size_t frame_bytes;
    uint64_t frames_delivered;
    bool retain_resources;
} XiguaRearCameraCaptureResult;

XiguaRearCameraCaptureResult xigua_rear_camera_capture(
    const XiguaRearCameraCaptureInput *input);

#endif
