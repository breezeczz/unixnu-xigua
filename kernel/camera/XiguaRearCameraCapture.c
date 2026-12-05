/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraCci.h"
#include "XiguaRearCameraCapture.h"
#include "XiguaRearCameraDma.h"
#include "XiguaRearCameraDmaNative.h"

#ifdef XIGUA_CAM_VERBOSE_LOG
#define CAPTURE_VLOG(...) CAPTURE_LOG(__VA_ARGS__)
#else
#define CAPTURE_VLOG(...) do {} while (0)
#endif
#ifdef XIGUA27_MODEM_RUNTIME
#include <kern/misc_protos.h>
extern void IOSleep(unsigned milliseconds);
#define CAPTURE_LOG(...) printf(__VA_ARGS__)
#else
#define CAPTURE_LOG(...) do {} while (0)
#endif

enum {
    Jd5516wSlaveAddr7 = 0x0cu,
    Jd5516wInitialDac = 313u, /* 0x0139 from com.qti.sensormodule.qtech_imx890.bin */
};

#ifdef __APPLE__
#define CAP_TBL __attribute__((section("__DATA,__camtbl")))
#else
#define CAP_TBL
#endif

static const XiguaRearCameraCciWrite CAP_TBL kJd5516wInit[7] = {
    {0x02u, 0x01u, 1u, 100u},
    {0x02u, 0x00u, 1u, 100u},
    {0x02u, 0x02u, 1u, 100u},
    {0x06u, 0x40u, 1u, 100u},
    {0x07u, 0x08u, 1u, 100u},
    {0x08u, 0x01u, 1u, 100u},
    {0x03u, Jd5516wInitialDac, 2u, 0u},
};

static bool init_rear_actuator(const XiguaRearCameraCaptureInput *input, bool *requires_reset)
{
    if (!input || !input->cci || input->camera_id != XiguaCameraIdRear)
        return true;
    XiguaRearCameraCciResult res = xigua_rear_camera_cci_write_device(
        input->cci, input->cci_version, Jd5516wSlaveAddr7, kJd5516wInit, 7u);
    CAPTURE_LOG("X27CAM af init=%d w=%zu\n", res.status, res.writes_completed);
    if (requires_reset && res.requires_reset)
        *requires_reset = true;
    return !res.requires_reset;
}

static bool apply_actuator_focus(const XiguaRearCameraCaptureInput *input,
    uint32_t lens_dac, bool *requires_reset)
{
    if (!input || !input->cci || input->camera_id != XiguaCameraIdRear)
        return true;
    uint16_t dac = (uint16_t)(lens_dac > 1023u ? 1023u : lens_dac);
    const XiguaRearCameraCciWrite w = {0x03u, dac, 2u, 0u};
    XiguaRearCameraCciResult res = xigua_rear_camera_cci_write_device(
        input->cci, input->cci_version, Jd5516wSlaveAddr7, &w, 1u);
    if (requires_reset && res.requires_reset)
        *requires_reset = true;
    return !res.requires_reset;
}

static bool apply_sensor_ae(const XiguaRearCameraCaptureInput *input,
    uint32_t exposure_lines, uint32_t analog_gain_x256, bool *requires_reset)
{
    if (!input || !input->cci || !exposure_lines || !analog_gain_x256)
        return true;
    uint32_t gain = analog_gain_x256 < 256u ? 256u : analog_gain_x256;
    XiguaRearCameraCciResult res = {.status = XiguaRearCameraCciOk};
    if (input->camera_id == XiguaCameraIdFront) {
        if (gain > 4096u) gain = 4096u;
        uint32_t cit = exposure_lines < 16u ? 16u : (exposure_lines > 2990u ? 2990u : exposure_lines);
        uint32_t reg = gain >> 3;
        if (reg < 0x0020u) reg = 0x0020u;
        if (reg > 0x0200u) reg = 0x0200u;
        const XiguaRearCameraCciWrite writes[2] = {
            {0x0202u, (uint16_t)cit, 2u, 0u},
            {0x0204u, (uint16_t)reg, 2u, 0u},
        };
        res = xigua_rear_camera_cci_apply(input->cci, input->cci_version, writes, 2u);
    } else {
        const bool rear = (input->camera_id == XiguaCameraIdRear);
        const uint32_t max_g = rear ? 16384u : 4096u;
        const uint32_t max_cit = rear ? 4070u : 2448u;
        const uint32_t gbase = rear ? 16384u : 1024u;
        const uint32_t rmax = rear ? 16128u : 960u;
        if (gain > max_g) gain = max_g;
        uint32_t cit = exposure_lines < 16u ? 16u : (exposure_lines > max_cit ? max_cit : exposure_lines);
        uint32_t reg = gbase - (gbase * 256u) / gain;
        if (reg > rmax) reg = rmax;
        const XiguaRearCameraCciWrite writes[6] = {
            {0x0104u, 0x0001u, 1u, 0u},
            {0x0202u, (uint16_t)(cit >> 8), 1u, 0u},
            {0x0203u, (uint16_t)(cit & 0xffu), 1u, 0u},
            {0x0204u, (uint16_t)(reg >> 8), 1u, 0u},
            {0x0205u, (uint16_t)(reg & 0xffu), 1u, 0u},
            {0x0104u, 0x0000u, 1u, 0u},
        };
        res = xigua_rear_camera_cci_apply(input->cci, input->cci_version, writes, 6u);
    }
    if (res.status != XiguaRearCameraCciOk)
        CAPTURE_LOG("X27CAM ae c=%u err=%d\n", input->camera_id, res.status);
    if (requires_reset && res.requires_reset)
        *requires_reset = true;
    return !res.requires_reset;
}

static void receive_frames(const XiguaRearCameraCaptureInput *input, XiguaRearCameraCaptureResult *result)
{
    result->status = XiguaCameraCaptureTimeout;
    unsigned remaining = input->frame_polls;
#ifdef XIGUA27_MODEM_RUNTIME
    unsigned idle_ms = 0;
#else
    uint64_t spare = input->rdi->iova + 2u * (uint64_t)XiguaRearCameraRaw10Bytes;
#endif
    while (remaining--) {
        if (input->stop_requested && input->stop_requested(input->stream_context)) {
            result->status = XiguaCameraCaptureOk;
            return;
        }
        XiguaRearCameraRdiStatus status = xigua_rear_camera_rdi_poll(input->mmio, &result->rdi);
        if (status == XiguaCameraRdiPending) {
#ifdef XIGUA27_MODEM_RUNTIME
            if (idle_ms >= 26u && idle_ms < 40u) {
                input->delay_us(input->mmio->context, 50);
                if (!(remaining & 15u))
                    ++idle_ms;
            } else {
                IOSleep(1);
                ++idle_ms;
            }
#else
            input->delay_us(input->mmio->context, 50);
#endif
            continue;
        }
        if (status != XiguaCameraRdiOk) {
            result->status = XiguaCameraCaptureReceiver;
            return;
        }
#ifndef XIGUA27_MODEM_RUNTIME
        if (!input->on_frame) {
            result->frames_delivered = 1;
            result->status = XiguaCameraCaptureOk;
            return;
        }
#endif
        uint64_t consumed = (uint64_t)result->rdi.consumed_address << 8;
        uint64_t next_iova;
#ifdef XIGUA27_MODEM_RUNTIME
        uint32_t cslot = (uint32_t)((consumed - input->rdi->iova) / XiguaRearCameraRaw10Bytes);
        int nslot = input->pick_next_slot(input->stream_context, cslot);
        if (nslot < 0 || (unsigned)nslot >= XiguaRearCameraStreamSlots) {
            result->status = XiguaCameraCaptureConsumer;
            return;
        }
        next_iova = input->rdi->iova + (uint64_t)(unsigned)nslot * XiguaRearCameraRaw10Bytes;
#else
        next_iova = spare;
        if (input->pick_next_slot) {
            uint32_t cslot = (uint32_t)((consumed - input->rdi->iova) / XiguaRearCameraRaw10Bytes);
            int nslot = input->pick_next_slot(input->stream_context, cslot);
            if (nslot < 0 || (unsigned)nslot >= XiguaRearCameraStreamSlots) {
                result->status = XiguaCameraCaptureConsumer;
                return;
            }
            next_iova = input->rdi->iova + (uint64_t)(unsigned)nslot * XiguaRearCameraRaw10Bytes;
        }
        spare = consumed;
#endif
        if (xigua_rear_camera_rdi_queue(input->mmio, &result->rdi, next_iova) != XiguaCameraRdiOk) {
            result->status = XiguaCameraCaptureReceiver;
            return;
        }
        XiguaRearCameraFrameAction action = input->on_frame(input->stream_context, &result->rdi);
        if (action != XiguaCameraFrameContinue && action != XiguaCameraFrameStop) {
            result->status = XiguaCameraCaptureConsumer;
            return;
        }
        ++result->frames_delivered;
        if (action == XiguaCameraFrameStop) {
            result->status = XiguaCameraCaptureOk;
            return;
        }
        if (input->poll_ae) {
            uint32_t exp_lines = 0, gain_x256 = 0;
            if (input->poll_ae(input->stream_context, &exp_lines, &gain_x256)) {
                bool need_reset = false;
                if (!apply_sensor_ae(input, exp_lines, gain_x256, &need_reset) || need_reset) {
                    result->retain_resources = true;
                    result->status = XiguaCameraCaptureStream;
                    return;
                }
            }
        }
        if (input->poll_focus && input->camera_id == XiguaCameraIdRear) {
            uint32_t lens_dac = 0;
            if (input->poll_focus(input->stream_context, &lens_dac)) {
                bool need_reset = false;
                if (!apply_actuator_focus(input, lens_dac, &need_reset) || need_reset) {
                    result->retain_resources = true;
                    result->status = XiguaCameraCaptureStream;
                    return;
                }
            }
        }
        remaining = input->frame_polls;
#ifdef XIGUA27_MODEM_RUNTIME
        idle_ms = 0;
#endif
    }
#ifdef XIGUA27_MODEM_RUNTIME
    uint32_t csid_top = 0, csid_rdi0 = 0, ife_bus0 = 0, ife_overflow = 0, ife_consumed = 0, phy_st = 0, phy_l0 = 0;
    const XiguaRearCameraRdiIo *io = input->mmio;
    bool readable = io->read(io->context, 0x0acb707c, &csid_top) &&
        io->read(io->context, 0x0acb70ec, &csid_rdi0) &&
        io->read(io->context, 0x0ac62c1c, &ife_bus0) &&
        io->read(io->context, 0x0ac62c68, &ife_overflow) &&
        io->read(io->context, 0x0ac64574, &ife_consumed) &&
        io->read(io->context, input->phy->phy_base + (input->phy->cphy ? 0x340u : 0x0b0u), &phy_st) &&
        io->read(io->context, input->phy->phy_base + (input->phy->cphy ? 0x358u : 0x0c0u), &phy_l0);
    CAPTURE_LOG("X27CAM to %u rx=%08x dn=%08x top=%08x rdi=%08x bus=%08x ovf=%08x con=%08x prg=%08x q=%08x phy=%08x/%08x\n",
        readable, result->rdi.rx_irq, result->rdi.done_irq, csid_top, csid_rdi0, ife_bus0, ife_overflow,
        ife_consumed, result->rdi.programmed_address, result->rdi.queued_address, phy_st, phy_l0);
#endif
}

XiguaRearCameraCaptureResult xigua_rear_camera_capture(
    const XiguaRearCameraCaptureInput *input)
{
    XiguaRearCameraCaptureResult result = {.status = XiguaCameraCaptureInvalid};
    if (!input || !input->cci || !input->cci_version || !input->mode ||
        !input->mode->width || !input->mode->height ||
        !input->mode->stream_on || !input->mode->stream_on_count ||
        !input->mode->stream_off || !input->mode->stream_off_count ||
        !input->mmio || !input->delay_us || !input->phy || !input->rdi ||
        !input->receiver_stopped || !input->frame_polls ||
        (input->stop_requested && !input->on_frame) ||
        (input->on_frame && input->rdi->mapped_bytes != XiguaRearCameraStreamSlots * XiguaRearCameraRaw10Bytes))
        return result;

    const XiguaRearCameraMode *mode = input->mode;
    result.status = XiguaCameraCaptureConfigure;
    result.sensor = xigua_rear_camera_cci_configure(input->cci, input->cci_version,
        mode->initialization, mode->initialization_count, mode->settings,
        mode->settings_count, mode->width, mode->height);
    if (result.sensor.status != XiguaRearCameraCciOk) {
        if (result.sensor.requires_reset) {
            result.retain_resources = true;
            return result;
        }
        goto stop_receiver;
    }

    if (input->camera_id == XiguaCameraIdRear && input->on_frame) {
        bool af_reset = false;
        if (!init_rear_actuator(input, &af_reset) || af_reset) {
            result.retain_resources = true;
            return result;
        }
    }

    result.status = XiguaCameraCapturePhy;
    if (xigua_rear_camera_phy_start(input->mmio, input->delay_us,
        input->phy, &result.phy) != XiguaCameraPhyOk)
        goto stop_receiver;

    result.status = XiguaCameraCaptureReceiver;
    if (xigua_rear_camera_rdi_start(input->mmio, input->rdi,
        &result.rdi) != XiguaCameraRdiOk)
        goto stop_receiver;
    if (input->on_frame && xigua_rear_camera_rdi_queue(input->mmio, &result.rdi,
        input->rdi->iova + XiguaRearCameraRaw10Bytes) != XiguaCameraRdiOk)
        goto stop_receiver;

    result.status = XiguaCameraCaptureStream;
    result.stream_start = xigua_rear_camera_cci_apply(input->cci, input->cci_version,
        mode->stream_on, mode->stream_on_count);
    if (result.stream_start.requires_reset) {
        result.retain_resources = true;
        return result;
    }
    if (result.stream_start.status == XiguaRearCameraCciOk)
        receive_frames(input, &result);

    CAPTURE_VLOG("X27CAM stream-off\n");
    result.stream_stop = xigua_rear_camera_cci_apply(input->cci, input->cci_version,
        mode->stream_off, mode->stream_off_count);
    CAPTURE_VLOG("X27CAM stream-off=%d\n", result.stream_stop.status);
    if (result.stream_stop.status != XiguaRearCameraCciOk) {
        result.status = XiguaCameraCaptureCleanup;
        result.retain_resources = true;
        return result;
    }

stop_receiver:
    CAPTURE_VLOG("X27CAM csid-stop=%u\n", result.rdi.state);
    if (result.rdi.state != XiguaCameraRdiIdle &&
        xigua_rear_camera_rdi_stop(input->mmio, input->delay_us, &result.rdi) != XiguaCameraRdiOk)
        goto retain;
    CAPTURE_VLOG("X27CAM csid-rst=%08x\n", result.rdi.reset_irq);
    if (result.phy != XiguaCameraPhyIdle &&
        xigua_rear_camera_phy_stop(input->mmio, input->delay_us,
            input->phy, &result.phy) != XiguaCameraPhyOk)
        goto retain;
    CAPTURE_VLOG("X27CAM phy-stop\n");
    if (!input->receiver_stopped(input->dma_context, input->rdi->iova, input->rdi->mapped_bytes,
            !input->on_frame && result.status == XiguaCameraCaptureOk))
        goto retain;

    if (!input->on_frame && result.status == XiguaCameraCaptureOk)
        result.frame_bytes = result.rdi.frame_bytes;
    return result;

retain:
    result.status = XiguaCameraCaptureCleanup;
    result.retain_resources = true;
    return result;
}
