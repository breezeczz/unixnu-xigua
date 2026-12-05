/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_SAMPLE_BUFFER_H
#define XIGUA_REAR_CAMERA_SAMPLE_BUFFER_H

#include <CoreMedia/CMSampleBuffer.h>
#include <CoreVideo/CVPixelBufferPool.h>

#include "XiguaRearCameraRaw10.h"

typedef struct XiguaRearCameraOutput XiguaRearCameraOutput;
typedef void (^XiguaCameraPixelHandler)(CVPixelBufferRef, CMTime);

/* Retain the capture graph's IOSurface pool for one negotiated output. */
OSStatus xigua_camera_output_create(CVPixelBufferPoolRef pool, size_t sensor_width, size_t sensor_height,
    XiguaRaw10Scale scale, int32_t maximum_buffers, XiguaRearCameraOutput **output);
/* The caller owns the pool's global allocation policy. Its capture-stream
 * retain count is not a cap on buffers retained elsewhere in the graph. */
OSStatus xigua_camera_output_create_for_caller_pool(CVPixelBufferPoolRef pool,
    size_t sensor_width, size_t sensor_height, XiguaRaw10Scale scale,
    int32_t capture_retain_count, XiguaRearCameraOutput **output);
void xigua_camera_output_destroy(XiguaRearCameraOutput *output);

/* Call the capture graph's PixelBufferHandler synchronously. The stream
 * owns the block and the RAW frame until delivery returns. */
OSStatus xigua_camera_output_deliver(const XiguaRearCameraOutput *output,
    const XiguaRaw10Frame *frame, const XiguaRaw10ColorCurve *curve,
    CMTime presentation_time, CFStringRef metadata_key, CFDictionaryRef metadata,
    XiguaCameraPixelHandler handler);

/* The producer holds the completed RAW10 frame until this function returns.
 * On success the caller owns the sample and the pixel buffer stays in use
 * until its last reference is released. Timestamps use the capture clock. */
OSStatus xigua_camera_output_copy_sample(const XiguaRearCameraOutput *output,
    const XiguaRaw10Frame *frame, const XiguaRaw10ColorCurve *curve,
    CMTime presentation_time, CMTime duration, CMSampleBufferRef *sample);

#endif
