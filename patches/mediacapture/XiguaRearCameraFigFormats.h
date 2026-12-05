/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_FIG_FORMATS_H
#define XIGUA_REAR_CAMERA_FIG_FORMATS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>

enum {
    XiguaCameraFigPrimary,
    XiguaCameraFigSecondary,
    XiguaCameraFigStill,
    XiguaCameraFigIntermediateTap,
    XiguaCameraFigOutputCount,
};

enum {
    XiguaCameraFigPhoto = 0,
    XiguaCameraFigVideo = 1,
    XiguaCameraFigFormatCount = 2,
};

CFArrayRef xigua_camera_fig_create_formats(const CFStringRef output_keys[XiguaCameraFigOutputCount],
    uint32_t camera_id);

#endif
