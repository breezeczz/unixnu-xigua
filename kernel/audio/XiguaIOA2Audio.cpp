// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thin xigua (OnePlus Ace 2 Pro / SM8550) board adapter for NativeIOA2Audio.
// Keeps the existing XiguaIOA2Audio.h C ABI intact for XiguaAudioPcm.cpp and
// XiguaAudioPlayback27.cpp while keeping board policy (x27-hap boot-arg,
// 19.2 MHz ZTS slew, PM8550B HAP525 envelope bucket, and XiguaHaptics* hooks)
// strictly inside the device repository.

#include "NativeIOA2Audio.h"
#include "XiguaHapticsAudio.h"
#include "XiguaIOA2Audio.h"

#include <pexpert/pexpert.h>
#include <stddef.h>

static_assert(sizeof(XiguaIOA2SharedState) == sizeof(NativeIOA2SharedState),
              "XiguaIOA2SharedState size drift");
static_assert(alignof(XiguaIOA2SharedState) == alignof(NativeIOA2SharedState),
              "XiguaIOA2SharedState alignment drift");
static_assert(static_cast<uint32_t>(XIGUA_IOA2_RATE) == static_cast<uint32_t>(NATIVE_IOA2_RATE),
              "rate mismatch");
static_assert(static_cast<uint32_t>(XIGUA_IOA2_RING_FRAMES) == static_cast<uint32_t>(NATIVE_IOA2_RING_FRAMES),
              "ring size mismatch");
static_assert(static_cast<uint32_t>(XIGUA_IOA2_ROUTE_SPEAKER) == static_cast<uint32_t>(NATIVE_IOA2_ROUTE_SPEAKER),
              "speaker route mismatch");
static_assert(static_cast<uint32_t>(XIGUA_IOA2_ROUTE_RECEIVER) == static_cast<uint32_t>(NATIVE_IOA2_ROUTE_RECEIVER),
              "receiver route mismatch");

#define CHECK_IOA2_FIELD(field)                                              \
    static_assert(__builtin_offsetof(XiguaIOA2SharedState, field) ==         \
                      __builtin_offsetof(NativeIOA2SharedState, field),      \
                  "XiguaIOA2SharedState offset mismatch: " #field)

CHECK_IOA2_FIELD(speaker_ring);
CHECK_IOA2_FIELD(receiver_ring);
CHECK_IOA2_FIELD(mic_ring);
CHECK_IOA2_FIELD(actuator_ring);
CHECK_IOA2_FIELD(published);
CHECK_IOA2_FIELD(speaker_running);
CHECK_IOA2_FIELD(receiver_running);
CHECK_IOA2_FIELD(mic_running);
CHECK_IOA2_FIELD(actuator_running);
CHECK_IOA2_FIELD(wanted_route);
CHECK_IOA2_FIELD(active_route);
CHECK_IOA2_FIELD(output_epoch);
CHECK_IOA2_FIELD(input_epoch);
CHECK_IOA2_FIELD(speaker_anchor_host);
CHECK_IOA2_FIELD(receiver_anchor_host);
CHECK_IOA2_FIELD(mic_anchor_host);
CHECK_IOA2_FIELD(actuator_anchor_host);
CHECK_IOA2_FIELD(speaker_volume);
CHECK_IOA2_FIELD(receiver_volume);
CHECK_IOA2_FIELD(speaker_starts);
CHECK_IOA2_FIELD(receiver_starts);
CHECK_IOA2_FIELD(mic_starts);
CHECK_IOA2_FIELD(actuator_starts);
CHECK_IOA2_FIELD(actuator_envelopes);
CHECK_IOA2_FIELD(actuator_peak);
CHECK_IOA2_FIELD(control_sets);
#undef CHECK_IOA2_FIELD

extern "C" {
volatile int32_t native_audio_service[8] = {};
struct XiguaIOA2SharedState g_xigua_ioa2_state = {};
}

namespace {

int xiguaActuatorStart(void *) {
    return xigua27_haptics_start_service();
}

void xiguaActuatorResetCancel(void *) {
    xigua27_haptics_reset_cancel();
}

void xiguaActuatorEnqueueSample(void *, uint8_t amplitude) {
    xigua27_haptics_enqueue_sample(amplitude);
}

void xiguaActuatorCancel(void *) {
    xigua27_haptics_cancel();
}

constexpr NativeIOA2ActuatorOps kXiguaActuatorOps = {
    .ctx = nullptr,
    .start = xiguaActuatorStart,
    .reset_cancel = xiguaActuatorResetCancel,
    .enqueue_sample = xiguaActuatorEnqueueSample,
    .cancel = xiguaActuatorCancel,
};

} // namespace

extern "C" int xigua_ioa2_audio_publish(uint32_t initial_route) {
    NativeIOA2Config cfg = {};
    native_ioa2_config_init_defaults(&cfg);
    cfg.initial_route = initial_route;
    cfg.endpoint_mask = NATIVE_IOA2_EP_ALL;
    cfg.speaker_channels = 2u;
    cfg.receiver_channels = 1u;
    cfg.mic_channels = 1u;
    cfg.out_latency_frames = XIGUA_IOA2_OUT_LATENCY_FRAMES;
    cfg.out_safety_frames = XIGUA_IOA2_OUT_SAFETY_FRAMES;
    cfg.in_latency_frames = XIGUA_IOA2_IN_LATENCY_FRAMES;
    cfg.in_safety_frames = XIGUA_IOA2_IN_SAFETY_FRAMES;
    native_ioa2_config_set_slew_19_2mhz(&cfg);
    cfg.service_counters = native_audio_service;

    unsigned hapEnabled = 0;
    if (PE_parse_boot_argn("x27-hap", &hapEnabled, sizeof(hapEnabled)) && hapEnabled == 1u) {
        cfg.enable_actuator = true;
        cfg.actuator_latency_frames = XIGUA_IOA2_ACTUATOR_LATENCY_FRAMES;
        cfg.actuator_safety_frames = XIGUA_IOA2_ACTUATOR_SAFETY_FRAMES;
        cfg.actuator_bucket_frames = XIGUA_IOA2_ACTUATOR_BUCKET_FRAMES;
        cfg.actuator_ops = &kXiguaActuatorOps;
    }

    return native_ioa2_audio_publish_into(
        &cfg, reinterpret_cast<NativeIOA2SharedState *>(&g_xigua_ioa2_state));
}

extern "C" void xigua_ioa2_audio_withdraw(void) {
    native_ioa2_audio_withdraw();
}

extern "C" void xigua_ioa2_audio_tick(void) {
    native_ioa2_audio_tick();
}

extern "C" void xigua_ioa2_on_output_dma(uint32_t route, uint64_t dma_frames, uint64_t now_host) {
    native_ioa2_on_output_dma(route, dma_frames, now_host);
}

extern "C" void xigua_ioa2_on_input_dma(uint64_t dma_frames, uint64_t now_host) {
    native_ioa2_on_input_dma(dma_frames, now_host);
}

extern "C" uint64_t xigua_ioa2_client_output_pos(uint32_t route) {
    return native_ioa2_client_output_pos(route);
}

extern "C" uint32_t xigua_ioa2_volume_q15(uint32_t vol_0_100) {
    return native_ioa2_volume_q15(vol_0_100);
}
