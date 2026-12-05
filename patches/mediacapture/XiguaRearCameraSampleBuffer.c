/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraSampleBuffer.h"
#include "XiguaRearCameraClient.h"
#include "XiguaRearCameraRuntimeTrace.h"

#include <CoreVideo/CVPixelBufferIOSurface.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <syslog.h>

struct XiguaRearCameraOutput {
    CVPixelBufferPoolRef pool;
    CFDictionaryRef allocation_limit;
    CMVideoFormatDescriptionRef format;
    size_t sensor_width;
    size_t sensor_height;
    size_t width;
    size_t height;
    OSType pixel_format;
    XiguaRaw10Scale scale;
    unsigned observations;
};

static void attach_color_description(CVPixelBufferRef buffer)
{
    CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey,
        kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey,
        kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey,
        kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
}

static CFDictionaryRef allocation_limit(int32_t maximum_buffers)
{
    CFNumberRef limit = CFNumberCreate(NULL, kCFNumberSInt32Type, &maximum_buffers);
    if (!limit)
        return NULL;
    const void *key = kCVPixelBufferPoolAllocationThresholdKey;
    const void *value = limit;
    CFDictionaryRef attributes = CFDictionaryCreate(NULL, &key, &value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(limit);
    return attributes;
}

static OSStatus allocate_pixel_buffer(const XiguaRearCameraOutput *output, CVPixelBufferRef *buffer)
{
    if (output->allocation_limit)
        return CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, output->pool,
            output->allocation_limit, buffer);
    return CVPixelBufferPoolCreatePixelBuffer(NULL, output->pool, buffer);
}

static OSStatus create_output(CVPixelBufferPoolRef pool, size_t sensor_width, size_t sensor_height,
    XiguaRaw10Scale scale, int32_t maximum_buffers, bool caller_managed,
    XiguaRearCameraOutput **output)
{
    if (!output)
        return kCMFormatDescriptionError_InvalidParameter;
    *output = NULL;
    if (!pool || CFGetTypeID(pool) != CVPixelBufferPoolGetTypeID() ||
        (scale != XiguaRaw10FullSize && scale != XiguaRaw10HalfSize) ||
        !sensor_width || sensor_width % 4 || !sensor_height ||
        sensor_height % (2 * (size_t)scale) || sensor_width / scale > INT32_MAX ||
        sensor_height / scale > INT32_MAX || maximum_buffers <= 0)
        return kCMFormatDescriptionError_InvalidParameter;

    XiguaRearCameraOutput *result = calloc(1, sizeof(*result));
    if (!result)
        return kCMFormatDescriptionError_AllocationFailed;
    result->sensor_width = sensor_width;
    result->sensor_height = sensor_height;
    result->scale = scale;
    result->pool = CVPixelBufferPoolRetain(pool);
    result->allocation_limit = caller_managed ? NULL : allocation_limit(maximum_buffers);
    if (!caller_managed && !result->allocation_limit) {
        xigua_camera_output_destroy(result);
        return kCMFormatDescriptionError_AllocationFailed;
    }

    CVPixelBufferRef example = NULL;
    OSStatus status = allocate_pixel_buffer(result, &example);
    if (status)
        goto fail;
    result->width = CVPixelBufferGetWidth(example);
    result->height = CVPixelBufferGetHeight(example);
    result->pixel_format = CVPixelBufferGetPixelFormatType(example);
    /* Keep live preview/video outputs on fast 4-sample half-res Bayer demosaic to prevent
     * CPU starvation on Front 2304x1728 -> 1652x1240; reserve FullSize for full-res Stills. */
    if (result->scale == XiguaRaw10HalfSize &&
        (result->width >= sensor_width || result->height >= sensor_height)) {
        result->scale = XiguaRaw10FullSize;
    }
    static bool observed_pool;
    if (!__atomic_exchange_n(&observed_pool, true, __ATOMIC_RELAXED)) {
        xigua_camera_trace_value("PoolWidth", (uint32_t)result->width);
        xigua_camera_trace_value("PoolHeight", (uint32_t)result->height);
        xigua_camera_trace_value("PoolFormat", result->pixel_format);
        xigua_camera_trace_value("PoolCallerManaged", caller_managed);
        xigua_camera_trace_value("PoolCaptureRetainCount", (uint32_t)maximum_buffers);
    }
    bool nv12_8 = result->pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
        result->pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    bool nv12_10 = result->pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
        result->pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    syslog(LOG_NOTICE, "X27CAM ISP: pool %zux%zu fmt=%08x scale=%u nv12=%u/%u",
        result->width, result->height, (unsigned)result->pixel_format,
        (unsigned)result->scale, (unsigned)nv12_8, (unsigned)nv12_10);
    if ((nv12_8 || nv12_10) && CVPixelBufferGetIOSurface(example) && CVPixelBufferGetPlaneCount(example) == 2 &&
        result->width && result->height && !((result->width | result->height) & 1u) &&
        result->width <= INT32_MAX && result->height <= INT32_MAX) {
        attach_color_description(example);
        status = CMVideoFormatDescriptionCreateForImageBuffer(NULL, example, &result->format);
    } else {
        status = kCVReturnInvalidPixelBufferAttributes;
    }
    CVPixelBufferRelease(example);
    if (status)
        goto fail;
    *output = result;
    return 0;

fail:
    xigua_camera_output_destroy(result);
    return status;
}

OSStatus xigua_camera_output_create(CVPixelBufferPoolRef pool, size_t sensor_width, size_t sensor_height,
    XiguaRaw10Scale scale, int32_t maximum_buffers, XiguaRearCameraOutput **output)
{
    return create_output(pool,sensor_width,sensor_height,scale,maximum_buffers,false,output);
}

OSStatus xigua_camera_output_create_for_caller_pool(CVPixelBufferPoolRef pool,
    size_t sensor_width,size_t sensor_height,XiguaRaw10Scale scale,
    int32_t capture_retain_count,XiguaRearCameraOutput **output)
{
    return create_output(pool,sensor_width,sensor_height,scale,capture_retain_count,true,output);
}

void xigua_camera_output_destroy(XiguaRearCameraOutput *output)
{
    if (!output)
        return;
    if (output->format)
        CFRelease(output->format);
    if (output->allocation_limit)
        CFRelease(output->allocation_limit);
    if (output->pool)
        CVPixelBufferPoolRelease(output->pool);
    free(output);
}

static XiguaNv12Plane buffer_plane(CVPixelBufferRef buffer, size_t plane)
{
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    size_t height = CVPixelBufferGetHeightOfPlane(buffer, plane);
    if (!stride || height > SIZE_MAX / stride)
        return (XiguaNv12Plane){0};
    return (XiguaNv12Plane){CVPixelBufferGetBaseAddressOfPlane(buffer, plane), stride * height, stride};
}

enum { MaximumRenderTasks = 4 };

typedef struct {
    const XiguaRaw10Frame *raw;
    const XiguaRaw10ColorCurve *curve;
    XiguaRaw10Scale scale;
    XiguaNv12Frame output;
    size_t tasks;
    bool done[MaximumRenderTasks];
} Render;

static void render_rows(void *context, size_t task)
{
    Render *render = context;
    size_t pairs = render->output.height / 2;
    size_t first = (pairs * task / render->tasks) * 2;
    size_t limit = (pairs * (task + 1) / render->tasks) * 2;
    render->done[task] = xigua_raw10_to_nv12_rows(render->raw, render->curve, render->scale,
        &render->output, first, limit - first);
}

static bool render_frame(const XiguaRearCameraOutput *output, CVPixelBufferRef buffer,
    const XiguaRaw10Frame *raw, const XiguaRaw10ColorCurve *curve)
{
    if (CVPixelBufferGetWidth(buffer) != output->width ||
        CVPixelBufferGetHeight(buffer) != output->height ||
        CVPixelBufferGetPixelFormatType(buffer) != output->pixel_format ||
        CVPixelBufferGetPlaneCount(buffer) != 2 || !CVPixelBufferGetIOSurface(buffer))
        return false;
    const bool is_10bit = output->pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
        output->pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    const bool video_range = output->pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        output->pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    uint8_t *tmp_y = NULL, *tmp_uv = NULL;
    XiguaNv12Plane dst_y = buffer_plane(buffer, 0);
    XiguaNv12Plane dst_uv = buffer_plane(buffer, 1);
    XiguaNv12Plane luma_plane = dst_y;
    XiguaNv12Plane chroma_plane = dst_uv;
    if (is_10bit) {
        size_t y_bytes = output->width * output->height;
        size_t uv_bytes = output->width * (output->height / 2);
        tmp_y = malloc(y_bytes);
        tmp_uv = malloc(uv_bytes);
        if (!tmp_y || !tmp_uv) {
            free(tmp_y);
            free(tmp_uv);
            return false;
        }
        luma_plane = (XiguaNv12Plane){tmp_y, y_bytes, output->width};
        chroma_plane = (XiguaNv12Plane){tmp_uv, uv_bytes, output->width};
    }
    size_t pairs = output->height / 2;
    Render render = {
        .raw = raw, .curve = curve, .scale = output->scale,
        .output = {
            .width = output->width, .height = output->height,
            .video_range = video_range,
            .luma = luma_plane, .chroma = chroma_plane,
        },
        .tasks = pairs < MaximumRenderTasks ? pairs : MaximumRenderTasks,
    };
    static bool observed_render_begin;
    if (!__atomic_exchange_n(&observed_render_begin, true, __ATOMIC_RELAXED))
        xigua_camera_trace_value("RenderBeginTasks", (uint32_t)render.tasks);
    dispatch_apply_f(render.tasks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
        &render, render_rows);
    static bool observed_render_end;
    if (!__atomic_exchange_n(&observed_render_end, true, __ATOMIC_RELAXED))
        xigua_camera_trace_value("RenderEnd", 1);
    bool ok = true;
    for (size_t task = 0; task < render.tasks; ++task)
        if (!render.done[task])
            ok = false;
    if (ok && is_10bit) {
        for (size_t y = 0; y < output->height; ++y) {
            const uint8_t *src = tmp_y + y * output->width;
            uint16_t *dst = (uint16_t *)(dst_y.data + y * dst_y.stride);
            for (size_t x = 0; x < output->width; ++x)
                dst[x] = (uint16_t)(((uint16_t)src[x] << 8) | src[x]);
        }
        for (size_t y = 0; y < output->height / 2; ++y) {
            const uint8_t *src = tmp_uv + y * output->width;
            uint16_t *dst = (uint16_t *)(dst_uv.data + y * dst_uv.stride);
            for (size_t x = 0; x < output->width; ++x)
                dst[x] = (uint16_t)(((uint16_t)src[x] << 8) | src[x]);
        }
    }
    if (ok) {
        unsigned ordinal=__atomic_add_fetch(&((XiguaRearCameraOutput *)output)->observations,1,__ATOMIC_RELAXED);
        if (ordinal==1 || ordinal==30) {
            uint32_t minimum=255,maximum=0,sum=0;
            for (unsigned y=0;y<32;++y) for (unsigned x=0;x<32;++x) {
                size_t row=(output->height-1)*y/31,col=(output->width-1)*x/31;
                uint32_t value=render.output.luma.data[row*render.output.luma.stride+col];
                if (value<minimum) minimum=value;
                if (value>maximum) maximum=value;
                sum+=value;
            }
            uint32_t mean=sum/1024;
            xigua_camera_klog(42, ((ordinal & 0xFFu) << 24) | ((minimum & 0xFFu) << 16) |
                ((mean & 0xFFu) << 8) | (maximum & 0xFFu));
            xigua_camera_klog(43, (((uint32_t)output->width & 0xFFFFu) << 16) | ((uint32_t)output->height & 0xFFFFu));
            xigua_camera_klog(44, (uint32_t)output->pixel_format);
            char label[64];
            snprintf(label,sizeof(label),"Luma%uMinimum",ordinal);xigua_camera_trace_value(label,minimum);
            snprintf(label,sizeof(label),"Luma%uMaximum",ordinal);xigua_camera_trace_value(label,maximum);
        }
    }
    free(tmp_y);
    free(tmp_uv);
    return ok;
}

static OSStatus copy_pixel_buffer(const XiguaRearCameraOutput *output,
    const XiguaRaw10Frame *frame, const XiguaRaw10ColorCurve *curve,
    CVPixelBufferRef *pixel_buffer)
{
    if (!output || !frame || !curve || frame->width != output->sensor_width ||
        frame->height != output->sensor_height)
        return kCMSampleBufferError_InvalidMediaFormat;
    CVPixelBufferRef buffer = NULL;
    OSStatus status = allocate_pixel_buffer(output, &buffer);
    if (status)
        return status;
    status = CVPixelBufferLockBaseAddress(buffer, 0);
    if (!status) {
        bool converted = render_frame(output, buffer, frame, curve);
        status = CVPixelBufferUnlockBaseAddress(buffer, 0);
        if (!status && !converted)
            status = kCMSampleBufferError_InvalidMediaFormat;
    }
    if (status) {
        CVPixelBufferRelease(buffer);
        return status;
    }
    attach_color_description(buffer);
    *pixel_buffer = buffer;
    return 0;
}

OSStatus xigua_camera_output_deliver(const XiguaRearCameraOutput *output,
    const XiguaRaw10Frame *frame, const XiguaRaw10ColorCurve *curve,
    CMTime presentation_time, CFStringRef metadata_key, CFDictionaryRef metadata,
    XiguaCameraPixelHandler handler)
{
    if (!handler || !metadata_key || CFGetTypeID(metadata_key) != CFStringGetTypeID() ||
        (metadata && CFGetTypeID(metadata) != CFDictionaryGetTypeID()))
        return kCMSampleBufferError_RequiredParameterMissing;
    if (!CMTIME_IS_NUMERIC(presentation_time) || presentation_time.timescale <= 0)
        return kCMSampleBufferError_SampleTimingInfoInvalid;
    CVPixelBufferRef buffer;
    OSStatus status = copy_pixel_buffer(output, frame, curve, &buffer);
    if (status)
        return status;
    if (metadata)
        CVBufferSetAttachment(buffer, metadata_key, metadata, kCVAttachmentMode_ShouldPropagate);
    else
        CVBufferRemoveAttachment(buffer, metadata_key);
    handler(buffer, presentation_time);
    CVPixelBufferRelease(buffer);
    return 0;
}

OSStatus xigua_camera_output_copy_sample(const XiguaRearCameraOutput *output,
    const XiguaRaw10Frame *frame, const XiguaRaw10ColorCurve *curve,
    CMTime presentation_time, CMTime duration, CMSampleBufferRef *sample)
{
    if (!sample)
        return kCMSampleBufferError_RequiredParameterMissing;
    *sample = NULL;
    if (!CMTIME_IS_NUMERIC(presentation_time) || presentation_time.timescale <= 0 ||
        !CMTIME_IS_NUMERIC(duration) || duration.timescale <= 0 || duration.value <= 0)
        return kCMSampleBufferError_SampleTimingInfoInvalid;
    CVPixelBufferRef buffer;
    OSStatus status = copy_pixel_buffer(output, frame, curve, &buffer);
    if (status)
        return status;
    CMSampleTimingInfo timing = {
        .duration = duration,
        .presentationTimeStamp = presentation_time,
        .decodeTimeStamp = kCMTimeInvalid,
    };
    status = CMSampleBufferCreateReadyWithImageBuffer(NULL, buffer, output->format, &timing, sample);
    CVPixelBufferRelease(buffer);
    return status;
}
