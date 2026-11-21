// SPDX-License-Identifier: BSD-2-Clause-Patent
// The sheng built-in audio device for the iOS audio server: one device with a stereo output stream (the six speakers) and a mono input
// stream (the microphones). Samples move through rings shared with the kernel service ShengAudio (package/ShengAudioAbi.h); the service
// feeds the audio DSP. Objects: the plug-in (1), the device (2), the output stream (3), the input stream (4), the output volume (5).
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <os/log.h>
#include "ShengAudioAbi.h"

enum {
    kPlugIn = kAudioObjectPlugInObject, kDevice = 2, kOutStream = 3, kInStream = 4,
    kVolume = 5, kReceiver = 7, kReceiverStream = 8, kMic = 9, kReceiverVolume = 10
};
struct Endpoint {
    AudioObjectID device, stream, volume;
    UInt32 channels, route, ioBit, portType, terminalType;
    bool input;
    CFStringRef (*uid)(void);
};
static CFStringRef speakerUID(void) { return CFSTR("Speaker"); }
static CFStringRef receiverUID(void) { return CFSTR("Receiver"); }
static CFStringRef micUID(void) { return CFSTR("HPMic"); }
static const struct Endpoint endpoints[] = {
    {kDevice, kOutStream, kVolume, 2, ShengAudioRouteSpeaker, 1, 'pspk',
        kAudioStreamTerminalTypeSpeaker, false, speakerUID},
    {kReceiver, kReceiverStream, kReceiverVolume, 1, ShengAudioRouteReceiver, 2, 'prec',
        kAudioStreamTerminalTypeReceiverSpeaker, false, receiverUID},
    {kMic, kInStream, kAudioObjectUnknown, 1, 0, 4, 'pmbi',
        kAudioStreamTerminalTypeMicrophone, true, micUID},
};
static const struct Endpoint *endpoint(AudioObjectID device) {
    for (unsigned i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); ++i)
        if (endpoints[i].device == device) return &endpoints[i];
    return NULL;
}
static const struct Endpoint *streamEndpoint(AudioObjectID stream) {
    for (unsigned i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); ++i)
        if (endpoints[i].stream == stream) return &endpoints[i];
    return NULL;
}
static bool isVolume(AudioObjectID object) {
    return object == kVolume || object == kReceiverVolume;
}
#define kPlugInBundleID "org.unixnu.sheng.audio"
#define kDeviceUID "Speaker"
#define kModelUID "ShengAudioModel"
static const Float64 kRate = SHENG_AUDIO_RATE;
// The time stamp period. It must exceed the safety offset plus an IO cycle, or the audio server never runs IO (i543: 8192, no writes).
static const UInt32 kZeroPeriod = SHENG_AUDIO_RING_FRAMES;
// The time stamps start at the frame IO started on, as in Apple's sample driver, not on a grid from boot: the audio server took the first
// stamp, up to a period old, for the start, and wrote that much late (least write-ahead -734 frames with a 16384 period, i539; about
// -9700 with 65536, i540 to i542). Sample times stay those of the shared timeline. Playback is smooth this way (i544); i545 went back to
// the grid with a 32768 period and SimpleIIR, and both directions stuttered.
static _Atomic(uint64_t) gZeroOrigin, gZeroSeed;

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static io_connect_t gConnect;
static ShengAudioControl *gControl;
static int16_t *gOut, *gIn;
static UInt32 gIoUsers[3];
static atomic_uint gIoActive, gPlaybackDevice;
static atomic_uint gPublished, gWatcherStarted;
static struct {mach_vm_address_t address; mach_vm_size_t size;} gMappings[3];
static _Atomic(Float32) gVolume[2] = {1.0f, 1.0f};
static Float32 volume(AudioObjectID object) {
    return atomic_load_explicit(&gVolume[object == kReceiverVolume], memory_order_relaxed);
}
static Float64 gHostTicksPerFrame;
static void setHostClock(void);
static void trace(AudioObjectID,const AudioObjectPropertyAddress *,UInt32,OSStatus);

// ---- Kernel service ------------------------------------------------------------------------------------------------------------
static void disconnectService(void) {
    for (unsigned i = 0; i < 3; ++i) {
        if (gMappings[i].address) IOConnectUnmapMemory64(gConnect, i, mach_task_self(), gMappings[i].address);
        gMappings[i].address = 0; gMappings[i].size = 0;
    }
    if (gConnect) IOServiceClose(gConnect);
    gConnect = 0; gControl = NULL; gOut = gIn = NULL;
}
static int mapType(uint32_t type, void **out) {
    if (type >= 3 || !out) return -1;
    mach_vm_address_t address = 0; mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gConnect, type, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS) return -1;
    const uint64_t needed = type == 0 ? 4096 : SHENG_AUDIO_RING_FRAMES * 2u * (type == 1 ? SHENG_AUDIO_OUT_CHANNELS : SHENG_AUDIO_IN_CHANNELS);
    if (!address || size < needed) {if (address) IOConnectUnmapMemory64(gConnect, type, mach_task_self(), address); return -1;}
    gMappings[type].address = address; gMappings[type].size = size;
    *out = (void *)(uintptr_t)address; return 0;
}
static int connectService(void) {
    if (gControl) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(SHENG_AUDIO_CLASS));
    if (!service) return -1;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &gConnect);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) return -1;
    void *control = NULL, *out = NULL, *in = NULL;
    if (mapType(ShengAudioMemoryControl, &control) || mapType(ShengAudioMemoryOutput, &out)) {
        disconnectService(); return -1;
    }
    ShengAudioControl *c = control;
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != SHENG_AUDIO_MAGIC || c->version != SHENG_AUDIO_VERSION || c->rate != SHENG_AUDIO_RATE ||
        c->out_channels != SHENG_AUDIO_OUT_CHANNELS || c->in_channels != SHENG_AUDIO_IN_CHANNELS ||
        c->ring_frames != SHENG_AUDIO_RING_FRAMES || c->period_frames != SHENG_AUDIO_PERIOD_FRAMES || !c->ticks_per_frame_q32) {
        disconnectService(); return -1;
    }
    const uint32_t ready = ShengAudioOutputReady | ShengAudioInputReady;
    if ((__atomic_load_n(&c->state, __ATOMIC_ACQUIRE) & ready) != ready || mapType(ShengAudioMemoryInput, &in)) {
        disconnectService();
        return -1;
    }
    gOut = out; gIn = in; gControl = c;
    gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    setHostClock();
    return 0;
}
static kern_return_t call(uint32_t selector) {return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;}

static void setHostClock(void) {
    ShengAudioDiag *diag = (ShengAudioDiag *)((uint8_t *)gControl + SHENG_AUDIO_DIAG_OFFSET);
    Float64 (*frequency)(void) = (Float64 (*)(void))dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
    if (!frequency) {
        diag->host_clock_result = -1;
        return;
    }
    const Float64 hz = frequency();
    diag->host_clock = hz > 0 && hz < UINT32_MAX ? (uint32_t)hz : 0;
    diag->host_clock_result = 0;
}

// ---- Helpers ---------------------------------------------------------------------------------------------------------------------
static AudioStreamBasicDescription format(UInt32 channels) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = kRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4 * channels; f.mFramesPerPacket = 1; f.mBytesPerFrame = 4 * channels;
    f.mChannelsPerFrame = channels; f.mBitsPerChannel = 32;
    return f;
}
#define REPLY(type, value) do { if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; *(type *)outData = (value); *outDataSize = sizeof(type); return 0; } while (0)
#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))
static UInt32 latencyFrames(void) {return gControl ? gControl->lead_frames : 2 * SHENG_AUDIO_PERIOD_FRAMES;}

// ---- IUnknown --------------------------------------------------------------------------------------------------------------------
static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);
static ULONG AddRef(void *self) {(void)self; return atomic_fetch_add(&gRefs, 1) + 1;}
static ULONG Release(void *self) {(void)self; UInt32 r = atomic_load(&gRefs); if (r) r = atomic_fetch_sub(&gRefs, 1) - 1; return r;}

// Publish only after the native service supplies an actual ready output ring.
static int inputReady(void) {return atomic_load_explicit(&gPublished, memory_order_acquire) && gControl && gIn && (gControl->state & ShengAudioInputReady);}
/* Called with gLock held. A ready device belongs in the host's initial
 * enumeration; use the watcher only when the native backend is not ready. */
static int publishReadyDevice(void) {
    if (atomic_load_explicit(&gPublished, memory_order_acquire)) return 1;
    if (connectService() || !gControl || !(gControl->state & ShengAudioOutputReady)) return 0;
    ShengAudioDiag *diag = (ShengAudioDiag *)((uint8_t *)gControl + SHENG_AUDIO_DIAG_OFFSET);
    diag->loads += 1; diag->volume_milli = (UInt32)(volume(kVolume) * 1000.0f);
    atomic_store_explicit(&gPublished, 1, memory_order_release);
    return 1;
}
typedef OSStatus (*GetRouteProperty)(AudioObjectID, const AudioObjectPropertyAddress *,
                                     UInt32, const void *, UInt32 *, void *);

static AudioObjectID findRegisteredEndpoint(GetRouteProperty get, AudioObjectID system) {
    AudioObjectPropertyAddress property = {'bidp', kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef bundleID = CFSTR(kPlugInBundleID);
    AudioObjectID plugIn = kAudioObjectUnknown;
    UInt32 size = sizeof(plugIn);
    if (get(system, &property, sizeof(bundleID), &bundleID, &size, &plugIn) ||
        plugIn == kAudioObjectUnknown) return kAudioObjectUnknown;
    property.mSelector = kAudioPlugInPropertyDeviceList;
    AudioObjectID devices[8] = {};
    size = sizeof(devices);
    if (get(plugIn, &property, 0, NULL, &size, devices) ||
        size > sizeof(devices) || size % sizeof(devices[0])) return kAudioObjectUnknown;
    property.mSelector = kAudioDevicePropertyModelUID;
    for (unsigned n = 0; n < size / sizeof(devices[0]); ++n) {
        CFStringRef model = NULL;
        UInt32 modelSize = sizeof(model);
        const OSStatus status = get(devices[n], &property, 0, NULL, &modelSize, &model);
        const bool ours = !status && model && CFEqual(model, CFSTR(kModelUID));
        if (model) CFRelease(model);
        if (ours) return devices[n];
    }
    return kAudioObjectUnknown;
}

static void *probeHostRoutes(void *unused) {
    (void)unused;
    // Run off the plug-in host callback and the ring's real-time thread.
    usleep(1500000);
    ShengAudioRouteProbe *probe = (ShengAudioRouteProbe *)((uint8_t *)gControl + SHENG_AUDIO_ROUTE_PROBE_OFFSET);
    GetRouteProperty get = (GetRouteProperty)dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyData");
    if (!get) {
        probe->list_status = probe->output_status = probe->input_status = kAudioHardwareUnsupportedOperationError;
        __atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    const AudioObjectID system = 1;
    AudioObjectPropertyAddress property = {'dev#', kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectID devices[64] = {};
    UInt32 size = sizeof(devices);
    probe->list_status = get(system, &property, 0, NULL, &size, devices);
    if (!probe->list_status && size <= sizeof(devices) && size % sizeof(devices[0]) == 0) {
        probe->device_count = size / sizeof(devices[0]);
        property.mSelector = kAudioDevicePropertyDeviceUID;
        for (UInt32 i = 0; i < probe->device_count; ++i) {
            CFStringRef uid = NULL;
            UInt32 uidSize = sizeof(uid);
            if (!get(devices[i], &property, 0, NULL, &uidSize, &uid) && uid) {
                if (CFEqual(uid, CFSTR(kDeviceUID))) probe->native_device = devices[i];
                CFRelease(uid);
            }
        }
    }
    if (!probe->native_device) probe->native_device = findRegisteredEndpoint(get, system);
    property.mSelector = 'dOut';
    size = sizeof(probe->default_output);
    probe->output_status = get(system, &property, 0, NULL, &size, &probe->default_output);
    property.mSelector = 'dIn ';
    size = sizeof(probe->default_input);
    probe->input_status = get(system, &property, 0, NULL, &size, &probe->default_input);
    typedef OSStatus (*IsSettable)(AudioObjectID, const AudioObjectPropertyAddress *, Boolean *);
    IsSettable isSettable = (IsSettable)dlsym(RTLD_DEFAULT, "AudioObjectIsPropertySettable");
    if (isSettable) {
        Boolean allowed = false;
        const OSStatus inputResult = isSettable(system, &property, &allowed);
        trace(kPlugIn, &property, 32 | (allowed ? 1 : 0), inputResult);
        property.mSelector = 'dOut';
        allowed = false;
        const OSStatus outputResult = isSettable(system, &property, &allowed);
        trace(kPlugIn, &property, 32 | (allowed ? 1 : 0), outputResult);
    }
    __atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void *watchService(void *unused) {
    (void)unused;
    for (unsigned i = 0; i < 1800; ++i) {
        pthread_mutex_lock(&gLock);
        const int wasPublished = atomic_load_explicit(&gPublished, memory_order_acquire);
        const int ready = publishReadyDevice();
        pthread_mutex_unlock(&gLock);
        if (ready && !wasPublished) {
            const AudioObjectPropertyAddress published = {'late', kAudioObjectPropertyScopeGlobal, 0};
            trace(kPlugIn, &published, 16, 0);
            const AudioObjectPropertyAddress changed[2] = {
                {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
            gHost->PropertiesChanged(gHost, kPlugIn, 2, changed);
            os_log_error(OS_LOG_DEFAULT, "ShengAudio: native duplex ready, publishing xigua device");
        }
        if (ready) {
            pthread_t diagnostic;
            if (!pthread_create(&diagnostic, NULL, probeHostRoutes, NULL)) pthread_detach(diagnostic);
            return NULL;
        }
        usleep(100000);
    }
    os_log_error(OS_LOG_DEFAULT, "ShengAudio: native output never became ready; no device published");
    return NULL;
}
static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    if (!host) return kAudioHardwareIllegalOperationError;
    gHost = host;
    pthread_mutex_lock(&gLock);
    const int ready = publishReadyDevice();
    pthread_mutex_unlock(&gLock);
    if (ready) {
        const AudioObjectPropertyAddress published = {'sync', kAudioObjectPropertyScopeGlobal, 0};
        trace(kPlugIn, &published, 16, 0);
    }
    if (!atomic_exchange(&gWatcherStarted, 1)) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, watchService, NULL)) {
            atomic_store(&gWatcherStarted, 0); return kAudioHardwareNotRunningError;
        }
        pthread_detach(thread);
    }
    return 0;
}
static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *o) {(void)d; (void)desc; (void)c; (void)o; return kAudioHardwareUnsupportedOperationError;}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {(void)d; (void)o; return kAudioHardwareUnsupportedOperationError;}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {(void)d; (void)o; (void)c; return 0;}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {(void)d; (void)o; (void)c; return 0;}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {(void)d; (void)o; (void)a; (void)i; return 0;}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {(void)d; (void)o; (void)a; (void)i; return 0;}

// ---- Properties ------------------------------------------------------------------------------------------------------------------
static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a);
static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size);
static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static void trace(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 kind, OSStatus r) {
    if (!gControl) return;
    ShengAudioTrace *tr = (ShengAudioTrace *)((uint8_t *)gControl + SHENG_AUDIO_TRACE_OFFSET);
    const UInt32 info = (UInt32)o << 24 | (a->mScope >> 24) << 16 | kind | (r ? 2u : 0u);
    const UInt32 n = tr->count < SHENG_AUDIO_TRACE_SLOTS ? tr->count : SHENG_AUDIO_TRACE_SLOTS;
    for (UInt32 i = 0; i < n; ++i) if (tr->entry[i][0] == a->mSelector && tr->entry[i][1] == info) return;
    if (n < SHENG_AUDIO_TRACE_SLOTS) {tr->entry[n][0] = a->mSelector; tr->entry[n][1] = info; tr->count = n + 1;}
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)d; (void)pid;
    *out = (isVolume(o) && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                            a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
        (streamEndpoint(o) && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
                               a->mSelector == kAudioStreamPropertyPhysicalFormat ||
                               a->mSelector == kAudioStreamPropertyIsActive)) ||
        (endpoint(o) && a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

// The output volume spans kMinDb..0 dB on a squared curve over the scalar (loud in the middle, fine steps near the bottom); scalar 0
// mutes. The audio server maps its user volume onto this range: a -96 dB floor made a third of full volume -56 dB (i532), a linear
// -40 dB range still -26 dB (i533, quiet); now it is -16 dB.
static const Float32 kMinDb = -36.0f;
static Float32 toDb(Float32 scalar) {const Float32 r = 1.0f - (scalar < 0 ? 0 : scalar > 1 ? 1 : scalar); return kMinDb * r * r;}
static Float32 toScalar(Float32 db) {return db <= kMinDb ? 0.0f : db >= 0 ? 1.0f : 1.0f - sqrtf(db / kMinDb);}
static Float32 gain(Float32 value) {return value <= 0.0f ? 0.0f : powf(10.0f, toDb(value) / 20.0f);}

static OSStatus setProperty(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 size, const void *data) {
    if (isVolume(o) && data && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = toScalar(v);
        else if (a->mSelector != kAudioLevelControlPropertyScalarValue) return kAudioHardwareUnknownPropertyError;
        const Float32 scalar = v < 0 ? 0 : v > 1 ? 1 : v;
        atomic_store_explicit(&gVolume[o == kReceiverVolume], scalar, memory_order_relaxed);
        if (gControl) {
            ShengAudioDiag *diag = (ShengAudioDiag *)((uint8_t *)gControl + SHENG_AUDIO_DIAG_OFFSET);
            diag->volume_milli = (UInt32)(scalar * 1000.0f);
            diag->volume_sets += 1;
        }
        AudioObjectPropertyAddress changed[2] = {{kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                                                 {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
        if (gHost) gHost->PropertiesChanged(gHost, o, 2, changed);
        return 0;
    }
    const struct Endpoint *stream = streamEndpoint(o);
    if (stream && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = data;
        return data && size >= sizeof *f && f->mSampleRate == kRate && f->mChannelsPerFrame == stream->channels ?
            0 : kAudioDeviceUnsupportedFormatError;
    }
    if (endpoint(o) && a->mSelector == kAudioDevicePropertyNominalSampleRate)
        return data && size >= sizeof(Float64) && *(const Float64 *)data == kRate ? 0 : kAudioDeviceUnsupportedFormatError;
    if (stream && a->mSelector == kAudioStreamPropertyIsActive)
        return size >= sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UInt32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    const OSStatus r = setProperty(o, a, size, data);
    trace(o, a, 1, r);
    return r;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a) {
    UInt32 size = 0;
    return GetPropertyDataSize(d, o, pid, a, 0, NULL, &size) == 0;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size) {
    UInt8 scratch[1024];
    UInt32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof scratch, &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static UInt32 objects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UInt32 count = 0;
    if (o == kPlugIn) {
        if (atomic_load_explicit(&gPublished, memory_order_acquire)) {
            for (unsigned i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); ++i)
                list[count++] = endpoints[i].device;
        }
        return count;
    }
    const struct Endpoint *device = endpoint(o);
    if (!device || (device->input && scope == kAudioObjectPropertyScopeOutput) ||
        (!device->input && scope == kAudioObjectPropertyScopeInput)) return 0;
    list[count++] = device->stream;
    if (device->volume != kAudioObjectUnknown) list[count++] = device->volume;
    return count;
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 inDataSize,
                             UInt32 *outDataSize, void *outData) {
    const AudioObjectPropertySelector s = a->mSelector;
    if (o != kPlugIn && !atomic_load_explicit(&gPublished, memory_order_acquire)) return kAudioHardwareBadObjectError;
    if ((o == kInStream || o == kMic) && !inputReady()) return kAudioHardwareBadObjectError;
    // Lists every object answers, empty here: custom properties ('cust'), and on the plug-in its boxes and clock devices. The audio
    // server's device manager reads them for each new device and drops a device whose answer is an unknown-property error (i525).
    const struct Endpoint *described = endpoint(o);
    if (described && s == kAudioObjectPropertyCustomPropertyInfoList) {
        const AudioServerPlugInCustomPropertyInfo property = {'ptyp', 'raww', 0};
        if (inDataSize < sizeof(property)) return kAudioHardwareBadPropertySizeError;
        memcpy(outData, &property, sizeof(property));
        *outDataSize = sizeof(property);
        return 0;
    }
    if (o <= kReceiverVolume && (s == kAudioObjectPropertyCustomPropertyInfoList || ((s == kAudioPlugInPropertyBoxList ||
        s == kAudioPlugInPropertyClockDeviceList) && o == kPlugIn) || (s == 'taps' && streamEndpoint(o)))) {
        *outDataSize = 0;
        return 0;
    }
    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID list[3];
            const UInt32 count = objects(kPlugIn, kAudioObjectPropertyScopeGlobal, list);
            const UInt32 size = count * sizeof(list[0]);
            if (size > inDataSize) return kAudioHardwareBadPropertySizeError;
            if (size) memcpy(outData, list, size);
            *outDataSize = size;
            return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = q && qs >= sizeof(CFStringRef) ? *(const CFStringRef *)q : NULL;
            AudioObjectID found = kAudioObjectUnknown;
            if (uid) {
                for (unsigned i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); ++i)
                    if (CFEqual(uid, endpoints[i].uid())) found = endpoints[i].device;
            }
            REPLY(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: REPLY_STR("");
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kDevice:
    case kReceiver:
    case kMic: {
        const struct Endpoint *device = endpoint(o);
        const bool wrongScope = (device->input && a->mScope == kAudioObjectPropertyScopeOutput) ||
            (!device->input && a->mScope == kAudioObjectPropertyScopeInput);
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY(CFStringRef, device->uid());
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case 'ptyp': REPLY(UInt32, device->portType);
        case kAudioDevicePropertyDeviceUID: REPLY(CFStringRef, device->uid());
        case kAudioDevicePropertyModelUID: REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR("xigua Audio");
        case kAudioObjectPropertySerialNumber: REPLY_STR("0001");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify: REPLY(UInt32, 0);
        // Private device properties the audio server reads for each new device (i526: 'accs' and 'auto' were its last unanswered ones).
        case 'accs': REPLY(UInt32, 0);
        case 'auto': REPLY(UInt32, 0);
        case 'siso': REPLY(UInt32, 0); /* No isolated I/O implementation. */
        case 'drte': REPLY(UInt32, 0); /* The integrated audio ports have no display route. */
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        // VirtualAudio 24A446 recognizes the Speaker UID in its built-in
        // device factory. The on-board output is advertised with that identity.
        case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, o);
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, atomic_load_explicit(&gPublished, memory_order_acquire) && gControl && (gControl->state & ShengAudioOutputReady));
        case kAudioDevicePropertyDeviceIsRunning:
            REPLY(UInt32, (atomic_load_explicit(&gIoActive, memory_order_acquire) & device->ioBit) != 0);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: REPLY(UInt32, !wrongScope);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, !wrongScope && o == kDevice);
        case kAudioDevicePropertyLatency: REPLY(UInt32, latencyFrames());
        // The service takes a period lead_frames before it plays (its own queue and the DSP's); the service measures and publishes it, so
        // the audio server writes each frame at least that early.
        case kAudioDevicePropertySafetyOffset: REPLY(UInt32, latencyFrames() + 2 * SHENG_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        // Raw: the zero time stamps are exact (one host clock), so smoothing only delays the audio server's view of them.
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1; ((UInt32 *)outData)[1] = device->channels;
            *outDataSize = 2 * sizeof(UInt32); return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 channels = device->channels;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = channels;
            l->mChannelDescriptions[0].mChannelLabel = channels == 1 ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (channels == 2) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes; return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[4];
            UInt32 n = objects(o, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const bool control = list[i] == device->volume;
                if (s == kAudioDevicePropertyStreams && control) continue;
                if (s == kAudioObjectPropertyControlList && !control) continue;
                if ((out + 1) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID); return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case kOutStream:
    case kReceiverStream:
    case kInStream: {
        const struct Endpoint *device = streamEndpoint(o);
        const UInt32 channels = device->channels;
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, device->device);
        case kAudioObjectPropertyName: REPLY(CFStringRef, device->uid());
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive: REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection: REPLY(UInt32, device->input);
        case kAudioStreamPropertyTerminalType: REPLY(UInt32, device->terminalType);
        case kAudioStreamPropertyStartingChannel: REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency: REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, format(channels));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = {format(channels), {kRate, kRate}};
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case kVolume:
    case kReceiverVolume:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, o == kVolume ? kDevice : kReceiver);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: REPLY(Float32, volume(o));
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(volume(o)));
        case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){kMinDb, 0.0}));
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

// Every property the audio server asks for and the plug-in does not answer is logged once (object, selector, scope), so a client that
// drops the device after an unknown-property error names what it wanted.
static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d;
    const OSStatus r = propertyData(o, a, qs, q, inDataSize, outDataSize, outData);
    trace(o, a, 0, r);
    if (r == kAudioHardwareUnknownPropertyError) {
        static UInt64 seen[128];
        static atomic_uint count;
        const UInt64 key = (UInt64)o << 56 ^ (UInt64)a->mSelector << 24 ^ a->mScope;
        unsigned n = atomic_load(&count);
        for (unsigned i = 0; i < n && i < 128; ++i) if (seen[i] == key) return r;
        n = atomic_fetch_add(&count, 1);
        if (n < 128) seen[n] = key;
        const UInt32 v = a->mSelector, sc = a->mScope;
        if (gControl && n < SHENG_AUDIO_DIAG_SLOTS) {
            ShengAudioDiag *diag = (ShengAudioDiag *)((uint8_t *)gControl + SHENG_AUDIO_DIAG_OFFSET);
            diag->selector[n] = v;
            diag->where[n] = (UInt32)o << 24 | (sc >> 24);
            diag->count = n + 1;
        }
        os_log_error(OS_LOG_DEFAULT, "ShengAudio: unknown property object %u selector '%c%c%c%c' scope '%c%c%c%c' element %u pid %d", o,
               (char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v, (char)(sc >> 24), (char)(sc >> 16), (char)(sc >> 8), (char)sc,
               a->mElement, pid);
    }
    return r;
}

// ---- The audio server's view of the device ---------------------------------------------------------------------------------------
static kern_return_t selectOutput(const struct Endpoint *device) {
    const UInt32 selector = device->route == ShengAudioRouteReceiver ? ShengAudioSelectReceiver : ShengAudioSelectSpeaker;
    return call(selector);
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    const struct Endpoint *device = endpoint(o);
    if (!device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    const unsigned index = (unsigned)(device - endpoints);
    const UInt32 active = atomic_load_explicit(&gIoActive, memory_order_acquire);
    OSStatus result = 0;
    const AudioObjectID previousOutput = atomic_load_explicit(&gPlaybackDevice, memory_order_acquire);
    if (!gIoUsers[index] || (!device->input && previousOutput == kAudioObjectUnknown)) {
        if (connectService() || !gControl || (device->input && !inputReady())) {
            result = kAudioHardwareNotRunningError;
        } else if (device->input) {
            __atomic_store_n(&gControl->input_activity_host, 0, __ATOMIC_RELEASE);
            if (call(ShengAudioStartInput) != KERN_SUCCESS) result = kAudioHardwareNotRunningError;
        } else if (selectOutput(device) != KERN_SUCCESS) {
            result = kAudioHardwareNotRunningError;
        } else if (call(ShengAudioStartOutput) != KERN_SUCCESS) {
            const struct Endpoint *previous = endpoint(previousOutput);
            if (previous) selectOutput(previous);
            result = kAudioHardwareNotRunningError;
        } else {
            __atomic_store_n(&gControl->output_activity_host, 0, __ATOMIC_RELEASE);
            atomic_store_explicit(&gPlaybackDevice, o, memory_order_release);
        }
    }
    if (!result) {
        if (!active) {
            setHostClock();
            const uint64_t host = mach_absolute_time(), anchor = gControl->out_anchor_host;
            const uint64_t origin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
            atomic_store_explicit(&gZeroOrigin, origin, memory_order_release);
            atomic_fetch_add_explicit(&gZeroSeed, 1, memory_order_release);
        }
        ++gIoUsers[index];
        atomic_store_explicit(&gIoActive, active | device->ioBit, memory_order_release);
    }
    pthread_mutex_unlock(&gLock);
    return result;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    const struct Endpoint *device = endpoint(o);
    if (!device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    const unsigned index = (unsigned)(device - endpoints);
    if (gIoUsers[index] && --gIoUsers[index] == 0) {
        atomic_fetch_and_explicit(&gIoActive, ~device->ioBit, memory_order_release);
        if (device->input) {
            call(ShengAudioStopInput);
        } else if (atomic_load_explicit(&gPlaybackDevice, memory_order_acquire) == o) {
            const unsigned other = index ^ 1;
            AudioObjectID fallback = kAudioObjectUnknown;
            if (gIoUsers[other] && selectOutput(&endpoints[other]) == KERN_SUCCESS)
                fallback = endpoints[other].device;
            atomic_store_explicit(&gPlaybackDevice, fallback, memory_order_release);
            if (fallback == kAudioObjectUnknown) call(ShengAudioStopOutput);
        }
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client, Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)o; (void)client;
    if (!gControl) return kAudioHardwareNotRunningError;
    uint32_t seq;
    uint64_t anchor;
    do {seq = gControl->out_seq; anchor = gControl->out_anchor_host;} while ((seq & 1) || seq != gControl->out_seq);
    const uint64_t now = mach_absolute_time();
    const Float64 period = gHostTicksPerFrame * kZeroPeriod;
    const uint64_t firstFrame = atomic_load_explicit(&gZeroOrigin, memory_order_acquire);
    const uint64_t origin = anchor + (uint64_t)((Float64)firstFrame * gHostTicksPerFrame);
    const uint64_t wraps = now > origin ? (uint64_t)((Float64)(now - origin) / period) : 0;
    *sampleTime = (Float64)(firstFrame + wraps * kZeroPeriod);
    *hostTime = origin + (uint64_t)((Float64)wraps * period);
    *seed = 1 + seq / 2 + atomic_load_explicit(&gZeroSeed, memory_order_acquire);
    return 0;
}
static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client, UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)client;
    const struct Endpoint *device = endpoint(o);
    if (!device) return kAudioHardwareBadObjectError;
    *will = device->input ? op == kAudioServerPlugInIOOperationReadInput : op == kAudioServerPlugInIOOperationWriteMix;
    *inPlace = true;
    return 0;
}
static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info; return 0;
}
// Records how the audio server schedules its IO thread (i545: 98 gaps of more than 160 ms between IO cycles).
static void noteThread(ShengAudioDiag *diag) {
    const thread_act_t self = mach_thread_self();
    thread_extended_info_data_t info;
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(self, THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
        diag->io_pri = info.pth_curpri;
        diag->io_base = info.pth_priority;
        diag->io_policy = info.pth_policy;
        if (!diag->io_pri_min || info.pth_curpri < diag->io_pri_min) diag->io_pri_min = info.pth_curpri;
    }
    thread_time_constraint_policy_data_t tc;
    count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t def = false;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc, &count, &def) == KERN_SUCCESS) {
        diag->io_tc = def ? 0 : 1;
        diag->io_period = tc.period;
        diag->io_computation = tc.computation;
        diag->io_constraint = tc.constraint;
    } else diag->io_tc = -1;
    mach_port_deallocate(mach_task_self(), self);
}
static inline int16_t toS16(Float32 v) {if (!isfinite(v)) return 0; v *= 32767.0f; return (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);}
static void publishSpeakerReference(UInt64, int16_t, int16_t);
static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary) {
    (void)d; (void)client; (void)secondary;
    const struct Endpoint *device = endpoint(o);
    if (!device || device->stream != stream || !main || !frames || frames > SHENG_AUDIO_RING_FRAMES) return 0;
    if (!gControl || !info || !(atomic_load_explicit(&gIoActive, memory_order_acquire) & device->ioBit)) {
        if (device->input && op == kAudioServerPlugInIOOperationReadInput)
            memset(main, 0, frames * sizeof(Float32));
        return 0;
    }
    // The play position now, on the timeline GetZeroTimeStamp gives the audio server.
    const uint64_t host = mach_absolute_time(), anchor = gControl->out_anchor_host;
    const int64_t nowFrames = host > anchor ? (int64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
    ShengAudioDiag *diag = (ShengAudioDiag *)((uint8_t *)gControl + SHENG_AUDIO_DIAG_OFFSET);
    if (op == kAudioServerPlugInIOOperationWriteMix && !device->input) {
        if (atomic_load_explicit(&gPlaybackDevice, memory_order_acquire) != o ||
            __atomic_load_n(&gControl->out_route, __ATOMIC_ACQUIRE) != device->route) return 0;
        const Float64 outputTime = info->mOutputTime.mSampleTime;
        const Float64 currentTime = info->mCurrentTime.mSampleTime;
        const Float64 low = nowFrames > SHENG_AUDIO_RING_FRAMES ? nowFrames - SHENG_AUDIO_RING_FRAMES : 0;
        const Float64 high = (Float64)nowFrames + SHENG_AUDIO_RING_FRAMES;
        __atomic_store_n(&gControl->output_activity_host, host, __ATOMIC_RELEASE);
        if (!(outputTime >= low && outputTime <= high)) return 0;
        const int32_t ahead = (int32_t)((int64_t)outputTime - nowFrames);
        const int32_t skew = currentTime >= low && currentTime <= high ?
            (int32_t)((int64_t)currentTime - nowFrames) : 0;
        if (!diag->writes || skew < diag->skew_min) diag->skew_min = skew;
        if (!diag->writes || skew > diag->skew_max) diag->skew_max = skew;
        if (!diag->writes || ahead < diag->ahead_min) diag->ahead_min = ahead;
        if (!diag->writes || ahead > diag->ahead_max) diag->ahead_max = ahead;
        diag->io_frames = frames;
        if (diag->writes % 256 == 0) noteThread(diag);
        diag->writes += 1;
        const Float32 *src = main;
        uint64_t t = (uint64_t)outputTime;
        const Float32 g = gain(volume(device->volume));
        Float32 peak = 0;
        for (UInt32 i = 0; i < device->channels * frames; ++i) {const Float32 v = fabsf(src[i]); if (v > peak) peak = v;}
        const UInt32 p = (UInt32)(fminf(peak, 1.0f) * 32767.0f);
        uint32_t previous = __atomic_load_n(&diag->mix_peak, __ATOMIC_RELAXED);
        while (p > previous && !__atomic_compare_exchange_n(
            &diag->mix_peak, &previous, p, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        // The audio server runs more than one IO context on the device (i539: 65291 writes of 1024 frames in a 600 s run, 2.3 times the
        // frames that played), each with its own mix. Each is added to what the ring holds, so a context writing silence does not replace
        // another one's sound; the service clears every period it takes.
        if (diag->last_host) {
            const Float64 ms = (Float64)(host - diag->last_host) / gHostTicksPerFrame / (kRate / 1000.0);
            diag->interval[ms < 15 ? 0 : ms < 25 ? 1 : ms < 40 ? 2 : ms < 80 ? 3 : ms < 160 ? 4 : 5] += 1;
            if (ms < 160 && t > diag->last_end) {diag->gaps += 1; diag->gap_frames += (uint32_t)(t - diag->last_end);}
        }
        diag->last_host = host;
        diag->last_end = t + frames;
        __atomic_add_fetch(&diag->frames_total, frames, __ATOMIC_RELAXED);
        const uint64_t written = gControl->out_written;
        if (t < written) {
            diag->overlaps += 1;
            if (written - t > diag->overlap_max) diag->overlap_max = (uint32_t)(written - t);
        }
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            int16_t *dst = gOut + 2 * (t % SHENG_AUDIO_RING_FRAMES);
            const UInt32 base = device->channels * i;
            dst[0] = toS16(dst[0] / 32767.0f + src[base] * g);
            dst[1] = toS16(dst[1] / 32767.0f + src[base + device->channels - 1] * g);
            if (o == kDevice) publishSpeakerReference(t, dst[0], dst[1]);
        }
        if (t > gControl->out_written) gControl->out_written = t;
        gControl->out_written_host = host;
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream) {
        // Frames the service has not captured yet read as silence, not as what the ring held one turn earlier; such reads are counted.
        Float32 *dst = main;
        const Float64 sampleTime = info->mInputTime.mSampleTime;
        const Float64 low = nowFrames > SHENG_AUDIO_RING_FRAMES ? nowFrames - SHENG_AUDIO_RING_FRAMES : 0;
        __atomic_store_n(&gControl->input_activity_host, host, __ATOMIC_RELEASE);
        if (!(sampleTime >= low && sampleTime <= (Float64)nowFrames + SHENG_AUDIO_RING_FRAMES)) {
            memset(dst, 0, frames * sizeof(*dst));
            return 0;
        }
        if (!(__atomic_load_n(&gControl->state, __ATOMIC_ACQUIRE) & ShengAudioInputRunning)) {
            memset(dst, 0, frames * sizeof(*dst));
            return 0;
        }
        const int32_t behind = (int32_t)(nowFrames - (int64_t)sampleTime);
        if (!diag->behind_max || behind < diag->behind_min) diag->behind_min = behind;
        if (behind > diag->behind_max) diag->behind_max = behind;
        const uint64_t start = (uint64_t)sampleTime;
        const uint64_t generation = __atomic_load_n(&gControl->in_valid_start, __ATOMIC_ACQUIRE);
        const uint64_t written = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);
        const uint64_t oldest = written > SHENG_AUDIO_RING_FRAMES ? written - SHENG_AUDIO_RING_FRAMES : 0;
        const uint64_t available = oldest > generation ? oldest : generation;
        UInt32 valid = 0, nonzero = 0;
        for (UInt32 i = 0; i < frames; ++i) {
            const uint64_t frame = start + i;
            int16_t sample = 0;
            if (frame >= available && frame < written) {
                sample = __atomic_load_n(&gIn[frame % SHENG_AUDIO_RING_FRAMES], __ATOMIC_RELAXED);
                ++valid;
                nonzero += sample != 0;
            }
            dst[i] = sample / 32768.0f;
        }
        const uint64_t latest = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);
        if (generation != __atomic_load_n(&gControl->in_valid_start, __ATOMIC_ACQUIRE) ||
            !(__atomic_load_n(&gControl->state, __ATOMIC_ACQUIRE) & ShengAudioInputRunning) ||
            latest < written || (latest > start && latest - start > SHENG_AUDIO_RING_FRAMES)) {
            memset(dst, 0, frames * sizeof(*dst));
            ++diag->in_misses;
            return 0;
        }
        __atomic_add_fetch(&diag->input_frames, valid, __ATOMIC_RELAXED);
        __atomic_add_fetch(&diag->input_nonzero, nonzero, __ATOMIC_RELAXED);
        if (valid != frames) ++diag->in_misses;
    }
    return 0;
}
static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info; return 0;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, AddDeviceClient, RemoveDeviceClient,
    PerformDeviceConfigurationChange, AbortDeviceConfigurationChange, HasProperty, IsPropertySettable, GetPropertyDataSize,
    GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation, DoIOOperation, EndIOOperation};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("hidden"))) void *ShengAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!gHostTicksPerFrame) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = 1e9 / kRate * tb.denom / tb.numer;
    }
    return &gInterfacePtr;
}

#include "XiguaVoiceServerRouteProbe.inc"
#include "XiguaAudioPhysical27.inc"
