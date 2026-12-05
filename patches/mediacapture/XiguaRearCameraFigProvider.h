/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_FIG_PROVIDER_H
#define XIGUA_REAR_CAMERA_FIG_PROVIDER_H

#include "XiguaRearCameraFigAbi.h"

XiguaFigStatus xigua_camera_fig_create_device(XiguaFigAllocator allocator,
    XiguaFigDictionary options, XiguaFigObject *device);

#endif
