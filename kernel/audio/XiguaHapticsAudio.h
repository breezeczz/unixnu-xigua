// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef XIGUA_HAPTICS_AUDIO_H
#define XIGUA_HAPTICS_AUDIO_H

#include <stdint.h>

#define XIGUA_HAPTICS_SERVICE "AHSFirmwareReadyNotifier"
#define XIGUA_HAPTICS_PERIOD_US 7692u
#define XIGUA_HAPTICS_PACKET_SAMPLES 32u
#define XIGUA_HAPTICS_STREAM_FILL 12u

enum {
    XiguaHapticsSubmit = 0,
    XiguaHapticsCancel,
    XiguaHapticsRouteResult,
    XiguaHapticsRegistrationResult,
};

struct XiguaHapticsRouteStatus {
    uint32_t device;
    int32_t status;
};

enum {
    XiguaHapticsReadPlugInDevices = 1u << 0,
    XiguaHapticsReadDeviceUID = 1u << 1,
    XiguaHapticsReadDeviceStreams = 1u << 2,
    XiguaHapticsReadStreamFormat = 1u << 3,
    XiguaHapticsReadDeviceAlive = 1u << 4,
};

enum {
    XiguaHapticsLookupPlugIn = 1u << 0,
    XiguaHapticsLookupScopedUID = 1u << 1,
    XiguaHapticsLookupDeviceList = 1u << 2,
    XiguaHapticsLookupSystemUID = 1u << 3,
};

struct XiguaHapticsRegistrationStatus {
    uint32_t property_queries;
    uint32_t lookup_attempts;
    uint32_t plugin;
    int32_t plugin_status;
    struct XiguaHapticsRouteStatus scoped_uid;
    struct XiguaHapticsRouteStatus device_list;
    uint32_t device_list_bytes;
    struct XiguaHapticsRouteStatus system_uid;
};

#ifdef __cplusplus
extern "C" {
#endif

// The caller supplies up to capacity samples. A negative result stops playback.
typedef int (*XiguaHapticsRefill)(void *context, uint8_t *samples, unsigned capacity);
int xigua27_haptics_play_stream(const uint8_t *samples, unsigned count,
    XiguaHapticsRefill refill, void *context);
int xigua27_haptics_check_hardware(void);
int xigua27_haptics_start_service(void);
void xigua27_haptics_enqueue_sample(uint8_t amplitude);
void xigua27_haptics_cancel(void);
void xigua27_haptics_reset_cancel(void);
extern int xigua27_haptics_audio_ready;

#ifdef __cplusplus
}
#endif
#endif
