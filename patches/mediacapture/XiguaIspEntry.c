/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraFigProvider.h"
#include <syslog.h>

/*
 * Official stock 24A446 CMCapture plugin factory symbol (Entry #0):
 *   IOKit service: "AppleCamera"
 *   Plugin path:   "/System/Library/MediaCapture/ISP.mediacapture"
 *   Factory:       "ISPCaptureDeviceCreate"
 */
__attribute__((visibility("default")))
XiguaFigStatus ISPCaptureDeviceCreate(XiguaFigAllocator allocator,
    XiguaFigDictionary options, XiguaFigObject *device)
{
    syslog(LOG_NOTICE, "X27CAM ISP: ISPCaptureDeviceCreate invoked (Plan B zero-patch plugin)");
    XiguaFigStatus status = xigua_camera_fig_create_device(allocator, options, device);
    syslog(LOG_NOTICE, "X27CAM ISP: ISPCaptureDeviceCreate status=%d device=%p",
        status, device ? (void *)*device : NULL);
    return status;
}
