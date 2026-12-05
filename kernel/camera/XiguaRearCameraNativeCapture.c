/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraNativeCapture.h"
#include "XiguaRearCameraClocks.h"
#include "XiguaRearCameraCpas.h"
#include "XiguaRearCameraReceiverPower.h"

#ifdef XIGUA27_MODEM_RUNTIME
#include <kern/misc_protos.h>
#define CAPTURE_LOG(...) printf(__VA_ARGS__)
#else
#define CAPTURE_LOG(...) do {} while (0)
#endif
#ifdef XIGUA_CAM_VERBOSE_LOG
#define CAPTURE_VLOG(...) CAPTURE_LOG(__VA_ARGS__)
#else
#define CAPTURE_VLOG(...) do {} while (0)
#endif

typedef struct {
    const XiguaRearCameraNativeCaptureInput *input;
    XiguaRearCameraNativeCaptureResult *result;
    const XiguaRearCameraCciIo *cci;
    uint32_t version;
} CameraCapture;

static bool mark_stopped(void *context, uint64_t iova, size_t bytes, bool frame_completed)
{
    CameraCapture *capture = context;
    if (iova != capture->input->rdi->iova || bytes != capture->input->rdi->mapped_bytes)
        return false;
    capture->result->dma_error = xigua_rear_camera_dma_mark_stopped(capture->result->frame,
        frame_completed);
    if (capture->result->dma_error)
        return false;
    return true;
}

static XiguaRearCameraFrameAction consume(void *context, const XiguaRearCameraRdi *receiver)
{
    CameraCapture *capture = context;
    const void *frame = xigua_rear_camera_dma_stream_bytes(capture->result->frame, receiver);
    if (!frame)
        return XiguaCameraFrameReject;
    return capture->input->on_frame(capture->input->stream_context, frame, receiver->frame_bytes,
        (uint64_t)receiver->consumed_address << 8);
}

static int pick_next_cb(void *context, uint32_t consumed_slot)
{
    CameraCapture *capture = context;
    return capture->input->pick_next_slot(capture->input->stream_context, consumed_slot);
}

static bool stopping(void *context)
{
    CameraCapture *capture = context;
    return capture->input->stop_requested(capture->input->stream_context);
}

static bool poll_ae_cb(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256)
{
    CameraCapture *capture = context;
    return capture->input->poll_ae(capture->input->stream_context, exposure_lines, analog_gain_x256);
}

static bool poll_focus_cb(void *context, uint32_t *lens_dac)
{
    CameraCapture *capture = context;
    return capture->input->poll_focus(capture->input->stream_context, lens_dac);
}

static bool capture_receiver(void *context, bool *retain_power)
{
    CameraCapture *capture = context;
    const XiguaRearCameraNativeCaptureInput *input = capture->input;
    XiguaRearCameraNativeCaptureResult *result = capture->result;

    /* The DT selects CSID0 and VFE780 IFE0. Read their live versions after
     * clock enable, with the CPAS 780 identity checked before starting DMA. */
    XiguaRearCameraRdiInput rdi = *input->rdi;
    if (!input->receiver->read(input->receiver->context, 0x0acb7000, &rdi.csid_version) ||
        !rdi.csid_version || rdi.csid_version == UINT32_MAX ||
        !input->receiver->read(input->receiver->context, 0x0ac62000, &rdi.ife_version) ||
        !rdi.ife_version || rdi.ife_version == UINT32_MAX)
        return false;
    result->csid_version = rdi.csid_version;
    result->ife_version = rdi.ife_version;

    const unsigned phy_index = input->phy_index;
    result->receiver_ready = xigua_rear_camera_camnoc_activate_for_phy(input->receiver,
        phy_index, input->receiver_delay_us, retain_power);
    if (!result->receiver_ready)
        return false;
    if (input->cached_dma && *input->cached_dma) {
        result->dma_error = xigua_rear_camera_dma_reuse_for_phy(*input->cached_dma,
            input->receiver, phy_index, input->receiver_delay_us);
        if (result->dma_error) {
            *retain_power = true;
            return false;
        }
        result->frame = *input->cached_dma;
    } else {
        result->dma_error = xigua_rear_camera_dma_acquire_for_phy(input->receiver, phy_index,
            input->receiver_delay_us, input->rdi->iova, input->rdi->mapped_bytes,
            input->dma_storage, &result->frame);
        if (result->dma_error) {
            *retain_power = result->frame != NULL;
            return false;
        }
        if (input->cached_dma)
            *input->cached_dma = result->frame;
    }

    const XiguaRearCameraCaptureInput session = {
        .cci = capture->cci, .cci_version = capture->version, .mode = input->mode,
        .mmio = input->receiver, .delay_us = input->receiver_delay_us,
        .phy = input->phy, .rdi = &rdi, .receiver_stopped = mark_stopped,
        .dma_context = capture, .frame_polls = input->frame_polls,
        .camera_id = input->camera_id,
        .on_frame = input->on_frame ? consume : NULL,
        .pick_next_slot = input->pick_next_slot ? pick_next_cb : NULL,
        .stop_requested = input->stop_requested ? stopping : NULL,
        .poll_ae = input->poll_ae ? poll_ae_cb : NULL,
        .poll_focus = input->poll_focus ? poll_focus_cb : NULL,
        .stream_context = capture,
    };
    result->capture = xigua_rear_camera_capture(&session);
    *retain_power = result->capture.retain_resources;
    return result->capture.status == XiguaCameraCaptureOk;
}

static bool capture_clocked(void *context, bool *retain_power)
{
    CameraCapture *capture = context;
    return xigua_rear_camera_with_receiver_clocks_for_phy(capture->input->board,
        capture->input->phy_index, capture_receiver, capture, retain_power);
}

static XiguaRearCameraCciResult capture_sensor(void *context, const XiguaRearCameraCciIo *cci,
    uint32_t version, bool *retain_power)
{
    CameraCapture *capture = context;
    XiguaRearCameraCciResult sensor = xigua_rear_camera_cci_apply(cci, version, NULL, 0);
    if (sensor.status != XiguaRearCameraCciOk)
        return sensor;
    capture->cci = cci;
    capture->version = version;
    (void)xigua_rear_camera_with_receiver_power_for_phy(capture->input->board,
        capture->input->phy_index, capture_clocked, capture, retain_power);
    if (capture->result->capture.status != XiguaCameraCaptureInvalid)
        return capture->result->capture.sensor;
    return sensor;
}

XiguaRearCameraNativeCaptureResult xigua_rear_camera_native_capture(
    const XiguaRearCameraNativeCaptureInput *input)
{
    XiguaRearCameraNativeCaptureResult result = {
        .board.status = XiguaCameraBoardInvalid,
        .board.cci.status = XiguaRearCameraCciInvalid,
        .capture.status = XiguaCameraCaptureInvalid,
    };
    if (!input || !input->board || !input->receiver || !input->receiver->read ||
        !input->receiver->write || !input->receiver_delay_us ||
        !input->mode || !input->mode->width || !input->mode->height ||
        !input->phy || !input->rdi || !input->frame_polls ||
        input->camera_id >= XiguaCameraCount ||
        (input->stop_requested && !input->on_frame))
        return result;
    size_t mapped_bytes = input->on_frame ?
        XiguaRearCameraStreamSlots * XiguaRearCameraRaw10Bytes : XiguaRearCameraRaw10Bytes;
    if (input->rdi->mapped_bytes != mapped_bytes)
        return result;

    CameraCapture capture = {.input = input, .result = &result};
    result.board = xigua_rear_camera_board_run_camera(input->board, input->camera_id,
        37500000, capture_sensor, &capture);
    result.retain_power = result.board.retain_power;
    const bool keep_cached = input->cached_dma && result.frame && *input->cached_dma == result.frame;
    if (result.frame && !result.retain_power) {
        if (keep_cached) {
            result.dma_error = xigua_rear_camera_dma_drain_only(result.frame);
            result.retain_power = result.dma_error != 0;
            result.cpas_closed = !result.retain_power;
            if (result.dma_error)
                CAPTURE_LOG("X27CAM dma drn=%d\n", result.dma_error);
            if (!result.retain_power)
                result.frame = NULL;
        } else {
            result.dma_error = xigua_rear_camera_dma_retire(result.frame);
            result.retain_power = result.dma_error != 0;
            result.cpas_closed = !result.retain_power;
            if (result.dma_error)
                CAPTURE_LOG("X27CAM dma ret=%d\n", result.dma_error);
            if (result.cpas_closed && input->survey_progress)
                input->survey_progress(XiguaCameraSurveyDmaRetired);
        }
    }
    if (result.retain_power && keep_cached)
        *input->cached_dma = NULL;
    if (result.frame && !result.retain_power && (input->on_frame ||
        result.board.status != XiguaCameraBoardOk || result.capture.status != XiguaCameraCaptureOk)) {
        if (xigua_rear_camera_dma_destroy(result.frame))
            result.frame = NULL;
        else
            result.retain_power = true;
    }
    if (result.board.status != XiguaCameraBoardOk || result.retain_power)
        result.capture.frame_bytes = 0;
    return result;
}
