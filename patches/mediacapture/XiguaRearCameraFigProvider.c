/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraFigProvider.h"
#include "XiguaCameraColorTuning.h"
#include "XiguaRearCameraClient.h"
#include "XiguaCMCaptureVmView.h"
#include "XiguaRearCameraFigFormats.h"
#include "XiguaRearCameraPoolSpec.h"
#include "XiguaRearCameraRuntimeTrace.h"
#include "XiguaRearCameraSampleBuffer.h"
#include "XiguaRearCameraTransport.h"

#include <arm_neon.h>
#include <Block.h>
#include <CoreMedia/CMAttachment.h>
#include <CoreMedia/CMSync.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/ucontext.h>
#include <time.h>

enum {
    FigInvalidParameter = -12780,
    FigUnsupported = -12782,
    FigUnavailable = -12783,
};

typedef struct {
    XiguaFigStatus (*create)(CFAllocatorRef, const void *, const void *, XiguaFigObject *);
    void *(*storage)(XiguaFigObject);
    const void *(*device_id)(void);
    const void *(*stream_id)(void);
    const void *(*sync_group_id)(void);
    CFStringRef output_keys[XiguaCameraFigOutputCount];
    CFStringRef rear_port;
    CFStringRef front_port;
    CFStringRef superwide_port;
    CFStringRef sg_supported_streams;
    CFStringRef sg_active_streams;
    CFStringRef sg_sync_master;
    CFStringRef sg_sync_primary;
    CFStringRef sg_base_zoom_by_port;
    CFStringRef sg_base_zooms;
    CFStringRef sg_master_cfg;
    CFStringRef sg_master_cfg_keys;
    CFStringRef sg_primary_cfg;
    CFStringRef sg_primary_cfg_keys;
    CFStringRef sg_key_master;
    CFStringRef sg_key_primary;
    CFStringRef sg_key_slave_cfg;
    CFStringRef sg_key_secondary_cfg;
    CFStringRef sg_key_ae_master;
    CFStringRef sg_key_af_master;
    CFStringRef sg_key_awb_master;
    CFStringRef sg_key_ae_primary;
    CFStringRef sg_key_af_primary;
    CFStringRef sg_key_awb_primary;
    CFStringRef pool;
    CFStringRef pool_count;
    CFStringRef width;
    CFStringRef height;
    CFStringRef pixel_format;
    CFStringRef row_alignment;
    CFStringRef pixel_handler;
    CFStringRef metadata;
    CFStringRef pts;
    CFStringRef port_metadata;
    CFStringRef capture_id;
    CFStringRef synchronized_capture_id;
    CFStringRef zoom;
    CFStringRef current_fps;
    CFStringRef ae_stable;
    CFStringRef af_stable;
    CFStringRef exposure_time;
    CFStringRef still_capture_now;
    CFStringRef prop_torch_level;
    CFStringRef prop_torch_beam;
    CFStringRef prop_flash_mode;
    CFStringRef prop_low_curr_torch;
    CFStringRef prop_high_curr_torch;
    CFStringRef still_flash_mode;
    CFStringRef flash_mode_on;
    CFStringRef flash_mode_off;
    CFStringRef meta_snr;
    CFStringRef meta_flash_brightness;
    CFStringRef meta_strobe_main;
} FigAbi;

static FigAbi abi;
static pthread_once_t abi_once = PTHREAD_ONCE_INIT;

static CFStringRef stock_key(const char *name)
{
    const CFStringRef *key = dlsym(RTLD_DEFAULT, name);
    return key ? *key : NULL;
}

static void load_fig_abi(void)
{
    abi.create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
    abi.storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
    abi.device_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
    abi.stream_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
    abi.sync_group_id = dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID");
    abi.output_keys[XiguaCameraFigPrimary] = stock_key("kFigCaptureStreamVideoOutputID_PrimaryScaler");
    abi.output_keys[XiguaCameraFigSecondary] = stock_key("kFigCaptureStreamVideoOutputID_SecondaryScaler");
    abi.output_keys[XiguaCameraFigStill] = stock_key("kFigCaptureStreamVideoOutputID_StillImage");
    abi.output_keys[XiguaCameraFigIntermediateTap] = stock_key("kFigCaptureStreamVideoOutputID_IntermediateTap");
    if (!abi.output_keys[XiguaCameraFigIntermediateTap])
        abi.output_keys[XiguaCameraFigIntermediateTap] = CFSTR("IntermediateTap");
    abi.rear_port = stock_key("kFigCapturePortType_BackFacingCamera");
    abi.front_port = stock_key("kFigCapturePortType_FrontFacingCamera");
    abi.superwide_port = stock_key("kFigCapturePortType_BackFacingSuperWideCamera");
    if (!abi.superwide_port)
        abi.superwide_port = CFSTR("PortTypeBackSuperWide");
    abi.sg_supported_streams = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_SupportedStreams");
    if (!abi.sg_supported_streams) abi.sg_supported_streams = CFSTR("SupportedStreams");
    abi.sg_active_streams = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_ActiveStreams");
    if (!abi.sg_active_streams) abi.sg_active_streams = CFSTR("ActiveStreams");
    abi.sg_sync_master = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationMaster");
    if (!abi.sg_sync_master) abi.sg_sync_master = CFSTR("SynchronizationMaster");
    abi.sg_sync_primary = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationPrimaryStream");
    if (!abi.sg_sync_primary) abi.sg_sync_primary = CFSTR("SynchronizationPrimaryStream");
    abi.sg_base_zoom_by_port = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_BaseZoomFactorsByPortType");
    if (!abi.sg_base_zoom_by_port) abi.sg_base_zoom_by_port = CFSTR("BaseZoomFactorsByPortType");
    abi.sg_base_zooms = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_BaseZoomFactors");
    if (!abi.sg_base_zooms) abi.sg_base_zooms = CFSTR("BaseZoomFactors");
    abi.sg_master_cfg = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfiguration");
    if (!abi.sg_master_cfg) abi.sg_master_cfg = CFSTR("MasterConfiguration");
    abi.sg_master_cfg_keys = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfigurationSupportedKeys");
    if (!abi.sg_master_cfg_keys) abi.sg_master_cfg_keys = CFSTR("MasterConfigurationSupportedKeys");
    abi.sg_primary_cfg = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfiguration");
    if (!abi.sg_primary_cfg) abi.sg_primary_cfg = CFSTR("PrimaryStreamConfiguration");
    abi.sg_primary_cfg_keys = stock_key("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfigurationSupportedKeys");
    if (!abi.sg_primary_cfg_keys) abi.sg_primary_cfg_keys = CFSTR("PrimaryStreamConfigurationSupportedKeys");
    abi.sg_key_master = stock_key("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_Master");
    if (!abi.sg_key_master) abi.sg_key_master = CFSTR("Master");
    abi.sg_key_primary = stock_key("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_PrimaryStream");
    if (!abi.sg_key_primary) abi.sg_key_primary = CFSTR("PrimaryStream");
    abi.sg_key_slave_cfg = stock_key("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_SlaveConfigurationByPortType");
    if (!abi.sg_key_slave_cfg) abi.sg_key_slave_cfg = CFSTR("SlaveConfigurationByPortType");
    abi.sg_key_secondary_cfg = stock_key("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_SecondaryStreamConfigurationByPortType");
    if (!abi.sg_key_secondary_cfg) abi.sg_key_secondary_cfg = CFSTR("SecondaryStreamConfigurationByPortType");
    abi.sg_key_ae_master = stock_key("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoExposureControlMaster");
    abi.sg_key_af_master = stock_key("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoFocusControlMaster");
    abi.sg_key_awb_master = stock_key("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoWhiteBalanceControlMaster");
    abi.sg_key_ae_primary = stock_key("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoExposureControlStream");
    abi.sg_key_af_primary = stock_key("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoFocusControlStream");
    abi.sg_key_awb_primary = stock_key("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoWhiteBalanceControlStream");
    abi.pool = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_BufferPool");
    abi.pool_count = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_BufferPoolCountForCaptureStream");
    abi.width = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_Width");
    abi.height = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_Height");
    abi.pixel_format = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_PixelFormat");
    abi.row_alignment = stock_key("kFigCaptureStreamVideoOutputConfigurationKey_BufferPoolBytesPerRowAlignmentRequirement");
    abi.pixel_handler = stock_key("kFigCaptureStreamVideoOutputHandlerKey_PixelBufferHandler");
    abi.metadata = stock_key("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
    abi.pts = stock_key("kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp");
    abi.port_metadata = stock_key("kFigCaptureStreamMetadata_PortType");
    abi.capture_id = stock_key("kFigCaptureStreamMetadata_CaptureID");
    abi.synchronized_capture_id = stock_key("kFigCaptureStreamMetadata_SynchronizedStreamsCaptureID");
    abi.zoom = stock_key("kFigCaptureStreamMetadata_ZoomFactor");
    abi.current_fps = stock_key("kFigCaptureStreamMetadata_CurrentFrameRate");
    abi.ae_stable = stock_key("kFigCaptureStreamMetadata_AEStable");
    abi.af_stable = stock_key("kFigCaptureStreamMetadata_AFStable");
    abi.exposure_time = stock_key("kFigCaptureStreamMetadata_ExposureTime");
    abi.still_capture_now = stock_key("kFigCaptureStreamProperty_StillImageCaptureNow");
    if (!abi.still_capture_now)
        abi.still_capture_now = CFSTR("StillImageCaptureNow");
    abi.prop_torch_level = stock_key("kFigCaptureStreamProperty_TorchLevel");
    if (!abi.prop_torch_level)
        abi.prop_torch_level = CFSTR("TorchLevel");
    abi.prop_torch_beam = stock_key("kFigCaptureStreamProperty_TorchBeamWidth");
    if (!abi.prop_torch_beam)
        abi.prop_torch_beam = CFSTR("TorchBeamWidth");
    abi.prop_flash_mode = stock_key("kFigCaptureStreamProperty_FlashMode");
    if (!abi.prop_flash_mode)
        abi.prop_flash_mode = CFSTR("FlashMode");
    abi.prop_low_curr_torch = stock_key("kFigCaptureStreamProperty_LowCurrentTorchEnabled");
    if (!abi.prop_low_curr_torch)
        abi.prop_low_curr_torch = CFSTR("LowCurrentTorchEnabled");
    abi.prop_high_curr_torch = stock_key("kFigCaptureStreamProperty_HighCurrentTorchEnabled");
    if (!abi.prop_high_curr_torch)
        abi.prop_high_curr_torch = CFSTR("HighCurrentTorchEnabled");
    abi.still_flash_mode = stock_key("kFigCaptureStreamStillImageCaptureNowKey_FlashMode");
    if (!abi.still_flash_mode)
        abi.still_flash_mode = CFSTR("FlashMode");
    abi.flash_mode_on = stock_key("kFigCaptureFlashMode_ForceFlashOn");
    abi.flash_mode_off = stock_key("kFigCaptureFlashMode_ForceFlashOff");
    abi.meta_snr = stock_key("kFigCaptureStreamMetadata_SNR");
    if (!abi.meta_snr)
        abi.meta_snr = CFSTR("SNR");
    abi.meta_flash_brightness = stock_key("kFigCaptureStreamMetadata_FlashBrightness");
    if (!abi.meta_flash_brightness)
        abi.meta_flash_brightness = CFSTR("FlashBrightness");
    abi.meta_strobe_main = stock_key("kFigCaptureStreamMetadata_StrobeCurrentMain");
    if (!abi.meta_strobe_main)
        abi.meta_strobe_main = CFSTR("StrobeCurrentMain");
}

static CFMutableDictionaryRef dictionary(void)
{
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
}

static CFTypeRef retain_value(CFTypeRef value)
{
    return value ? CFRetain(value) : NULL;
}

static void release_value(CFTypeRef value)
{
    if (value)
        CFRelease(value);
}

static bool is_type(CFTypeRef value, CFTypeID type)
{
    return value && CFGetTypeID(value) == type;
}

static bool key_is(CFStringRef key, CFStringRef name)
{
    return key && CFEqual(key, name);
}

static CFNumberRef numeric(double value)
{
    return CFNumberCreate(NULL, kCFNumberDoubleType, &value);
}

static bool read_number(CFTypeRef value, double *number)
{
    return is_type(value, CFNumberGetTypeID()) && CFNumberGetValue(value, kCFNumberDoubleType, number);
}

static XiguaFigStatus property_result(XiguaFigValue *out, CFTypeRef value)
{
    if (!out) {
        release_value(value);
        return FigInvalidParameter;
    }
    *out = value;
    return value ? 0 : FigUnavailable;
}

typedef struct { CFStringRef name, type, access; } Property;

static CFDictionaryRef supported(const Property *properties, size_t count)
{
    CFMutableDictionaryRef result = dictionary();
    if (!result)
        return NULL;
    const void *keys[] = {CFSTR("PropertyType"), CFSTR("ReadWriteStatus")};
    for (size_t i = 0; i < count; ++i) {
        const void *values[] = {properties[i].type, properties[i].access};
        CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (!info) {
            CFRelease(result);
            return NULL;
        }
        CFDictionarySetValue(result, properties[i].name, info);
        CFRelease(info);
    }
    return result;
}

#define PROPERTY(key, type, access) {CFSTR(key), CFSTR(type), CFSTR(access)}
static const Property device_properties[] = {
    PROPERTY("StreamArray", "Collection", "ReadOnly"),
    PROPERTY("Clock", "Clock", "ReadOnly"),
    PROPERTY("SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly"),
    PROPERTY("ClientIsActive", "Boolean", "ReadWrite"),
};
static const Property stream_properties[] = {
    PROPERTY("PortType", "String", "ReadOnly"),
    PROPERTY("UniqueID", "String", "ReadOnly"),
    PROPERTY("NonLocalizedName", "String", "ReadOnly"),
    PROPERTY("SupportedFormatsArray", "Collection", "ReadOnly"),
    PROPERTY("Clock", "Clock", "ReadOnly"),
    PROPERTY("FocalLength", "Number", "ReadOnly"),
    PROPERTY("LensFNumber", "Number", "ReadOnly"),
    PROPERTY("PixelSize", "Number", "ReadOnly"),
    PROPERTY("CameraViewMatrix", "Data", "ReadOnly"),
    PROPERTY("CameraPoseMatrix", "Data", "ReadOnly"),
    PROPERTY("SensorDimensions", "Collection", "ReadOnly"),
    PROPERTY("SynchronizedStreamsSecondaryStreamConfiguration", "Collection", "ReadWrite"),
    PROPERTY("MaxZoomFactor", "Number", "ReadOnly"),
    PROPERTY("VideoZoomFactor", "Number", "ReadWrite"),
    PROPERTY("FocusMode", "Number", "ReadWrite"),
    PROPERTY("LensPosition", "Number", "ReadWrite"),
    PROPERTY("FocusPointOfInterest", "Collection", "ReadWrite"),
    PROPERTY("AFWindowParams", "Collection", "ReadWrite"),
    PROPERTY("SupportedColorSpaces", "Collection", "ReadOnly"),
    PROPERTY("FormatIndex", "Number", "ReadWrite"),
    PROPERTY("MinimumFrameRate", "Number", "ReadWrite"),
    PROPERTY("MaximumFrameRate", "Number", "ReadWrite"),
    PROPERTY("VideoOutputConfigurations", "Collection", "ReadWrite"),
    PROPERTY("VideoOutputsEnabled", "Collection", "ReadWrite"),
    PROPERTY("VideoOutputHandlers", "Collection", "WriteOnly"),
    PROPERTY("VideoOutputsColorInfo", "Collection", "ReadWrite"),
    PROPERTY("ColorSpace", "Number", "ReadWrite"),
    PROPERTY("MultipleOutputSupportEnabled", "Boolean", "ReadWrite"),
    PROPERTY("VideoRecordingInProgress", "Boolean", "ReadWrite"),
    PROPERTY("StillImageCaptureNow", "Collection", "WriteOnly"),
};
static const Property rear_flash_properties[] = {
    PROPERTY("TorchLevel", "Number", "ReadWrite"),
    PROPERTY("FlashMode", "Number", "ReadWrite"),
    PROPERTY("LowCurrentTorchEnabled", "Boolean", "ReadWrite"),
    PROPERTY("HighCurrentTorchEnabled", "Boolean", "ReadWrite"),
    PROPERTY("TorchActive", "Boolean", "ReadOnly"),
    PROPERTY("FlashActive", "Boolean", "ReadOnly"),
    PROPERTY("TorchOverheated", "Boolean", "ReadOnly"),
    PROPERTY("FlashOverheated", "Boolean", "ReadOnly"),
};
#undef PROPERTY

enum { Configurations, Enabled, Handlers, ColorInfo, DictionaryCount };

typedef struct Stream {
    pthread_mutex_t lock;
    atomic_uint references;
    uint32_t camera_id;
    CFStringRef port_type;
    CFStringRef unique_id;
    CFStringRef localized_name;
    double focal_length;
    double f_number;
    double pixel_size;
    size_t sensor_width;
    size_t sensor_height;
    unsigned red_x;
    unsigned red_y;
    CFDictionaryRef dictionaries[DictionaryCount];
    CFDictionaryRef pending_still;
    CFDictionaryRef secondary_cfg;
    CFDictionaryRef supported;
    CFArrayRef formats;
    XiguaRaw10ColorCurve curve;
    double awb_r, awb_g, awb_b;
    double awb_rg, awb_bg, awb_cct;
    double ae_exposure_lines;
    double ae_analog_gain;
    double ae_luma;
    uint32_t hw_exp_sent;
    uint32_t hw_gain_sent;
    double zoom_factor;
    /* Rear Flash Still synchronization state */
    CFDictionaryRef still_flash_target;
    uint8_t still_flash_warmup;
    bool still_flash_fired;
    /* Rear JD5516W CDAF state */
    uint8_t af_state;       /* 0 = coarse sweep, 1 = fine sweep, 2 = locked */
    uint8_t af_step;
    uint8_t af_wait;
    uint32_t af_dac;
    uint32_t af_best_dac;
    double af_best_score;
    double af_lock_luma;
    double af_lock_score;
    double af_roi_x;        /* Normalized 0..1 tap-to-focus ROI center (default 0.5) */
    double af_roi_y;
    bool af_retrigger;
    uint64_t awb_frames;
    uint64_t generation;
    int format;
    double minimum_fps, maximum_fps;
    bool recording, reserved, started, running, invalidated;
} Stream;

typedef struct {
    XiguaRearCameraOutput *output;
    CVPixelBufferPoolRef pool;
    int32_t limit;
    bool caller_managed;
    uint32_t observed;
    CVPixelBufferPoolRef owned_pool;
    XiguaCameraPoolSpec owned_spec;
} Output;

typedef struct {
    CFDictionaryRef configurations, enabled, handlers, still;
    double maximum_fps;
} Graph;

typedef struct {
    CFArrayRef streams;
    CFArrayRef sync_groups;
    CFDictionaryRef supported;
    atomic_bool active;
} Device;

/* Serialize exclusive CSID0/IFE0 hardware ownership across Rear, Front, and UltraWide streams.
 * Single source of truth: g_hw_target names the ONLY stream eligible to own CSID0/IFE0.
 * g_sync_master tracks the active Rear/UltraWide master inside Back Dual Wide SyncGroup.
 * g_streams[] allows preempting both active and queued peer workers during rapid switching. */
static pthread_mutex_t g_hw_session_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_hw_owner_lock = PTHREAD_MUTEX_INITIALIZER;
static Stream *g_hw_owner = NULL;
static Stream *g_hw_target = NULL;
static Stream *g_sync_master = NULL;
static Stream *g_streams[XiguaCameraCount];
static atomic_uint g_prof_bgra_us;

/* Shared PM8550 rear LED Flash / Torch state (used by both Camera.app and Control Center AVFlashlight). */
static pthread_mutex_t g_flash_lock = PTHREAD_MUTEX_INITIALIZER;
static double g_torch_level = 0.0;
static double g_torch_beam = 0.5;
static bool g_low_curr_torch = false;
static bool g_high_curr_torch = false;
static int32_t g_flash_mode = 0; /* 0=Off, 1=On, 2=Auto */
static bool g_flash_strobing = false;

static void apply_torch_hw_locked(void)
{
    if (g_flash_strobing)
        return;
    if (g_torch_level > 0.001) {
        double frac = g_torch_level;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        double max_ma = g_low_curr_torch ? 180.0 : (g_high_curr_torch ? 380.0 : 320.0);
        uint32_t ma = (uint32_t)lround(20.0 + (max_ma - 20.0) * (0.35 * frac + 0.65 * frac * frac));
        IOReturn rc = xigua_camera_set_flash(XiguaCameraFlashTorch, ma, 0u);
        xigua_camera_klog(57, 0x01000000u | ((uint32_t)(rc != 0) << 20) | (ma & 0xFFFFu));
    } else {
        IOReturn rc = xigua_camera_set_flash(XiguaCameraFlashOff, 0u, 0u);
        xigua_camera_klog(57, ((uint32_t)(rc != 0) << 20));
    }
}

static bool ascii_contains(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    if (!nlen)
        return true;
    for (const char *p = hay; *p; ++p)
        if (strncmp(p, needle, nlen) == 0)
            return true;
    return false;
}

static bool parse_flash_mode(CFTypeRef val, int32_t *out_mode)
{
    if (!out_mode)
        return false;
    if (!val) {
        *out_mode = 0;
        return true;
    }
    if (abi.flash_mode_on && CFEqual(val, abi.flash_mode_on)) {
        *out_mode = 1;
        return true;
    }
    if (abi.flash_mode_off && CFEqual(val, abi.flash_mode_off)) {
        *out_mode = 0;
        return true;
    }
    double num = 0.0;
    if (read_number(val, &num) && isfinite(num)) {
        *out_mode = (int32_t)lround(num);
        return true;
    }
    if (is_type(val, CFBooleanGetTypeID())) {
        *out_mode = CFBooleanGetValue(val) ? 1 : 0;
        return true;
    }
    if (is_type(val, CFStringGetTypeID())) {
        typedef Boolean (*GetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
        static GetCStringFn get_cstr_fm;
        if (!get_cstr_fm)
            get_cstr_fm = (GetCStringFn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
        char buf[48] = {0};
        if (get_cstr_fm && get_cstr_fm((CFStringRef)val, buf, sizeof(buf), kCFStringEncodingASCII)) {
            uint32_t tag4 = ((uint32_t)(uint8_t)buf[0] << 24) | ((uint32_t)(uint8_t)buf[1] << 16) |
                ((uint32_t)(uint8_t)buf[2] << 8) | (uint32_t)(uint8_t)buf[3];
            xigua_camera_klog(58, tag4);
            if (ascii_contains(buf, "Off") || ascii_contains(buf, "off") || strcmp(buf, "0") == 0) {
                *out_mode = 0;
                return true;
            }
            if (ascii_contains(buf, "Auto") || ascii_contains(buf, "auto")) {
                *out_mode = 2;
                return true;
            }
            if (ascii_contains(buf, "On") || ascii_contains(buf, "on") || ascii_contains(buf, "Force")) {
                *out_mode = 1;
                return true;
            }
        }
        *out_mode = 0;
        return true;
    }
    return false;
}

static bool still_wants_flash(const Stream *stream, CFDictionaryRef still_dict)
{
    if (!stream || stream->camera_id == XiguaCameraIdFront)
        return false;
    int32_t fm = -1;
    if (still_dict) {
        CFTypeRef fmv = abi.still_flash_mode ? CFDictionaryGetValue(still_dict, abi.still_flash_mode) : NULL;
        if (!fmv)
            fmv = CFDictionaryGetValue(still_dict, CFSTR("FlashMode"));
        if (fmv)
            (void)parse_flash_mode(fmv, &fm);
    }
    if (fm < 0) {
        pthread_mutex_lock(&g_flash_lock);
        fm = g_flash_mode;
        pthread_mutex_unlock(&g_flash_lock);
    }
    xigua_camera_klog(58, 0xF0000000u | ((uint32_t)fm & 0xFFu));
    if (fm == 1)
        return true;
    if (fm == 2)
        return (stream->ae_analog_gain >= 4.0) || (stream->ae_luma > 0.5 && stream->ae_luma < 65.0);
    return false;
}

static bool is_stream_hw_eligible(Stream *stream)
{
    if (!stream)
        return false;
    pthread_mutex_lock(&g_hw_owner_lock);
    bool ok = (g_hw_target == stream);
    pthread_mutex_unlock(&g_hw_owner_lock);
    return ok;
}

static void stream_release(Stream *stream)
{
    if (atomic_fetch_sub_explicit(&stream->references, 1, memory_order_acq_rel) != 1)
        return;
    for (unsigned i = 0; i < DictionaryCount; ++i)
        release_value(stream->dictionaries[i]);
    release_value(stream->pending_still);
    release_value(stream->secondary_cfg);
    release_value(stream->supported);
    release_value(stream->formats);
    pthread_mutex_destroy(&stream->lock);
    free(stream);
}

static const XiguaSensorColorProfile *sensor_color_profile(uint32_t camera_id);
static void build_android_srgb_gamma(uint8_t gamma[XIGUA_RAW10_GAMMA_SIZE]);
static void update_ccm_for_cct(const XiguaSensorColorProfile *prof, double cct, int16_t out_ccm[9]);
static void update_lsc_for_gain(const XiguaSensorColorProfile *prof, double analog_gain,
    XiguaRaw10ColorCurve *curve);
static void populate_wb_lut(const XiguaSensorColorProfile *prof, double rg, double bg,
    double dig_gain, XiguaRaw10ColorCurve *curve);

static Stream *stream_create(uint32_t camera_id)
{
    Stream *stream = calloc(1, sizeof(*stream));
    if (!stream)
        return NULL;
    if (pthread_mutex_init(&stream->lock, NULL)) {
        free(stream);
        return NULL;
    }
    atomic_init(&stream->references, 1);
    stream->camera_id = camera_id;
    if (camera_id == XiguaCameraIdFront) {
        stream->port_type = abi.front_port;
        stream->unique_id = CFSTR("com.unixnu.xigua.front-s5k3p9");
        stream->localized_name = CFSTR("Front Camera");
        stream->focal_length = 2.71;
        stream->f_number = 2.4;
        stream->pixel_size = 1.0;
        stream->sensor_width = XiguaCameraFrontWidth;
        stream->sensor_height = XiguaCameraFrontHeight;
        /* S5K3P9 with 0x0101=0x00 (compensating 270 deg mount vs Rear 90 deg) -> native GRBG (red at x=1, y=0). */
        stream->red_x = 1;
        stream->red_y = 0;
    } else if (camera_id == XiguaCameraIdUltraWide) {
        stream->port_type = abi.superwide_port;
        stream->unique_id = CFSTR("com.unixnu.xigua.ultrawide-imx355");
        stream->localized_name = CFSTR("Back Ultra Wide Camera");
        stream->focal_length = 1.54;
        stream->f_number = 2.2;
        stream->pixel_size = 1.12;
        stream->sensor_width = XiguaCameraUltraWideWidth;
        stream->sensor_height = XiguaCameraUltraWideHeight;
        /* IMX355 3264x2448 RAW10 (0x0101=0x00) is RGGB (red at x=0, y=0). */
        stream->red_x = 0;
        stream->red_y = 0;
    } else {
        stream->port_type = abi.rear_port;
        stream->unique_id = CFSTR("com.unixnu.xigua.rear-imx890");
        stream->localized_name = CFSTR("Back Camera");
        stream->focal_length = 5.59;
        stream->f_number = 1.8;
        stream->pixel_size = 2.0;
        stream->sensor_width = XiguaCameraTransportWidth;
        stream->sensor_height = XiguaCameraTransportHeight;
        /* IMX890 4096x3072 RAW10 is BGGR (red at x=1, y=1). */
        stream->red_x = 1;
        stream->red_y = 1;
    }
    CFDictionaryRef base_sup = supported(stream_properties, sizeof(stream_properties) / sizeof(stream_properties[0]));
    if (base_sup && camera_id != XiguaCameraIdFront) {
        CFMutableDictionaryRef merged = CFDictionaryCreateMutableCopy(NULL, 0, base_sup);
        CFDictionaryRef flash_sup = supported(rear_flash_properties,
            sizeof(rear_flash_properties) / sizeof(rear_flash_properties[0]));
        if (merged && flash_sup) {
            for (size_t fi = 0; fi < sizeof(rear_flash_properties) / sizeof(rear_flash_properties[0]); ++fi) {
                CFTypeRef fv = CFDictionaryGetValue(flash_sup, rear_flash_properties[fi].name);
                if (fv)
                    CFDictionarySetValue(merged, rear_flash_properties[fi].name, fv);
            }
            CFRelease(base_sup);
            base_sup = merged;
        } else {
            release_value(merged);
        }
        release_value(flash_sup);
    }
    stream->supported = base_sup;
    stream->formats = xigua_camera_fig_create_formats(abi.output_keys, camera_id);
    for (unsigned i = 0; i < DictionaryCount; ++i)
        stream->dictionaries[i] = dictionary();
    if (!stream->supported || !stream->formats || !stream->dictionaries[Configurations] ||
        !stream->dictionaries[Enabled] || !stream->dictionaries[Handlers] || !stream->dictionaries[ColorInfo]) {
        stream_release(stream);
        return NULL;
    }
    stream->minimum_fps = stream->maximum_fps = 30;
    const XiguaSensorColorProfile *cprof = sensor_color_profile(camera_id);
    stream->awb_rg = cprof->default_rg;
    stream->awb_bg = cprof->default_bg;
    stream->awb_cct = 4500.0;
    stream->awb_r = 1.0 / stream->awb_rg;
    stream->awb_g = 1.0;
    stream->awb_b = 1.0 / stream->awb_bg;
    stream->ae_exposure_lines = (camera_id == XiguaCameraIdFront) ? 2048.0 :
        ((camera_id == XiguaCameraIdUltraWide) ? 2448.0 : 4070.0);
    stream->ae_analog_gain = 1.0;
    stream->hw_exp_sent = (uint32_t)stream->ae_exposure_lines;
    stream->hw_gain_sent = 256u;
    stream->zoom_factor = 1.0;
    stream->af_state = 0;
    stream->af_step = 0;
    stream->af_wait = 0;
    stream->af_dac = 313u;
    stream->af_best_dac = 313u;
    stream->af_best_score = 0.0;
    stream->af_lock_luma = 0.0;
    stream->af_lock_score = 0.0;
    stream->af_retrigger = false;
    stream->awb_frames = 0;
    stream->curve.zoom_x256 = 256u;
    build_android_srgb_gamma(stream->curve.gamma);
    update_ccm_for_cct(cprof, stream->awb_cct, stream->curve.ccm);
    update_lsc_for_gain(cprof, stream->ae_analog_gain, &stream->curve);
    populate_wb_lut(cprof, stream->awb_rg, stream->awb_bg, 1.0, &stream->curve);
    return stream;
}

static unsigned raw10_sample(const uint8_t *row, size_t x)
{
    const uint8_t *group = row + (x / 4) * 5;
    unsigned offset = (unsigned)(x % 4);
    return ((unsigned)group[offset] << 2) | ((group[4] >> (2 * offset)) & 3u);
}

static double clamp_d(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static const XiguaSensorColorProfile *sensor_color_profile(uint32_t camera_id)
{
    if (camera_id == XiguaCameraIdFront)
        return &kXiguaColorS5k3p9;
    if (camera_id == XiguaCameraIdUltraWide)
        return &kXiguaColorImx355;
    return &kXiguaColorImx890;
}

static void build_android_srgb_gamma(uint8_t gamma[XIGUA_RAW10_GAMMA_SIZE])
{
    /* Blend 35% OnePlus Ace 2 Pro Android ToneCurve_imx890 (deep clean blacks,
     * lifted midtones, smooth highlight shoulder) with 65% linear, then encode
     * with standard IEC 61966-2-1 sRGB OETF. 1024 = 1.0 nominal white -> 255. */
    for (unsigned i = 0; i < XIGUA_RAW10_GAMMA_SIZE; ++i) {
        double x = (double)i / 1024.0;
        if (x > 1.0)
            x = 1.0;
        double fidx = x * 127.0;
        unsigned k0 = (unsigned)fidx;
        if (k0 >= 127u) k0 = 126u;
        double frac = fidx - (double)k0;
        double tc = (double)kXiguaAndroidToneCurve[k0] * (1.0 - frac) +
                    (double)kXiguaAndroidToneCurve[k0 + 1u] * frac;
        double lin = 0.65 * x + 0.35 * tc;
        if (lin < 0.0) lin = 0.0;
        if (lin > 1.0) lin = 1.0;
        double encoded = (lin <= 0.0031308) ? (12.92 * lin) : (1.055 * pow(lin, 1.0 / 2.4) - 0.055);
        long v = lround(255.0 * encoded);
        gamma[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}

static void update_ccm_for_cct(const XiguaSensorColorProfile *prof, double cct, int16_t out_ccm[9])
{
    double m[9];
    if (cct <= prof->ccms[0].cct) {
        for (unsigned i = 0; i < 9; ++i) m[i] = prof->ccms[0].m[i];
    } else if (cct >= prof->ccms[XIGUA_CCM_ANCHORS - 1u].cct) {
        for (unsigned i = 0; i < 9; ++i) m[i] = prof->ccms[XIGUA_CCM_ANCHORS - 1u].m[i];
    } else {
        unsigned k = 0;
        while (k + 1u < XIGUA_CCM_ANCHORS && cct > prof->ccms[k + 1u].cct)
            ++k;
        double span = prof->ccms[k + 1u].cct - prof->ccms[k].cct;
        double t = span > 1.0 ? (cct - prof->ccms[k].cct) / span : 0.0;
        for (unsigned i = 0; i < 9; ++i)
            m[i] = prof->ccms[k].m[i] * (1.0 - t) + prof->ccms[k + 1u].m[i] * t;
    }
    /* Quantize to Q8 and enforce exact row sum == 256 so neutral white is invariant. */
    for (unsigned r = 0; r < 3; ++r) {
        int c0 = (int)lround(m[r * 3 + 0] * 256.0);
        int c1 = (int)lround(m[r * 3 + 1] * 256.0);
        int c2 = (int)lround(m[r * 3 + 2] * 256.0);
        int err = 256 - (c0 + c1 + c2);
        if (r == 0) c0 += err;
        else if (r == 1) c1 += err;
        else c2 += err;
        out_ccm[r * 3 + 0] = (int16_t)c0;
        out_ccm[r * 3 + 1] = (int16_t)c1;
        out_ccm[r * 3 + 2] = (int16_t)c2;
    }
}

static void update_lsc_for_gain(const XiguaSensorColorProfile *prof, double analog_gain,
    XiguaRaw10ColorCurve *curve)
{
    /* Full 100% color-shading correction (R/G, B/G) at all ISOs; ISO-adaptive
     * luminance rolloff (65% at low ISO -> 25% at high ISO) to keep dark corners noise-free. */
    double iso_t = clamp_d((analog_gain - 1.5) / 10.5, 0.0, 1.0);
    double luma_strength = 0.65 - 0.40 * iso_t;
    for (unsigned i = 0; i < XIGUA_RAW10_LSC_SIZE; ++i) {
        double g_raw = (double)prof->lsc_g_q8[i] / 256.0;
        double g = clamp_d(1.0 + luma_strength * (g_raw - 1.0), 1.0, 3.2);
        double rg = (double)prof->lsc_rg_q8[i] / 256.0;
        double bg = (double)prof->lsc_bg_q8[i] / 256.0;
        long qr = lround(g * rg * 256.0);
        long qg = lround(g * 256.0);
        long qb = lround(g * bg * 256.0);
        curve->lsc_r[i] = (uint16_t)(qr < 256 ? 256 : (qr > 1024 ? 1024 : qr));
        curve->lsc_g[i] = (uint16_t)(qg < 256 ? 256 : (qg > 1024 ? 1024 : qg));
        curve->lsc_b[i] = (uint16_t)(qb < 256 ? 256 : (qb > 1024 ? 1024 : qb));
    }
    curve->use_lsc = true;
}

static void awb_project_to_locus(const XiguaSensorColorProfile *prof, double rg, double bg,
    double *proj_rg, double *proj_bg, double *out_cct, double *out_d2)
{
    double best_d2 = 1e9;
    double best_rg = prof->default_rg;
    double best_bg = prof->default_bg;
    double best_cct = 4500.0;
    for (unsigned k = 0; k + 1u < XIGUA_AWB_REFPTS; ++k) {
        double ax = prof->ref_pts[k].rg, ay = prof->ref_pts[k].bg;
        double bx = prof->ref_pts[k + 1u].rg, by = prof->ref_pts[k + 1u].bg;
        double dx = bx - ax, dy = by - ay;
        double len2 = dx * dx + dy * dy;
        double t = (len2 > 1e-9) ? (((rg - ax) * dx + (bg - ay) * dy) / len2) : 0.0;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        double px = ax + t * dx;
        double py = ay + t * dy;
        double nr = (rg - px) / (px > 0.1 ? px : 0.1);
        double nb = (bg - py) / (py > 0.1 ? py : 0.1);
        double d2 = nr * nr + nb * nb;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_rg = px;
            best_bg = py;
            best_cct = prof->ref_pts[k].cct + t * (prof->ref_pts[k + 1u].cct - prof->ref_pts[k].cct);
        }
    }
    *proj_rg = best_rg;
    *proj_bg = best_bg;
    *out_cct = best_cct;
    *out_d2 = best_d2;
}

static void populate_wb_lut(const XiguaSensorColorProfile *prof, double rg, double bg,
    double dig_gain, XiguaRaw10ColorCurve *curve)
{
    double wb_r = 1.0 / (rg > 0.15 ? rg : 0.15);
    double wb_g = 1.0;
    double wb_b = 1.0 / (bg > 0.15 ? bg : 0.15);
    double min_wb = wb_g;
    if (wb_r < min_wb) min_wb = wb_r;
    if (wb_b < min_wb) min_wb = wb_b;
    wb_r /= min_wb;
    wb_g /= min_wb;
    wb_b /= min_wb;

    long wc = lround(1024.0 * dig_gain);
    if (wc < 256) wc = 256;
    if (wc >= (long)XIGUA_RAW10_GAMMA_SIZE) wc = (long)(XIGUA_RAW10_GAMMA_SIZE - 1u);
    curve->white_cap = (uint16_t)wc;

    const double bl = prof->black_level;
    const double scale = 1024.0 / (1023.0 - bl);
    const double gr = wb_r * dig_gain;
    const double gg = wb_g * dig_gain;
    const double gb = wb_b * dig_gain;
    for (unsigned i = 0; i < 1024u; ++i) {
        double base = ((double)i > bl) ? ((double)i - bl) * scale : 0.0;
        long vr = lround(base * gr);
        long vg = lround(base * gg);
        long vb = lround(base * gb);
        if (vr < 0) vr = 0; else if (vr >= (long)XIGUA_RAW10_GAMMA_SIZE) vr = (long)(XIGUA_RAW10_GAMMA_SIZE - 1u);
        if (vg < 0) vg = 0; else if (vg >= (long)XIGUA_RAW10_GAMMA_SIZE) vg = (long)(XIGUA_RAW10_GAMMA_SIZE - 1u);
        if (vb < 0) vb = 0; else if (vb >= (long)XIGUA_RAW10_GAMMA_SIZE) vb = (long)(XIGUA_RAW10_GAMMA_SIZE - 1u);
        curve->red[i] = (uint16_t)vr;
        curve->green[i] = (uint16_t)vg;
        curve->blue[i] = (uint16_t)vb;
    }
}

static void update_rear_cdaf(Stream *stream, XiguaCameraConnection *connection,
    const XiguaRaw10Frame *raw, double luma)
{
    if (!connection || stream->camera_id != XiguaCameraIdRear ||
        !raw || !raw->data || raw->width < 64 || raw->height < 64)
        return;

    /* Check user tap-to-focus / retrigger flag. */
    pthread_mutex_lock(&stream->lock);
    bool retrigger = stream->af_retrigger;
    stream->af_retrigger = false;
    pthread_mutex_unlock(&stream->lock);
    if (retrigger) {
        stream->af_state = 0;
        stream->af_step = 0;
        stream->af_wait = 0;
        stream->af_best_dac = 313u;
        stream->af_best_score = 0.0;
    }

    if (stream->af_wait > 0) {
        --stream->af_wait;
        return;
    }

    /* Fast ROI Tenengrad contrast score on green Bayer samples (normalized by luma).
     * Centered on tap-to-focus (af_roi_x, af_roi_y), default (0.5, 0.5). */
    pthread_mutex_lock(&stream->lock);
    double cx_n = (stream->af_roi_x > 0.05 && stream->af_roi_x < 0.95) ? stream->af_roi_x : 0.5;
    double cy_n = (stream->af_roi_y > 0.05 && stream->af_roi_y < 0.95) ? stream->af_roi_y : 0.5;
    pthread_mutex_unlock(&stream->lock);
    size_t half_w = raw->width / 5, half_h = raw->height / 5;
    size_t cx = (size_t)(cx_n * (double)raw->width);
    size_t cy = (size_t)(cy_n * (double)raw->height);
    const size_t x0 = cx > half_w ? cx - half_w : 0;
    const size_t x1 = (cx + half_w < raw->width) ? cx + half_w : raw->width;
    const size_t y0 = cy > half_h ? cy - half_h : 0;
    const size_t y1 = (cy + half_h < raw->height) ? cy + half_h : raw->height;
    const size_t y_step = (y1 - y0) / 16;
    const size_t x_step = (x1 - x0) / 16;
    if (y_step < 4 || x_step < 4)
        return;
    double grad_sum = 0.0;
    unsigned samples = 0;
    for (size_t y = y0; y + 2 < y1; y += y_step) {
        const uint8_t *r0 = raw->data + y * raw->stride;
        const uint8_t *r2 = raw->data + (y + 2) * raw->stride;
        for (size_t x = x0; x + 2 < x1; x += x_step) {
            int g0 = (int)raw10_sample(r0, x);
            int gx = (int)raw10_sample(r0, x + 2) - g0;
            int gy = (int)raw10_sample(r2, x) - g0;
            if (gx < 0) gx = -gx;
            if (gy < 0) gy = -gy;
            grad_sum += (double)(gx + gy);
            ++samples;
        }
    }
    if (!samples)
        return;
    double score = (grad_sum / (double)samples) / (luma + 16.0);

    static const uint16_t kCoarseDacs[7] = {150u, 260u, 370u, 480u, 610u, 750u, 880u};
    if (stream->af_state == 0) {
        /* Coarse sweep across full JD5516W infinity -> macro range. */
        if (stream->af_step > 0 && score > stream->af_best_score) {
            stream->af_best_score = score;
            stream->af_best_dac = stream->af_dac;
        }
        if (stream->af_step < 7) {
            uint32_t next_dac = kCoarseDacs[stream->af_step++];
            stream->af_dac = next_dac;
            (void)xigua_camera_connection_set_focus(connection, next_dac);
            stream->af_wait = 2;
        } else {
            /* Transition to fine sweep around coarse peak. */
            stream->af_state = 1;
            stream->af_step = 0;
            uint32_t start = stream->af_best_dac > 54u ? stream->af_best_dac - 54u : 120u;
            stream->af_dac = start;
            (void)xigua_camera_connection_set_focus(connection, start);
            stream->af_wait = 2;
        }
    } else if (stream->af_state == 1) {
        /* Fine sweep: 7 points covering [peak-54 .. peak+54] in 18-DAC steps. */
        if (score > stream->af_best_score) {
            stream->af_best_score = score;
            stream->af_best_dac = stream->af_dac;
        }
        if (stream->af_step < 6) {
            ++stream->af_step;
            uint32_t next_dac = stream->af_dac + 18u;
            if (next_dac > 950u) next_dac = 950u;
            stream->af_dac = next_dac;
            (void)xigua_camera_connection_set_focus(connection, next_dac);
            stream->af_wait = 2;
        } else {
            /* Lock at best DAC! */
            stream->af_dac = stream->af_best_dac;
            (void)xigua_camera_connection_set_focus(connection, stream->af_dac);
            stream->af_state = 2;
            stream->af_lock_luma = luma;
            stream->af_lock_score = stream->af_best_score;
            stream->af_wait = 12;
            xigua_camera_klog(49, (stream->af_dac & 0xFFFFu) |
                (((uint32_t)(stream->af_best_score * 100.0) & 0xFFFFu) << 16));
        }
    } else {
        /* Locked: monitor scene change every ~0.4s and re-focus if scene shifted. */
        double dl = luma - stream->af_lock_luma;
        if (dl < 0) dl = -dl;
        bool luma_changed = (stream->af_lock_luma > 10.0) && (dl > stream->af_lock_luma * 0.35 + 25.0);
        bool focus_dropped = (stream->af_lock_score > 0.08) && (score < stream->af_lock_score * 0.62);
        if (luma_changed || focus_dropped) {
            stream->af_state = 0;
            stream->af_step = 0;
            stream->af_best_score = 0.0;
            stream->af_best_dac = stream->af_dac;
            stream->af_wait = 0;
        } else {
            stream->af_wait = 12;
        }
    }
}

static void update_awb_curve(Stream *stream, XiguaCameraConnection *connection, const XiguaRaw10Frame *raw)
{
    if (!raw || !raw->data || raw->width < 32 || raw->height < 32)
        return;
    uint64_t n = ++stream->awb_frames;
    /* Run every frame during active flash warmup, every 2nd frame during startup convergence
     * or active AF sweep, then every 4th frame in steady state to minimize CPU overhead. */
    bool flash_active = stream->still_flash_fired;
    bool fast_cadence = (n <= 24) || (stream->camera_id == XiguaCameraIdRear && stream->af_state != 2);
    if (!flash_active && n > 1 && (n & (fast_cadence ? 1u : 3u)) != 0)
        return;

    const XiguaSensorColorProfile *prof = sensor_color_profile(stream->camera_id);
    const double bl = prof->black_level;
    /* Update ISO-adaptive 17x13 LSC mesh first so AWB grid statistics see true
     * color-shading-corrected R/G/B across the entire field of view. */
    update_lsc_for_gain(prof, stream->ae_analog_gain, &stream->curve);

    double w_luma = 0.0, w_total = 0.0;
    double awb_rg_sum = 0.0, awb_bg_sum = 0.0, awb_w_sum = 0.0;
    unsigned raw_min = 1023u, raw_max = 0u;
    const size_t y_step = (raw->height / 2) / 16;
    const size_t x_step = (raw->width / 2) / 16;
    if (!y_step || !x_step)
        return;
    for (unsigned gy = 1; gy <= 15; ++gy) {
        size_t qy = gy * y_step;
        if (2 * qy + 1 >= raw->height) break;
        const uint8_t *row0 = raw->data + (2 * qy) * raw->stride;
        const uint8_t *row1 = row0 + raw->stride;
        const uint8_t *r_row = raw->red_y ? row1 : row0;
        const uint8_t *b_row = raw->red_y ? row0 : row1;
        /* Nearest LSC mesh row for this grid row (1..15 -> 0..12) */
        unsigned ly = (gy * (XIGUA_RAW10_LSC_ROWS - 1u) + 8u) / 16u;
        if (ly >= XIGUA_RAW10_LSC_ROWS) ly = XIGUA_RAW10_LSC_ROWS - 1u;
        for (unsigned gx = 1; gx <= 15; ++gx) {
            size_t qx = gx * x_step;
            if (2 * qx + 1 >= raw->width) break;
            size_t rx = 2 * qx + raw->red_x;
            size_t bx = 2 * qx + (1 - raw->red_x);
            unsigned s_r = raw10_sample(r_row, rx);
            unsigned s_g1 = raw10_sample(r_row, bx);
            unsigned s_g2 = raw10_sample(b_row, rx);
            unsigned s_b = raw10_sample(b_row, bx);
            unsigned vals[4] = {s_r, s_g1, s_g2, s_b};
            for (unsigned k = 0; k < 4; ++k) {
                if (vals[k] < raw_min) raw_min = vals[k];
                if (vals[k] > raw_max) raw_max = vals[k];
            }
            unsigned lx = (gx * (XIGUA_RAW10_LSC_COLS - 1u) + 8u) / 16u;
            if (lx >= XIGUA_RAW10_LSC_COLS) lx = XIGUA_RAW10_LSC_COLS - 1u;
            unsigned lidx = ly * XIGUA_RAW10_LSC_COLS + lx;
            double lsc_r = (double)stream->curve.lsc_r[lidx] / 256.0;
            double lsc_g = (double)stream->curve.lsc_g[lidx] / 256.0;
            double lsc_b = (double)stream->curve.lsc_b[lidx] / 256.0;

            double r = ((double)s_r - bl) * lsc_r;
            double g = (0.5 * ((double)s_g1 + (double)s_g2) - bl) * lsc_g;
            double b = ((double)s_b - bl) * lsc_b;
            if (r < 0.0) r = 0.0;
            if (g < 0.0) g = 0.0;
            if (b < 0.0) b = 0.0;
            /* Center-weighted metering (3x inside central 7x7 grid), using WB-aware luma. */
            double wt = (gx >= 5 && gx <= 11 && gy >= 5 && gy <= 11) ? 3.0 : 1.0;
            double r_wb = r / (stream->awb_rg > 0.2 ? stream->awb_rg : 0.5);
            double b_wb = b / (stream->awb_bg > 0.2 ? stream->awb_bg : 0.5);
            w_luma += wt * (0.2126 * r_wb + 0.7152 * g + 0.0722 * b_wb);
            w_total += wt;

            /* Android/Qualcomm Planckian-locus AWB gray-zone weighting:
             * neutral surfaces close to refPtV1 get high weight (~1.0), while
             * strongly colored objects (cardboard/wood/foliage) get low weight (~0.05). */
            if (s_r > 72u && s_g1 > 72u && s_g2 > 72u && s_b > 72u &&
                s_r < 950u && s_g1 < 950u && s_g2 < 950u && s_b < 950u && g > 8.0) {
                double rg = r / g;
                double bg = b / g;
                if (rg > 0.15 && rg < 2.2 && bg > 0.15 && bg < 2.0) {
                    double px, py, cell_cct, d2;
                    awb_project_to_locus(prof, rg, bg, &px, &py, &cell_cct, &d2);
                    double w_gray = 1.0 / (1.0 + d2 / (0.16 * 0.16));
                    double w_bright = clamp_d(g / 80.0, 0.25, 2.0);
                    double w = w_gray * w_bright;
                    awb_rg_sum += w * rg;
                    awb_bg_sum += w * bg;
                    awb_w_sum += w;
                }
            }
        }
    }
    if (w_total <= 0.0)
        return;
    double luma = w_luma / w_total;
    const double max_exp = (stream->camera_id == XiguaCameraIdFront) ? 2990.0 :
        ((stream->camera_id == XiguaCameraIdUltraWide) ? 2448.0 : 4070.0);
    const double max_gain = (stream->camera_id == XiguaCameraIdRear) ? 32.0 : 16.0;
    const double target_luma = 195.0; /* ~19% linear -> ~130/255 sRGB with clean highlight headroom */

    /* Closed-loop hardware sensor AE (exposure lines first, then analog gain). */
    if (luma < 165.0 || luma > 230.0) {
        double eff_luma = luma > 1.5 ? luma : 1.5;
        double gamma_step = flash_active ? 0.85 : ((n <= 24) ? 0.55 : 0.35);
        double min_step = flash_active ? 0.15 : 0.55;
        double step = clamp_d(pow(target_luma / eff_luma, gamma_step), min_step, 2.0);
        double total_ev = stream->ae_exposure_lines * stream->ae_analog_gain * step;
        double min_ev = 16.0;
        double max_ev = max_exp * max_gain;
        total_ev = clamp_d(total_ev, min_ev, max_ev);
        if (total_ev <= max_exp) {
            stream->ae_exposure_lines = total_ev;
            stream->ae_analog_gain = 1.0;
        } else {
            stream->ae_exposure_lines = max_exp;
            stream->ae_analog_gain = clamp_d(total_ev / max_exp, 1.0, max_gain);
        }
        uint32_t new_exp = (uint32_t)lround(stream->ae_exposure_lines);
        uint32_t new_gain = (uint32_t)lround(stream->ae_analog_gain * 256.0);
        uint32_t max_gain_x256 = (uint32_t)lround(max_gain * 256.0);
        if (new_exp < 16u) new_exp = 16u;
        if (new_gain < 256u) new_gain = 256u;
        if (new_gain > max_gain_x256) new_gain = max_gain_x256;
        int32_t d_exp = (int32_t)new_exp - (int32_t)stream->hw_exp_sent;
        int32_t d_gain = (int32_t)new_gain - (int32_t)stream->hw_gain_sent;
        if (d_exp < 0) d_exp = -d_exp;
        if (d_gain < 0) d_gain = -d_gain;
        if (connection && ((uint32_t)d_exp * 32u >= stream->hw_exp_sent ||
                           (uint32_t)d_gain * 32u >= stream->hw_gain_sent)) {
            if (xigua_camera_connection_set_ae(connection, new_exp, new_gain) == kIOReturnSuccess) {
                stream->hw_exp_sent = new_exp;
                stream->hw_gain_sent = new_gain;
            }
        }
    }

    /* Drive Rear IMX890 JD5516W contrast-detection auto-focus once AE starts settling. */
    if (stream->camera_id == XiguaCameraIdRear && n >= 4)
        update_rear_cdaf(stream, connection, raw, luma);

    /* Combine measured gray-zone chromaticity with calibrated indoor-daylight prior
     * so pitch-dark or monochrome frames never fall back to raw 1:1:1 green. */
    const double prior_w = 2.0;
    double est_rg = (awb_rg_sum + prior_w * prof->default_rg) / (awb_w_sum + prior_w);
    double est_bg = (awb_bg_sum + prior_w * prof->default_bg) / (awb_w_sum + prior_w);

    /* Softly clamp perpendicular deviation from the sensor's real refPtV1 Planckian
     * locus (allow +-15% Duv for green/magenta fluorescent lamps, block color inversions). */
    double proj_rg, proj_bg, est_cct, est_d2;
    awb_project_to_locus(prof, est_rg, est_bg, &proj_rg, &proj_bg, &est_cct, &est_d2);
    const double max_dev = 0.15;
    if (est_d2 > max_dev * max_dev) {
        double scale_back = max_dev / sqrt(est_d2);
        est_rg = proj_rg + (est_rg - proj_rg) * scale_back;
        est_bg = proj_bg + (est_bg - proj_bg) * scale_back;
    }

    double alpha = flash_active ? 0.75 : ((n <= 4) ? 0.65 : 0.25);
    stream->awb_rg += alpha * (est_rg - stream->awb_rg);
    stream->awb_bg += alpha * (est_bg - stream->awb_bg);
    stream->awb_cct += alpha * (est_cct - stream->awb_cct);
    stream->awb_r = 1.0 / (stream->awb_rg > 0.15 ? stream->awb_rg : 0.15);
    stream->awb_g = 1.0;
    stream->awb_b = 1.0 / (stream->awb_bg > 0.15 ? stream->awb_bg : 0.15);

    /* Digital fine-gain: gentle 0.80..1.60 while hardware AE has headroom, up to 2.8x at max ISO. */
    stream->ae_luma = luma;
    double max_dig = (stream->ae_analog_gain >= max_gain * 0.90) ? 2.8 : 1.6;
    double min_dig = flash_active ? 0.35 : 0.78;
    double dig_gain = (luma > 1.0) ? clamp_d(target_luma / luma, min_dig, max_dig) : 1.0;

    if (n == 1 || n == 28 || (n % 120u) == 0) {
        xigua_camera_klog(41, (stream->camera_id << 24) | ((raw_min & 0x3FFu) << 12) | (raw_max & 0x3FFu));
        xigua_camera_klog(46, (stream->camera_id << 24) | ((uint32_t)(luma * 16.0) & 0xFFFFu));
        xigua_camera_klog(47, (stream->camera_id << 24) | ((stream->hw_exp_sent & 0xFFFu) << 12) |
            ((stream->hw_gain_sent >> 2) & 0xFFFu));
        uint32_t cct_q = (uint32_t)lround(clamp_d(stream->awb_cct / 40.0, 0.0, 255.0));
        uint32_t rg_q = (uint32_t)lround(clamp_d(stream->awb_rg * 128.0, 0.0, 255.0));
        uint32_t bg_q = (uint32_t)lround(clamp_d(stream->awb_bg * 128.0, 0.0, 255.0));
        xigua_camera_klog(48, (stream->camera_id << 24) | (cct_q << 16) | (rg_q << 8) | bg_q);
    }

    pthread_mutex_lock(&stream->lock);
    double z = stream->zoom_factor;
    pthread_mutex_unlock(&stream->lock);
    stream->curve.zoom_x256 = (uint32_t)lround(clamp_d(z, 1.0, 10.0) * 256.0);
    update_ccm_for_cct(prof, stream->awb_cct, stream->curve.ccm);
    populate_wb_lut(prof, stream->awb_rg, stream->awb_bg, dig_gain, &stream->curve);
}

static Stream *stream_state(XiguaFigObject object)
{
    Stream **storage = abi.storage(object);
    return storage ? *storage : NULL;
}

static bool output_enabled(CFDictionaryRef enabled, CFStringRef output_key)
{
    CFTypeRef value = CFDictionaryGetValue(enabled, output_key);
    if (!value)
        return true;
    if (is_type(value, CFBooleanGetTypeID()))
        return CFBooleanGetValue(value);
    double setting;
    return read_number(value, &setting) && setting != 0;
}

static CFTypeRef nested_value(CFDictionaryRef dictionary_value, CFStringRef key, CFStringRef inner)
{
    CFTypeRef nested = CFDictionaryGetValue(dictionary_value, key);
    return is_type(nested, CFDictionaryGetTypeID()) && inner ? CFDictionaryGetValue(nested, inner) : NULL;
}

static int32_t pool_limit(CFDictionaryRef configurations, CFStringRef key)
{
    double count;
    return read_number(nested_value(configurations, key, abi.pool_count), &count) &&
        count >= 1 && count <= INT32_MAX ? (int32_t)count : 8;
}

static CFDictionaryRef frame_metadata(const Stream *stream, CMTime pts, CFDictionaryRef still)
{
    CFMutableDictionaryRef metadata = dictionary();
    if (!metadata)
        return NULL;
    CFDictionarySetValue(metadata, abi.port_metadata, stream->port_type);
    CFDictionaryRef time = CMTimeCopyAsDictionary(pts, NULL);
    CFNumberRef zoom = numeric(stream->zoom_factor >= 1.0 ? stream->zoom_factor : 1.0);
    CFNumberRef fps = numeric(stream->maximum_fps > 0 ? stream->maximum_fps : 30.0);
    double fll = (stream->camera_id == XiguaCameraIdFront) ? 3008.0 :
        ((stream->camera_id == XiguaCameraIdUltraWide) ? 2484.0 : 4130.0);
    double cur_exp_s = clamp_d((stream->ae_exposure_lines / fll) / 30.0, 1.0 / 8000.0, 1.0 / 30.0);
    CFNumberRef exp_t = numeric(cur_exp_s);
    if (time)
        CFDictionarySetValue(metadata, abi.pts, time);
    if (zoom)
        CFDictionarySetValue(metadata, abi.zoom, zoom);
    if (fps && abi.current_fps)
        CFDictionarySetValue(metadata, abi.current_fps, fps);
    if (exp_t && abi.exposure_time)
        CFDictionarySetValue(metadata, abi.exposure_time, exp_t);
    if (abi.ae_stable)
        CFDictionarySetValue(metadata, abi.ae_stable, kCFBooleanTrue);
    if (abi.af_stable) {
        bool stable = (stream->camera_id != XiguaCameraIdRear) || (stream->af_state == 2);
        CFDictionarySetValue(metadata, abi.af_stable, stable ? kCFBooleanTrue : kCFBooleanFalse);
    }
    if (stream->camera_id != XiguaCameraIdFront) {
        CFDictionarySetValue(metadata, CFSTR("SynchronizedStreamsIsPrimaryStream"), kCFBooleanTrue);
        CFDictionarySetValue(metadata, CFSTR("SynchronizedStreamsIsMaster"), kCFBooleanTrue);
        if (abi.meta_snr) {
            double snr_val = 32.0 / sqrt(stream->ae_analog_gain > 1.0 ? stream->ae_analog_gain : 1.0);
            CFNumberRef snr_num = numeric(snr_val);
            if (snr_num) {
                CFDictionarySetValue(metadata, abi.meta_snr, snr_num);
                CFRelease(snr_num);
            }
        }
    }
    release_value(time);
    release_value(zoom);
    release_value(fps);
    release_value(exp_t);
    if (still) {
        CFStringRef keys[] = {abi.capture_id, abi.synchronized_capture_id};
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            CFTypeRef identifier = keys[i] ? CFDictionaryGetValue(still, keys[i]) : NULL;
            if (identifier)
                CFDictionarySetValue(metadata, keys[i], identifier);
        }
        if (stream->still_flash_fired) {
            if (abi.meta_flash_brightness) {
                CFNumberRef fb = numeric(1.0);
                if (fb) {
                    CFDictionarySetValue(metadata, abi.meta_flash_brightness, fb);
                    CFRelease(fb);
                }
            }
            if (abi.meta_strobe_main) {
                CFNumberRef sc = numeric(760.0);
                if (sc) {
                    CFDictionarySetValue(metadata, abi.meta_strobe_main, sc);
                    CFRelease(sc);
                }
            }
        }
    }
    return metadata;
}

static bool pool_dimension(CFDictionaryRef configuration, CFStringRef key, uint32_t *value)
{
    double number;
    if (!key || !read_number(CFDictionaryGetValue(configuration, key), &number) ||
        !isfinite(number) || number < 1 || number > UINT32_MAX || floor(number) != number)
        return false;
    *value = (uint32_t)number;
    return true;
}

static OSStatus create_output_pool(const Stream *stream, Output *output,
    CFDictionaryRef configurations, CFStringRef key)
{
    CFTypeRef value = CFDictionaryGetValue(configurations, key);
    if (!is_type(value, CFDictionaryGetTypeID()))
        return FigInvalidParameter;
    CFDictionaryRef configuration = (CFDictionaryRef)value;
    XiguaCameraPoolSpec spec = {.row_alignment = 64};
    bool valid = pool_dimension(configuration, abi.width, &spec.width) &&
        pool_dimension(configuration, abi.height, &spec.height) &&
        pool_dimension(configuration, abi.pixel_format, &spec.pixel_format);
    if (abi.row_alignment && CFDictionaryGetValue(configuration, abi.row_alignment))
        valid &= pool_dimension(configuration, abi.row_alignment, &spec.row_alignment);
    if (!valid || !xigua_camera_pool_spec_valid(spec, (uint32_t)stream->sensor_width,
        (uint32_t)stream->sensor_height))
        return FigInvalidParameter;
    if (output->owned_pool && output->owned_spec.width == spec.width &&
        output->owned_spec.height == spec.height &&
        output->owned_spec.pixel_format == spec.pixel_format &&
        output->owned_spec.row_alignment == spec.row_alignment)
        return 0;
    CFMutableDictionaryRef attributes = dictionary();
    CFMutableDictionaryRef surface = dictionary();
    CFMutableDictionaryRef pool_attributes = dictionary();
    if (!attributes || !surface || !pool_attributes) {
        release_value(attributes);
        release_value(surface);
        release_value(pool_attributes);
        return FigUnavailable;
    }
    CFStringRef keys[] = {
        kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
        kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferBytesPerRowAlignmentKey,
        kCVPixelBufferPoolMinimumBufferCountKey,
    };
    uint32_t values[] = {spec.width, spec.height, spec.pixel_format, spec.row_alignment, 1};
    for (unsigned i = 0; i < 5; ++i) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &values[i]);
        if (!number) {
            CFRelease(attributes);
            CFRelease(surface);
            CFRelease(pool_attributes);
            return FigUnavailable;
        }
        CFDictionarySetValue(i == 4 ? pool_attributes : attributes, keys[i], number);
        CFRelease(number);
    }
    CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, surface);
    CVPixelBufferPoolRef pool = NULL;
    OSStatus status = CVPixelBufferPoolCreate(NULL, pool_attributes, attributes, &pool);
    CFRelease(attributes);
    CFRelease(surface);
    CFRelease(pool_attributes);
    if (status)
        return status;
    xigua_camera_output_destroy(output->output);
    output->output = NULL;
    output->pool = NULL;
    if (output->owned_pool)
        CVPixelBufferPoolRelease(output->owned_pool);
    output->owned_pool = pool;
    output->owned_spec = spec;
    return 0;
}

static dispatch_queue_t g_video_encode_q;
static dispatch_once_t g_video_encode_q_once;
static atomic_uint g_video_encode_inflight;

static void init_video_encode_q(void *ctx)
{
    (void)ctx;
    g_video_encode_q = dispatch_queue_create("com.unixnu.xigua.cam.videnc", NULL);
}

typedef struct {
    XiguaCameraPixelHandler cb;
    CVPixelBufferRef buf;
    CMTime pts;
} VideoEncodeWork;

static void run_video_encode_work(void *ctx)
{
    VideoEncodeWork *w = (VideoEncodeWork *)ctx;
    w->cb(w->buf, w->pts);
    CVPixelBufferRelease(w->buf);
    Block_release(w->cb);
    free(w);
    atomic_fetch_sub_explicit(&g_video_encode_inflight, 1, memory_order_release);
}

static bool is_valid_handler(CFTypeRef h)
{
    if (!h)
        return false;
    static const CFTypeRef *kcf_null_ptr;
    static bool kcf_null_checked;
    if (!kcf_null_checked) {
        kcf_null_ptr = (const CFTypeRef *)dlsym(RTLD_DEFAULT, "kCFNull");
        kcf_null_checked = true;
    }
    if (kcf_null_ptr && h == *kcf_null_ptr)
        return false;
    return true;
}

static bool deliver(Stream *stream, Output outputs[XiguaCameraFigOutputCount], const Graph *graph,
    const XiguaCameraFrame *frame, bool moving)
{
    bool still_delivered = false;
    bool sec_configured = graph->configurations && abi.output_keys[XiguaCameraFigSecondary] &&
        CFDictionaryGetValue(graph->configurations, abi.output_keys[XiguaCameraFigSecondary]) != NULL;
    CFTypeRef sec_handler = nested_value(graph->handlers, abi.output_keys[XiguaCameraFigSecondary], abi.pixel_handler);
    bool dual_video_preview =
        sec_configured &&
        output_enabled(graph->enabled, abi.output_keys[XiguaCameraFigPrimary]) &&
        output_enabled(graph->enabled, abi.output_keys[XiguaCameraFigSecondary]) &&
        is_valid_handler(sec_handler);
    /* In Video mode (both Primary=Video and Secondary=Preview active), deliver Secondary
     * (Preview) first and dispatch Primary (H.264 encode) asynchronously with in-flight cap <= 2
     * so software H.264 encode latency never stalls the live viewfinder. */
    static const unsigned order_dual[XiguaCameraFigOutputCount] = {
        XiguaCameraFigSecondary, XiguaCameraFigPrimary, XiguaCameraFigStill, XiguaCameraFigIntermediateTap
    };
    uint32_t out_us[2] = {0, 0};
    bool prof_out = (stream->awb_frames == 1 || stream->awb_frames == 10 ||
                     stream->awb_frames == 30 || stream->awb_frames == 100);
    for (unsigned step = 0; step < XiguaCameraFigOutputCount; ++step) {
        unsigned i = dual_video_preview ? order_dual[step] : step;
        CFStringRef key = abi.output_keys[i];
        Output *output = &outputs[i];
        bool enabled = output_enabled(graph->enabled, key);
        CFTypeRef raw_handler = nested_value(graph->handlers, key, abi.pixel_handler);
        XiguaCameraPixelHandler handler = is_valid_handler(raw_handler) ?
            (XiguaCameraPixelHandler)raw_handler : NULL;
        if (!enabled || !handler) {
            /* Release caller-managed CVPixelBufferPool immediately when an output is disabled
             * or its handler cleared (e.g. live Photo <-> Video switch on same camera without
             * stream_stop) so BWGraph stop: does not stall waiting on retained pools. */
            if (output->output) {
                xigua_camera_output_destroy(output->output);
                output->output = NULL;
                output->pool = NULL;
                output->limit = 0;
                output->caller_managed = false;
            }
            if (!enabled)
                continue;
            if (!(output->observed & 1u)) {
                output->observed |= 1u;
                xigua_camera_klog(9, (stream->camera_id << 24) | (i << 16) | 1u);
            }
            continue;
        }
        if (i == XiguaCameraFigStill ? !graph->still : !moving)
            continue;
        bool async_vid = (dual_video_preview && i == XiguaCameraFigPrimary);
        /* In Video mode preview (before Record is pressed), only deliver 1 priming frame to
         * PrimaryScaler (4096x3072 / 2304x1728 video path) so SecondaryScaler viewfinder runs
         * at full 30 fps with minimal CPU; resume full PrimaryScaler delivery when recording. */
        if (async_vid && !stream->recording && (output->observed & 16u))
            continue;
        if (async_vid && atomic_load_explicit(&g_video_encode_inflight, memory_order_acquire) >= 2u)
            continue;
        CFTypeRef caller_pool = nested_value(graph->configurations, key, abi.pool);
        CVPixelBufferPoolRef pool = NULL;
        bool caller_managed = false;
        if (is_type(caller_pool, CVPixelBufferPoolGetTypeID())) {
            pool = (CVPixelBufferPoolRef)caller_pool;
            caller_managed = true;
        } else {
            if (create_output_pool(stream, output, graph->configurations, key) != 0) {
                if (!(output->observed & 2u)) {
                    output->observed |= 2u;
                    xigua_camera_klog(9, (stream->camera_id << 24) | (i << 16) | 2u);
                }
                continue;
            }
            pool = output->owned_pool;
            caller_managed = false;
        }
        int32_t limit = pool_limit(graph->configurations, key);
        if (output->pool != pool || output->limit != limit || output->caller_managed != caller_managed) {
            xigua_camera_output_destroy(output->output);
            output->output = NULL;
            output->pool = NULL;
            output->limit = 0;
            output->caller_managed = false;
            XiguaRaw10Scale scale = i == XiguaCameraFigStill ? XiguaRaw10FullSize : XiguaRaw10HalfSize;
            OSStatus create_st = caller_managed ?
                xigua_camera_output_create_for_caller_pool(pool, stream->sensor_width,
                    stream->sensor_height, scale, limit, &output->output) :
                xigua_camera_output_create(pool, stream->sensor_width,
                    stream->sensor_height, scale, limit, &output->output);
            if (create_st) {
                if (!(output->observed & 4u)) {
                    output->observed |= 4u;
                    xigua_camera_klog(9, (stream->camera_id << 24) | (i << 16) | 3u);
                }
                continue;
            }
            output->pool = pool;
            output->limit = limit;
            output->caller_managed = caller_managed;
            if (!(output->observed & 8u)) {
                output->observed |= 8u;
                xigua_camera_klog(9, (stream->camera_id << 24) | (i << 16) | (caller_managed ? 5u : 4u));
            }
        }
        CFDictionaryRef metadata = frame_metadata(stream, frame->presentation_time,
            i == XiguaCameraFigStill ? graph->still : NULL);
        if (!metadata)
            continue;
        XiguaCameraPixelHandler callback = Block_copy(handler);
        OSStatus status = FigUnavailable;
        struct timespec ot0, ot1;
        if (prof_out && i < 2) clock_gettime(CLOCK_MONOTONIC, &ot0);
        if (callback) {
            if (async_vid) {
                dispatch_once_f(&g_video_encode_q_once, NULL, init_video_encode_q);
                XiguaCameraPixelHandler wrapped = ^(CVPixelBufferRef buf, CMTime pts) {
                    if (!g_video_encode_q ||
                        atomic_load_explicit(&g_video_encode_inflight, memory_order_acquire) >= 2u)
                        return;
                    VideoEncodeWork *w = (VideoEncodeWork *)malloc(sizeof(*w));
                    if (!w)
                        return;
                    w->cb = Block_copy(callback);
                    w->buf = CVPixelBufferRetain(buf);
                    w->pts = pts;
                    atomic_fetch_add_explicit(&g_video_encode_inflight, 1, memory_order_acq_rel);
                    dispatch_async_f(g_video_encode_q, w, run_video_encode_work);
                };
                status = xigua_camera_output_deliver(output->output, &frame->raw, &stream->curve,
                    frame->presentation_time, abi.metadata, metadata, wrapped);
            } else {
                status = xigua_camera_output_deliver(output->output, &frame->raw, &stream->curve,
                    frame->presentation_time, abi.metadata, metadata, callback);
            }
            Block_release(callback);
        }
        if (prof_out && i < 2) {
            clock_gettime(CLOCK_MONOTONIC, &ot1);
            out_us[i] = (uint32_t)(((ot1.tv_sec - ot0.tv_sec) * 1000000LL) +
                ((ot1.tv_nsec - ot0.tv_nsec) / 1000LL));
        }
        CFRelease(metadata);
        if (!(output->observed & 16u)) {
            output->observed |= 16u;
            xigua_camera_klog(5, (stream->camera_id << 24) | (i << 16) | ((uint32_t)status & 0xFFFFu));
        }
        if (i == XiguaCameraFigStill) {
            xigua_camera_klog(6, (stream->camera_id << 24) | ((uint32_t)status & 0xFFFFu));
            syslog(LOG_NOTICE, "X27CAM ISP: still cam=%u status=%d", stream->camera_id, (int)status);
            if (!status)
                still_delivered = true;
        }
    }
    if (prof_out && (out_us[0] || out_us[1])) {
        xigua_camera_klog(61, (stream->camera_id << 28) |
            (((out_us[0] / 100u) & 0x3FFFu) << 14) | ((out_us[1] / 100u) & 0x3FFFu));
    }
    return still_delivered;
}

static bool snapshot(Stream *stream, uint64_t generation, Graph *graph)
{
    if (!is_stream_hw_eligible(stream))
        return false;
    pthread_mutex_lock(&stream->lock);
    bool active = !stream->invalidated && (stream->started || stream->reserved) &&
        stream->generation == generation;
    if (active) {
        graph->configurations = CFRetain(stream->dictionaries[Configurations]);
        graph->enabled = CFRetain(stream->dictionaries[Enabled]);
        graph->handlers = CFRetain(stream->dictionaries[Handlers]);
        graph->still = retain_value(stream->pending_still);
        graph->maximum_fps = stream->maximum_fps;
    }
    pthread_mutex_unlock(&stream->lock);
    return active;
}

static void finish_graph(Stream *stream, Graph *graph, bool still_delivered)
{
    if (still_delivered) {
        pthread_mutex_lock(&stream->lock);
        if (stream->pending_still == graph->still) {
            CFRelease(stream->pending_still);
            stream->pending_still = NULL;
        }
        pthread_mutex_unlock(&stream->lock);
    }
    release_value(graph->still);
    CFRelease(graph->handlers);
    CFRelease(graph->enabled);
    CFRelease(graph->configurations);
}

static bool moving_frame(CMTime pts, double max_fps, CMTime *next)
{
    if (max_fps >= 30) {
        *next = kCMTimeInvalid;
        return true;
    }
    CMTime interval = CMTimeMakeWithSeconds(1 / max_fps, 1000000);
    if (CMTIME_IS_NUMERIC(*next) && CMTimeCompare(pts, *next) < 0)
        return false;
    if (!CMTIME_IS_NUMERIC(*next) || CMTimeCompare(pts, CMTimeAdd(*next, interval)) >= 0)
        *next = pts;
    *next = CMTimeAdd(*next, interval);
    return true;
}

static XiguaCameraConnection *g_shared_conn;
static void update_live_digital_zoom(Stream *stream);

static void run_session(Stream *stream, uint64_t generation)
{
    pthread_mutex_lock(&g_hw_session_lock);
    pthread_mutex_lock(&stream->lock);
    bool still_wanted = !stream->invalidated && (stream->started || stream->reserved) &&
        stream->generation == generation && is_stream_hw_eligible(stream);
    pthread_mutex_unlock(&stream->lock);
    if (!still_wanted) {
        pthread_mutex_unlock(&g_hw_session_lock);
        return;
    }

    pthread_mutex_lock(&g_hw_owner_lock);
    g_hw_owner = stream;
    pthread_mutex_unlock(&g_hw_owner_lock);

    XiguaCameraConnection *connection = g_shared_conn;
    IOReturn status = kIOReturnError;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        pthread_mutex_lock(&stream->lock);
        bool ok_go = !stream->invalidated && (stream->started || stream->reserved) &&
            stream->generation == generation && is_stream_hw_eligible(stream);
        pthread_mutex_unlock(&stream->lock);
        if (!ok_go)
            goto unlock;
        if (!connection) {
            status = xigua_camera_connection_open(&connection);
            if (status == kIOReturnSuccess)
                g_shared_conn = connection;
        } else {
            status = kIOReturnSuccess;
        }
        if (status == kIOReturnSuccess) {
            status = xigua_camera_connection_start(connection, stream->camera_id);
            if (status == kIOReturnSuccess)
                break;
            xigua_camera_connection_close(connection);
            connection = NULL;
            g_shared_conn = NULL;
        }
        xigua_camera_klog(19, (stream->camera_id << 8) | (0x80u + attempt));
        const struct timespec backoff = {.tv_nsec = 20000000};
        nanosleep(&backoff, NULL);
    }
    if (status != kIOReturnSuccess || !connection) {
        syslog(LOG_ERR, "xigua camera cam=%u open/start failed %#x", stream->camera_id, status);
        goto unlock;
    }
    syslog(LOG_NOTICE, "X27CAM ISP: start cam=%u status=%#x", stream->camera_id, status);
    Output outputs[XiguaCameraFigOutputCount] = {0};
    unsigned idle = 0;
    unsigned restarts = 0;
    CMTime next_moving = kCMTimeInvalid;
    Graph graph;
    stream->awb_frames = 0;
    stream->ae_exposure_lines = (stream->camera_id == XiguaCameraIdFront) ? 2048.0 :
        ((stream->camera_id == XiguaCameraIdUltraWide) ? 2448.0 : 4070.0);
    stream->ae_analog_gain = 1.0;
    stream->hw_exp_sent = (uint32_t)stream->ae_exposure_lines;
    stream->hw_gain_sent = 256u;
    stream->af_state = 0;
    stream->af_step = 0;
    stream->af_wait = 0;
    stream->af_dac = 313u;
    stream->af_best_dac = 313u;
    stream->af_best_score = 0.0;
    stream->af_lock_luma = 0.0;
    stream->af_lock_score = 0.0;
    while (status == kIOReturnSuccess && snapshot(stream, generation, &graph)) {
        XiguaCameraFrame frame = {0};
        status = xigua_camera_connection_acquire(connection, stream->red_x, stream->red_y, &frame);
        bool still = false;
        if (status == kIOReturnSuccess) {
            idle = 0;
            struct timespec tp0, tp1;
            bool prof = (stream->awb_frames == 0 || stream->awb_frames == 9 ||
                         stream->awb_frames == 29 || stream->awb_frames == 99);
            if (prof) clock_gettime(CLOCK_MONOTONIC, &tp0);
            update_awb_curve(stream, connection, &frame.raw);
            update_live_digital_zoom(stream);
            /* Synchronized rear Flash strobe for StillImageCaptureNow:
             * Fire PM8550 strobe (760 mA, 500 ms HW safety timer) and wait 3 frames (~100 ms)
             * so rolling shutter integrates cleanly under steady flash light + AE adjusts,
             * then deliver the flash-lit full-res still and immediately turn strobe OFF. */
            bool hold_still_for_flash = false;
            if (graph.still) {
                if (stream->still_flash_target != graph.still) {
                    stream->still_flash_target = graph.still;
                    stream->still_flash_fired = false;
                    if (still_wants_flash(stream, graph.still)) {
                        pthread_mutex_lock(&g_flash_lock);
                        g_flash_strobing = true;
                        IOReturn frc = xigua_camera_set_flash(XiguaCameraFlashStrobe, 760u, 500u);
                        pthread_mutex_unlock(&g_flash_lock);
                        xigua_camera_klog(57, 0x02000000u | ((uint32_t)(frc != 0) << 20) | 760u);
                        if (frc == kIOReturnSuccess) {
                            stream->still_flash_warmup = 3u;
                            stream->still_flash_fired = true;
                            hold_still_for_flash = true;
                        } else {
                            pthread_mutex_lock(&g_flash_lock);
                            g_flash_strobing = false;
                            apply_torch_hw_locked();
                            pthread_mutex_unlock(&g_flash_lock);
                        }
                    } else {
                        stream->still_flash_warmup = 0u;
                    }
                } else if (stream->still_flash_warmup > 0u) {
                    --stream->still_flash_warmup;
                    if (stream->still_flash_warmup > 0u)
                        hold_still_for_flash = true;
                }
            } else if (stream->still_flash_target != NULL) {
                stream->still_flash_target = NULL;
                stream->still_flash_warmup = 0u;
                if (stream->still_flash_fired) {
                    stream->still_flash_fired = false;
                    pthread_mutex_lock(&g_flash_lock);
                    g_flash_strobing = false;
                    apply_torch_hw_locked();
                    pthread_mutex_unlock(&g_flash_lock);
                }
            }
            bool moving = moving_frame(frame.presentation_time, graph.maximum_fps, &next_moving);
            CFDictionaryRef saved_still = graph.still;
            if (hold_still_for_flash)
                graph.still = NULL;
            still = deliver(stream, outputs, &graph, &frame, moving);
            graph.still = saved_still;
            if (still && stream->still_flash_fired) {
                stream->still_flash_fired = false;
                stream->still_flash_target = NULL;
                stream->still_flash_warmup = 0u;
                pthread_mutex_lock(&g_flash_lock);
                g_flash_strobing = false;
                apply_torch_hw_locked();
                pthread_mutex_unlock(&g_flash_lock);
            }
            if (prof) {
                clock_gettime(CLOCK_MONOTONIC, &tp1);
                uint32_t total_us = (uint32_t)(((tp1.tv_sec - tp0.tv_sec) * 1000000LL) +
                    ((tp1.tv_nsec - tp0.tv_nsec) / 1000LL));
                uint32_t bgra_us = atomic_load_explicit(&g_prof_bgra_us, memory_order_relaxed);
                xigua_camera_klog(60, (stream->camera_id << 28) |
                    (((total_us / 100u) & 0x3FFFu) << 14) | ((bgra_us / 100u) & 0x3FFFu));
            }
            status = xigua_camera_connection_release(connection, &frame);
        } else if (status == kIOReturnNotReady) {
            XiguaCameraConnectionStatus state;
            status = kIOReturnSuccess;
            if (!(++idle % 16)) {
                status = xigua_camera_connection_status(connection, &state);
                if (status == kIOReturnSuccess && !state.running) {
                    if (state.native_error != 0 && restarts < 8) {
                        ++restarts;
                        xigua_camera_klog(19, (stream->camera_id << 8) | restarts);
                        const struct timespec settle = {.tv_nsec = 25000000};
                        nanosleep(&settle, NULL);
                        status = xigua_camera_connection_start(connection, stream->camera_id);
                        idle = 0;
                    } else {
                        syslog(LOG_ERR, "xigua camera cam=%u capture ended with error %d",
                            stream->camera_id, state.native_error);
                        status = kIOReturnOffline;
                    }
                }
            }
            const struct timespec delay = {.tv_nsec = 2000000};
            nanosleep(&delay, NULL);
        }
        finish_graph(stream, &graph, still);
    }
    if (stream->still_flash_fired) {
        stream->still_flash_fired = false;
        stream->still_flash_target = NULL;
        stream->still_flash_warmup = 0u;
        pthread_mutex_lock(&g_flash_lock);
        g_flash_strobing = false;
        apply_torch_hw_locked();
        pthread_mutex_unlock(&g_flash_lock);
    }
    if (status != kIOReturnSuccess)
        syslog(LOG_ERR, "xigua camera cam=%u stream ended %#x", stream->camera_id, status);
    for (unsigned dw = 0; dw < 100 && atomic_load_explicit(&g_video_encode_inflight, memory_order_acquire) > 0; ++dw) {
        const struct timespec dly = {.tv_nsec = 5000000};
        nanosleep(&dly, NULL);
    }
    for (unsigned i = 0; i < XiguaCameraFigOutputCount; ++i) {
        xigua_camera_output_destroy(outputs[i].output);
        if (outputs[i].owned_pool)
            CVPixelBufferPoolRelease(outputs[i].owned_pool);
    }
    /* Keep the shared IOUserClient + 48 MiB DMA/SMMU mapping hot across lens switches
     * so 1x <-> 0.5x and Rear <-> Front switches skip SMMU/48MiB teardown & rebuild. */
    if (status == kIOReturnSuccess) {
        if (xigua_camera_connection_stop(connection) != kIOReturnSuccess) {
            xigua_camera_connection_close(connection);
            g_shared_conn = NULL;
        }
    } else {
        xigua_camera_connection_close(connection);
        g_shared_conn = NULL;
    }

unlock:
    pthread_mutex_lock(&g_hw_owner_lock);
    if (g_hw_owner == stream)
        g_hw_owner = NULL;
    pthread_mutex_unlock(&g_hw_owner_lock);
    pthread_mutex_unlock(&g_hw_session_lock);
}

static void *stream_worker(void *context)
{
    Stream *stream = context;
    for (;;) {
        pthread_mutex_lock(&stream->lock);
        if (stream->invalidated || !(stream->started || stream->reserved) || !is_stream_hw_eligible(stream)) {
            stream->running = false;
            pthread_mutex_unlock(&stream->lock);
            break;
        }
        uint64_t generation = stream->generation;
        pthread_mutex_unlock(&stream->lock);
        run_session(stream, generation);
        pthread_mutex_lock(&stream->lock);
        if (generation == stream->generation) {
            /* Never wipe stream->started/reserved here — only stop_stream() from CMCapture
             * owns stream lifecycle, so transient HW/switch races never permanently kill a camera. */
            stream->running = false;
            pthread_mutex_unlock(&stream->lock);
            break;
        }
        pthread_mutex_unlock(&stream->lock);
    }
    stream_release(stream);
    return NULL;
}

static bool ensure_worker(Stream *stream)
{
    if (stream->running)
        return true;
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes))
        return false;
    pthread_t thread;
    bool started = false;
    if (!pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED)) {
        atomic_fetch_add_explicit(&stream->references, 1, memory_order_relaxed);
        stream->running = true;
        started = pthread_create(&thread, &attributes, stream_worker, stream) == 0;
        if (!started) {
            stream->running = false;
            stream_release(stream);
        }
    }
    pthread_attr_destroy(&attributes);
    return started;
}

static void preempt_other_hardware_owner(Stream *incoming, bool keep_started)
{
    (void)keep_started;
    Stream *peers[XiguaCameraCount] = {NULL};
    unsigned n = 0;
    pthread_mutex_lock(&g_hw_owner_lock);
    for (unsigned i = 0; i < XiguaCameraCount; ++i) {
        Stream *s = g_streams[i];
        if (s && s != incoming) {
            atomic_fetch_add_explicit(&s->references, 1, memory_order_relaxed);
            peers[n++] = s;
        }
    }
    if (g_hw_owner && g_hw_owner != incoming) {
        bool seen = false;
        for (unsigned i = 0; i < n; ++i)
            if (peers[i] == g_hw_owner) { seen = true; break; }
        if (!seen && n < XiguaCameraCount) {
            atomic_fetch_add_explicit(&g_hw_owner->references, 1, memory_order_relaxed);
            peers[n++] = g_hw_owner;
        }
    }
    pthread_mutex_unlock(&g_hw_owner_lock);
    for (unsigned i = 0; i < n; ++i) {
        Stream *other = peers[i];
        pthread_mutex_lock(&other->lock);
        ++other->generation;
        pthread_mutex_unlock(&other->lock);
        stream_release(other);
    }
}

static XiguaFigStatus start_stream(Stream *stream, bool reserve)
{
    if (!stream)
        return FigInvalidParameter;
    bool became_target = false;
    if (stream->camera_id == XiguaCameraIdFront) {
        pthread_mutex_lock(&g_hw_owner_lock);
        g_sync_master = NULL;
        g_hw_target = stream;
        became_target = true;
        pthread_mutex_unlock(&g_hw_owner_lock);
    } else {
        pthread_mutex_lock(&g_hw_owner_lock);
        if (!g_sync_master)
            g_sync_master = stream;
        if (g_sync_master == stream) {
            g_hw_target = stream;
            became_target = true;
        }
        pthread_mutex_unlock(&g_hw_owner_lock);
    }
    if (became_target)
        preempt_other_hardware_owner(stream, true);
    pthread_mutex_lock(&stream->lock);
    bool ready = !stream->invalidated;
    if (ready) {
        if (reserve)
            stream->reserved = true;
        else
            stream->started = true;
        if (is_stream_hw_eligible(stream)) {
            ++stream->generation;
            ready = ensure_worker(stream);
            if (!ready)
                stream->started = stream->reserved = false;
        }
    }
    pthread_mutex_unlock(&stream->lock);
    return ready ? 0 : FigUnavailable;
}

static void stop_stream(Stream *stream, bool invalidate, bool relinquish)
{
    if (!stream)
        return;
    pthread_mutex_lock(&g_hw_owner_lock);
    if (!relinquish) {
        if (g_sync_master == stream)
            g_sync_master = NULL;
        if (g_hw_target == stream)
            g_hw_target = NULL;
    }
    if (invalidate && stream->camera_id < XiguaCameraCount && g_streams[stream->camera_id] == stream)
        g_streams[stream->camera_id] = NULL;
    pthread_mutex_unlock(&g_hw_owner_lock);
    pthread_mutex_lock(&stream->lock);
    stream->reserved = false;
    if (!relinquish)
        stream->started = false;
    stream->invalidated |= invalidate;
    if (!stream->started || invalidate) {
        ++stream->generation;
        release_value(stream->pending_still);
        stream->pending_still = NULL;
    }
    pthread_mutex_unlock(&stream->lock);
}

static int dictionary_index(CFStringRef key)
{
    const CFStringRef keys[] = {CFSTR("VideoOutputConfigurations"), CFSTR("VideoOutputsEnabled"),
        CFSTR("VideoOutputHandlers"), CFSTR("VideoOutputsColorInfo")};
    for (unsigned i = 0; i < DictionaryCount; ++i)
        if (key_is(key, keys[i]))
            return (int)i;
    return -1;
}

static XiguaFigStatus stream_copy(XiguaFigObject object, XiguaFigString key,
    XiguaFigAllocator allocator, XiguaFigValue *out)
{
    (void)allocator;
    Stream *stream = stream_state(object);
    if (!stream)
        return property_result(out, NULL);
    CFTypeRef value = NULL;
    pthread_mutex_lock(&stream->lock);
    int index = dictionary_index(key);
    if (index >= 0 && index != Handlers)
        value = CFRetain(stream->dictionaries[index]);
    else if (key_is(key, CFSTR("SupportedPropertiesDictionary")))
        value = CFRetain(stream->supported);
    else if (key_is(key, CFSTR("SupportedFormatsArray"))) {
        static uint32_t fmt_logged;
        uint32_t bit = 1u << (stream->camera_id & 7u);
        if (!(__atomic_fetch_or(&fmt_logged, bit, __ATOMIC_RELAXED) & bit))
            xigua_camera_klog(17, stream->camera_id);
        value = CFRetain(stream->formats);
    }
    else if (key_is(key, CFSTR("PortType"))) {
        static uint32_t port_logged;
        uint32_t bit = 1u << (stream->camera_id & 7u);
        if (!(__atomic_fetch_or(&port_logged, bit, __ATOMIC_RELAXED) & bit))
            xigua_camera_klog(18, stream->camera_id);
        value = CFRetain(stream->port_type);
    }
    else if (key_is(key, CFSTR("UniqueID")) || key_is(key, CFSTR("ModelID")))
        value = CFRetain(stream->unique_id);
    else if (key_is(key, CFSTR("NonLocalizedName")) || key_is(key, CFSTR("LocalizedName")))
        value = CFRetain(stream->localized_name);
    else if (key_is(key, CFSTR("Clock")))
        value = CFRetain(CMClockGetHostTimeClock());
    else if (key_is(key, CFSTR("FormatIndex")))
        value = numeric(stream->format);
    else if (key_is(key, CFSTR("MinimumFrameRate")))
        value = numeric(stream->minimum_fps);
    else if (key_is(key, CFSTR("MaximumFrameRate")))
        value = numeric(stream->maximum_fps);
    else if (key_is(key, CFSTR("FocalLength")))
        value = numeric(stream->focal_length);
    else if (key_is(key, CFSTR("LensFNumber")))
        value = numeric(stream->f_number);
    else if (key_is(key, CFSTR("PixelSize")))
        value = numeric(stream->pixel_size);
    else if (key_is(key, CFSTR("CameraViewMatrix")) || key_is(key, CFSTR("CameraPoseMatrix"))) {
        static const float kIdentity3x4[12] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
        };
        value = CFDataCreate(NULL, (const UInt8 *)kIdentity3x4, sizeof(kIdentity3x4));
    }
    else if (key_is(key, CFSTR("SensorDimensions"))) {
        CFMutableDictionaryRef dims = dictionary();
        int32_t sw = (int32_t)stream->sensor_width;
        int32_t sh = (int32_t)stream->sensor_height;
        CFNumberRef nw = CFNumberCreate(NULL, kCFNumberSInt32Type, &sw);
        CFNumberRef nh = CFNumberCreate(NULL, kCFNumberSInt32Type, &sh);
        if (dims && nw && nh) {
            CFDictionarySetValue(dims, CFSTR("width"), nw);
            CFDictionarySetValue(dims, CFSTR("height"), nh);
            value = dims;
        } else {
            release_value(dims);
        }
        release_value(nw);
        release_value(nh);
    }
    else if (key_is(key, CFSTR("SynchronizedStreamsSecondaryStreamConfiguration"))) {
        if (stream->secondary_cfg) {
            value = CFRetain(stream->secondary_cfg);
        } else {
            CFMutableDictionaryRef scfg = dictionary();
            int32_t ratio = 1;
            CFNumberRef rnum = CFNumberCreate(NULL, kCFNumberSInt32Type, &ratio);
            if (scfg && rnum) {
                CFDictionarySetValue(scfg, CFSTR("PrimaryToSecondaryFrameRateRatio"), rnum);
                value = scfg;
            } else {
                release_value(scfg);
            }
            release_value(rnum);
        }
    }
    else if (key_is(key, CFSTR("MaxZoomFactor")))
        value = numeric(10.0);
    else if (key_is(key, CFSTR("VideoZoomFactor")))
        value = numeric(stream->zoom_factor >= 1.0 ? stream->zoom_factor : 1.0);
    else if (key_is(key, CFSTR("FocusMode")))
        value = numeric(stream->camera_id == XiguaCameraIdRear ? 2 : 0);
    else if (key_is(key, CFSTR("LensPosition")))
        value = numeric(clamp_d(((double)stream->af_dac - 200.0) / 600.0, 0.0, 1.0));
    else if (key_is(key, CFSTR("ColorSpace")))
        value = numeric(0);
    else if (key_is(key, CFSTR("MultipleOutputSupportEnabled")))
        value = CFRetain(kCFBooleanTrue);
    else if (key_is(key, CFSTR("VideoRecordingInProgress")))
        value = CFRetain(stream->recording ? kCFBooleanTrue : kCFBooleanFalse);
    else if (key_is(key, CFSTR("SupportedColorSpaces"))) {
        CFTypeRef srgb = numeric(0);
        value = srgb ? CFArrayCreate(NULL, &srgb, 1, &kCFTypeArrayCallBacks) : NULL;
        release_value(srgb);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("TorchLevel")) || (abi.prop_torch_level && key_is(key, abi.prop_torch_level)))) {
        pthread_mutex_lock(&g_flash_lock);
        double lvl = g_torch_level;
        pthread_mutex_unlock(&g_flash_lock);
        value = numeric(lvl);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("TorchBeamWidth")) || (abi.prop_torch_beam && key_is(key, abi.prop_torch_beam)))) {
        pthread_mutex_lock(&g_flash_lock);
        double bw = g_torch_beam;
        pthread_mutex_unlock(&g_flash_lock);
        value = numeric(bw);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("FlashMode")) || (abi.prop_flash_mode && key_is(key, abi.prop_flash_mode)))) {
        pthread_mutex_lock(&g_flash_lock);
        int32_t fm = g_flash_mode;
        pthread_mutex_unlock(&g_flash_lock);
        if (fm == 1 && abi.flash_mode_on)
            value = CFRetain(abi.flash_mode_on);
        else if (fm == 0 && abi.flash_mode_off)
            value = CFRetain(abi.flash_mode_off);
        else
            value = numeric((double)fm);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("LowCurrentTorchEnabled")) || (abi.prop_low_curr_torch && key_is(key, abi.prop_low_curr_torch)))) {
        pthread_mutex_lock(&g_flash_lock);
        bool lc = g_low_curr_torch;
        pthread_mutex_unlock(&g_flash_lock);
        value = CFRetain(lc ? kCFBooleanTrue : kCFBooleanFalse);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("HighCurrentTorchEnabled")) || (abi.prop_high_curr_torch && key_is(key, abi.prop_high_curr_torch)))) {
        pthread_mutex_lock(&g_flash_lock);
        bool hc = g_high_curr_torch;
        pthread_mutex_unlock(&g_flash_lock);
        value = CFRetain(hc ? kCFBooleanTrue : kCFBooleanFalse);
    }
    else if (stream->camera_id != XiguaCameraIdFront && key_is(key, CFSTR("TorchActive"))) {
        pthread_mutex_lock(&g_flash_lock);
        bool act = (g_torch_level > 0.001);
        pthread_mutex_unlock(&g_flash_lock);
        value = CFRetain(act ? kCFBooleanTrue : kCFBooleanFalse);
    }
    else if (stream->camera_id != XiguaCameraIdFront && key_is(key, CFSTR("FlashActive"))) {
        pthread_mutex_lock(&g_flash_lock);
        bool act = g_flash_strobing;
        pthread_mutex_unlock(&g_flash_lock);
        value = CFRetain(act ? kCFBooleanTrue : kCFBooleanFalse);
    }
    else if (stream->camera_id != XiguaCameraIdFront &&
             (key_is(key, CFSTR("TorchOverheated")) || key_is(key, CFSTR("FlashOverheated")))) {
        value = CFRetain(kCFBooleanFalse);
    }
    pthread_mutex_unlock(&stream->lock);
    if (!value && key) {
        typedef Boolean (*GetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
        static GetCStringFn get_cstr_copy;
        if (!get_cstr_copy)
            get_cstr_copy = (GetCStringFn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
        char buf[16] = {0};
        if (get_cstr_copy && get_cstr_copy(key, buf, sizeof(buf), kCFStringEncodingASCII)) {
            uint32_t tag4 = ((uint32_t)(uint8_t)buf[0] << 24) | ((uint32_t)(uint8_t)buf[1] << 16) |
                ((uint32_t)(uint8_t)buf[2] << 8) | (uint32_t)(uint8_t)buf[3];
            static uint32_t seen_c[24];
            static unsigned seen_cn;
            bool dup = false;
            for (unsigned si = 0; si < seen_cn && si < 24; ++si)
                if (seen_c[si] == tag4) { dup = true; break; }
            if (!dup && seen_cn < 24) {
                seen_c[seen_cn++] = tag4;
                xigua_camera_klog(48, tag4);
            }
        }
    }
    return property_result(out, value);
}

static XiguaFigStatus stream_set(XiguaFigObject object, XiguaFigString key, XiguaFigValue value)
{
    Stream *stream = stream_state(object);
    if (!stream)
        return FigUnavailable;
    XiguaFigStatus result = FigUnsupported;
    int index = dictionary_index(key);
    bool still = key_is(key, CFSTR("StillImageCaptureNow")) ||
        (abi.still_capture_now && key_is(key, abi.still_capture_now));
    if (index >= 0 || still) {
        CFDictionaryRef copy = NULL;
        if (still && value == NULL) {
            copy = dictionary();
        } else {
            if (!is_type(value, CFDictionaryGetTypeID()))
                return FigInvalidParameter;
            copy = CFDictionaryCreateCopy(NULL, value);
        }
        if (!copy)
            return FigUnavailable;
        Stream *target = stream;
        if (still && stream->camera_id == XiguaCameraIdRear) {
            /* Apple's Bravo BWFigVideoCaptureDevice always dispatches StillImageCaptureNow
             * to the primary Bravo stream (_captureStream = Wide) even when SuperWide is the
             * active synchronized master. Route the trigger to the active sync-group master. */
            pthread_mutex_lock(&g_hw_owner_lock);
            Stream *sm = g_sync_master;
            pthread_mutex_unlock(&g_hw_owner_lock);
            if (sm && sm != stream && sm->camera_id == XiguaCameraIdUltraWide) {
                pthread_mutex_lock(&sm->lock);
                bool sm_active = !sm->invalidated && sm->started;
                pthread_mutex_unlock(&sm->lock);
                if (sm_active)
                    target = sm;
            }
        }
        pthread_mutex_lock(&target->lock);
        if (target->invalidated || (still && target->pending_still)) {
            result = FigUnavailable;
        } else if (still) {
            target->pending_still = copy;
            copy = NULL;
            xigua_camera_klog(6, (target->camera_id << 24) | 0xFFFFu);
            result = 0;
        } else {
            if (index == Configurations) {
                CFMutableDictionaryRef fixed = CFDictionaryCreateMutableCopy(NULL, 0, copy);
                if (fixed) {
                    for (unsigned oi = 0; oi < XiguaCameraFigOutputCount; ++oi) {
                        CFTypeRef cfg = CFDictionaryGetValue(fixed, abi.output_keys[oi]);
                        if (is_type(cfg, CFDictionaryGetTypeID())) {
                            uint32_t cw = 0, cpf = 0;
                            pool_dimension((CFDictionaryRef)cfg, abi.width, &cw);
                            pool_dimension((CFDictionaryRef)cfg, abi.pixel_format, &cpf);
                            if (cw > 0 && cpf == 0 && abi.pixel_format) {
                                CFMutableDictionaryRef mcfg = CFDictionaryCreateMutableCopy(NULL, 0,
                                    (CFDictionaryRef)cfg);
                                if (mcfg) {
                                    int32_t fourcc = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
                                    CFNumberRef pf_num = CFNumberCreate(NULL, kCFNumberSInt32Type, &fourcc);
                                    if (pf_num) {
                                        CFDictionarySetValue(mcfg, abi.pixel_format, pf_num);
                                        CFRelease(pf_num);
                                    }
                                    CFDictionarySetValue(fixed, abi.output_keys[oi], mcfg);
                                    CFRelease(mcfg);
                                    cpf = (uint32_t)fourcc;
                                }
                            }
                            xigua_camera_klog(20u + oi, (stream->camera_id << 24) | (oi << 16) | (cw & 0xFFFFu));
                            xigua_camera_klog(30u + oi, cpf);
                        }
                    }
                    CFRelease(copy);
                    copy = fixed;
                }
            }
            CFDictionaryRef old = stream->dictionaries[index];
            stream->dictionaries[index] = copy;
            copy = old;
            xigua_camera_klog(11, (stream->camera_id << 24) | ((uint32_t)index << 16) |
                ((uint32_t)CFDictionaryGetCount(stream->dictionaries[index]) & 0xFFFFu));
            result = 0;
        }
        pthread_mutex_unlock(&target->lock);
        release_value(copy);
        return result;
    }

    double number;
    pthread_mutex_lock(&stream->lock);
    if (stream->invalidated) {
        result = FigUnavailable;
    } else if (key_is(key, CFSTR("FormatIndex"))) {
        if (read_number(value, &number) && number >= 0 && number < CFArrayGetCount(stream->formats)) {
            stream->format = (int)number;
            xigua_camera_klog(7, (stream->camera_id << 24) | (uint32_t)stream->format);
            xigua_camera_trace_value("SelectedFormatIndex", (uint32_t)stream->format);
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (key_is(key, CFSTR("MinimumFrameRate")) || key_is(key, CFSTR("MaximumFrameRate"))) {
        if (read_number(value, &number) && number >= 1 && number <= 30) {
            if (key_is(key, CFSTR("MinimumFrameRate")))
                stream->minimum_fps = number;
            else
                stream->maximum_fps = number;
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (key_is(key, CFSTR("ColorSpace"))) {
        result = read_number(value, &number) && number == 0 ? 0 : FigUnsupported;
    } else if (key_is(key, CFSTR("VideoRecordingInProgress")) && is_type(value, CFBooleanGetTypeID())) {
        stream->recording = CFBooleanGetValue(value);
        xigua_camera_klog(8, (stream->camera_id << 24) | (uint32_t)stream->recording);
        result = 0;
    } else if (key_is(key, CFSTR("VideoZoomFactor"))) {
        if (read_number(value, &number) && isfinite(number) && number >= 1.0 && number <= 10.0) {
            bool zchg = fabs(stream->zoom_factor - number) > 0.05;
            stream->zoom_factor = number;
            if (zchg)
                xigua_camera_klog(56, (stream->camera_id << 24) | 0x800000u |
                    ((uint32_t)lround(number * 256.0) & 0xFFFFu));
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (key_is(key, CFSTR("SynchronizedStreamsSecondaryStreamConfiguration"))) {
        if (value == NULL || is_type(value, CFDictionaryGetTypeID())) {
            release_value(stream->secondary_cfg);
            stream->secondary_cfg = value ? CFDictionaryCreateCopy(NULL, (CFDictionaryRef)value) : NULL;
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (key_is(key, CFSTR("FocusMode")) || key_is(key, CFSTR("LensPosition"))) {
        if (stream->camera_id == XiguaCameraIdRear)
            stream->af_retrigger = true;
        result = 0;
    } else if (key_is(key, CFSTR("FocusPointOfInterest")) || key_is(key, CFSTR("AFWindowParams"))) {
        if (stream->camera_id == XiguaCameraIdRear) {
            if (is_type(value, CFDictionaryGetTypeID())) {
                double rx = 0.5, ry = 0.5;
                if (read_number(CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("X")), &rx) &&
                    read_number(CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("Y")), &ry)) {
                    stream->af_roi_x = clamp_d(rx, 0.1, 0.9);
                    stream->af_roi_y = clamp_d(ry, 0.1, 0.9);
                }
            }
            stream->af_retrigger = true;
        }
        result = 0;
    } else if (key_is(key, CFSTR("MultipleOutputSupportEnabled")) && is_type(value, CFBooleanGetTypeID())) {
        result = 0;
    } else if (stream->camera_id != XiguaCameraIdFront &&
               (key_is(key, CFSTR("TorchLevel")) || (abi.prop_torch_level && key_is(key, abi.prop_torch_level)))) {
        if (read_number(value, &number) && isfinite(number)) {
            if (number < 0.0) number = 0.0;
            if (number > 1.0) number = 1.0;
            pthread_mutex_lock(&g_flash_lock);
            g_torch_level = number;
            apply_torch_hw_locked();
            pthread_mutex_unlock(&g_flash_lock);
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (stream->camera_id != XiguaCameraIdFront &&
               (key_is(key, CFSTR("TorchBeamWidth")) || (abi.prop_torch_beam && key_is(key, abi.prop_torch_beam)))) {
        if (read_number(value, &number) && isfinite(number)) {
            pthread_mutex_lock(&g_flash_lock);
            g_torch_beam = clamp_d(number, 0.0, 1.0);
            pthread_mutex_unlock(&g_flash_lock);
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (stream->camera_id != XiguaCameraIdFront &&
               (key_is(key, CFSTR("FlashMode")) || (abi.prop_flash_mode && key_is(key, abi.prop_flash_mode)))) {
        int32_t fm = 0;
        if (parse_flash_mode(value, &fm)) {
            pthread_mutex_lock(&g_flash_lock);
            g_flash_mode = fm;
            pthread_mutex_unlock(&g_flash_lock);
            xigua_camera_klog(57, 0x03000000u | ((uint32_t)fm & 0xFFFFu));
            result = 0;
        } else {
            result = FigInvalidParameter;
        }
    } else if (stream->camera_id != XiguaCameraIdFront &&
               (key_is(key, CFSTR("LowCurrentTorchEnabled")) || (abi.prop_low_curr_torch && key_is(key, abi.prop_low_curr_torch))) &&
               is_type(value, CFBooleanGetTypeID())) {
        pthread_mutex_lock(&g_flash_lock);
        g_low_curr_torch = CFBooleanGetValue(value);
        if (g_torch_level > 0.001)
            apply_torch_hw_locked();
        pthread_mutex_unlock(&g_flash_lock);
        result = 0;
    } else if (stream->camera_id != XiguaCameraIdFront &&
               (key_is(key, CFSTR("HighCurrentTorchEnabled")) || (abi.prop_high_curr_torch && key_is(key, abi.prop_high_curr_torch))) &&
               is_type(value, CFBooleanGetTypeID())) {
        pthread_mutex_lock(&g_flash_lock);
        g_high_curr_torch = CFBooleanGetValue(value);
        if (g_torch_level > 0.001)
            apply_torch_hw_locked();
        pthread_mutex_unlock(&g_flash_lock);
        result = 0;
    }
    pthread_mutex_unlock(&stream->lock);
    if (result == FigInvalidParameter) {
        xigua_camera_klog(12, (stream->camera_id << 24) | 0xEEEEu);
        if (key) {
            typedef Boolean (*GetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
            static GetCStringFn get_cstr_inv;
            if (!get_cstr_inv)
                get_cstr_inv = (GetCStringFn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
            char ibuf[16] = {0};
            if (get_cstr_inv && get_cstr_inv(key, ibuf, sizeof(ibuf), kCFStringEncodingASCII)) {
                uint32_t tag4 = ((uint32_t)(uint8_t)ibuf[0] << 24) | ((uint32_t)(uint8_t)ibuf[1] << 16) |
                    ((uint32_t)(uint8_t)ibuf[2] << 8) | (uint32_t)(uint8_t)ibuf[3];
                xigua_camera_klog(13, tag4);
            }
        }
    }
    else if (result == FigUnsupported && key) {
        typedef Boolean (*GetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
        static GetCStringFn get_cstr;
        if (!get_cstr)
            get_cstr = (GetCStringFn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
        char buf[16] = {0};
        if (get_cstr && get_cstr(key, buf, sizeof(buf), kCFStringEncodingASCII)) {
            uint32_t tag4 = ((uint32_t)(uint8_t)buf[0] << 24) | ((uint32_t)(uint8_t)buf[1] << 16) |
                ((uint32_t)(uint8_t)buf[2] << 8) | (uint32_t)(uint8_t)buf[3];
            static uint32_t seen[16];
            static unsigned seen_n;
            bool dup = false;
            for (unsigned si = 0; si < seen_n && si < 16; ++si)
                if (seen[si] == tag4) { dup = true; break; }
            if (!dup && seen_n < 16) {
                seen[seen_n++] = tag4;
                xigua_camera_klog(45, tag4);
            }
        }
    }
    return result;
}

static XiguaFigStatus stream_start(XiguaFigObject object)
{
    Stream *s = stream_state(object);
    if (s)
        xigua_camera_klog(3, s->camera_id);
    return start_stream(s, false);
}

static XiguaFigStatus stream_stop(XiguaFigObject object)
{
    Stream *s = stream_state(object);
    if (s)
        xigua_camera_klog(4, s->camera_id);
    stop_stream(s, false, false);
    return 0;
}

static XiguaFigStatus stream_invalidate(XiguaFigObject object)
{
    stop_stream(stream_state(object), true, false);
    return 0;
}

static void stream_finalize(XiguaFigObject object)
{
    Stream *stream = stream_state(object);
    if (stream) {
        stop_stream(stream, true, false);
        stream_release(stream);
    }
}

static XiguaFigStatus stream_add_attachments(XiguaFigObject object, XiguaFigSampleBuffer buffer,
    XiguaFigDictionary options)
{
    (void)object;
    (void)options;
    if (!buffer)
        return FigInvalidParameter;
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(buffer);
    if (image) {
        CFDictionaryRef attachments = CVBufferCopyAttachments(image, kCVAttachmentMode_ShouldPropagate);
        if (attachments) {
            CMSetAttachments(buffer, attachments, kCMAttachmentMode_ShouldPropagate);
            CFRelease(attachments);
        }
    }
    return 0;
}

static const XiguaFigBaseClass stream_base = {
    .version = XiguaFigBaseVersion, .storage_size = sizeof(Stream *),
    .invalidate = stream_invalidate, .finalize = stream_finalize,
    .copy_property = stream_copy, .set_property = stream_set,
};
static const XiguaFigStreamClass stream_class = {
    .version = XiguaFigStreamVersion, .start = stream_start, .stop = stream_stop,
    .add_attachments = stream_add_attachments,
};
static const XiguaFigStreamVTable stream_vtable = {.base = &stream_base, .stream = &stream_class};

static bool device_contains_stream(Device *device, const void *candidate)
{
    if (!device || !device->streams || !candidate)
        return false;
    CFIndex count = CFArrayGetCount(device->streams);
    for (CFIndex i = 0; i < count; ++i)
        if (CFArrayGetValueAtIndex(device->streams, i) == candidate)
            return true;
    return false;
}

static bool owns_streams(Device *device, CFArrayRef streams)
{
    if (!streams)
        return true;
    if (!is_type(streams, CFArrayGetTypeID()))
        return false;
    CFIndex count = CFArrayGetCount(streams);
    if (count <= 0)
        return false;
    for (CFIndex i = 0; i < count; ++i)
        if (!device_contains_stream(device, CFArrayGetValueAtIndex(streams, i)))
            return false;
    return true;
}

static void log_missing_key(uint32_t tag, CFStringRef key, uint32_t *seen, unsigned *seen_n, unsigned max_n)
{
    if (!key)
        return;
    typedef Boolean (*GetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
    static GetCStringFn get_cstr;
    if (!get_cstr)
        get_cstr = (GetCStringFn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
    char buf[16] = {0};
    if (get_cstr && get_cstr(key, buf, sizeof(buf), kCFStringEncodingASCII)) {
        uint32_t tag4 = ((uint32_t)(uint8_t)buf[0] << 24) | ((uint32_t)(uint8_t)buf[1] << 16) |
            ((uint32_t)(uint8_t)buf[2] << 8) | (uint32_t)(uint8_t)buf[3];
        for (unsigned si = 0; si < *seen_n && si < max_n; ++si)
            if (seen[si] == tag4)
                return;
        if (*seen_n < max_n) {
            seen[(*seen_n)++] = tag4;
            xigua_camera_klog(tag, tag4);
        }
    }
}

static XiguaFigStatus device_copy(XiguaFigObject object, XiguaFigString key,
    XiguaFigAllocator allocator, XiguaFigValue *out)
{
    (void)allocator;
    Device *device = abi.storage(object);
    CFTypeRef value = NULL;
    if (key_is(key, CFSTR("StreamArray")))
        value = CFRetain(device->streams);
    else if (key_is(key, CFSTR("Clock")))
        value = CFRetain(CMClockGetHostTimeClock());
    else if (key_is(key, CFSTR("SupportedPropertiesDictionary")))
        value = CFRetain(device->supported);
    else if (key_is(key, CFSTR("SupportedSynchronizedStreamsGroups")))
        value = device->sync_groups ? CFRetain(device->sync_groups) :
            CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
    else if (key_is(key, CFSTR("ClientIsActive")))
        value = CFRetain(atomic_load(&device->active) ? kCFBooleanTrue : kCFBooleanFalse);
    if (!value) {
        static uint32_t dev_seen[16];
        static unsigned dev_seen_n;
        log_missing_key(54, key, dev_seen, &dev_seen_n, 16);
    }
    return property_result(out, value);
}

static XiguaFigStatus device_set(XiguaFigObject object, XiguaFigString key, XiguaFigValue value)
{
    if (!key_is(key, CFSTR("ClientIsActive"))) {
        static uint32_t dev_set_seen[16];
        static unsigned dev_set_seen_n;
        log_missing_key(55, key, dev_set_seen, &dev_set_seen_n, 16);
        return FigUnsupported;
    }
    if (!is_type(value, CFBooleanGetTypeID()))
        return FigInvalidParameter;
    Device *device = abi.storage(object);
    atomic_store(&device->active, CFBooleanGetValue(value));
    return 0;
}

static XiguaFigStatus request_control(XiguaFigObject object, XiguaFigArray streams, XiguaFigDictionary options)
{
    (void)options;
    Device *device = abi.storage(object);
    if (!owns_streams(device, streams))
        return FigInvalidParameter;
    uint32_t mask = 0;
    uint32_t cnt = streams ? (uint32_t)CFArrayGetCount(streams) : 0xFFu;
    if (streams) {
        for (CFIndex i = 0; i < CFArrayGetCount(streams); ++i) {
            Stream *st = stream_state((XiguaFigObject)CFArrayGetValueAtIndex(streams, i));
            if (st)
                mask |= (1u << (st->camera_id & 7u));
        }
    }
    static uint32_t req_count;
    uint32_t n = __atomic_add_fetch(&req_count, 1, __ATOMIC_RELAXED);
    if (n <= 24 || (n & 0xFFu) == 0)
        xigua_camera_klog(2, (mask << 8) | (cnt & 0xFFu));
    /* Defer physical sensor/SMMU start until explicit stream_start() so early-boot
     * discovery/control probes do not spin up camera rails before Wi-Fi settles SMMU. */
    return 0;
}

static XiguaFigStatus relinquish_control(XiguaFigObject object, XiguaFigArray streams, XiguaFigDictionary options)
{
    (void)options;
    Device *device = abi.storage(object);
    if (!owns_streams(device, streams))
        return FigInvalidParameter;
    CFArrayRef list = streams ? streams : device->streams;
    CFIndex count = CFArrayGetCount(list);
    static uint32_t rel_count;
    uint32_t n = __atomic_add_fetch(&rel_count, 1, __ATOMIC_RELAXED);
    if (n <= 16 || (n & 0xFFu) == 0)
        xigua_camera_klog(55, ((uint32_t)count & 0xFFu) | (n << 8));
    for (CFIndex i = 0; i < count; ++i)
        stop_stream(stream_state((XiguaFigObject)CFArrayGetValueAtIndex(list, i)), false, true);
    return 0;
}

static XiguaFigStatus device_invalidate(XiguaFigObject object)
{
    Device *device = abi.storage(object);
    if (device->streams) {
        CFIndex count = CFArrayGetCount(device->streams);
        for (CFIndex i = 0; i < count; ++i)
            stream_invalidate((XiguaFigObject)CFArrayGetValueAtIndex(device->streams, i));
    }
    return 0;
}

static void device_finalize(XiguaFigObject object)
{
    Device *device = abi.storage(object);
    device_invalidate(object);
    release_value(device->sync_groups);
    release_value(device->streams);
    release_value(device->supported);
}

/* -------------------------------------------------------------------------
 * 24A446 FigCaptureSynchronizedStreamsGroup (Back Dual Wide: IMX890 + IMX355)
 * Exact PAC discriminators verified from H16ISP.mediacapture (0x275eaa8a8).
 * Enables stock Camera.app 0.5x / 1x / 2x switching with exclusive CSID0/IFE0
 * Master/Slave arbitration between Rear Main (1x/2x) and Rear Ultra Wide (0.5x).
 * ------------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t lock;
    CFArrayRef supported_streams;
    CFArrayRef active_streams;
    XiguaFigObject rear_obj;
    XiguaFigObject uw_obj;
    XiguaFigObject master_obj;
    CFDictionaryRef master_config;
    CFDictionaryRef primary_config;
    CFDictionaryRef base_zoom_by_port;
    CFArrayRef base_zooms;
    CFDictionaryRef extrinsics;
    CFDictionaryRef zoom_by_port_output;
    CFDictionaryRef supported;
    bool mid_frame_sync;
} SyncGroup;

static CFDictionaryRef build_sync_group_supported(void)
{
    const Property props[] = {
        {abi.sg_supported_streams, CFSTR("Collection"), CFSTR("ReadOnly")},
        {abi.sg_active_streams, CFSTR("Collection"), CFSTR("ReadWrite")},
        {abi.sg_sync_master, CFSTR("Object"), CFSTR("ReadWrite")},
        {abi.sg_sync_primary, CFSTR("Object"), CFSTR("ReadWrite")},
        {abi.sg_base_zoom_by_port, CFSTR("Collection"), CFSTR("ReadOnly")},
        {abi.sg_base_zooms, CFSTR("Collection"), CFSTR("ReadOnly")},
        {abi.sg_master_cfg, CFSTR("Collection"), CFSTR("ReadWrite")},
        {abi.sg_master_cfg_keys, CFSTR("Collection"), CFSTR("ReadOnly")},
        {abi.sg_primary_cfg, CFSTR("Collection"), CFSTR("ReadWrite")},
        {abi.sg_primary_cfg_keys, CFSTR("Collection"), CFSTR("ReadOnly")},
        {CFSTR("Extrinsics"), CFSTR("Collection"), CFSTR("ReadOnly")},
        {CFSTR("MaximumNumberOfSecondaryStreamsWithFrameProcessingEnabled"), CFSTR("Number"), CFSTR("ReadOnly")},
        {CFSTR("MaximumNumberOfSecondaryStreamsWithoutFrameSkipping"), CFSTR("Number"), CFSTR("ReadOnly")},
        {CFSTR("MinimumPrimaryToSecondaryFrameRateRatio"), CFSTR("Number"), CFSTR("ReadOnly")},
        {CFSTR("MidFrameSynchronizationEnabled"), CFSTR("Boolean"), CFSTR("ReadWrite")},
        {CFSTR("ZoomFactorByPortTypeAndOutput"), CFSTR("Collection"), CFSTR("ReadWrite")},
    };
    return supported(props, sizeof(props) / sizeof(props[0]));
}

static SyncGroup *sync_group_state(XiguaFigObject object)
{
    SyncGroup **st = abi.storage(object);
    return st ? *st : NULL;
}

static void sync_group_switch_master(SyncGroup *sg, XiguaFigObject new_master_obj)
{
    if (!sg || !new_master_obj)
        return;
    Stream *target = stream_state(new_master_obj);
    if (!target || (target->camera_id != XiguaCameraIdRear && target->camera_id != XiguaCameraIdUltraWide))
        return;
    bool changed = false;
    pthread_mutex_lock(&g_hw_owner_lock);
    if (g_sync_master != target || g_hw_target != target) {
        g_sync_master = target;
        g_hw_target = target;
        changed = true;
    }
    pthread_mutex_unlock(&g_hw_owner_lock);
    if (changed) {
        xigua_camera_klog(51, target->camera_id);
        preempt_other_hardware_owner(target, true);
    }
    pthread_mutex_lock(&target->lock);
    if (!target->invalidated && (target->started || target->reserved) && (changed || !target->running)) {
        ++target->generation;
        (void)ensure_worker(target);
    }
    pthread_mutex_unlock(&target->lock);
}

static XiguaFigObject sync_group_resolve_stream(SyncGroup *sg, CFTypeRef candidate)
{
    if (!sg || !candidate)
        return NULL;
    if (candidate == sg->rear_obj || candidate == sg->uw_obj)
        return (XiguaFigObject)candidate;
    if (is_type(candidate, CFStringGetTypeID())) {
        if (key_is((CFStringRef)candidate, abi.rear_port))
            return sg->rear_obj;
        if (key_is((CFStringRef)candidate, abi.superwide_port))
            return sg->uw_obj;
    }
    return NULL;
}

static XiguaFigStatus sync_group_copy(XiguaFigObject object, XiguaFigString key,
    XiguaFigAllocator allocator, XiguaFigValue *out)
{
    (void)allocator;
    SyncGroup *sg = sync_group_state(object);
    if (!sg || !key)
        return property_result(out, NULL);
    CFTypeRef value = NULL;
    pthread_mutex_lock(&sg->lock);
    if (key_is(key, CFSTR("SupportedPropertiesDictionary"))) {
        value = retain_value(sg->supported);
    } else if (key_is(key, abi.sg_supported_streams)) {
        value = retain_value(sg->supported_streams);
        xigua_camera_klog(50, 1);
    } else if (key_is(key, abi.sg_active_streams)) {
        value = retain_value(sg->active_streams);
    } else if (key_is(key, abi.sg_sync_master) || key_is(key, abi.sg_sync_primary)) {
        value = retain_value(sg->master_obj);
    } else if (key_is(key, abi.sg_base_zoom_by_port)) {
        value = retain_value(sg->base_zoom_by_port);
        xigua_camera_klog(50, 2);
    } else if (key_is(key, abi.sg_base_zooms)) {
        value = retain_value(sg->base_zooms);
    } else if (key_is(key, CFSTR("Extrinsics"))) {
        value = retain_value(sg->extrinsics);
    } else if (key_is(key, CFSTR("MaximumNumberOfSecondaryStreamsWithFrameProcessingEnabled"))) {
        value = numeric(0);
    } else if (key_is(key, CFSTR("MaximumNumberOfSecondaryStreamsWithoutFrameSkipping"))) {
        value = numeric(0);
    } else if (key_is(key, CFSTR("MinimumPrimaryToSecondaryFrameRateRatio"))) {
        value = numeric(1);
    } else if (key_is(key, CFSTR("MidFrameSynchronizationEnabled"))) {
        value = CFRetain(sg->mid_frame_sync ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (key_is(key, CFSTR("ZoomFactorByPortTypeAndOutput"))) {
        value = sg->zoom_by_port_output ? CFRetain(sg->zoom_by_port_output) : dictionary();
    } else if (key_is(key, abi.sg_master_cfg)) {
        value = retain_value(sg->master_config);
    } else if (key_is(key, abi.sg_primary_cfg)) {
        value = retain_value(sg->primary_config);
    } else if (key_is(key, abi.sg_master_cfg_keys)) {
        const void *ks[5];
        CFIndex n = 0;
        if (abi.sg_key_master) ks[n++] = abi.sg_key_master;
        if (abi.sg_key_slave_cfg) ks[n++] = abi.sg_key_slave_cfg;
        if (abi.sg_key_ae_master) ks[n++] = abi.sg_key_ae_master;
        if (abi.sg_key_af_master) ks[n++] = abi.sg_key_af_master;
        if (abi.sg_key_awb_master) ks[n++] = abi.sg_key_awb_master;
        value = CFArrayCreate(NULL, ks, n, &kCFTypeArrayCallBacks);
    } else if (key_is(key, abi.sg_primary_cfg_keys)) {
        const void *ks[5];
        CFIndex n = 0;
        if (abi.sg_key_primary) ks[n++] = abi.sg_key_primary;
        if (abi.sg_key_secondary_cfg) ks[n++] = abi.sg_key_secondary_cfg;
        if (abi.sg_key_ae_primary) ks[n++] = abi.sg_key_ae_primary;
        if (abi.sg_key_af_primary) ks[n++] = abi.sg_key_af_primary;
        if (abi.sg_key_awb_primary) ks[n++] = abi.sg_key_awb_primary;
        value = CFArrayCreate(NULL, ks, n, &kCFTypeArrayCallBacks);
    }
    pthread_mutex_unlock(&sg->lock);
    if (!value) {
        static uint32_t sg_seen[16];
        static unsigned sg_seen_n;
        log_missing_key(52, key, sg_seen, &sg_seen_n, 16);
    }
    return property_result(out, value);
}

static XiguaFigStatus sync_group_set(XiguaFigObject object, XiguaFigString key, XiguaFigValue value)
{
    SyncGroup *sg = sync_group_state(object);
    if (!sg || !key)
        return FigInvalidParameter;
    XiguaFigObject promote = NULL;
    bool handled = false;
    pthread_mutex_lock(&sg->lock);
    if (key_is(key, abi.sg_active_streams)) {
        handled = true;
        if (value && is_type(value, CFArrayGetTypeID())) {
            release_value(sg->active_streams);
            sg->active_streams = (CFArrayRef)CFRetain(value);
            CFIndex cnt = CFArrayGetCount(sg->active_streams);
            if (cnt == 1) {
                XiguaFigObject only = sync_group_resolve_stream(sg, CFArrayGetValueAtIndex(sg->active_streams, 0));
                if (only) {
                    sg->master_obj = only;
                    promote = only;
                }
            } else if (cnt > 1 && sg->master_obj) {
                promote = sg->master_obj;
            }
            xigua_camera_klog(50, 0x100u | ((uint32_t)cnt & 0xFu));
        }
    } else if (key_is(key, abi.sg_sync_master) || key_is(key, abi.sg_sync_primary)) {
        handled = true;
        XiguaFigObject m = sync_group_resolve_stream(sg, value);
        if (m) {
            sg->master_obj = m;
            promote = m;
            Stream *ms = stream_state(m);
            if (ms)
                xigua_camera_klog(50, 0x200u | (ms->camera_id & 0xFu));
        }
    } else if (key_is(key, abi.sg_master_cfg) || key_is(key, abi.sg_primary_cfg)) {
        handled = true;
        if (value && is_type(value, CFDictionaryGetTypeID())) {
            CFDictionaryRef dict = (CFDictionaryRef)value;
            if (key_is(key, abi.sg_master_cfg)) {
                release_value(sg->master_config);
                sg->master_config = CFDictionaryCreateCopy(NULL, dict);
            } else {
                release_value(sg->primary_config);
                sg->primary_config = CFDictionaryCreateCopy(NULL, dict);
            }
            CFTypeRef mv = CFDictionaryGetValue(dict, abi.sg_key_master);
            if (!mv) mv = CFDictionaryGetValue(dict, abi.sg_key_primary);
            XiguaFigObject m = sync_group_resolve_stream(sg, mv);
            if (m) {
                sg->master_obj = m;
                promote = m;
                Stream *ms = stream_state(m);
                if (ms)
                    xigua_camera_klog(50, 0x300u | (ms->camera_id & 0xFu));
            }
        }
    } else if (key_is(key, CFSTR("MidFrameSynchronizationEnabled"))) {
        handled = true;
        if (is_type(value, CFBooleanGetTypeID()))
            sg->mid_frame_sync = CFBooleanGetValue(value);
    } else if (key_is(key, CFSTR("StillImageCaptureNow")) ||
               (abi.still_capture_now && key_is(key, abi.still_capture_now))) {
        handled = true;
        XiguaFigObject mobj = sg->master_obj ? sg->master_obj : sg->rear_obj;
        Stream *ms = stream_state(mobj);
        pthread_mutex_unlock(&sg->lock);
        if (!ms)
            return FigUnavailable;
        CFDictionaryRef copy = (value && is_type(value, CFDictionaryGetTypeID())) ?
            CFDictionaryCreateCopy(NULL, (CFDictionaryRef)value) : dictionary();
        if (!copy)
            return FigUnavailable;
        XiguaFigStatus st = 0;
        pthread_mutex_lock(&ms->lock);
        if (ms->invalidated || ms->pending_still) {
            st = FigUnavailable;
        } else {
            ms->pending_still = copy;
            copy = NULL;
            xigua_camera_klog(6, (ms->camera_id << 24) | 0xFFFEu);
        }
        pthread_mutex_unlock(&ms->lock);
        release_value(copy);
        return st;
    } else if (key_is(key, CFSTR("ZoomFactorByPortTypeAndOutput"))) {
        handled = true;
        if (value && is_type(value, CFDictionaryGetTypeID())) {
            CFDictionaryRef dict = (CFDictionaryRef)value;
            release_value(sg->zoom_by_port_output);
            sg->zoom_by_port_output = CFDictionaryCreateCopy(NULL, dict);
            XiguaFigObject objs[2] = {sg->rear_obj, sg->uw_obj};
            CFStringRef ports[2] = {abi.rear_port, abi.superwide_port};
            for (unsigned i = 0; i < 2; ++i) {
                CFTypeRef pv = ports[i] ? CFDictionaryGetValue(dict, ports[i]) : NULL;
                double z = 0.0;
                if (read_number(pv, &z)) {
                    /* direct number */
                } else if (is_type(pv, CFDictionaryGetTypeID())) {
                    CFDictionaryRef od = (CFDictionaryRef)pv;
                    CFTypeRef zv = abi.output_keys[XiguaCameraFigSecondary] ?
                        CFDictionaryGetValue(od, abi.output_keys[XiguaCameraFigSecondary]) : NULL;
                    if (!zv && abi.output_keys[XiguaCameraFigPrimary])
                        zv = CFDictionaryGetValue(od, abi.output_keys[XiguaCameraFigPrimary]);
                    (void)read_number(zv, &z);
                }
                if (isfinite(z) && z >= 1.0 && z <= 10.0) {
                    Stream *st = stream_state(objs[i]);
                    if (st) {
                        pthread_mutex_lock(&st->lock);
                        bool zchg = fabs(st->zoom_factor - z) > 0.05;
                        st->zoom_factor = z;
                        pthread_mutex_unlock(&st->lock);
                        if (zchg)
                            xigua_camera_klog(56, (st->camera_id << 24) | ((uint32_t)lround(z * 256.0) & 0xFFFFu));
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&sg->lock);
    if (!handled) {
        static uint32_t sgs_seen[16];
        static unsigned sgs_seen_n;
        log_missing_key(53, key, sgs_seen, &sgs_seen_n, 16);
    }
    if (promote)
        sync_group_switch_master(sg, promote);
    return 0;
}

static XiguaFigStatus sync_group_stop(XiguaFigObject object)
{
    SyncGroup *sg = sync_group_state(object);
    if (sg) {
        stop_stream(stream_state(sg->rear_obj), false, false);
        stop_stream(stream_state(sg->uw_obj), false, false);
        xigua_camera_klog(50, 0xFFu);
    }
    return 0;
}

static void sync_group_finalize(XiguaFigObject object)
{
    SyncGroup *sg = sync_group_state(object);
    if (!sg)
        return;
    release_value(sg->supported_streams);
    release_value(sg->active_streams);
    release_value(sg->master_config);
    release_value(sg->primary_config);
    release_value(sg->base_zoom_by_port);
    release_value(sg->base_zooms);
    release_value(sg->extrinsics);
    release_value(sg->zoom_by_port_output);
    release_value(sg->supported);
    pthread_mutex_destroy(&sg->lock);
    free(sg);
}

static const XiguaFigBaseClass sync_group_base = {
    .version = XiguaFigBaseVersion, .storage_size = sizeof(SyncGroup *),
    .finalize = sync_group_finalize,
    .copy_property = sync_group_copy, .set_property = sync_group_set,
};
static const XiguaFigSyncGroupClass sync_group_class = {
    .version = XiguaFigSyncGroupVersion, .stop = sync_group_stop,
};
static const XiguaFigSyncGroupVTable sync_group_vtable = {
    .base = &sync_group_base, .sync_group = &sync_group_class,
};

static XiguaFigObject create_fig_sync_group(XiguaFigAllocator allocator,
    XiguaFigObject rear_obj, XiguaFigObject uw_obj)
{
    if (!abi.sync_group_id || !rear_obj || !uw_obj)
        return NULL;
    SyncGroup *sg = calloc(1, sizeof(*sg));
    if (!sg || pthread_mutex_init(&sg->lock, NULL)) {
        free(sg);
        return NULL;
    }
    const void *pair[2] = {rear_obj, uw_obj};
    sg->supported_streams = CFArrayCreate(allocator, pair, 2, &kCFTypeArrayCallBacks);
    const void *init_active[1] = {rear_obj};
    sg->active_streams = CFArrayCreate(allocator, init_active, 1, &kCFTypeArrayCallBacks);
    sg->rear_obj = rear_obj;
    sg->uw_obj = uw_obj;
    sg->master_obj = rear_obj;
    CFNumberRef z_wide = numeric(2.0);
    CFNumberRef z_uw = numeric(1.0);
    CFMutableDictionaryRef zmap = dictionary();
    if (zmap && z_wide && z_uw) {
        CFDictionarySetValue(zmap, abi.rear_port, z_wide);
        CFDictionarySetValue(zmap, abi.superwide_port, z_uw);
    }
    sg->base_zoom_by_port = zmap;
    const void *zarr[2] = {z_wide, z_uw};
    sg->base_zooms = (z_wide && z_uw) ? CFArrayCreate(allocator, zarr, 2, &kCFTypeArrayCallBacks) : NULL;
    release_value(z_wide);
    release_value(z_uw);
    static const float kId3x4[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
    CFDataRef id_data = CFDataCreate(allocator, (const UInt8 *)kId3x4, sizeof(kId3x4));
    CFMutableDictionaryRef ext_root = dictionary();
    CFMutableDictionaryRef ext_back = dictionary();
    CFMutableDictionaryRef ext_uw = dictionary();
    if (id_data && ext_root && ext_back && ext_uw) {
        CFDictionarySetValue(ext_back, abi.superwide_port, id_data);
        CFDictionarySetValue(ext_uw, abi.rear_port, id_data);
        CFDictionarySetValue(ext_root, abi.rear_port, ext_back);
        CFDictionarySetValue(ext_root, abi.superwide_port, ext_uw);
    }
    release_value(ext_back);
    release_value(ext_uw);
    release_value(id_data);
    sg->extrinsics = ext_root;
    sg->supported = build_sync_group_supported();
    XiguaFigObject obj = NULL;
    if (!sg->supported_streams || !sg->active_streams || !sg->base_zoom_by_port ||
        !sg->base_zooms || !sg->extrinsics || !sg->supported ||
        abi.create(allocator, &sync_group_vtable, abi.sync_group_id(), &obj) != 0 || !obj) {
        release_value(sg->supported_streams);
        release_value(sg->active_streams);
        release_value(sg->base_zoom_by_port);
        release_value(sg->base_zooms);
        release_value(sg->extrinsics);
        release_value(sg->supported);
        pthread_mutex_destroy(&sg->lock);
        free(sg);
        return NULL;
    }
    *(SyncGroup **)abi.storage(obj) = sg;
    return obj;
}

static const XiguaFigBaseClass device_base = {
    .version = XiguaFigBaseVersion, .storage_size = sizeof(Device),
    .invalidate = device_invalidate, .finalize = device_finalize,
    .copy_property = device_copy, .set_property = device_set,
};
static const XiguaFigDeviceClass device_class = {
    .version = XiguaFigDeviceVersion, .request_control = request_control, .relinquish_control = relinquish_control,
};
static const XiguaFigDeviceVTable device_vtable = {.base = &device_base, .device = &device_class};

static XiguaFigObject create_fig_stream(XiguaFigAllocator allocator, uint32_t camera_id)
{
    Stream *state = stream_create(camera_id);
    if (!state)
        return NULL;
    XiguaFigObject stream = NULL;
    XiguaFigStatus result = abi.create(allocator, &stream_vtable, abi.stream_id(), &stream);
    if (result || !stream) {
        stream_release(state);
        return NULL;
    }
    *(Stream **)abi.storage(stream) = state;
    if (camera_id < XiguaCameraCount) {
        pthread_mutex_lock(&g_hw_owner_lock);
        g_streams[camera_id] = state;
        pthread_mutex_unlock(&g_hw_owner_lock);
    }
    return stream;
}

static int g_vm_view_applied;

/* -------------------------------------------------------------------------
 * CMCapture Runtime Adaptations for SM8550 (iOS 27 Zero-Vulkan NativeMetal)
 *   1. Scoped +[FigMetalContext metalDevice] stub for FigCapturePreviewSinkPipeline
 *   2. Zero-copy preview passthrough + zero-cost Front selfie vertical flip
 *   3. ARM64 NEON NV12 -> 32BGRA IOSurface conversion in BWImageQueueSinkNode
 *   4. Direct StillImageCaptureNow path (TimeMachine/ZSL disabled)
 *   5. Photo encoding HEIC ('hvc1'/'heic'/'heif') -> JPEG ('jpeg'/'jfif')
 *   6. Video encoding HEVC ('hvc1') -> H.264 ('avc1')
 * ------------------------------------------------------------------------- */
typedef void (*XiguaRenderSampleImp)(void *self, void *sel, void *sbuf, void *input);
typedef int (*XiguaCaptureStillImp)(void *self, void *sel, void *settings);
typedef bool (*XiguaBoolGetterImp)(void *self, void *sel);
typedef void (*XiguaBoolSetterImp)(void *self, void *sel, bool val);
typedef void (*XiguaIntSetterImp)(void *self, void *sel, int32_t val);
typedef void (*XiguaU32SetterImp)(void *self, void *sel, uint32_t val);
typedef void (*XiguaDimsSetterImp)(void *self, void *sel, uint64_t dims);
typedef void (*XiguaTransformSetterImp)(void *self, void *sel, uint64_t x2, uint64_t x3);
typedef void *(*XiguaMetalDeviceImp)(void *self, void *sel);
typedef void *(*XiguaPreviewInitImp)(void *self, void *sel,
    void *a1, void *a2, void *a3, void *a4, void *a5, void *a6,
    void *a7, void *a8, void *a9, void *a10, void *a11, void *a12, void *a13);
typedef void (*XiguaPhotoFinishImp)(void *self, void *sel, void *ctrl, void *sbuf, uint64_t type, void *inp, int err);

static void *(*g_objc_msgSend)(void *, void *);
static bool (*g_objc_msgSend_resp)(void *, void *, void *);
static void *g_sel_responds;
static void *g_sel_alloc;
static void *g_sel_init;
static void *g_sel_req_settings;

/* Adaptation 1: Scoped Metal device/queue stub for preview sink pipeline build */
static XiguaMetalDeviceImp g_orig_fig_metal_device;
static XiguaPreviewInitImp g_orig_preview_init;
static void *g_stub_metal_queue_cls;
static void *g_stub_metal_device;
static atomic_int g_in_preview_pipeline_build;

/* Live digital zoom bridge from BWFigVideoCaptureDevice / BWZoomCommandHandler */
typedef void (*XiguaFloatSetterImp)(void *self, void *sel, float val);
typedef void (*XiguaDevDeallocImp)(void *self, void *sel);
static XiguaFloatSetterImp g_orig_dev_set_zoom;
static XiguaDevDeallocImp g_orig_dev_dealloc;
static XiguaFloatSetterImp g_orig_zch_set_req_zoom;
static XiguaFloatSetterImp g_orig_zch_apply_fudged_zoom;
static void *g_sel_zoom_factor;
static void *g_sel_req_zoom_rel_port;
static void *g_sel_bravo_sw_stream;
static pthread_mutex_t g_zoom_dev_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_active_capture_dev;
static bool g_active_dev_is_dual;
static float g_hook_zoom_factor;

static void xigua_track_capture_dev(void *dev)
{
    if (!dev)
        return;
    bool is_dual = false;
    if (g_objc_msgSend && g_objc_msgSend_resp && g_sel_bravo_sw_stream &&
        g_objc_msgSend_resp(dev, g_sel_responds, g_sel_bravo_sw_stream) &&
        g_objc_msgSend(dev, g_sel_bravo_sw_stream) != NULL)
        is_dual = true;
    pthread_mutex_lock(&g_zoom_dev_lock);
    g_active_capture_dev = dev;
    g_active_dev_is_dual = is_dual;
    pthread_mutex_unlock(&g_zoom_dev_lock);
}

static void xigua_hook_dev_dealloc(void *self, void *sel)
{
    pthread_mutex_lock(&g_zoom_dev_lock);
    if (g_active_capture_dev == self) {
        g_active_capture_dev = NULL;
        g_active_dev_is_dual = false;
        g_hook_zoom_factor = 0.0f;
    }
    pthread_mutex_unlock(&g_zoom_dev_lock);
    if (g_orig_dev_dealloc)
        g_orig_dev_dealloc(self, sel);
}

static void xigua_hook_dev_set_zoom(void *self, void *sel, float z)
{
    if (self)
        xigua_track_capture_dev(self);
    if (isfinite(z) && z >= 1.0f && z <= 32.0f) {
        pthread_mutex_lock(&g_zoom_dev_lock);
        g_hook_zoom_factor = z;
        pthread_mutex_unlock(&g_zoom_dev_lock);
    }
    if (g_orig_dev_set_zoom)
        g_orig_dev_set_zoom(self, sel, z);
}

static void xigua_hook_zch_set_req_zoom(void *self, void *sel, float z)
{
    if (isfinite(z) && z >= 1.0f && z <= 32.0f) {
        pthread_mutex_lock(&g_zoom_dev_lock);
        g_hook_zoom_factor = z;
        pthread_mutex_unlock(&g_zoom_dev_lock);
    }
    if (g_orig_zch_set_req_zoom)
        g_orig_zch_set_req_zoom(self, sel, z);
}

static void xigua_hook_zch_apply_fudged_zoom(void *self, void *sel, float z)
{
    if (isfinite(z) && z >= 1.0f && z <= 32.0f) {
        pthread_mutex_lock(&g_zoom_dev_lock);
        g_hook_zoom_factor = z;
        pthread_mutex_unlock(&g_zoom_dev_lock);
    }
    if (g_orig_zch_apply_fudged_zoom)
        g_orig_zch_apply_fudged_zoom(self, sel, z);
}

static void update_live_digital_zoom(Stream *stream)
{
    if (!stream)
        return;
    double sensor_zoom = 1.0;
    unsigned src_tag = 0;
    pthread_mutex_lock(&g_zoom_dev_lock);
    void *dev = g_active_capture_dev;
    bool is_dual = g_active_dev_is_dual;
    float hook_z = g_hook_zoom_factor;
    if (dev && g_objc_msgSend && g_objc_msgSend_resp) {
        if (g_sel_req_zoom_rel_port && stream->port_type &&
            g_objc_msgSend_resp(dev, g_sel_responds, g_sel_req_zoom_rel_port)) {
            float (*send_f_obj)(void *, void *, void *) =
                (float (*)(void *, void *, void *))(void *)g_objc_msgSend;
            float rz = send_f_obj(dev, g_sel_req_zoom_rel_port, (void *)stream->port_type);
            if (isfinite(rz) && rz >= 1.0f && rz <= 32.0f) {
                sensor_zoom = (double)rz;
                src_tag = 1u;
            }
        }
        if (src_tag == 0u && g_sel_zoom_factor &&
            g_objc_msgSend_resp(dev, g_sel_responds, g_sel_zoom_factor)) {
            float (*send_f)(void *, void *) = (float (*)(void *, void *))(void *)g_objc_msgSend;
            float dz = send_f(dev, g_sel_zoom_factor);
            if (isfinite(dz) && dz >= 1.0f && dz <= 32.0f) {
                double base = (stream->camera_id == XiguaCameraIdRear && is_dual) ? 2.0 : 1.0;
                sensor_zoom = (double)dz / base;
                src_tag = 2u;
            }
        }
    }
    pthread_mutex_unlock(&g_zoom_dev_lock);

    if (src_tag == 0u && isfinite(hook_z) && hook_z >= 1.0f && hook_z <= 32.0f) {
        double base = (stream->camera_id == XiguaCameraIdRear && is_dual) ? 2.0 : 1.0;
        sensor_zoom = (double)hook_z / base;
        src_tag = 3u;
    }
    if (src_tag == 0u) {
        pthread_mutex_lock(&stream->lock);
        if (isfinite(stream->zoom_factor) && stream->zoom_factor >= 1.0)
            sensor_zoom = stream->zoom_factor;
        pthread_mutex_unlock(&stream->lock);
    }
    sensor_zoom = clamp_d(sensor_zoom, 1.0, 10.0);
    uint32_t zx256 = (uint32_t)lround(sensor_zoom * 256.0);
    if (zx256 < 256u) zx256 = 256u;
    if (zx256 > 2560u) zx256 = 2560u;

    pthread_mutex_lock(&stream->lock);
    stream->zoom_factor = sensor_zoom;
    pthread_mutex_unlock(&stream->lock);
    uint32_t prev = stream->curve.zoom_x256 ? stream->curve.zoom_x256 : 256u;
    stream->curve.zoom_x256 = zx256;
    int32_t dz = (int32_t)zx256 - (int32_t)prev;
    if (dz < 0) dz = -dz;
    if (dz >= 16)
        xigua_camera_klog(56, (stream->camera_id << 24) | ((src_tag & 0xFu) << 16) | (zx256 & 0xFFFFu));
}

static void *xigua_hook_preview_init(void *self, void *sel,
    void *a1, void *a2, void *a3, void *a4, void *a5, void *a6,
    void *a7, void *a8, void *a9, void *a10, void *a11, void *a12, void *a13)
{
    if (a9)
        xigua_track_capture_dev(a9);
    atomic_fetch_add_explicit(&g_in_preview_pipeline_build, 1, memory_order_acq_rel);
    void *ret = g_orig_preview_init ? g_orig_preview_init(self, sel,
        a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13) : NULL;
    atomic_fetch_sub_explicit(&g_in_preview_pipeline_build, 1, memory_order_acq_rel);
    xigua_camera_klog(84, ret ? 1u : 0u);
    return ret;
}

static void *xigua_stub_mtl_new_cmd_queue(void *self, void *sel)
{
    (void)self; (void)sel;
    if (!g_stub_metal_queue_cls || !g_objc_msgSend || !g_sel_alloc || !g_sel_init)
        return NULL;
    void *obj = g_objc_msgSend(g_stub_metal_queue_cls, g_sel_alloc);
    return obj ? g_objc_msgSend(obj, g_sel_init) : NULL;
}

static void *xigua_stub_mtl_new_cmd_queue_max(void *self, void *sel, uint64_t max_cnt)
{
    (void)max_cnt;
    return xigua_stub_mtl_new_cmd_queue(self, sel);
}

static void *xigua_stub_mtl_new_cmd_queue_desc(void *self, void *sel, void *desc)
{
    (void)desc;
    return xigua_stub_mtl_new_cmd_queue(self, sel);
}

static uint64_t xigua_stub_mtl_u64_zero(void *self, void *sel)
{
    (void)self; (void)sel;
    return 0;
}

static bool xigua_stub_mtl_bool_false(void *self, void *sel)
{
    (void)self; (void)sel;
    return false;
}

static void *xigua_stub_mtl_nil_4(void *self, void *sel, void *a1, void *a2, void *a3, void *a4)
{
    (void)self; (void)sel; (void)a1; (void)a2; (void)a3; (void)a4;
    return NULL;
}

static void xigua_stub_mtl_dnrs(void *self, void *sel, void *bad_sel)
{
    (void)self; (void)sel;
    const char *(*sel_name)(void *) = dlsym(RTLD_DEFAULT, "sel_getName");
    const char *name = (sel_name && bad_sel) ? sel_name(bad_sel) : "?";
    uint32_t t0 = 0, t1 = 0;
    for (int i = 0; i < 4 && name[i]; ++i) t0 = (t0 << 8) | (uint8_t)name[i];
    for (int i = 4; i < 8 && name[i]; ++i) t1 = (t1 << 8) | (uint8_t)name[i];
    xigua_camera_klog(85, t0);
    xigua_camera_klog(86, t1);
}

static uintptr_t g_cmcapture_base;

static void xigua_crash_sig_handler(int sig, siginfo_t *info, void *uctx)
{
    (void)info;
    xigua_camera_klog(91, (uint32_t)sig);
#if defined(__arm64__)
    if (uctx) {
        ucontext_t *uc = (ucontext_t *)uctx;
        uintptr_t pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
        uintptr_t lr = (uintptr_t)__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
        uintptr_t pco = (g_cmcapture_base && pc >= g_cmcapture_base && pc - g_cmcapture_base < 0x2000000u) ?
            (pc - g_cmcapture_base) : (pc & 0xFFFFFFFFu);
        uintptr_t lro = (g_cmcapture_base && lr >= g_cmcapture_base && lr - g_cmcapture_base < 0x2000000u) ?
            (lr - g_cmcapture_base) : (lr & 0xFFFFFFFFu);
        xigua_camera_klog(92, (uint32_t)pco);
        xigua_camera_klog(93, (uint32_t)lro);
        if (sig == SIGTRAP) {
            /* BWGraph timeout brk #0 encodes 8-byte tag in x16 and node name in x17..x19 */
            uint64_t r16 = uc->uc_mcontext->__ss.__x[16];
            uint64_t r17 = uc->uc_mcontext->__ss.__x[17];
            uint64_t r18 = uc->uc_mcontext->__ss.__x[18];
            xigua_camera_klog(94, (uint32_t)(r16 >> 32));
            xigua_camera_klog(95, (uint32_t)(r16 & 0xFFFFFFFFu));
            xigua_camera_klog(96, (uint32_t)(r17 >> 32));
            xigua_camera_klog(97, (uint32_t)(r17 & 0xFFFFFFFFu));
            xigua_camera_klog(98, (uint32_t)(r18 >> 32));
            xigua_camera_klog(99, (uint32_t)(r18 & 0xFFFFFFFFu));
        }
    }
#endif
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigaction(sig, &dfl, NULL);
    raise(sig);
}

static void xigua_uncaught_ns_exception(void *exc)
{
    xigua_camera_klog(91, 0xE0u);
    if (exc && g_objc_msgSend) {
        void *(*sel_reg)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
        if (sel_reg) {
            void *name_obj = g_objc_msgSend(exc, sel_reg("name"));
            void *reason_obj = g_objc_msgSend(exc, sel_reg("reason"));
            const char *ns = name_obj ? (const char *)g_objc_msgSend(name_obj, sel_reg("UTF8String")) : NULL;
            const char *rs = reason_obj ? (const char *)g_objc_msgSend(reason_obj, sel_reg("UTF8String")) : NULL;
            if (ns) {
                uint32_t a = 0, b = 0;
                for (int i = 0; i < 4 && ns[i]; ++i) a = (a << 8) | (uint8_t)ns[i];
                for (int i = 4; i < 8 && ns[i]; ++i) b = (b << 8) | (uint8_t)ns[i];
                xigua_camera_klog(94, a);
                xigua_camera_klog(95, b);
            }
            if (rs) {
                /* Log up to 16 chars of reason across tags 96..99 */
                for (int k = 0; k < 4; ++k) {
                    uint32_t w = 0;
                    for (int i = 0; i < 4 && rs[k * 4 + i]; ++i)
                        w = (w << 8) | (uint8_t)rs[k * 4 + i];
                    if (w) xigua_camera_klog(96u + (uint32_t)k, w);
                }
            }
            void *stack = g_objc_msgSend(exc, sel_reg("callStackReturnAddresses"));
            if (stack) {
                CFIndex cnt = CFArrayGetCount((CFArrayRef)stack);
                for (CFIndex i = 0; i < cnt && i < 8; ++i) {
                    CFNumberRef num = (CFNumberRef)CFArrayGetValueAtIndex((CFArrayRef)stack, i);
                    uint64_t addr = 0;
                    if (num && CFNumberGetValue(num, kCFNumberSInt64Type, &addr)) {
                        uint64_t off = (g_cmcapture_base && addr >= g_cmcapture_base &&
                            addr - g_cmcapture_base < 0x2000000u) ? (addr - g_cmcapture_base) : (addr & 0xFFFFFFFFu);
                        xigua_camera_klog(100u + (uint32_t)i, (uint32_t)off);
                    }
                }
            }
        }
    }
}

typedef bool (*XiguaConnectImp)(void *self, void *sel, void *outp, void *inp, void *stage);
static XiguaConnectImp g_orig_graph_connect;
static void *g_pt_cls;
static void *g_iq_cls;
static void *g_sel_node;
static void *g_sel_is_kind;
static const char *(*g_obj_get_class_name)(void *);
static void pt_preview_register_force(void *node);

static uint32_t xigua_cls_tag4(const char *name)
{
    if (!name) return 0;
    if (name[0] == 'B' && name[1] == 'W' && name[2])
        name += 2;
    uint32_t t = 0;
    for (int i = 0; i < 4 && name[i]; ++i)
        t = (t << 8) | (uint8_t)name[i];
    return t;
}

static bool xigua_hook_graph_connect(void *self, void *sel, void *outp, void *inp, void *stage)
{
    if (!inp) {
        uintptr_t lr = (uintptr_t)__builtin_return_address(0);
        uintptr_t off = (g_cmcapture_base && lr >= g_cmcapture_base && lr - g_cmcapture_base < 0x2000000u) ?
            (lr - g_cmcapture_base) : (lr & 0xFFFFFFFFu);
        xigua_camera_klog(88, (uint32_t)off);
    } else if (outp && g_objc_msgSend && g_objc_msgSend_resp && g_sel_node && g_sel_is_kind) {
        bool in_pvp = atomic_load_explicit(&g_in_preview_pipeline_build, memory_order_acquire) > 0;
        void *src_node = g_objc_msgSend_resp(outp, g_sel_responds, g_sel_node) ?
            g_objc_msgSend(outp, g_sel_node) : NULL;
        void *dst_node = g_objc_msgSend_resp(inp, g_sel_responds, g_sel_node) ?
            g_objc_msgSend(inp, g_sel_node) : NULL;
        bool dst_is_iq = dst_node && g_iq_cls && g_objc_msgSend_resp(dst_node, g_sel_is_kind, g_iq_cls);
        if (in_pvp || dst_is_iq) {
            if (src_node && g_pt_cls && g_objc_msgSend_resp(src_node, g_sel_is_kind, g_pt_cls))
                pt_preview_register_force(src_node);
            if (dst_node && g_pt_cls && g_objc_msgSend_resp(dst_node, g_sel_is_kind, g_pt_cls))
                pt_preview_register_force(dst_node);
            if (g_obj_get_class_name && src_node && dst_node) {
                uint32_t st = xigua_cls_tag4(g_obj_get_class_name(src_node));
                uint32_t dt = xigua_cls_tag4(g_obj_get_class_name(dst_node));
                uint64_t edge = ((uint64_t)st << 32) | dt;
                static pthread_mutex_t edge_lock = PTHREAD_MUTEX_INITIALIZER;
                static uint64_t seen_edges[32];
                static unsigned seen_edge_n;
                bool dup = false;
                pthread_mutex_lock(&edge_lock);
                for (unsigned i = 0; i < seen_edge_n; ++i)
                    if (seen_edges[i] == edge) { dup = true; break; }
                if (!dup && seen_edge_n < 32)
                    seen_edges[seen_edge_n++] = edge;
                pthread_mutex_unlock(&edge_lock);
                if (!dup) {
                    xigua_camera_klog(70, st);
                    xigua_camera_klog(69, dt);
                }
            }
        }
    }
    return g_orig_graph_connect ? g_orig_graph_connect(self, sel, outp, inp, stage) : false;
}

static void *xigua_stub_mtl_dev_name(void *self, void *sel)
{
    (void)self; (void)sel;
    return (void *)CFSTR("XiguaStubMetalDevice");
}

static bool xigua_stub_mtl_supports_family(void *self, void *sel, int64_t family)
{
    (void)self; (void)sel; (void)family;
    return false;
}

static void xigua_stub_mtl_noop_ptr(void *self, void *sel, void *arg)
{
    (void)self; (void)sel; (void)arg;
}

static void xigua_stub_mtl_noop_u64(void *self, void *sel, uint64_t val)
{
    (void)self; (void)sel; (void)val;
}

static bool xigua_stub_mtl_set_prio_off(void *self, void *sel, uint64_t val, uint16_t off)
{
    (void)self; (void)sel; (void)val; (void)off;
    return true;
}

static void *xigua_stub_mtl_queue_device(void *self, void *sel)
{
    (void)self; (void)sel;
    return g_stub_metal_device;
}

static void *xigua_stub_mtl_queue_label(void *self, void *sel)
{
    (void)self; (void)sel;
    return (void *)CFSTR("XiguaStubMetalCommandQueue");
}

static void *xigua_stub_mtl_nil(void *self, void *sel)
{
    (void)self; (void)sel;
    return NULL;
}

static void *xigua_stub_mtl_nil_1(void *self, void *sel, void *a1)
{
    (void)self; (void)sel; (void)a1;
    return NULL;
}

static void *xigua_stub_mtl_nil_2(void *self, void *sel, void *a1, void *a2)
{
    (void)self; (void)sel; (void)a1; (void)a2;
    return NULL;
}

static void *xigua_stub_mtl_nil_3(void *self, void *sel, void *a1, uint64_t a2, uint64_t a3)
{
    (void)self; (void)sel; (void)a1; (void)a2; (void)a3;
    return NULL;
}

static void *xigua_hook_fig_metal_device(void *self, void *sel)
{
    void *real = g_orig_fig_metal_device ? g_orig_fig_metal_device(self, sel) : NULL;
    if (real)
        return real;
    if (atomic_load_explicit(&g_in_preview_pipeline_build, memory_order_acquire) <= 0)
        return NULL;
    return g_stub_metal_device;
}

/* Adaptation 2: Keep BWPreviewStitcherNode & preview-pipeline BWPixelTransferNode
 * in zero-copy passthrough (avoiding stub-Metal zero NV12 buffers, 1240x2772
 * unrotated aspect-ratio stretch on Front/switch frames, 40-104 ms stalls, and
 * delayed EndOfData hangs on mode switch) and apply rotation + flip inside the
 * NEON NV12->32BGRA pass at zero extra cost. */
typedef void *(*XiguaInitImp)(void *self, void *sel);
typedef void (*XiguaDeallocImp)(void *self, void *sel);
typedef void (*XiguaU64SetterImp)(void *self, void *sel, uint64_t val);
static XiguaInitImp g_orig_pt_init;
static XiguaDeallocImp g_orig_pt_dealloc;
static XiguaU64SetterImp g_orig_pt_set_out_w;
static XiguaU64SetterImp g_orig_pt_set_out_h;
static XiguaBoolSetterImp g_orig_pt_set_flip_h;
static XiguaBoolSetterImp g_orig_pt_set_flip_v;
static XiguaRenderSampleImp g_orig_pt_render;
static XiguaBoolSetterImp g_orig_ps_set_flip_h;
static XiguaBoolSetterImp g_orig_ps_set_flip_v;
static XiguaIntSetterImp g_orig_ps_set_rot;
static XiguaRenderSampleImp g_orig_ps_render;
typedef void (*XiguaPsStoppingImp)(void *self, void *sel, bool stopping, bool delayed_eod, bool fast_switch, bool smart_style);
static XiguaPsStoppingImp g_orig_ps_set_stopping;
static void *g_sel_output;
static void *g_sel_emit_sbuf;
static void *g_sel_rot_deg;

typedef struct {
    void *node;
    bool logged;
    uint64_t stamp;
} PreviewPtSlot;

static pthread_mutex_t g_pt_preview_lock = PTHREAD_MUTEX_INITIALIZER;
static PreviewPtSlot g_preview_pt_nodes[16];
static uint64_t g_pt_preview_stamp;

static void pt_preview_register_force(void *node)
{
    if (!node)
        return;
    pthread_mutex_lock(&g_pt_preview_lock);
    int free_idx = -1, oldest_idx = 0;
    for (int i = 0; i < 16; ++i) {
        if (g_preview_pt_nodes[i].node == node) {
            g_preview_pt_nodes[i].stamp = ++g_pt_preview_stamp;
            pthread_mutex_unlock(&g_pt_preview_lock);
            return;
        }
        if (!g_preview_pt_nodes[i].node && free_idx < 0)
            free_idx = i;
        if (g_preview_pt_nodes[i].stamp < g_preview_pt_nodes[oldest_idx].stamp)
            oldest_idx = i;
    }
    int idx = (free_idx >= 0) ? free_idx : oldest_idx;
    g_preview_pt_nodes[idx] = (PreviewPtSlot){
        .node = node, .logged = false, .stamp = ++g_pt_preview_stamp,
    };
    pthread_mutex_unlock(&g_pt_preview_lock);
}

static void pt_preview_register(void *node)
{
    if (!node || atomic_load_explicit(&g_in_preview_pipeline_build, memory_order_acquire) <= 0)
        return;
    pt_preview_register_force(node);
}

static void pt_preview_unregister(void *node)
{
    if (!node)
        return;
    pthread_mutex_lock(&g_pt_preview_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_preview_pt_nodes[i].node == node) {
            g_preview_pt_nodes[i] = (PreviewPtSlot){0};
            break;
        }
    }
    pthread_mutex_unlock(&g_pt_preview_lock);
}

static bool pt_preview_check(void *node, bool *should_log)
{
    if (!node)
        return false;
    bool found = false;
    bool do_log = false;
    pthread_mutex_lock(&g_pt_preview_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_preview_pt_nodes[i].node == node) {
            found = true;
            if (!g_preview_pt_nodes[i].logged) {
                g_preview_pt_nodes[i].logged = true;
                do_log = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_pt_preview_lock);
    if (should_log)
        *should_log = do_log;
    return found;
}

static void *xigua_hook_pt_init(void *self, void *sel)
{
    void *ret = g_orig_pt_init ? g_orig_pt_init(self, sel) : self;
    if (ret)
        pt_preview_register(ret);
    return ret;
}

static void xigua_hook_pt_dealloc(void *self, void *sel)
{
    pt_preview_unregister(self);
    if (g_orig_pt_dealloc)
        g_orig_pt_dealloc(self, sel);
}

static void xigua_hook_pt_set_out_w(void *self, void *sel, uint64_t val)
{
    pt_preview_register(self);
    if (g_orig_pt_set_out_w)
        g_orig_pt_set_out_w(self, sel, val);
}

static void xigua_hook_pt_set_out_h(void *self, void *sel, uint64_t val)
{
    pt_preview_register(self);
    if (g_orig_pt_set_out_h)
        g_orig_pt_set_out_h(self, sel, val);
}

static void xigua_hook_pt_set_flip_h(void *self, void *sel, bool val)
{
    (void)val;
    pt_preview_register(self);
    if (g_orig_pt_set_flip_h)
        g_orig_pt_set_flip_h(self, sel, false);
}

static void xigua_hook_pt_set_flip_v(void *self, void *sel, bool val)
{
    (void)val;
    pt_preview_register(self);
    if (g_orig_pt_set_flip_v)
        g_orig_pt_set_flip_v(self, sel, false);
}

static void xigua_hook_pt_render(void *self, void *sel, void *sbuf, void *input)
{
    bool do_log = false;
    CVPixelBufferRef pb = sbuf ? CMSampleBufferGetImageBuffer((CMSampleBufferRef)sbuf) : NULL;
    if (self && pb && g_objc_msgSend && g_sel_output && g_sel_emit_sbuf &&
        pt_preview_check(self, &do_log)) {
        if (do_log) {
            size_t pw = CVPixelBufferGetWidth(pb);
            size_t ph = CVPixelBufferGetHeight(pb);
            xigua_camera_klog(71, ((uint32_t)(pw & 0xFFFFu) << 16) | (uint32_t)(ph & 0xFFFFu));
        }
        void *out = g_objc_msgSend(self, g_sel_output);
        if (out) {
            void (*send1)(void *, void *, void *) = (void (*)(void *, void *, void *))(void *)g_objc_msgSend;
            send1(out, g_sel_emit_sbuf, sbuf);
            return;
        }
    } else if (pb) {
        static uint32_t last_unreg_wh;
        uint32_t wh = ((uint32_t)(CVPixelBufferGetWidth(pb) & 0xFFFFu) << 16) |
            (uint32_t)(CVPixelBufferGetHeight(pb) & 0xFFFFu);
        if (wh != last_unreg_wh) {
            last_unreg_wh = wh;
            xigua_camera_klog(68, wh);
        }
    }
    if (g_orig_pt_render)
        g_orig_pt_render(self, sel, sbuf, input);
}

typedef struct {
    void *node;
    int32_t rot_deg;
    bool flip_v;
    bool flip_h;
    bool rot_set;
    uint32_t last_in_wh;
    uint64_t stamp;
} PsNodeState;

static pthread_mutex_t g_ps_state_lock = PTHREAD_MUTEX_INITIALIZER;
static PsNodeState g_ps_nodes[16];
static uint64_t g_ps_stamp;

static PsNodeState *ps_state_slot_locked(void *node, bool create)
{
    if (!node)
        return NULL;
    int free_idx = -1;
    int oldest_idx = 0;
    for (int i = 0; i < 16; ++i) {
        if (g_ps_nodes[i].node == node) {
            g_ps_nodes[i].stamp = ++g_ps_stamp;
            return &g_ps_nodes[i];
        }
        if (!g_ps_nodes[i].node && free_idx < 0)
            free_idx = i;
        if (g_ps_nodes[i].stamp < g_ps_nodes[oldest_idx].stamp)
            oldest_idx = i;
    }
    if (!create)
        return NULL;
    int idx = (free_idx >= 0) ? free_idx : oldest_idx;
    g_ps_nodes[idx] = (PsNodeState){
        .node = node, .rot_deg = 90, .flip_v = false, .flip_h = false,
        .rot_set = false, .stamp = ++g_ps_stamp,
    };
    return &g_ps_nodes[idx];
}

static void xigua_hook_ps_set_flip_h(void *self, void *sel, bool val)
{
    pthread_mutex_lock(&g_ps_state_lock);
    PsNodeState *st = ps_state_slot_locked(self, true);
    if (st) st->flip_h = val;
    pthread_mutex_unlock(&g_ps_state_lock);
    if (val)
        xigua_camera_klog(78, 2u);
    if (g_orig_ps_set_flip_h)
        g_orig_ps_set_flip_h(self, sel, false);
}

static void xigua_hook_ps_set_flip_v(void *self, void *sel, bool val)
{
    pthread_mutex_lock(&g_ps_state_lock);
    PsNodeState *st = ps_state_slot_locked(self, true);
    if (st) st->flip_v = val;
    pthread_mutex_unlock(&g_ps_state_lock);
    if (val)
        xigua_camera_klog(78, 4u);
    if (g_orig_ps_set_flip_v)
        g_orig_ps_set_flip_v(self, sel, false);
}

static void xigua_hook_ps_set_rot(void *self, void *sel, int32_t deg)
{
    int32_t norm = ((deg % 360) + 360) % 360;
    pthread_mutex_lock(&g_ps_state_lock);
    PsNodeState *st = ps_state_slot_locked(self, true);
    if (st) {
        st->rot_deg = norm;
        st->rot_set = true;
    }
    pthread_mutex_unlock(&g_ps_state_lock);
    xigua_camera_klog(78, 0x1000u | ((uint32_t)norm & 0xFFFFu));
    if (g_orig_ps_set_rot)
        g_orig_ps_set_rot(self, sel, deg);
}

static void xigua_hook_ps_render(void *self, void *sel, void *sbuf, void *input)
{
    CVPixelBufferRef ps_pb = sbuf ? CMSampleBufferGetImageBuffer((CMSampleBufferRef)sbuf) : NULL;
    if (self && ps_pb && g_objc_msgSend && g_sel_output && g_sel_emit_sbuf) {
        uint32_t in_wh = ((uint32_t)(CVPixelBufferGetWidth(ps_pb) & 0xFFFFu) << 16) |
            (uint32_t)(CVPixelBufferGetHeight(ps_pb) & 0xFFFFu);
        int32_t norm = 90;
        bool fv = false, fh = false;
        bool log_in = false;
        pthread_mutex_lock(&g_ps_state_lock);
        PsNodeState *st = ps_state_slot_locked(self, true);
        if (st) {
            if (g_sel_rot_deg) {
                int32_t (*get_i32)(void *, void *) = (int32_t (*)(void *, void *))(void *)g_objc_msgSend;
                int32_t deg = get_i32(self, g_sel_rot_deg);
                int32_t live = ((deg % 360) + 360) % 360;
                if (!st->rot_set || st->rot_deg != live) {
                    st->rot_deg = live;
                    st->rot_set = true;
                    xigua_camera_klog(78, 0x2000u | ((uint32_t)live & 0xFFFFu));
                }
            }
            if (st->last_in_wh != in_wh) {
                st->last_in_wh = in_wh;
                log_in = true;
            }
            norm = st->rot_deg;
            fv = st->flip_v;
            fh = st->flip_h;
        }
        pthread_mutex_unlock(&g_ps_state_lock);
        if (log_in)
            xigua_camera_klog(72, in_wh);

        /* Stamp per-frame transform directly onto sbuf so rapid camera/mode switches
         * never race on global rotation/flip state between overlapping pipelines. */
        typedef void (*CMSetAttFn)(CMAttachmentBearerRef, CFStringRef, CFTypeRef, CMAttachmentMode);
        static CMSetAttFn cm_set_att_ps;
        if (!cm_set_att_ps)
            cm_set_att_ps = (CMSetAttFn)dlsym(RTLD_DEFAULT, "CMSetAttachment");
        if (cm_set_att_ps) {
            int32_t packed = (norm & 0xFFFF) | (fv ? (1 << 16) : 0) | (fh ? (1 << 17) : 0) | (1 << 20);
            CFNumberRef xf = CFNumberCreate(NULL, kCFNumberSInt32Type, &packed);
            if (xf) {
                cm_set_att_ps((CMAttachmentBearerRef)sbuf, CFSTR("XiguaPreviewXform"),
                    xf, kCMAttachmentMode_ShouldPropagate);
                CFRelease(xf);
            }
        }
        void *out = g_objc_msgSend(self, g_sel_output);
        if (out) {
            void (*send1)(void *, void *, void *) = (void (*)(void *, void *, void *))(void *)g_objc_msgSend;
            send1(out, g_sel_emit_sbuf, sbuf);
            return;
        }
    }
    if (g_orig_ps_render)
        g_orig_ps_render(self, sel, sbuf, input);
}

static void xigua_hook_ps_set_stopping(void *self, void *sel, bool stopping, bool delayed_eod,
    bool fast_switch, bool smart_style)
{
    (void)delayed_eod;
    if (g_orig_ps_set_stopping)
        g_orig_ps_set_stopping(self, sel, stopping, false, fast_switch, smart_style);
}

/* Adaptation 3: ARM64 NEON NV12 ('420f'/'420v') -> 32BGRA IOSurface conversion
 * for WindowServer NativeAdrenoMetal true-color preview compositing. */
static XiguaRenderSampleImp g_orig_iq_render;
static atomic_uint g_iq_render_count;
static pthread_mutex_t g_iq_bgra_lock = PTHREAD_MUTEX_INITIALIZER;
enum { XiguaBgraPoolCacheSize = 6 };
typedef struct {
    CVPixelBufferPoolRef pool;
    size_t w;
    size_t h;
    uint64_t stamp;
} BgraPoolSlot;
static BgraPoolSlot g_iq_bgra_pools[XiguaBgraPoolCacheSize];
static uint64_t g_iq_bgra_stamp;

static inline uint8_t xigua_clamp_u8(int v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline void xigua_store_bgra16_wc(uint8_t *dst, uint8x16_t b, uint8x16_t g, uint8x16_t r, uint8x16_t a)
{
    uint8x16_t bg0 = vzip1q_u8(b, g);
    uint8x16_t bg1 = vzip2q_u8(b, g);
    uint8x16_t ra0 = vzip1q_u8(r, a);
    uint8x16_t ra1 = vzip2q_u8(r, a);
    uint8x16_t q0 = vreinterpretq_u8_u16(vzip1q_u16(vreinterpretq_u16_u8(bg0), vreinterpretq_u16_u8(ra0)));
    uint8x16_t q1 = vreinterpretq_u8_u16(vzip2q_u16(vreinterpretq_u16_u8(bg0), vreinterpretq_u16_u8(ra0)));
    uint8x16_t q2 = vreinterpretq_u8_u16(vzip1q_u16(vreinterpretq_u16_u8(bg1), vreinterpretq_u16_u8(ra1)));
    uint8x16_t q3 = vreinterpretq_u8_u16(vzip2q_u16(vreinterpretq_u16_u8(bg1), vreinterpretq_u16_u8(ra1)));
    /* Full 64-byte contiguous linear stores so Write-Combined GPU IOSurface coalesces DRAM bursts */
    vst1q_u8(dst,      q0);
    vst1q_u8(dst + 16, q1);
    vst1q_u8(dst + 32, q2);
    vst1q_u8(dst + 48, q3);
}

typedef struct {
    const uint8_t *y_plane;
    const uint8_t *uv_plane;
    uint8_t *dst_base;
    size_t y_stride;
    size_t uv_stride;
    size_t dst_stride;
    size_t w;
    size_t h2;
    size_t stripes;
    int32_t rot_deg;
    bool is_full;
    bool flip_v;
    bool flip_h;
} BgraStripeCtx;

static inline uint32_t xigua_yuv_px(const BgraStripeCtx *c, size_t sx, size_t sy)
{
    int yv = (int)c->y_plane[sy * c->y_stride + sx];
    const uint8_t *uv = c->uv_plane + (sy >> 1) * c->uv_stride + (sx & ~(size_t)1u);
    int cb = (int)uv[0] - 128;
    int cr = (int)uv[1] - 128;
    int dr, dg, db;
    if (c->is_full) {
        dr = (202 * cr) >> 7;
        dg = (24 * cb + 60 * cr) >> 7;
        db = (119 * cb) >> 6;
    } else {
        yv = ((yv > 16 ? yv - 16 : 0) * 149) >> 7;
        dr = (229 * cr) >> 7;
        dg = (27 * cb + 68 * cr) >> 7;
        db = (135 * cb) >> 6;
    }
    return 0xFF000000u | ((uint32_t)xigua_clamp_u8(yv + dr) << 16) |
           ((uint32_t)xigua_clamp_u8(yv - dg) << 8) | xigua_clamp_u8(yv + db);
}

static void xigua_bgra_stripe_rot90(const BgraStripeCtx *c, size_t stripe)
{
    /* Fused L1-tiled 16x16 NEON NV12 -> 32BGRA + 90/270 rotation + post-rotation flip_v/flip_h.
     * Matches CoreMedia/BWPreviewStitcherNode order: rotate first, then apply flip_v/flip_h
     * in output portrait space (dst_w = h2, dst_h = w2).
     *   rot == 90  (CW):  sx(dy) = flip_v ? (w2-1-dy) : dy,      sy(dx) = flip_h ? dx : (h2-1-dx)
     *   rot == 270 (CCW): sx(dy) = flip_v ? dy : (w2-1-dy),      sy(dx) = flip_h ? (h2-1-dx) : dx */
    const size_t w2 = c->w & ~(size_t)1u;
    const size_t h2 = c->h2;
    const size_t dst_w = h2;
    const size_t dst_h = w2;
    const bool rev_x = (c->rot_deg == 90) ? c->flip_v : !c->flip_v;
    const bool rev_y = (c->rot_deg == 90) ? !c->flip_h : c->flip_h;
    const size_t tile_rows = dst_h >> 4;
    const size_t dy_start = ((tile_rows * stripe) / c->stripes) << 4;
    const size_t dy_end = (stripe + 1 == c->stripes) ? dst_h : (((tile_rows * (stripe + 1)) / c->stripes) << 4);
    const size_t dy_tiles_end = dy_end & ~(size_t)15u;
    const size_t dx_tiles_end = dst_w & ~(size_t)15u;

    const int16x8_t v128 = vdupq_n_s16(128);
    const uint8x8_t v16 = vdup_n_u8(16);
    const uint8x16_t vff16 = vdupq_n_u8(0xFF);

    for (size_t dy0 = dy_start; dy0 < dy_tiles_end; dy0 += 16) {
        const size_t sx_base = rev_x ? (w2 - 16 - dy0) : dy0;
        for (size_t dx0 = 0; dx0 < dx_tiles_end; dx0 += 16) {
            const size_t sy_base = rev_y ? (h2 - 16 - dx0) : dx0;
            uint32_t src_tile[16][16] __attribute__((aligned(16)));
            uint32_t dst_tile[16][16] __attribute__((aligned(16)));

            for (size_t s = 0; s < 16; s += 2) {
                const uint8_t *y0_p = c->y_plane + (sy_base + s) * c->y_stride + sx_base;
                const uint8_t *y1_p = y0_p + c->y_stride;
                const uint8_t *uv_p = c->uv_plane + ((sy_base + s) >> 1) * c->uv_stride + sx_base;

                uint8x16_t uv = vld1q_u8(uv_p);
                uint8x16_t cb_dup = vuzp1q_u8(uv, uv);
                uint8x16_t cr_dup = vuzp2q_u8(uv, uv);
                uint8x16_t cb16 = vzip1q_u8(cb_dup, cb_dup);
                uint8x16_t cr16 = vzip1q_u8(cr_dup, cr_dup);

                int16x8_t cb_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(cb16))), v128);
                int16x8_t cb_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(cb16))), v128);
                int16x8_t cr_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(cr16))), v128);
                int16x8_t cr_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(cr16))), v128);

                uint8x16_t y0_16v = vld1q_u8(y0_p);
                uint8x16_t y1_16v = vld1q_u8(y1_p);
                int16x8_t dr_lo, dg_lo, db_lo, dr_hi, dg_hi, db_hi;
                int16x8_t y0_lo, y0_hi, y1_lo, y1_hi;

                if (c->is_full) {
                    y0_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y0_16v)));
                    y0_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y0_16v)));
                    y1_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y1_16v)));
                    y1_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y1_16v)));
                    dr_lo = vshrq_n_s16(vmulq_n_s16(cr_lo, 202), 7);
                    dr_hi = vshrq_n_s16(vmulq_n_s16(cr_hi, 202), 7);
                    dg_lo = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_lo, 24), cr_lo, 60), 7);
                    dg_hi = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_hi, 24), cr_hi, 60), 7);
                    db_lo = vshrq_n_s16(vmulq_n_s16(cb_lo, 119), 6);
                    db_hi = vshrq_n_s16(vmulq_n_s16(cb_hi, 119), 6);
                } else {
                    y0_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_low_u8(y0_16v), v16)), 149), 7));
                    y0_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_high_u8(y0_16v), v16)), 149), 7));
                    y1_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_low_u8(y1_16v), v16)), 149), 7));
                    y1_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_high_u8(y1_16v), v16)), 149), 7));
                    dr_lo = vshrq_n_s16(vmulq_n_s16(cr_lo, 229), 7);
                    dr_hi = vshrq_n_s16(vmulq_n_s16(cr_hi, 229), 7);
                    dg_lo = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_lo, 27), cr_lo, 68), 7);
                    dg_hi = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_hi, 27), cr_hi, 68), 7);
                    db_lo = vshrq_n_s16(vmulq_n_s16(cb_lo, 135), 6);
                    db_hi = vshrq_n_s16(vmulq_n_s16(cb_hi, 135), 6);
                }

                uint8x16_t b0 = vcombine_u8(vqmovun_s16(vaddq_s16(y0_lo, db_lo)), vqmovun_s16(vaddq_s16(y0_hi, db_hi)));
                uint8x16_t g0 = vcombine_u8(vqmovun_s16(vsubq_s16(y0_lo, dg_lo)), vqmovun_s16(vsubq_s16(y0_hi, dg_hi)));
                uint8x16_t r0 = vcombine_u8(vqmovun_s16(vaddq_s16(y0_lo, dr_lo)), vqmovun_s16(vaddq_s16(y0_hi, dr_hi)));
                xigua_store_bgra16_wc((uint8_t *)src_tile[s], b0, g0, r0, vff16);

                uint8x16_t b1 = vcombine_u8(vqmovun_s16(vaddq_s16(y1_lo, db_lo)), vqmovun_s16(vaddq_s16(y1_hi, db_hi)));
                uint8x16_t g1 = vcombine_u8(vqmovun_s16(vsubq_s16(y1_lo, dg_lo)), vqmovun_s16(vsubq_s16(y1_hi, dg_hi)));
                uint8x16_t r1 = vcombine_u8(vqmovun_s16(vaddq_s16(y1_lo, dr_lo)), vqmovun_s16(vaddq_s16(y1_hi, dr_hi)));
                xigua_store_bgra16_wc((uint8_t *)src_tile[s + 1], b1, g1, r1, vff16);
            }

            /* Transpose in L1 cache and burst-write 64-byte linear rows to WC IOSurface */
            for (int s = 0; s < 16; ++s) {
                int k = rev_y ? (15 - s) : s;
                if (!rev_x) {
                    for (int col = 0; col < 16; ++col)
                        dst_tile[col][k] = src_tile[s][col];
                } else {
                    for (int col = 0; col < 16; ++col)
                        dst_tile[15 - col][k] = src_tile[s][col];
                }
            }
            for (size_t r = 0; r < 16; ++r) {
                uint8_t *out = c->dst_base + (dy0 + r) * c->dst_stride + dx0 * 4;
                const uint8_t *in = (const uint8_t *)dst_tile[r];
                vst1q_u8(out,      vld1q_u8(in));
                vst1q_u8(out + 16, vld1q_u8(in + 16));
                vst1q_u8(out + 32, vld1q_u8(in + 32));
                vst1q_u8(out + 48, vld1q_u8(in + 48));
            }
        }
        /* Right-edge remainder columns (dx_tiles_end .. dst_w - 1) */
        for (size_t r = 0; r < 16; ++r) {
            size_t dy = dy0 + r;
            size_t sx = rev_x ? (w2 - 1 - dy) : dy;
            uint32_t *out_row = (uint32_t *)(c->dst_base + dy * c->dst_stride);
            for (size_t dx = dx_tiles_end; dx < dst_w; ++dx) {
                size_t sy = rev_y ? (h2 - 1 - dx) : dx;
                out_row[dx] = xigua_yuv_px(c, sx, sy);
            }
        }
    }
    /* Bottom-edge remainder rows (dy_tiles_end .. dy_end - 1) */
    for (size_t dy = dy_tiles_end; dy < dy_end; ++dy) {
        size_t sx = rev_x ? (w2 - 1 - dy) : dy;
        uint32_t *out_row = (uint32_t *)(c->dst_base + dy * c->dst_stride);
        for (size_t dx = 0; dx < dst_w; ++dx) {
            size_t sy = rev_y ? (h2 - 1 - dx) : dx;
            out_row[dx] = xigua_yuv_px(c, sx, sy);
        }
    }
}

static void xigua_bgra_stripe(void *ctx_p, size_t stripe)
{
    const BgraStripeCtx *c = (const BgraStripeCtx *)ctx_p;
    if (c->rot_deg == 90 || c->rot_deg == 270) {
        xigua_bgra_stripe_rot90(c, stripe);
        return;
    }
    const bool eff_flip_v = (c->rot_deg == 180) ? !c->flip_v : c->flip_v;
    const bool eff_flip_h = (c->rot_deg == 180) ? !c->flip_h : c->flip_h;
    size_t pairs = c->h2 >> 1;
    size_t y_start = ((pairs * stripe) / c->stripes) << 1;
    size_t y_end = ((pairs * (stripe + 1)) / c->stripes) << 1;
    size_t w = c->w;
    size_t w16 = w & ~(size_t)15u;
    size_t w2 = w & ~(size_t)1u;
    const int16x8_t v128 = vdupq_n_s16(128);
    const uint8x8_t v16 = vdup_n_u8(16);
    const uint8x16_t vff16 = vdupq_n_u8(0xFF);

    if (eff_flip_h) {
        for (size_t y = y_start; y < y_end; ++y) {
            size_t sy = eff_flip_v ? (c->h2 - 1 - y) : y;
            uint32_t *d_row = (uint32_t *)(c->dst_base + y * c->dst_stride);
            for (size_t x = 0; x < w2; ++x)
                d_row[x] = xigua_yuv_px(c, w2 - 1 - x, sy);
        }
        return;
    }

    for (size_t y = y_start; y < y_end; y += 2) {
        size_t sy0 = eff_flip_v ? (c->h2 - 1 - y) : y;
        size_t sy1 = eff_flip_v ? (c->h2 - 2 - y) : (y + 1);
        size_t suv = (eff_flip_v ? (c->h2 - 2 - y) : y) >> 1;
        const uint8_t *y0_row = c->y_plane + sy0 * c->y_stride;
        const uint8_t *y1_row = c->y_plane + sy1 * c->y_stride;
        const uint8_t *uv_row = c->uv_plane + suv * c->uv_stride;
        uint8_t *d0_row = c->dst_base + y * c->dst_stride;
        uint8_t *d1_row = c->dst_base + (y + 1) * c->dst_stride;

        for (size_t x = 0; x < w16; x += 16) {
            uint8x16_t uv = vld1q_u8(uv_row + x);
            uint8x16_t cb_dup = vuzp1q_u8(uv, uv);
            uint8x16_t cr_dup = vuzp2q_u8(uv, uv);
            uint8x16_t cb16 = vzip1q_u8(cb_dup, cb_dup);
            uint8x16_t cr16 = vzip1q_u8(cr_dup, cr_dup);

            int16x8_t cb_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(cb16))), v128);
            int16x8_t cb_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(cb16))), v128);
            int16x8_t cr_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(cr16))), v128);
            int16x8_t cr_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(cr16))), v128);

            uint8x16_t y0_16v = vld1q_u8(y0_row + x);
            uint8x16_t y1_16v = vld1q_u8(y1_row + x);
            int16x8_t dr_lo, dg_lo, db_lo, dr_hi, dg_hi, db_hi;
            int16x8_t y0_lo, y0_hi, y1_lo, y1_hi;

            if (c->is_full) {
                y0_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y0_16v)));
                y0_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y0_16v)));
                y1_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y1_16v)));
                y1_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y1_16v)));
                dr_lo = vshrq_n_s16(vmulq_n_s16(cr_lo, 202), 7);
                dr_hi = vshrq_n_s16(vmulq_n_s16(cr_hi, 202), 7);
                dg_lo = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_lo, 24), cr_lo, 60), 7);
                dg_hi = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_hi, 24), cr_hi, 60), 7);
                db_lo = vshrq_n_s16(vmulq_n_s16(cb_lo, 119), 6);
                db_hi = vshrq_n_s16(vmulq_n_s16(cb_hi, 119), 6);
            } else {
                y0_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_low_u8(y0_16v), v16)), 149), 7));
                y0_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_high_u8(y0_16v), v16)), 149), 7));
                y1_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_low_u8(y1_16v), v16)), 149), 7));
                y1_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(vqsub_u8(vget_high_u8(y1_16v), v16)), 149), 7));
                dr_lo = vshrq_n_s16(vmulq_n_s16(cr_lo, 229), 7);
                dr_hi = vshrq_n_s16(vmulq_n_s16(cr_hi, 229), 7);
                dg_lo = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_lo, 27), cr_lo, 68), 7);
                dg_hi = vshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb_hi, 27), cr_hi, 68), 7);
                db_lo = vshrq_n_s16(vmulq_n_s16(cb_lo, 135), 6);
                db_hi = vshrq_n_s16(vmulq_n_s16(cb_hi, 135), 6);
            }

            uint8x16_t b0 = vcombine_u8(vqmovun_s16(vaddq_s16(y0_lo, db_lo)), vqmovun_s16(vaddq_s16(y0_hi, db_hi)));
            uint8x16_t g0 = vcombine_u8(vqmovun_s16(vsubq_s16(y0_lo, dg_lo)), vqmovun_s16(vsubq_s16(y0_hi, dg_hi)));
            uint8x16_t r0 = vcombine_u8(vqmovun_s16(vaddq_s16(y0_lo, dr_lo)), vqmovun_s16(vaddq_s16(y0_hi, dr_hi)));
            xigua_store_bgra16_wc(d0_row + x * 4, b0, g0, r0, vff16);

            uint8x16_t b1 = vcombine_u8(vqmovun_s16(vaddq_s16(y1_lo, db_lo)), vqmovun_s16(vaddq_s16(y1_hi, db_hi)));
            uint8x16_t g1 = vcombine_u8(vqmovun_s16(vsubq_s16(y1_lo, dg_lo)), vqmovun_s16(vsubq_s16(y1_hi, dg_hi)));
            uint8x16_t r1 = vcombine_u8(vqmovun_s16(vaddq_s16(y1_lo, dr_lo)), vqmovun_s16(vaddq_s16(y1_hi, dr_hi)));
            xigua_store_bgra16_wc(d1_row + x * 4, b1, g1, r1, vff16);
        }
        for (size_t x = w16; x < w2; x += 2) {
            int cb = (int)uv_row[x] - 128;
            int cr = (int)uv_row[x + 1] - 128;
            int dr = c->is_full ? ((202 * cr) >> 7) : ((229 * cr) >> 7);
            int dg = c->is_full ? ((24 * cb + 60 * cr) >> 7) : ((27 * cb + 68 * cr) >> 7);
            int db = c->is_full ? ((119 * cb) >> 6) : ((135 * cb) >> 6);
            uint32_t *p0 = (uint32_t *)d0_row;
            uint32_t *p1 = (uint32_t *)d1_row;
            for (size_t k = 0; k < 2; ++k) {
                int y0v = y0_row[x + k], y1v = y1_row[x + k];
                if (!c->is_full) {
                    y0v = ((y0v > 16 ? y0v - 16 : 0) * 149) >> 7;
                    y1v = ((y1v > 16 ? y1v - 16 : 0) * 149) >> 7;
                }
                p0[x + k] = 0xFF000000u | ((uint32_t)xigua_clamp_u8(y0v + dr) << 16) |
                            ((uint32_t)xigua_clamp_u8(y0v - dg) << 8) | xigua_clamp_u8(y0v + db);
                p1[x + k] = 0xFF000000u | ((uint32_t)xigua_clamp_u8(y1v + dr) << 16) |
                            ((uint32_t)xigua_clamp_u8(y1v - dg) << 8) | xigua_clamp_u8(y1v + db);
            }
        }
    }
}

static CMSampleBufferRef xigua_convert_preview_to_bgra(CMSampleBufferRef src_sbuf)
{
    if (!src_sbuf)
        return NULL;
    CVPixelBufferRef src = CMSampleBufferGetImageBuffer(src_sbuf);
    if (!src)
        return NULL;
    uint32_t fmt = CVPixelBufferGetPixelFormatType(src);
    bool is_full = (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    bool is_vid = (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    if ((!is_full && !is_vid) || CVPixelBufferGetPlaneCount(src) < 2)
        return NULL;

    size_t w = CVPixelBufferGetWidth(src);
    size_t h = CVPixelBufferGetHeight(src);
    if (w < 16 || h < 16 || w > 4096 || h > 4096)
        return NULL;
    size_t w2 = w & ~(size_t)1u;
    size_t h2 = h & ~(size_t)1u;

    typedef void *(*GetBaseAddrFn)(CVPixelBufferRef);
    typedef size_t (*GetBprFn)(CVPixelBufferRef);
    typedef OSStatus (*GetTimingFn)(CMSampleBufferRef, CMItemIndex, CMSampleTimingInfo *);
    typedef void (*PropAttFn)(CMAttachmentBearerRef, CMAttachmentBearerRef);
    typedef CFTypeRef (*CMGetAttFn)(CMAttachmentBearerRef, CFStringRef, CMAttachmentMode *);
    static GetBaseAddrFn cv_get_base;
    static GetBprFn cv_get_bpr;
    static GetTimingFn cm_get_timing;
    static PropAttFn cm_prop_att;
    static CMGetAttFn cm_get_att_iq;
    if (!cv_get_base)
        cv_get_base = (GetBaseAddrFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetBaseAddress");
    if (!cv_get_bpr)
        cv_get_bpr = (GetBprFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetBytesPerRow");
    if (!cm_get_timing)
        cm_get_timing = (GetTimingFn)dlsym(RTLD_DEFAULT, "CMSampleBufferGetSampleTimingInfo");
    if (!cm_prop_att)
        cm_prop_att = (PropAttFn)dlsym(RTLD_DEFAULT, "CMPropagateAttachments");
    if (!cm_get_att_iq)
        cm_get_att_iq = (CMGetAttFn)dlsym(RTLD_DEFAULT, "CMGetAttachment");
    if (!cv_get_base || !cv_get_bpr || !cm_get_timing || !cm_prop_att)
        return NULL;

    int32_t rot_deg = (w2 > h2) ? 90 : 0;
    bool flip_v = false, flip_h = false;
    if (cm_get_att_iq) {
        CFTypeRef xfv = cm_get_att_iq((CMAttachmentBearerRef)src_sbuf, CFSTR("XiguaPreviewXform"), NULL);
        int32_t packed = 0;
        if (xfv && CFGetTypeID(xfv) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)xfv, kCFNumberSInt32Type, &packed) && (packed & (1 << 20))) {
            rot_deg = packed & 0xFFFF;
            flip_v = (packed & (1 << 16)) != 0;
            flip_h = (packed & (1 << 17)) != 0;
        }
    }
    if (rot_deg != 0 && rot_deg != 90 && rot_deg != 180 && rot_deg != 270)
        rot_deg = (w2 > h2) ? 90 : 0;
    /* Guard: all 3 physical sensors emit landscape buffers (w2 > h2). If an upstream node
     * already produced a portrait buffer (w2 < h2), never rotate it sideways by 90/270. */
    if (w2 < h2 && (rot_deg == 90 || rot_deg == 270))
        rot_deg = 0;
    size_t dst_w = (rot_deg == 90 || rot_deg == 270) ? h2 : w2;
    size_t dst_h = (rot_deg == 90 || rot_deg == 270) ? w2 : h2;
    {
        static uint32_t last_sig;
        uint32_t sig = ((uint32_t)(dst_w & 0xFFFu) << 20) | ((uint32_t)(dst_h & 0xFFFu) << 8) |
            ((uint32_t)((rot_deg / 90) & 3u) << 4) | (flip_v ? 2u : 0u) | (flip_h ? 1u : 0u);
        if (sig != last_sig) {
            last_sig = sig;
            xigua_camera_klog(74, ((uint32_t)(dst_w & 0xFFFFu) << 16) | (uint32_t)(dst_h & 0xFFFFu));
        }
    }

    /* Persistent per-(dst_w, dst_h) 256-byte-aligned IOSurface pool cache so rapid Rear/Front/Video
     * switching never destroys pools in-flight or misaligns Adreno GPU texture pitch. */
    pthread_mutex_lock(&g_iq_bgra_lock);
    CVPixelBufferPoolRef pool = NULL;
    int free_idx = -1, oldest_idx = 0;
    for (int i = 0; i < XiguaBgraPoolCacheSize; ++i) {
        if (g_iq_bgra_pools[i].pool && g_iq_bgra_pools[i].w == dst_w && g_iq_bgra_pools[i].h == dst_h) {
            g_iq_bgra_pools[i].stamp = ++g_iq_bgra_stamp;
            pool = g_iq_bgra_pools[i].pool;
            break;
        }
        if (!g_iq_bgra_pools[i].pool && free_idx < 0)
            free_idx = i;
        if (g_iq_bgra_pools[i].stamp < g_iq_bgra_pools[oldest_idx].stamp)
            oldest_idx = i;
    }
    if (!pool) {
        int idx = (free_idx >= 0) ? free_idx : oldest_idx;
        if (g_iq_bgra_pools[idx].pool) {
            CVPixelBufferPoolRelease(g_iq_bgra_pools[idx].pool);
            g_iq_bgra_pools[idx].pool = NULL;
        }
        int32_t bgra_fmt = 0x42475241; /* kCVPixelFormatType_32BGRA */
        int32_t w32 = (int32_t)dst_w, h32 = (int32_t)dst_h, min_cnt = 8, align = 64;
        CFNumberRef nw = CFNumberCreate(NULL, kCFNumberSInt32Type, &w32);
        CFNumberRef nh = CFNumberCreate(NULL, kCFNumberSInt32Type, &h32);
        CFNumberRef nf = CFNumberCreate(NULL, kCFNumberSInt32Type, &bgra_fmt);
        CFNumberRef na = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
        CFNumberRef nm = CFNumberCreate(NULL, kCFNumberSInt32Type, &min_cnt);
        CFDictionaryRef empty_iosurf = CFDictionaryCreate(NULL, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *pk[1] = { kCVPixelBufferPoolMinimumBufferCountKey };
        const void *pv[1] = { nm };
        CFDictionaryRef pool_attr = (nm) ? CFDictionaryCreate(NULL, pk, pv, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        const void *bk[5] = {
            kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
            kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferBytesPerRowAlignmentKey,
            kCVPixelBufferIOSurfacePropertiesKey
        };
        const void *bv[5] = { nw, nh, nf, na, empty_iosurf };
        CFDictionaryRef pb_attr = (nw && nh && nf && na && empty_iosurf) ? CFDictionaryCreate(
            NULL, bk, bv, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        if (pool_attr && pb_attr) {
            if (CVPixelBufferPoolCreate(NULL, pool_attr, pb_attr, &pool) == 0 && pool) {
                g_iq_bgra_pools[idx] = (BgraPoolSlot){
                    .pool = pool, .w = dst_w, .h = dst_h, .stamp = ++g_iq_bgra_stamp,
                };
            }
        }
        if (nw) CFRelease(nw);
        if (nh) CFRelease(nh);
        if (nf) CFRelease(nf);
        if (na) CFRelease(na);
        if (nm) CFRelease(nm);
        if (empty_iosurf) CFRelease(empty_iosurf);
        if (pool_attr) CFRelease(pool_attr);
        if (pb_attr) CFRelease(pb_attr);
    }
    CVPixelBufferRef dst = NULL;
    if (pool)
        (void)CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &dst);
    pthread_mutex_unlock(&g_iq_bgra_lock);
    if (!dst)
        return NULL;

    if (CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly) != 0) {
        CVPixelBufferRelease(dst);
        return NULL;
    }
    if (CVPixelBufferLockBaseAddress(dst, 0) != 0) {
        CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(dst);
        return NULL;
    }

    const uint8_t *y_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 0);
    const uint8_t *uv_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 1);
    size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
    size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(src, 1);
    size_t y_h = CVPixelBufferGetHeightOfPlane(src, 0);
    size_t uv_h = CVPixelBufferGetHeightOfPlane(src, 1);
    uint8_t *dst_base = (uint8_t *)cv_get_base(dst);
    size_t dst_stride = cv_get_bpr(dst);

    if (y_plane && uv_plane && dst_base &&
        y_stride >= w2 && uv_stride >= w2 && y_h >= h2 && uv_h >= (h2 >> 1) &&
        dst_stride >= dst_w * 4u) {
        struct timespec bt0, bt1;
        clock_gettime(CLOCK_MONOTONIC, &bt0);
        size_t stripes = (dst_h >= 256u) ? 4u : 1u;
        BgraStripeCtx ctx = {
            .y_plane = y_plane, .uv_plane = uv_plane, .dst_base = dst_base,
            .y_stride = y_stride, .uv_stride = uv_stride, .dst_stride = dst_stride,
            .w = w2, .h2 = h2, .stripes = stripes, .rot_deg = rot_deg, .is_full = is_full,
            .flip_v = flip_v, .flip_h = flip_h,
        };
        if (stripes > 1u)
            dispatch_apply_f(stripes, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                &ctx, xigua_bgra_stripe);
        else
            xigua_bgra_stripe(&ctx, 0);
        clock_gettime(CLOCK_MONOTONIC, &bt1);
        uint32_t bus = (uint32_t)(((bt1.tv_sec - bt0.tv_sec) * 1000000LL) +
            ((bt1.tv_nsec - bt0.tv_nsec) / 1000LL));
        atomic_store_explicit(&g_prof_bgra_us, bus, memory_order_relaxed);
    } else {
        CVPixelBufferUnlockBaseAddress(dst, 0);
        CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(dst);
        return NULL;
    }

    CVPixelBufferUnlockBaseAddress(dst, 0);
    CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);

    CMVideoFormatDescriptionRef fmt_desc = NULL;
    if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, dst, &fmt_desc) != 0 || !fmt_desc) {
        CVPixelBufferRelease(dst);
        return NULL;
    }
    CMSampleTimingInfo timing;
    if (cm_get_timing(src_sbuf, 0, &timing) != 0)
        memset(&timing, 0, sizeof(timing));
    CMSampleBufferRef out_sbuf = NULL;
    OSStatus st = CMSampleBufferCreateReadyWithImageBuffer(NULL, dst, fmt_desc, &timing, &out_sbuf);
    CFRelease(fmt_desc);
    CVPixelBufferRelease(dst);
    if (st != 0 || !out_sbuf)
        return NULL;
    cm_prop_att((CMAttachmentBearerRef)src_sbuf, (CMAttachmentBearerRef)out_sbuf);
    return out_sbuf;
}

static void xigua_hook_iq_render(void *self, void *sel, void *sbuf, void *input)
{
    unsigned n = atomic_fetch_add_explicit(&g_iq_render_count, 1, memory_order_relaxed) + 1;
    CVPixelBufferRef src_pb = sbuf ? CMSampleBufferGetImageBuffer((CMSampleBufferRef)sbuf) : NULL;
    uint32_t src_fmt = src_pb ? CVPixelBufferGetPixelFormatType(src_pb) : 0;
    bool is_nv12 = (src_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                    src_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    CMSampleBufferRef bgra = xigua_convert_preview_to_bgra((CMSampleBufferRef)sbuf);
    if (is_nv12 && !bgra) {
        /* Never fall back to passing raw NV12 ('420f'/'420v') into WindowServer's
         * NativeAdrenoMetal compositor (which renders bi-planar NV12 as colored stripes). */
        return;
    }
    if (bgra && (n == 1 || (n % 200u) == 0))
        xigua_camera_klog(76, (n == 1) ? 0x42475241u : (0xB0000000u | (n & 0xFFFFFFu)));
    if (g_orig_iq_render)
        g_orig_iq_render(self, sel, bgra ? (void *)bgra : sbuf, input);
    if (bgra)
        CFRelease(bgra);
}

/* Adaptation 4: Disable TimeMachine/ZSL diversion so still captures always use StillImageCaptureNow */
static XiguaBoolSetterImp g_orig_set_tm_enabled;

static bool xigua_hook_tm_enabled(void *self, void *sel)
{
    (void)self; (void)sel;
    return false;
}

static void xigua_hook_set_tm_enabled(void *self, void *sel, bool val)
{
    (void)val;
    if (g_orig_set_tm_enabled)
        g_orig_set_tm_enabled(self, sel, false);
}

/* Adaptation 5: Rewrite HEIC ('hvc1'/'heic'/'heif') photo settings to JPEG ('jpeg'/'jfif') */
static ptrdiff_t g_sis_off_out_fmt;
static ptrdiff_t g_sis_off_out_ftype;
static ptrdiff_t g_sis_off_thumb_fmt;
static XiguaU32SetterImp g_orig_sis_set_out_fmt;
static XiguaU32SetterImp g_orig_sis_set_out_ftype;
static XiguaU32SetterImp g_orig_sis_set_thumb_fmt;
static XiguaCaptureStillImp g_orig_still_begin_moment;
typedef void *(*XiguaStillCoordInitImp)(void *self, void *sel, void *cfg, void *dev,
    void *input_ports, void *raw_ports, void *hires_dims);
static XiguaStillCoordInitImp g_orig_still_coord_init;

/* Legacy scheme-0 FigCaptureStillImageSinkPipeline only populates inputPortTypes with
 * captureStream (Wide) and bravoTelephotoCaptureStream, omitting bravoSuperWideCaptureStream
 * even though stillImageOutputsByPortType includes PortTypeBackSuperWide. Append SuperWide
 * in-place so BWStillImageCoordinatorNode and BWStillImageBufferRouterNode wire both ports. */
static void *xigua_hook_still_coord_init(void *self, void *sel, void *cfg, void *dev,
    void *input_ports, void *raw_ports, void *hires_dims)
{
    if (dev && input_ports && abi.superwide_port && g_objc_msgSend && g_objc_msgSend_resp) {
        static void *sel_sw;
        static void *sel_add;
        if (!sel_sw) {
            void *(*sel_reg)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
            if (sel_reg) {
                sel_sw = sel_reg("bravoSuperWideCaptureStream");
                sel_add = sel_reg("addObject:");
            }
        }
        if (sel_sw && sel_add && g_objc_msgSend_resp(dev, g_sel_responds, sel_sw) &&
            g_objc_msgSend(dev, sel_sw) != NULL) {
            CFArrayRef arr = (CFArrayRef)input_ports;
            bool has_sw = false;
            CFIndex cnt = CFArrayGetCount(arr);
            for (CFIndex i = 0; i < cnt; ++i) {
                CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
                if (item && CFEqual(item, abi.superwide_port)) {
                    has_sw = true;
                    break;
                }
            }
            if (!has_sw && g_objc_msgSend_resp(input_ports, g_sel_responds, sel_add)) {
                void (*send1)(void *, void *, void *) = (void (*)(void *, void *, void *))(void *)g_objc_msgSend;
                send1(input_ports, sel_add, (void *)abi.superwide_port);
                xigua_camera_klog(82, 0x5357u);
            }
        }
    }
    return g_orig_still_coord_init ?
        g_orig_still_coord_init(self, sel, cfg, dev, input_ports, raw_ports, hires_dims) : NULL;
}

typedef void *(*XiguaRouterInitImp)(void *self, void *sel, void *input_ports,
    bool hdr, bool sis, bool gnrsis, bool ltmhdr, bool depth);
static XiguaRouterInitImp g_orig_router_init;
static ptrdiff_t g_router_off_tele_out;
typedef void *(*XiguaDevStillSettingsImp)(void *self, void *sel, void *req, void *bundle, bool flushing);
static XiguaDevStillSettingsImp g_orig_dev_still_settings;
static ptrdiff_t g_scss_off_port_type;

/* Legacy scheme-0 BWFigVideoCaptureDevice stillImageCaptureSettingsWithSettings:
 * only maps Wide vs Telephoto, so when masterCaptureStream is PortTypeBackSuperWide (0.5x)
 * it still emits captureStreamSettings for PortTypeBack. Rewrite the target stream portType
 * to PortTypeBackSuperWide so 0.5x shutter captures directly from IMX355 (3264x2448). */
static void *xigua_hook_dev_still_settings(void *self, void *sel, void *req, void *bundle, bool flushing)
{
    void *cs = g_orig_dev_still_settings ? g_orig_dev_still_settings(self, sel, req, bundle, flushing) : NULL;
    if (!cs || !self || !abi.rear_port || !abi.superwide_port || !g_scss_off_port_type ||
        !g_objc_msgSend || !g_objc_msgSend_resp)
        return cs;
    static void *sel_sw, *sel_master, *sel_port, *sel_set_prim, *sel_css;
    if (!sel_sw) {
        void *(*sel_reg)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
        if (sel_reg) {
            sel_sw = sel_reg("bravoSuperWideCaptureStream");
            sel_master = sel_reg("masterCaptureStream");
            sel_port = sel_reg("portType");
            sel_set_prim = sel_reg("setPrimaryPortType:");
            sel_css = sel_reg("captureStreamSettings");
        }
    }
    if (!sel_sw || !sel_master || !sel_port || !sel_set_prim || !sel_css)
        return cs;
    if (!g_objc_msgSend_resp(self, g_sel_responds, sel_sw) || !g_objc_msgSend(self, sel_sw))
        return cs;
    void *master = g_objc_msgSend(self, sel_master);
    CFTypeRef mport = master ? (CFTypeRef)g_objc_msgSend(master, sel_port) : NULL;
    if (!mport || !CFEqual(mport, abi.superwide_port))
        return cs;
    void (*send1)(void *, void *, void *) = (void (*)(void *, void *, void *))(void *)g_objc_msgSend;
    if (g_objc_msgSend_resp(cs, g_sel_responds, sel_set_prim))
        send1(cs, sel_set_prim, (void *)abi.superwide_port);
    CFArrayRef arr = (CFArrayRef)g_objc_msgSend(cs, sel_css);
    if (arr && CFGetTypeID(arr) == CFArrayGetTypeID()) {
        CFIndex cnt = CFArrayGetCount(arr);
        for (CFIndex i = 0; i < cnt; ++i) {
            void *ss = (void *)CFArrayGetValueAtIndex(arr, i);
            if (!ss) continue;
            CFTypeRef *slot = (CFTypeRef *)((uint8_t *)ss + g_scss_off_port_type);
            if (*slot && CFEqual(*slot, abi.rear_port)) {
                CFTypeRef old = *slot;
                *slot = CFRetain(abi.superwide_port);
                CFRelease(old);
                xigua_camera_klog(82, 0x5557u); /* 'UW' */
            }
        }
    }
    return cs;
}

/* Legacy scheme-0 FigCaptureStillImageSinkPipeline unconditionally connects
 * [router bravoTelephotoOutput] into a 2-input BWFunnelNode for Bravo devices.
 * On Back Dual Wide (Wide + SuperWide, no Telephoto), create a real BWNodeOutput
 * driven by the SuperWide input so the funnel has both valid live inputs. */
static void *xigua_hook_router_init(void *self, void *sel, void *input_ports,
    bool hdr, bool sis, bool gnrsis, bool ltmhdr, bool depth)
{
    void *ret = g_orig_router_init ?
        g_orig_router_init(self, sel, input_ports, hdr, sis, gnrsis, ltmhdr, depth) : NULL;
    if (!ret || !input_ports || !abi.rear_port || !abi.superwide_port || !g_router_off_tele_out ||
        !g_objc_msgSend || !g_objc_msgSend_resp)
        return ret;
    CFArrayRef arr = (CFArrayRef)input_ports;
    bool has_wide = false, has_sw = false;
    CFIndex cnt = CFArrayGetCount(arr);
    for (CFIndex i = 0; i < cnt; ++i) {
        CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
        if (!item) continue;
        if (CFEqual(item, abi.rear_port)) has_wide = true;
        if (CFEqual(item, abi.superwide_port)) has_sw = true;
    }
    void **tele_slot = (void **)((uint8_t *)ret + g_router_off_tele_out);
    if (has_wide && has_sw && *tele_slot == NULL) {
        void *(*get_class)(const char *) = dlsym(RTLD_DEFAULT, "objc_getClass");
        void *(*sel_reg)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
        void *out_cls = get_class ? get_class("BWNodeOutput") : NULL;
        void *req_cls = get_class ? get_class("BWVideoFormatRequirements") : NULL;
        if (out_cls && req_cls && sel_reg) {
            void *(*send_ptr)(void *, void *, void *) = (void *(*)(void *, void *, void *))(void *)g_objc_msgSend;
            void *(*send_u32_ptr)(void *, void *, uint32_t, void *) =
                (void *(*)(void *, void *, uint32_t, void *))(void *)g_objc_msgSend;
            void (*send_u64)(void *, void *, uint64_t) = (void (*)(void *, void *, uint64_t))(void *)g_objc_msgSend;
            void (*send_i32)(void *, void *, int32_t) = (void (*)(void *, void *, int32_t))(void *)g_objc_msgSend;
            uint64_t (*send_ret_u64)(void *, void *) = (uint64_t (*)(void *, void *))(void *)g_objc_msgSend;

            void *sw_in = send_ptr(ret, sel_reg("inputForPortType:"), (void *)abi.superwide_port);
            uint64_t sw_idx = sw_in ? send_ret_u64(sw_in, sel_reg("index")) : 1u;
            void *sw_out = g_objc_msgSend(out_cls, g_sel_alloc);
            sw_out = sw_out ? send_u32_ptr(sw_out, sel_reg("initWithMediaType:node:"), 0x76696465u, ret) : NULL;
            if (sw_out) {
                void *req = g_objc_msgSend(req_cls, g_sel_alloc);
                req = req ? g_objc_msgSend(req, g_sel_init) : NULL;
                if (req) {
                    (void)send_ptr(sw_out, sel_reg("setFormatRequirements:"), req);
                    (void)g_objc_msgSend(req, sel_reg("release"));
                }
                send_i32(sw_out, sel_reg("setPassthroughMode:"), 1);
                send_u64(sw_out, sel_reg("setIndexOfInputWhichDrivesThisOutput:"), sw_idx);
                (void)send_ptr(sw_out, sel_reg("setName:"), (void *)CFSTR("SuperWide"));
                (void)send_ptr(ret, sel_reg("addOutput:"), sw_out);
                *tele_slot = sw_out;
                xigua_camera_klog(82, 0x5254u);
            }
        }
    }
    return ret;
}
static XiguaRenderSampleImp g_orig_pe_render;
static XiguaPhotoFinishImp g_orig_pe_finish;
static atomic_uint g_pe_render_count;

static void xigua_patch_still_settings_obj(void *sis)
{
    if (!sis)
        return;
    uint8_t *base = (uint8_t *)sis;
    if (g_sis_off_out_fmt) {
        uint32_t *p = (uint32_t *)(base + g_sis_off_out_fmt);
        if (*p == 0x68766331u) /* 'hvc1' -> 'jpeg' */
            *p = 0x6a706567u;
    }
    if (g_sis_off_out_ftype) {
        uint32_t *p = (uint32_t *)(base + g_sis_off_out_ftype);
        if (*p == 0x68656963u || *p == 0x68656966u) /* 'heic'/'heif' -> 'jfif' */
            *p = 0x6a666966u;
    }
    if (g_sis_off_thumb_fmt) {
        uint32_t *p = (uint32_t *)(base + g_sis_off_thumb_fmt);
        if (*p == 0x68766331u) /* 'hvc1' -> 'jpeg' */
            *p = 0x6a706567u;
    }
}

static void xigua_hook_sis_set_out_fmt(void *self, void *sel, uint32_t val)
{
    if (val == 0x68766331u)
        val = 0x6a706567u;
    if (g_orig_sis_set_out_fmt)
        g_orig_sis_set_out_fmt(self, sel, val);
}

static void xigua_hook_sis_set_out_ftype(void *self, void *sel, uint32_t val)
{
    if (val == 0x68656963u || val == 0x68656966u)
        val = 0x6a666966u;
    if (g_orig_sis_set_out_ftype)
        g_orig_sis_set_out_ftype(self, sel, val);
}

static void xigua_hook_sis_set_thumb_fmt(void *self, void *sel, uint32_t val)
{
    if (val == 0x68766331u)
        val = 0x6a706567u;
    if (g_orig_sis_set_thumb_fmt)
        g_orig_sis_set_thumb_fmt(self, sel, val);
}

static int xigua_hook_still_begin_moment(void *self, void *sel, void *settings)
{
    xigua_patch_still_settings_obj(settings);
    return g_orig_still_begin_moment ? g_orig_still_begin_moment(self, sel, settings) : -1;
}

static void xigua_hook_pe_render(void *self, void *sel, void *sbuf, void *input)
{
    unsigned n = atomic_fetch_add_explicit(&g_pe_render_count, 1, memory_order_relaxed) + 1;
    xigua_camera_klog(87, n);
    if (sbuf && g_objc_msgSend && g_objc_msgSend_resp && g_sel_req_settings) {
        typedef CFTypeRef (*CMGetAttFn)(CMAttachmentBearerRef, CFStringRef, CMAttachmentMode *);
        static CMGetAttFn cm_get_att_pe;
        if (!cm_get_att_pe)
            cm_get_att_pe = (CMGetAttFn)dlsym(RTLD_DEFAULT, "CMGetAttachment");
        if (cm_get_att_pe) {
            void *ss = (void *)cm_get_att_pe((CMAttachmentBearerRef)sbuf, CFSTR("StillSettings"), NULL);
            if (ss && g_objc_msgSend_resp(ss, g_sel_responds, g_sel_req_settings)) {
                void *req = g_objc_msgSend(ss, g_sel_req_settings);
                if (req)
                    xigua_patch_still_settings_obj(req);
            }
        }
    }
    if (g_orig_pe_render)
        g_orig_pe_render(self, sel, sbuf, input);
}

static void xigua_hook_pe_finish(void *self, void *sel, void *ctrl, void *sbuf, uint64_t type, void *inp, int err)
{
    xigua_camera_klog(130, (uint32_t)err);
    xigua_camera_klog(131, sbuf ? 1u : 0u);
    if (g_orig_pe_finish)
        g_orig_pe_finish(self, sel, ctrl, sbuf, type, inp, err);
}

/* Adaptation 6: Rewrite HEVC ('hvc1') video compression settings to H.264 ('avc1') */
static XiguaRenderSampleImp g_orig_vc_render;
static ptrdiff_t g_vc_off_session;
static ptrdiff_t g_vc_off_comp_settings;

static CFDictionaryRef xigua_patch_hevc_dict(CFDictionaryRef orig, bool *changed_out)
{
    if (!orig || CFGetTypeID(orig) != CFDictionaryGetTypeID())
        return NULL;
    CFTypeRef codec_val = CFDictionaryGetValue(orig, CFSTR("AVVideoCodecKey"));
    if (codec_val && CFGetTypeID(codec_val) == CFStringGetTypeID() && CFEqual(codec_val, CFSTR("hvc1"))) {
        CFMutableDictionaryRef patched = CFDictionaryCreateMutableCopy(NULL, 0, orig);
        if (!patched)
            return NULL;
        CFDictionarySetValue(patched, CFSTR("AVVideoCodecKey"), CFSTR("avc1"));
        CFTypeRef props_val = CFDictionaryGetValue(patched, CFSTR("AVVideoCompressionPropertiesKey"));
        if (props_val && CFGetTypeID(props_val) == CFDictionaryGetTypeID()) {
            CFMutableDictionaryRef props = CFDictionaryCreateMutableCopy(
                NULL, 0, (CFDictionaryRef)props_val);
            if (props) {
                if (CFDictionaryGetValue(props, CFSTR("ProfileLevel")) != NULL)
                    CFDictionarySetValue(props, CFSTR("ProfileLevel"), CFSTR("H264_High_AutoLevel"));
                CFDictionarySetValue(props, CFSTR("AllowFrameReordering"), kCFBooleanFalse);
                CFDictionarySetValue(patched, CFSTR("AVVideoCompressionPropertiesKey"), props);
                CFRelease(props);
            }
        }
        if (changed_out)
            *changed_out = true;
        return patched;
    }

    CFIndex cnt = CFDictionaryGetCount(orig);
    if (cnt <= 0 || cnt > 32)
        return NULL;
    const void *keys[32];
    const void *vals[32];
    typedef void (*DictGetKVFn)(CFDictionaryRef, const void **, const void **);
    static DictGetKVFn get_kv;
    if (!get_kv)
        get_kv = (DictGetKVFn)dlsym(RTLD_DEFAULT, "CFDictionaryGetKeysAndValues");
    if (!get_kv)
        return NULL;
    get_kv(orig, keys, vals);
    CFMutableDictionaryRef patched_outer = NULL;
    for (CFIndex i = 0; i < cnt; ++i) {
        if (!vals[i] || CFGetTypeID(vals[i]) != CFDictionaryGetTypeID())
            continue;
        bool sub_changed = false;
        CFDictionaryRef sub = xigua_patch_hevc_dict((CFDictionaryRef)vals[i], &sub_changed);
        if (sub && sub_changed) {
            if (!patched_outer)
                patched_outer = CFDictionaryCreateMutableCopy(NULL, 0, orig);
            if (patched_outer)
                CFDictionarySetValue(patched_outer, keys[i], sub);
            CFRelease(sub);
        } else if (sub) {
            CFRelease(sub);
        }
    }
    if (patched_outer) {
        if (changed_out)
            *changed_out = true;
        return patched_outer;
    }
    return NULL;
}

static void xigua_vc_force_h264_if_hevc(void *self, void *sbuf)
{
    if (self && g_vc_off_comp_settings && g_vc_off_session) {
        uint8_t *base = (uint8_t *)self;
        if (*(void *const *)(base + g_vc_off_session) == NULL) {
            CFDictionaryRef orig = *(CFDictionaryRef const *)(base + g_vc_off_comp_settings);
            bool changed = false;
            CFDictionaryRef patched = xigua_patch_hevc_dict(orig, &changed);
            if (patched && changed) {
                *(CFDictionaryRef *)(base + g_vc_off_comp_settings) = patched;
                CFRelease(orig);
                xigua_camera_klog(83, 0x61766331u); /* 'avc1' */
            } else if (patched) {
                CFRelease(patched);
            }
        }
    }
    if (sbuf) {
        typedef CFTypeRef (*CMGetAttFn)(CMAttachmentBearerRef, CFStringRef, CMAttachmentMode *);
        typedef void (*CMSetAttFn)(CMAttachmentBearerRef, CFStringRef, CFTypeRef, CMAttachmentMode);
        static CMGetAttFn cm_get_att;
        static CMSetAttFn cm_set_att;
        if (!cm_get_att)
            cm_get_att = (CMGetAttFn)dlsym(RTLD_DEFAULT, "CMGetAttachment");
        if (!cm_set_att)
            cm_set_att = (CMSetAttFn)dlsym(RTLD_DEFAULT, "CMSetAttachment");
        if (cm_get_att && cm_set_att) {
            CFTypeRef rvs = cm_get_att((CMAttachmentBearerRef)sbuf, CFSTR("RecordingVideoSettings"), NULL);
            if (rvs && CFGetTypeID(rvs) == CFDictionaryGetTypeID()) {
                bool changed = false;
                CFDictionaryRef patched = xigua_patch_hevc_dict((CFDictionaryRef)rvs, &changed);
                if (patched && changed) {
                    cm_set_att((CMAttachmentBearerRef)sbuf, CFSTR("RecordingVideoSettings"),
                        patched, kCMAttachmentMode_ShouldPropagate);
                    CFRelease(patched);
                    xigua_camera_klog(89, 0x61766331u); /* RecordingVideoSettings -> 'avc1' */
                } else if (patched) {
                    CFRelease(patched);
                }
            }
        }
    }
}

static void xigua_hook_vc_render(void *self, void *sel, void *sbuf, void *input)
{
    xigua_vc_force_h264_if_hevc(self, sbuf);
    if (g_orig_vc_render)
        g_orig_vc_render(self, sel, sbuf, input);
}

static ptrdiff_t xigua_ivar_off(void *cls, const char *name,
    void *(*get_ivar)(void *, const char *), ptrdiff_t (*ivar_off)(void *))
{
    if (!cls || !name || !get_ivar || !ivar_off)
        return 0;
    void *iv = get_ivar(cls, name);
    return iv ? ivar_off(iv) : 0;
}

static void install_cmcapture_adaptations(void)
{
    void *(*get_class)(const char *) = dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*sel_reg)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
    void *(*get_inst_m)(void *, void *) = dlsym(RTLD_DEFAULT, "class_getInstanceMethod");
    void *(*get_cls_m)(void *, void *) = dlsym(RTLD_DEFAULT, "class_getClassMethod");
    void *(*set_imp)(void *, void *) = dlsym(RTLD_DEFAULT, "method_setImplementation");
    void *(*get_ivar)(void *, const char *) = dlsym(RTLD_DEFAULT, "class_getInstanceVariable");
    ptrdiff_t (*ivar_off)(void *) = dlsym(RTLD_DEFAULT, "ivar_getOffset");
    void *(*alloc_cls_pair)(void *, const char *, size_t) = dlsym(RTLD_DEFAULT, "objc_allocateClassPair");
    bool (*add_method)(void *, void *, void *, const char *) = dlsym(RTLD_DEFAULT, "class_addMethod");
    void (*reg_cls_pair)(void *) = dlsym(RTLD_DEFAULT, "objc_registerClassPair");
    if (!get_class || !sel_reg || !get_inst_m || !set_imp)
        return;

    g_objc_msgSend = (void *(*)(void *, void *))dlsym(RTLD_DEFAULT, "objc_msgSend");
    g_objc_msgSend_resp = (bool (*)(void *, void *, void *))dlsym(RTLD_DEFAULT, "objc_msgSend");
    g_sel_responds = sel_reg("respondsToSelector:");
    g_sel_alloc = sel_reg("alloc");
    g_sel_init = sel_reg("init");
    g_sel_req_settings = sel_reg("requestedSettings");

    /* 1. Scoped +[FigMetalContext metalDevice] stub for FigCapturePreviewSinkPipeline */
    void *ns_obj_cls = get_class("NSObject");
    void *mtl_ctx_cls = get_class("FigMetalContext");
    void *mtl_dev_m = (mtl_ctx_cls && get_cls_m) ? get_cls_m(mtl_ctx_cls, sel_reg("metalDevice")) : NULL;
    if (mtl_dev_m && ns_obj_cls && alloc_cls_pair && add_method && reg_cls_pair && g_objc_msgSend) {
        void *qcls = get_class("XiguaStubMetalCommandQueue");
        if (!qcls) {
            qcls = alloc_cls_pair(ns_obj_cls, "XiguaStubMetalCommandQueue", 0);
            if (qcls) {
                add_method(qcls, sel_reg("setCompletionQueue:"), (void *)xigua_stub_mtl_noop_ptr, "v@:@");
                add_method(qcls, sel_reg("setSubmissionQueue:"), (void *)xigua_stub_mtl_noop_ptr, "v@:@");
                add_method(qcls, sel_reg("setLabel:"), (void *)xigua_stub_mtl_noop_ptr, "v@:@");
                add_method(qcls, sel_reg("label"), (void *)xigua_stub_mtl_queue_label, "@@:");
                add_method(qcls, sel_reg("device"), (void *)xigua_stub_mtl_queue_device, "@@:");
                add_method(qcls, sel_reg("setGPUPriority:"), (void *)xigua_stub_mtl_noop_u64, "v@:Q");
                add_method(qcls, sel_reg("setGPUPriority:offset:"), (void *)xigua_stub_mtl_set_prio_off, "B@:QS");
                add_method(qcls, sel_reg("setBackgroundGPUPriority:"), (void *)xigua_stub_mtl_noop_u64, "v@:Q");
                add_method(qcls, sel_reg("setBackgroundGPUPriority:offset:"), (void *)xigua_stub_mtl_set_prio_off, "B@:QS");
                add_method(qcls, sel_reg("commandBuffer"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(qcls, sel_reg("commandBufferWithUnretainedReferences"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(qcls, sel_reg("doesNotRecognizeSelector:"), (void *)xigua_stub_mtl_dnrs, "v@::");
                reg_cls_pair(qcls);
            }
        }
        g_stub_metal_queue_cls = qcls;
        void *dcls = get_class("XiguaStubMetalDevice");
        if (!dcls) {
            dcls = alloc_cls_pair(ns_obj_cls, "XiguaStubMetalDevice", 0);
            if (dcls) {
                add_method(dcls, sel_reg("newCommandQueue"), (void *)xigua_stub_mtl_new_cmd_queue, "@@:");
                add_method(dcls, sel_reg("newCommandQueueWithMaxCommandBufferCount:"), (void *)xigua_stub_mtl_new_cmd_queue_max, "@@:Q");
                add_method(dcls, sel_reg("newCommandQueueWithDescriptor:"), (void *)xigua_stub_mtl_new_cmd_queue_desc, "@@:@");
                add_method(dcls, sel_reg("name"), (void *)xigua_stub_mtl_dev_name, "@@:");
                add_method(dcls, sel_reg("supportsFamily:"), (void *)xigua_stub_mtl_supports_family, "B@:q");
                add_method(dcls, sel_reg("supportsGPUFamily:"), (void *)xigua_stub_mtl_supports_family, "B@:q");
                add_method(dcls, sel_reg("supportsFeatureSet:"), (void *)xigua_stub_mtl_supports_family, "B@:Q");
                add_method(dcls, sel_reg("supportsTextureSampleCount:"), (void *)xigua_stub_mtl_supports_family, "B@:Q");
                add_method(dcls, sel_reg("registryID"), (void *)xigua_stub_mtl_u64_zero, "Q@:");
                add_method(dcls, sel_reg("maxBufferLength"), (void *)xigua_stub_mtl_u64_zero, "Q@:");
                add_method(dcls, sel_reg("currentAllocatedSize"), (void *)xigua_stub_mtl_u64_zero, "Q@:");
                add_method(dcls, sel_reg("recommendedMaxWorkingSetSize"), (void *)xigua_stub_mtl_u64_zero, "Q@:");
                add_method(dcls, sel_reg("hasUnifiedMemory"), (void *)xigua_stub_mtl_bool_false, "B@:");
                add_method(dcls, sel_reg("isLowPower"), (void *)xigua_stub_mtl_bool_false, "B@:");
                add_method(dcls, sel_reg("isHeadless"), (void *)xigua_stub_mtl_bool_false, "B@:");
                add_method(dcls, sel_reg("isRemovable"), (void *)xigua_stub_mtl_bool_false, "B@:");
                add_method(dcls, sel_reg("newEvent"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(dcls, sel_reg("newSharedEvent"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(dcls, sel_reg("newFence"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(dcls, sel_reg("newDefaultLibrary"), (void *)xigua_stub_mtl_nil, "@@:");
                add_method(dcls, sel_reg("newBufferWithBytes:length:options:"), (void *)xigua_stub_mtl_nil_3, "@@:^vQQ");
                add_method(dcls, sel_reg("newBufferWithBytesNoCopy:length:options:deallocator:"), (void *)xigua_stub_mtl_nil_4, "@@:^vQQ@?");
                add_method(dcls, sel_reg("newBufferWithLength:options:"), (void *)xigua_stub_mtl_nil_2, "@@:QQ");
                add_method(dcls, sel_reg("newTextureWithDescriptor:"), (void *)xigua_stub_mtl_nil_1, "@@:@");
                add_method(dcls, sel_reg("newTextureWithDescriptor:iosurface:plane:"), (void *)xigua_stub_mtl_nil_3, "@@:@@Q");
                add_method(dcls, sel_reg("newSamplerStateWithDescriptor:"), (void *)xigua_stub_mtl_nil_1, "@@:@");
                add_method(dcls, sel_reg("newDepthStencilStateWithDescriptor:"), (void *)xigua_stub_mtl_nil_1, "@@:@");
                add_method(dcls, sel_reg("newHeapWithDescriptor:"), (void *)xigua_stub_mtl_nil_1, "@@:@");
                add_method(dcls, sel_reg("newDefaultLibraryWithBundle:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("newLibraryWithData:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("newLibraryWithFile:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("newLibraryWithURL:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("newLibraryWithSource:options:error:"), (void *)xigua_stub_mtl_nil_3, "@@:@@^@");
                add_method(dcls, sel_reg("newComputePipelineStateWithFunction:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("newComputePipelineStateWithFunction:options:reflection:error:"), (void *)xigua_stub_mtl_nil_4, "@@:@Q^@^@");
                add_method(dcls, sel_reg("newRenderPipelineStateWithDescriptor:error:"), (void *)xigua_stub_mtl_nil_2, "@@:@^@");
                add_method(dcls, sel_reg("doesNotRecognizeSelector:"), (void *)xigua_stub_mtl_dnrs, "v@::");
                reg_cls_pair(dcls);
            }
        }
        if (dcls && qcls) {
            void *inst = g_objc_msgSend(dcls, g_sel_alloc);
            g_stub_metal_device = inst ? g_objc_msgSend(inst, g_sel_init) : NULL;
            if (g_stub_metal_device)
                g_orig_fig_metal_device = (XiguaMetalDeviceImp)set_imp(mtl_dev_m, (void *)xigua_hook_fig_metal_device);
        }
        void *pvp_cls = get_class("FigCapturePreviewSinkPipeline");
        void *pvp_m = pvp_cls ? get_inst_m(pvp_cls, sel_reg(
            "initWithConfiguration:sourcePreviewOutput:sourceSensorRawPreviewOutput:"
            "sourceHueMapPreviewOutput:imageQueueSinkNode:graph:name:inferenceScheduler:"
            "captureDevice:previewTapDelegate:zoomPIPOverlayDelegate:"
            "personalPhotographerCaptureDelegate:sourceStillImageOutputsByPortType:")) : NULL;
        if (pvp_m)
            g_orig_preview_init = (XiguaPreviewInitImp)set_imp(pvp_m, (void *)xigua_hook_preview_init);
    }

    /* 2. Preview passthrough + Front vertical flip capture */
    void *(*get_super)(void *) = dlsym(RTLD_DEFAULT, "class_getSuperclass");
    g_obj_get_class_name = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "object_getClassName");
    g_sel_node = sel_reg("node");
    g_sel_is_kind = sel_reg("isKindOfClass:");
    void *pt_cls = get_class("BWPixelTransferNode");
    g_pt_cls = pt_cls;
    void *pt_super = (pt_cls && get_super) ? get_super(pt_cls) : NULL;
    void *sel_dealloc = sel_reg("dealloc");
    void *pt_init_m = pt_cls ? get_inst_m(pt_cls, g_sel_init) : NULL;
    void *pt_dealloc_m = pt_cls ? get_inst_m(pt_cls, sel_dealloc) : NULL;
    void *pt_ow_m = pt_cls ? get_inst_m(pt_cls, sel_reg("setOutputWidth:")) : NULL;
    void *pt_oh_m = pt_cls ? get_inst_m(pt_cls, sel_reg("setOutputHeight:")) : NULL;
    void *pt_fh_m = pt_cls ? get_inst_m(pt_cls, sel_reg("setFlipHorizontal:")) : NULL;
    void *pt_fv_m = pt_cls ? get_inst_m(pt_cls, sel_reg("setFlipVertical:")) : NULL;
    void *pt_ren_m = pt_cls ? get_inst_m(pt_cls, sel_reg("renderSampleBuffer:forInput:")) : NULL;
    if (pt_init_m && (!pt_super || pt_init_m != get_inst_m(pt_super, g_sel_init)))
        g_orig_pt_init = (XiguaInitImp)set_imp(pt_init_m, (void *)xigua_hook_pt_init);
    if (pt_dealloc_m && (!pt_super || pt_dealloc_m != get_inst_m(pt_super, sel_dealloc)))
        g_orig_pt_dealloc = (XiguaDeallocImp)set_imp(pt_dealloc_m, (void *)xigua_hook_pt_dealloc);
    if (pt_ow_m)
        g_orig_pt_set_out_w = (XiguaU64SetterImp)set_imp(pt_ow_m, (void *)xigua_hook_pt_set_out_w);
    if (pt_oh_m)
        g_orig_pt_set_out_h = (XiguaU64SetterImp)set_imp(pt_oh_m, (void *)xigua_hook_pt_set_out_h);
    if (pt_fh_m)
        g_orig_pt_set_flip_h = (XiguaBoolSetterImp)set_imp(pt_fh_m, (void *)xigua_hook_pt_set_flip_h);
    if (pt_fv_m)
        g_orig_pt_set_flip_v = (XiguaBoolSetterImp)set_imp(pt_fv_m, (void *)xigua_hook_pt_set_flip_v);
    if (pt_ren_m)
        g_orig_pt_render = (XiguaRenderSampleImp)set_imp(pt_ren_m, (void *)xigua_hook_pt_render);

    void *ps_cls = get_class("BWPreviewStitcherNode");
    void *ps_fh_m = ps_cls ? get_inst_m(ps_cls, sel_reg("setFlipHorizontal:")) : NULL;
    void *ps_fv_m = ps_cls ? get_inst_m(ps_cls, sel_reg("setFlipVertical:")) : NULL;
    void *ps_rot_m = ps_cls ? get_inst_m(ps_cls, sel_reg("setRotationDegrees:")) : NULL;
    void *ps_ren_m = ps_cls ? get_inst_m(ps_cls, sel_reg("renderSampleBuffer:forInput:")) : NULL;
    void *ps_stop_m = ps_cls ? get_inst_m(ps_cls, sel_reg(
        "setStoppingForModeSwitch:delayedEndOfDataEnabled:ispFastSwitchEnabled:smartStyleRenderingEnabledInTrueVideoGraph:")) : NULL;
    g_sel_output = sel_reg("output");
    g_sel_emit_sbuf = sel_reg("emitSampleBuffer:");
    g_sel_rot_deg = sel_reg("rotationDegrees");
    if (ps_fh_m)
        g_orig_ps_set_flip_h = (XiguaBoolSetterImp)set_imp(ps_fh_m, (void *)xigua_hook_ps_set_flip_h);
    if (ps_fv_m)
        g_orig_ps_set_flip_v = (XiguaBoolSetterImp)set_imp(ps_fv_m, (void *)xigua_hook_ps_set_flip_v);
    if (ps_rot_m)
        g_orig_ps_set_rot = (XiguaIntSetterImp)set_imp(ps_rot_m, (void *)xigua_hook_ps_set_rot);
    if (ps_ren_m)
        g_orig_ps_render = (XiguaRenderSampleImp)set_imp(ps_ren_m, (void *)xigua_hook_ps_render);
    if (ps_stop_m)
        g_orig_ps_set_stopping = (XiguaPsStoppingImp)set_imp(ps_stop_m, (void *)xigua_hook_ps_set_stopping);

    /* 3. NEON NV12 -> 32BGRA conversion in BWImageQueueSinkNode */
    void *iq_cls = get_class("BWImageQueueSinkNode");
    g_iq_cls = iq_cls;
    void *iq_m = iq_cls ? get_inst_m(iq_cls, sel_reg("renderSampleBuffer:forInput:")) : NULL;
    if (iq_m)
        g_orig_iq_render = (XiguaRenderSampleImp)set_imp(iq_m, (void *)xigua_hook_iq_render);

    /* 4. Disable TimeMachine/ZSL diversion on BWFigVideoCaptureStream */
    void *stm_cls = get_class("BWFigVideoCaptureStream");
    void *tm_get_m = stm_cls ? get_inst_m(stm_cls, sel_reg("timeMachineEnabled")) : NULL;
    void *tm_set_m = stm_cls ? get_inst_m(stm_cls, sel_reg("setTimeMachineEnabled:")) : NULL;
    if (tm_get_m)
        (void)set_imp(tm_get_m, (void *)xigua_hook_tm_enabled);
    if (tm_set_m)
        g_orig_set_tm_enabled = (XiguaBoolSetterImp)set_imp(tm_set_m, (void *)xigua_hook_set_tm_enabled);

    /* 5. Photo encoding HEIC -> JPEG */
    void *sis_cls = get_class("FigCaptureStillImageSettings");
    if (sis_cls) {
        g_sis_off_out_fmt = xigua_ivar_off(sis_cls, "_outputFormat", get_ivar, ivar_off);
        g_sis_off_out_ftype = xigua_ivar_off(sis_cls, "_outputFileType", get_ivar, ivar_off);
        g_sis_off_thumb_fmt = xigua_ivar_off(sis_cls, "_thumbnailFormat", get_ivar, ivar_off);
        void *m_fmt = get_inst_m(sis_cls, sel_reg("setOutputFormat:"));
        void *m_ft = get_inst_m(sis_cls, sel_reg("setOutputFileType:"));
        void *m_tf = get_inst_m(sis_cls, sel_reg("setThumbnailFormat:"));
        if (m_fmt)
            g_orig_sis_set_out_fmt = (XiguaU32SetterImp)set_imp(m_fmt, (void *)xigua_hook_sis_set_out_fmt);
        if (m_ft)
            g_orig_sis_set_out_ftype = (XiguaU32SetterImp)set_imp(m_ft, (void *)xigua_hook_sis_set_out_ftype);
        if (m_tf)
            g_orig_sis_set_thumb_fmt = (XiguaU32SetterImp)set_imp(m_tf, (void *)xigua_hook_sis_set_thumb_fmt);
    }
    void *sc_cls = get_class("BWStillImageCoordinatorNode");
    void *sc_bm = sc_cls ? get_inst_m(sc_cls, sel_reg("beginStillImageMomentCaptureWithSettings:")) : NULL;
    if (sc_bm)
        g_orig_still_begin_moment = (XiguaCaptureStillImp)set_imp(sc_bm, (void *)xigua_hook_still_begin_moment);
    void *sc_init = sc_cls ? get_inst_m(sc_cls, sel_reg(
        "initWithNodeConfiguration:captureDevice:inputPortTypes:sensorRawInputPortTypes:highResStillImageDimensions:")) : NULL;
    if (sc_init)
        g_orig_still_coord_init = (XiguaStillCoordInitImp)set_imp(sc_init, (void *)xigua_hook_still_coord_init);
    void *rt_cls = get_class("BWStillImageBufferRouterNode");
    if (rt_cls) {
        g_router_off_tele_out = xigua_ivar_off(rt_cls, "_bravoTelephotoOutput", get_ivar, ivar_off);
        void *rt_init = get_inst_m(rt_cls, sel_reg(
            "initWithInputPortTypes:HDRSupported:SISSupported:GNRSISSupported:LTMHDRSupported:depthDataDeliveryEnabled:"));
        if (rt_init && g_router_off_tele_out)
            g_orig_router_init = (XiguaRouterInitImp)set_imp(rt_init, (void *)xigua_hook_router_init);
    }
    void *dev_cls = get_class("BWFigVideoCaptureDevice");
    void *scss_cls = get_class("BWStillImageCaptureStreamSettings");
    g_sel_zoom_factor = sel_reg("zoomFactor");
    g_sel_req_zoom_rel_port = sel_reg("requestedZoomFactorRelativeToPortType:");
    g_sel_bravo_sw_stream = sel_reg("bravoSuperWideCaptureStream");
    if (dev_cls) {
        void *dev_super = get_super ? get_super(dev_cls) : NULL;
        void *dev_dealloc_m = get_inst_m(dev_cls, sel_dealloc);
        if (dev_dealloc_m && (!dev_super || dev_dealloc_m != get_inst_m(dev_super, sel_dealloc)))
            g_orig_dev_dealloc = (XiguaDevDeallocImp)set_imp(dev_dealloc_m, (void *)xigua_hook_dev_dealloc);
        void *dev_sz_m = get_inst_m(dev_cls, sel_reg("setZoomFactor:"));
        if (dev_sz_m)
            g_orig_dev_set_zoom = (XiguaFloatSetterImp)set_imp(dev_sz_m, (void *)xigua_hook_dev_set_zoom);
    }
    void *zch_cls = get_class("BWZoomCommandHandler");
    if (zch_cls) {
        void *zch_req_m = get_inst_m(zch_cls, sel_reg("setRequestedZoomFactor:"));
        void *zch_fud_m = get_inst_m(zch_cls, sel_reg("applyFudgedZoomFactor:"));
        if (zch_req_m)
            g_orig_zch_set_req_zoom = (XiguaFloatSetterImp)set_imp(zch_req_m, (void *)xigua_hook_zch_set_req_zoom);
        if (zch_fud_m)
            g_orig_zch_apply_fudged_zoom = (XiguaFloatSetterImp)set_imp(zch_fud_m, (void *)xigua_hook_zch_apply_fudged_zoom);
    }
    if (dev_cls && scss_cls) {
        g_scss_off_port_type = xigua_ivar_off(scss_cls, "_portType", get_ivar, ivar_off);
        void *dev_sis_m = get_inst_m(dev_cls, sel_reg(
            "stillImageCaptureSettingsWithSettings:assetBundle:flushing:"));
        if (dev_sis_m && g_scss_off_port_type)
            g_orig_dev_still_settings = (XiguaDevStillSettingsImp)set_imp(
                dev_sis_m, (void *)xigua_hook_dev_still_settings);
    }
    void *pe_cls = get_class("BWPhotoEncoderNode");
    void *pe_m = pe_cls ? get_inst_m(pe_cls, sel_reg("renderSampleBuffer:forInput:")) : NULL;
    void *pe_fin_m = pe_cls ? get_inst_m(pe_cls, sel_reg(
        "processorController:didFinishProcessingSampleBuffer:type:processorInput:err:")) : NULL;
    if (pe_m)
        g_orig_pe_render = (XiguaRenderSampleImp)set_imp(pe_m, (void *)xigua_hook_pe_render);
    if (pe_fin_m)
        g_orig_pe_finish = (XiguaPhotoFinishImp)set_imp(pe_fin_m, (void *)xigua_hook_pe_finish);

    /* 6. Video encoding HEVC -> H.264 */
    void *vc_cls = get_class("BWVideoCompressorNode");
    void *vc_m = vc_cls ? get_inst_m(vc_cls, sel_reg("renderSampleBuffer:forInput:")) : NULL;
    if (vc_m) {
        g_vc_off_session = xigua_ivar_off(vc_cls, "_compressionSession", get_ivar, ivar_off);
        g_vc_off_comp_settings = xigua_ivar_off(vc_cls, "_compressionSettings", get_ivar, ivar_off);
        g_orig_vc_render = (XiguaRenderSampleImp)set_imp(vc_m, (void *)xigua_hook_vc_render);
    }

    uint32_t mask = (g_orig_fig_metal_device ? 1u : 0u) | (g_orig_preview_init ? 2u : 0u) |
        (g_orig_ps_set_flip_v ? 4u : 0u) | (g_orig_iq_render ? 8u : 0u) |
        (tm_get_m ? 16u : 0u) | (g_orig_pe_render ? 32u : 0u) | (g_orig_vc_render ? 64u : 0u) |
        (g_orig_dev_set_zoom ? 128u : 0u) | (g_orig_zch_set_req_zoom ? 256u : 0u) |
        (g_orig_zch_apply_fudged_zoom ? 512u : 0u);
    xigua_camera_klog(62, mask);

    /* Diagnostic crash/exception hooks for CMCapture verification */
    void *bwg_cls = get_class("BWGraph");
    void *bwg_conn = bwg_cls ? get_inst_m(bwg_cls, sel_reg("connectOutput:toInput:pipelineStage:")) : NULL;
    if (bwg_conn)
        g_orig_graph_connect = (XiguaConnectImp)set_imp(bwg_conn, (void *)xigua_hook_graph_connect);
    int (*dladdr_fn)(const void *, Dl_info *) = dlsym(RTLD_DEFAULT, "dladdr");
    Dl_info dli;
    if (dladdr_fn && g_orig_preview_init && dladdr_fn((const void *)g_orig_preview_init, &dli) && dli.dli_fbase)
        g_cmcapture_base = (uintptr_t)dli.dli_fbase;
    void (*set_exc)(void (*)(void *)) = dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
    if (set_exc)
        set_exc(xigua_uncaught_ns_exception);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = xigua_crash_sig_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
}

__attribute__((constructor))
static void xigua_camera_provider_ctor(void)
{
    if (!__atomic_load_n(&g_vm_view_applied, __ATOMIC_ACQUIRE)) {
        int rc = xigua_cmcapture_physical_view();
        xigua_camera_klog(10, 0x200u | ((uint32_t)rc & 0xFFu));
        if (rc == 0)
            __atomic_store_n(&g_vm_view_applied, 1, __ATOMIC_RELEASE);
    }
}

static void *vm_view_retry_worker(void *arg)
{
    (void)arg;
    for (unsigned i = 0; i < 20; ++i) {
        usleep(100000);
        int rc = xigua_cmcapture_physical_view();
        if (rc == 0) {
            __atomic_store_n(&g_vm_view_applied, 1, __ATOMIC_RELEASE);
            xigua_camera_klog(10, 0x100u);
            break;
        }
    }
    return NULL;
}

XiguaFigStatus xigua_camera_fig_create_device(XiguaFigAllocator allocator,
    XiguaFigDictionary options, XiguaFigObject *device)
{
    (void)options;
    if (!device)
        return FigInvalidParameter;
    *device = NULL;
    pthread_once(&abi_once, load_fig_abi);
    static int adaptations_installed;
    if (!__atomic_exchange_n(&adaptations_installed, 1, __ATOMIC_RELAXED))
        install_cmcapture_adaptations();
    if (!__atomic_load_n(&g_vm_view_applied, __ATOMIC_ACQUIRE)) {
        int vm_rc = xigua_cmcapture_physical_view();
        xigua_camera_klog(10, (uint32_t)vm_rc);
        if (vm_rc == 0) {
            __atomic_store_n(&g_vm_view_applied, 1, __ATOMIC_RELEASE);
        } else if (vm_rc == 12) {
            static int retry_spawned;
            if (!__atomic_exchange_n(&retry_spawned, 1, __ATOMIC_RELAXED)) {
                pthread_t t;
                pthread_attr_t a;
                if (!pthread_attr_init(&a)) {
                    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
                    pthread_create(&t, &a, vm_view_retry_worker, NULL);
                    pthread_attr_destroy(&a);
                }
            }
        }
    }
    if (!abi.create || !abi.storage || !abi.device_id || !abi.stream_id ||
        !abi.rear_port || !abi.front_port ||
        !abi.pool || !abi.pixel_handler || !abi.metadata || !abi.pts || !abi.port_metadata ||
        !abi.zoom || !xigua_camera_connection_available())
        return FigUnavailable;

    XiguaFigObject rear_stream = create_fig_stream(allocator, XiguaCameraIdRear);
    XiguaFigObject front_stream = create_fig_stream(allocator, XiguaCameraIdFront);
    XiguaFigObject uw_stream = create_fig_stream(allocator, XiguaCameraIdUltraWide);
    if (!rear_stream || !front_stream || !uw_stream) {
        release_value(rear_stream);
        release_value(front_stream);
        release_value(uw_stream);
        return FigUnavailable;
    }
    const void *values[XiguaCameraCount] = {rear_stream, front_stream, uw_stream};
    CFArrayRef streams = CFArrayCreate(allocator, values, XiguaCameraCount, &kCFTypeArrayCallBacks);
    XiguaFigObject sync_group = create_fig_sync_group(allocator, rear_stream, uw_stream);
    CFArrayRef sync_groups = NULL;
    if (sync_group) {
        const void *sg_vals[1] = {sync_group};
        sync_groups = CFArrayCreate(allocator, sg_vals, 1, &kCFTypeArrayCallBacks);
        CFRelease(sync_group);
    }
    CFRelease(uw_stream);
    CFRelease(front_stream);
    CFRelease(rear_stream);
    CFDictionaryRef properties = supported(device_properties, sizeof(device_properties) / sizeof(device_properties[0]));
    if (!streams || !properties) {
        release_value(sync_groups);
        release_value(streams);
        release_value(properties);
        return FigUnavailable;
    }
    XiguaFigStatus result = abi.create(allocator, &device_vtable, abi.device_id(), device);
    if (result || !*device) {
        release_value(sync_groups);
        CFRelease(streams);
        CFRelease(properties);
        return result ? result : FigUnavailable;
    }
    Device *storage = abi.storage(*device);
    storage->streams = streams;
    storage->sync_groups = sync_groups;
    storage->supported = properties;
    atomic_init(&storage->active, false);
    xigua_camera_klog(1, (sync_groups ? 0x100u : 0u) | XiguaCameraCount);
    syslog(LOG_NOTICE, "X27CAM ISP: created dual-camera FigCaptureDevice (rear IMX890 + front S5K3P9)");
    return 0;
}
