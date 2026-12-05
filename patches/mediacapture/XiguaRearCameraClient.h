/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_CLIENT_H
#define XIGUA_REAR_CAMERA_CLIENT_H

#include "XiguaRearCameraRaw10.h"

#include <CoreMedia/CMTime.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct XiguaCameraConnection XiguaCameraConnection;

typedef struct {
    XiguaRaw10Frame raw;
    CMTime presentation_time;
    uint64_t sequence;
    uint64_t slot;
} XiguaCameraFrame;

typedef struct {
    bool running;
    int native_error;
    uint64_t dropped;
} XiguaCameraConnectionStatus;

bool xigua_camera_connection_available(void);
IOReturn xigua_camera_connection_open(XiguaCameraConnection **connection);
void xigua_camera_connection_close(XiguaCameraConnection *connection);
IOReturn xigua_camera_connection_start(XiguaCameraConnection *connection, uint32_t camera_id);
IOReturn xigua_camera_connection_stop(XiguaCameraConnection *connection);
IOReturn xigua_camera_connection_status(XiguaCameraConnection *connection, XiguaCameraConnectionStatus *status);
IOReturn xigua_camera_connection_acquire(XiguaCameraConnection *connection, unsigned red_x,
    unsigned red_y, XiguaCameraFrame *frame);
IOReturn xigua_camera_connection_release(XiguaCameraConnection *connection, XiguaCameraFrame *frame);
IOReturn xigua_camera_connection_set_ae(XiguaCameraConnection *connection,
    uint32_t exposure_lines, uint32_t analog_gain_x256);
IOReturn xigua_camera_connection_set_focus(XiguaCameraConnection *connection, uint32_t lens_dac);
IOReturn xigua_camera_set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms);
void xigua_camera_klog(uint32_t tag, uint32_t value);

#endif
