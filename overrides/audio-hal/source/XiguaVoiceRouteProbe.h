/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_VOICE_ROUTE_PROBE_H
#define XIGUA_VOICE_ROUTE_PROBE_H
#include <stdint.h>
#define XIGUA_VOICE_ROUTE_PROBE_OFFSET 1600u
#define XIGUA_VOICE_ROUTE_PROBE_VERSION 1u
enum {
    XiguaVoiceUIDCodec=1, XiguaVoiceUIDBaseband=2, XiguaVoiceUIDSpeaker=4,
    XiguaVoiceUIDReceiver=8, XiguaVoiceUIDMic=16, XiguaVoiceUIDHaptics=32,
};
typedef struct {
    uint32_t ready, version, bytes, mg_api;
    int32_t has_baseband, list_status;
    uint32_t raw_count, uid_mask, uid_failures, codec_id, baseband_id;
    uint32_t codec_bb2w_global, codec_bb2w_output, codec_w2bb_global, codec_w2bb_input;
    uint32_t baseband_clock_source, baseband_clock_sources;
} XiguaVoiceRouteProbe;
#endif
