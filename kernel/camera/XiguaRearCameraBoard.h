/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_BOARD_H
#define XIGUA_REAR_CAMERA_BOARD_H

#include "XiguaRearCameraCci.h"
#include "XiguaRearCameraTransport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    XiguaCameraAnalog,        /* Rear VANA: L3M 2.8V */
    XiguaCameraIo,            /* Shared VIO: L10B 1.8V */
    XiguaCameraDigital,       /* Rear VDIG: L1M 1.104V */
    XiguaCameraAuxiliary1,    /* Rear Custom1: L5M 1.8V */
    XiguaCameraAuxiliary2,    /* Rear Custom2: L7M 2.8V */
    XiguaCameraPhy1200,       /* Shared CSIPHY 1.2V: L3E */
    XiguaCameraPhy900,        /* Shared CSIPHY 0.9V: L1E */
    XiguaCameraFrontAnalog,      /* Front VANA: L4M 2.8V */
    XiguaCameraFrontDigital,     /* Front VDIG: PM8550VS_C GPIO4 1.056V */
    XiguaCameraUltraWideAnalog,  /* UltraWide VANA: L6M 2.85V */
    XiguaCameraUltraWideDigital, /* UltraWide VDIG: L2M 1.2V */
    XiguaCameraRailCount,
} XiguaRearCameraRail;

typedef struct {
    void *context;
    bool (*read)(void *context, uintptr_t address, uint32_t *value);
    bool (*write)(void *context, uintptr_t address, uint32_t value);
    void (*delay_us)(void *context, unsigned microseconds);
    /* Return false on an unconfirmed vote. Retain its ownership until reset. */
    bool (*set_rail)(void *context, XiguaRearCameraRail rail, bool enable);
} XiguaRearCameraBoardIo;

typedef enum {
    XiguaCameraBoardOk,
    XiguaCameraBoardInvalid,
    XiguaCameraBoardUnpowered,
    XiguaCameraBoardIrqOwned,
    XiguaCameraBoardClock,
    XiguaCameraBoardPins,
    XiguaCameraBoardSupply,
    XiguaCameraBoardController,
    XiguaCameraBoardSensor,
    XiguaCameraBoardRestore,
} XiguaRearCameraBoardStatus;

typedef struct {
    XiguaRearCameraBoardStatus status;
    XiguaRearCameraCciResult cci;
    bool retain_power;
    bool cci_access_fault;
} XiguaRearCameraBoardResult;

typedef struct {
    const XiguaRearCameraCciWrite *initialization;
    size_t initialization_count;
    const XiguaRearCameraCciWrite *settings;
    size_t settings_count;
    const XiguaRearCameraCciWrite *stream_on;
    size_t stream_on_count;
    const XiguaRearCameraCciWrite *stream_off;
    size_t stream_off_count;
    uint16_t width;
    uint16_t height;
    size_t frame_bytes;
} XiguaRearCameraMode;

typedef XiguaRearCameraCciResult (*XiguaRearCameraSensorOperation)(void *context,
    const XiguaRearCameraCciIo *cci, uint32_t version, bool *retain_power);

XiguaRearCameraBoardResult xigua_rear_camera_board_run_camera(
    const XiguaRearCameraBoardIo *io, uint32_t camera_id, uint32_t cci_clock_hz,
    XiguaRearCameraSensorOperation operation, void *context);

XiguaRearCameraBoardResult xigua_rear_camera_board_run_at_rate(
    const XiguaRearCameraBoardIo *io, uint32_t cci_clock_hz,
    XiguaRearCameraSensorOperation operation, void *context);

XiguaRearCameraBoardResult xigua_rear_camera_board_run(
    const XiguaRearCameraBoardIo *io,
    XiguaRearCameraSensorOperation operation, void *context);

XiguaRearCameraBoardResult xigua_rear_camera_board_probe(
    const XiguaRearCameraBoardIo *io);

#ifdef __cplusplus
}
#endif

#endif
