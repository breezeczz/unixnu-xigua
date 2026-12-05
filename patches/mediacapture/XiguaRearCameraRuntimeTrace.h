/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_RUNTIME_TRACE_H
#define XIGUA_REAR_CAMERA_RUNTIME_TRACE_H

#include <stdint.h>
#include <syslog.h>

static inline void xigua_camera_trace_value(const char *label, uint32_t value)
{
    syslog(LOG_NOTICE, "X27CAM ISP %s=%u (0x%x)", label ? label : "?", value, value);
}

#endif
