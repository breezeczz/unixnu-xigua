/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraFigFormats.h"
#include "XiguaRearCameraTransport.h"

#include <CoreMedia/CMFormatDescription.h>
#include <CoreVideo/CVPixelBuffer.h>
#include <math.h>
#include <stdbool.h>

static CFMutableDictionaryRef dictionary(void)
{
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
}

static bool number(CFMutableDictionaryRef dict, CFStringRef key, double value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &value);
    if (!n)
        return false;
    CFDictionarySetValue(dict, key, n);
    CFRelease(n);
    return true;
}

static CFArrayRef output_pixel_formats(void)
{
    const int32_t formats[] = {
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
    };
    CFNumberRef full = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[0]);
    CFNumberRef video = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[1]);
    const void *values[] = {full, video};
    CFArrayRef result = full && video ? CFArrayCreate(NULL, values, 2, &kCFTypeArrayCallBacks) : NULL;
    if (video) CFRelease(video);
    if (full) CFRelease(full);
    return result;
}

static CFDictionaryRef output_format(CFArrayRef pixels, int32_t width, int32_t height)
{
    CFMutableDictionaryRef result = dictionary();
    if (!result)
        return NULL;
    CFDictionarySetValue(result, CFSTR("SupportedPixelFormats"), pixels);
    if (!number(result, CFSTR("NativeWidth"), width) ||
        !number(result, CFSTR("NativeHeight"), height) ||
        !number(result, CFSTR("MaxDownscaleFactor"), 32) ||
        !number(result, CFSTR("MaxScaleFactor"), 2) ||
        !number(result, CFSTR("MinScaleFactor"), 1.0 / 32) ||
        !number(result, CFSTR("OutputWidthAlignmentRequirement"), 2)) {
        CFRelease(result);
        return NULL;
    }
    return result;
}

/*
 * Report exact FigCaptureStreamFormats matching our dual-camera D94 AVCaptureSession.plist:
 *   Back Camera (IMX890):  Photo = 4096x3072 @ 30fps, Video-30 = 4096x2304 @ 30fps
 *   Front Camera (S5K3P9): Photo = 2304x1728 @ 30fps, Video-30 = 2304x1296 @ 30fps
 */
static CFDictionaryRef sensor_format(const CFStringRef output_keys[XiguaCameraFigOutputCount],
    CFArrayRef pixels, int32_t sensor_w, int32_t sensor_h, int32_t crop_h, double fov)
{
    CFMutableDictionaryRef result = dictionary();
    CFMutableDictionaryRef outputs = dictionary();
    CMVideoFormatDescriptionRef description = NULL;
    if (!result || !outputs || CMVideoFormatDescriptionCreate(NULL,
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, sensor_w,
        crop_h, NULL, &description))
        goto fail;

    for (unsigned i = 0; i < XiguaCameraFigOutputCount; ++i) {
        CFDictionaryRef output = output_format(pixels, sensor_w, crop_h);
        if (!output)
            goto fail;
        CFDictionarySetValue(outputs, output_keys[i], output);
        CFRelease(output);
    }
    CFDictionarySetValue(result, CFSTR("FormatDescription"), description);
    CFDictionarySetValue(result, CFSTR("SupportedOutputs"), outputs);
    CFDictionarySetValue(result, CFSTR("VideoIsBinned"), kCFBooleanFalse);
    if (!number(result, CFSTR("SensorWidth"), sensor_w) ||
        !number(result, CFSTR("SensorHeight"), sensor_h) ||
        !number(result, CFSTR("VideoMaxWidth"), sensor_w) ||
        !number(result, CFSTR("VideoMaxHeight"), crop_h) ||
        !number(result, CFSTR("SensorCropWidth"), sensor_w) ||
        !number(result, CFSTR("SensorCropHeight"), crop_h) ||
        !number(result, CFSTR("PreGDCSensorCropWidth"), sensor_w) ||
        !number(result, CFSTR("PreGDCSensorCropHeight"), crop_h) ||
        !number(result, CFSTR("PostGDCCropWidth"), sensor_w) ||
        !number(result, CFSTR("PostGDCCropHeight"), crop_h) ||
        !number(result, CFSTR("GeometricDistortionCorrectedNativeWidth"), sensor_w) ||
        !number(result, CFSTR("GeometricDistortionCorrectedNativeHeight"), crop_h) ||
        !number(result, CFSTR("VideoRawBitDepth"), 10) ||
        !number(result, CFSTR("VideoFieldOfView"), fov) ||
        !number(result, CFSTR("VideoMinFrameRate"), 1) ||
        !number(result, CFSTR("VideoMaxFrameRate"), 30))
        goto fail;
    CFRelease(description);
    CFRelease(outputs);
    return result;

fail:
    if (description) CFRelease(description);
    if (outputs) CFRelease(outputs);
    if (result) CFRelease(result);
    return NULL;
}

CFArrayRef xigua_camera_fig_create_formats(const CFStringRef output_keys[XiguaCameraFigOutputCount],
    uint32_t camera_id)
{
    for (unsigned i = 0; i < XiguaCameraFigOutputCount; ++i)
        if (!output_keys[i])
            return NULL;
    CFArrayRef pixels = output_pixel_formats();
    if (!pixels)
        return NULL;

    int32_t sw = (camera_id == XiguaCameraIdFront) ? XiguaCameraFrontWidth :
        ((camera_id == XiguaCameraIdUltraWide) ? XiguaCameraUltraWideWidth : XiguaCameraTransportWidth);
    int32_t sh = (camera_id == XiguaCameraIdFront) ? XiguaCameraFrontHeight :
        ((camera_id == XiguaCameraIdUltraWide) ? XiguaCameraUltraWideHeight : XiguaCameraTransportHeight);
    int32_t video_h = (sw * 9 / 16) & ~1;
    double fov = (camera_id == XiguaCameraIdFront) ? 72.0 :
        ((camera_id == XiguaCameraIdUltraWide) ? 112.0 : 68.5);

    CFDictionaryRef photo = sensor_format(output_keys, pixels, sw, sh, sh, fov);
    CFDictionaryRef video = sensor_format(output_keys, pixels, sw, sh, video_h, fov);
    const void *values[XiguaCameraFigFormatCount] = {photo, video};
    CFArrayRef result = photo && video ?
        CFArrayCreate(NULL, values, XiguaCameraFigFormatCount, &kCFTypeArrayCallBacks) : NULL;
    if (video) CFRelease(video);
    if (photo) CFRelease(photo);
    CFRelease(pixels);
    return result;
}
