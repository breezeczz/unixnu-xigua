/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_TRANSPORT_H
#define XIGUA_REAR_CAMERA_TRANSPORT_H

#include <stdint.h>

/* Matches CMCapture 24A446 Entry #0 ("AppleCamera" -> /System/Library/MediaCapture/ISP.mediacapture)
 * and cameracaptured's stock entitlement ("AppleCameraUserClient"). */
#define XIGUA_REAR_CAMERA_SERVICE "AppleCamera"

enum {
    XiguaCameraIdRear = 0,
    XiguaCameraIdFront = 1,
    XiguaCameraIdUltraWide = 2,
    XiguaCameraCount = 3,
};

enum {
    XiguaCameraTransportVersion = 2,
    XiguaCameraTransportTraceType = 3,
    XiguaCameraTransportSlots = 4,
    /* Rear Main (Sony IMX890, Mode 1: 4096x3072 RAW10) */
    XiguaCameraTransportWidth = 4096,
    XiguaCameraTransportHeight = 3072,
    XiguaCameraTransportStride = 5120,
    XiguaCameraTransportFrameBytes = XiguaCameraTransportStride * XiguaCameraTransportHeight,
    /* Front (Samsung S5K3P9, Mode 1: 2304x1728 RAW10) */
    XiguaCameraFrontWidth = 2304,
    XiguaCameraFrontHeight = 1728,
    XiguaCameraFrontStride = 2880,
    XiguaCameraFrontFrameBytes = XiguaCameraFrontStride * XiguaCameraFrontHeight,
    /* Rear Ultra Wide (Sony IMX355, Mode 0: 3264x2448 RAW10) */
    XiguaCameraUltraWideWidth = 3264,
    XiguaCameraUltraWideHeight = 2448,
    XiguaCameraUltraWideStride = 4080,
    XiguaCameraUltraWideFrameBytes = XiguaCameraUltraWideStride * XiguaCameraUltraWideHeight,
    /* Shared mapping accommodates the largest sensor frame per slot. */
    XiguaCameraTransportMappingBytes = XiguaCameraTransportSlots * XiguaCameraTransportFrameBytes,
    XiguaCameraTransportMemoryFrames = 0,
};

enum {
    XiguaCameraFlashOff = 0,
    XiguaCameraFlashTorch = 1,
    XiguaCameraFlashStrobe = 2,
};

/* Scalar methods with the counts in their namesake client dispatch. A
 * successful dequeue returns a read-only slot until release(slot, sequence). */
enum {
    XiguaCameraTransportInfo,       /* out: version, slots, max frame bytes */
    XiguaCameraTransportStart,      /* in: camera_id (0=rear, 1=front, 2=ultrawide) */
    XiguaCameraTransportStop,
    XiguaCameraTransportDequeue,    /* out: slot, sequence, host ticks */
    XiguaCameraTransportRelease,    /* in: slot, sequence */
    XiguaCameraTransportStatus,     /* out: running, native errno, dropped */
    XiguaCameraTransportTrace,      /* in: tag, value */
    XiguaCameraTransportSetAe,      /* in: exposure_lines, analog_gain_x256 */
    XiguaCameraTransportSetFocus,   /* in: lens_dac (0..1023 for JD5516W VCM) */
    XiguaCameraTransportSetFlash,   /* in: mode (0=off,1=torch,2=strobe), total_ma, duration_ms */
};

#endif
