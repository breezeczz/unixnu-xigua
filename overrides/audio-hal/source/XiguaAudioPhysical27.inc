/* SPDX-License-Identifier: BSD-2-Clause-Patent */
struct PhysicalDeviceHost {
    OSStatus (*propertiesChanged)(struct PhysicalDeviceHost *, AudioObjectID, UInt32,
                                  const AudioObjectPropertyAddress *);
    OSStatus (*devicesCreated)(struct PhysicalDeviceHost *, UInt32, const AudioObjectID *);
    OSStatus (*devicesDestroyed)(struct PhysicalDeviceHost *, UInt32, const AudioObjectID *);
    void (*requestConfigChange)(struct PhysicalDeviceHost *, AudioObjectID, void *);
    void *reference;
    AudioObjectID pluginID;
    UInt32 reserved;
    OSStatus (*objectsChanged)(struct PhysicalDeviceHost *, AudioObjectID, UInt32, const AudioObjectID *,
                               UInt32, const AudioObjectID *);
};
_Static_assert(offsetof(struct PhysicalDeviceHost, reference) == 0x20, "PDP reference ABI");
_Static_assert(offsetof(struct PhysicalDeviceHost, objectsChanged) == 0x30, "PDP publication ABI");

#define EXPORT __attribute__((visibility("default")))
/* Selectors from AudioHardware.h, which also imports the legacy macOS ABI. */
enum {
    kPhysicalSystemObject = 1, kPhysicalHogMode = 'oink', kPhysicalBufferFrameSize = 'fsiz',
    kPhysicalBufferFrameSizeRange = 'fsz#', kPhysicalStreamConfiguration = 'slay',
    kPhysicalDataSource = 'ssrc', kPhysicalDataSources = 'ssc#', kPhysicalDataSourceName = 'lscn',
    kPhysicalSpeakerTap = kReceiverVolume + 1,
    kPhysicalPrimaryMicSource = 'imic', kPhysicalSecondaryMicSource = 'smic',
    kPhysicalMinBufferFrames = 128, kPhysicalMaxBufferFrames = 2048,
};
/* VirtualAudio requests both built-in source IDs together. Both select the
 * same WCD938x ADC1 mono stream on xigua. Keep the requested order for HAL. */
static const UInt32 micSources[] = {kPhysicalPrimaryMicSource, kPhysicalSecondaryMicSource};
static _Atomic(AudioObjectID) physicalIDs[kPhysicalSpeakerTap + 1];
static pthread_mutex_t physicalStateLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t speakerTapLock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(struct PhysicalDeviceHost *) physicalHost;
static atomic_bool physicalPublished;
static bool physicalRunning[3];
static _Atomic(pid_t) physicalHog[3] = {-1, -1, -1};
/* CoreAudio chooses its callback size independently of the 480-frame DSP
 * transfers. The shared PCM ring bridges the two without reconfiguring DMA. */
static _Atomic(UInt32) physicalBufferFrames[3];
static atomic_uint physicalPropertyTraceCount;
static _Atomic(UInt64) micSourceSelection;
_Static_assert(sizeof(micSources) == sizeof(UInt64), "microphone source selection storage");
/* The upper word identifies the frame, the lower words hold stereo PCM. */
static _Atomic(UInt64) speakerReference[SHENG_AUDIO_RING_FRAMES];

static void publishSpeakerReference(UInt64 frame, int16_t left, int16_t right)
{
    const UInt64 word = ((UInt64)(UInt32)(frame + 1) << 32) |
        ((UInt64)(uint16_t)right << 16) | (uint16_t)left;
    atomic_store_explicit(&speakerReference[frame % SHENG_AUDIO_RING_FRAMES], word, memory_order_relaxed);
}

static AudioObjectID localPhysical(AudioObjectID id)
{
    if (!id) return kAudioObjectUnknown;
    for (AudioObjectID object = kPlugIn; object <= kPhysicalSpeakerTap; ++object)
        if (atomic_load(&physicalIDs[object]) == id) return object;
    return kAudioObjectUnknown;
}

typedef OSStatus (*CreatePhysicalObject)(void *, AudioObjectID, AudioClassID, AudioObjectID *);

static OSStatus createPhysicalObject(CreatePhysicalObject create, struct PhysicalDeviceHost *host,
    AudioObjectID owner, AudioClassID type, AudioObjectID object)
{
    AudioObjectID id = kAudioObjectUnknown;
    OSStatus status = create(host->reference, owner, type, &id);
    if (status) return status;
    if (!id) return kAudioHardwareBadObjectError;
    atomic_store(&physicalIDs[object], id);
    return 0;
}

static void clearPhysical(void)
{
    for (AudioObjectID object = kPlugIn; object <= kPhysicalSpeakerTap; ++object)
        atomic_store(&physicalIDs[object], kAudioObjectUnknown);
    pthread_mutex_lock(&gLock);
    atomic_store(&gPublished, 0);
    disconnectService();
    pthread_mutex_unlock(&gLock);
    atomic_store(&physicalPropertyTraceCount, 0);
    atomic_store(&micSourceSelection, 0);
    atomic_store(&physicalHost, NULL);
}

EXPORT OSStatus PhysicalDevicePlugIn_Initialize(struct PhysicalDeviceHost *host)
{
    CreatePhysicalObject create = dlsym(RTLD_DEFAULT, "AudioObjectCreate");
    if (!create || !host || !host->reference || !host->pluginID || !host->devicesCreated ||
        !host->devicesDestroyed || !host->objectsChanged)
        return kAudioHardwareIllegalOperationError;
    struct PhysicalDeviceHost *empty = NULL;
    if (!atomic_compare_exchange_strong(&physicalHost, &empty, host))
        return kAudioHardwareIllegalOperationError;

    /* The kernel publishes both rings during early recovery. CoreAudio's
     * object creation and publication can synchronously enter its command gate. */
    pthread_mutex_lock(&gLock);
    const bool ready = publishReadyDevice();
    pthread_mutex_unlock(&gLock);
    OSStatus status = ready ? 0 : kAudioHardwareNotRunningError;
    UInt64 initialSources = 0;
    memcpy(&initialSources, micSources, sizeof(micSources[0]));
    atomic_store(&micSourceSelection, initialSources);
    AudioObjectID devices[sizeof(endpoints)/sizeof(endpoints[0])];
    UInt32 created = 0;
    atomic_store(&physicalIDs[kPlugIn], host->pluginID);
    for (unsigned i = 0; !status && i < sizeof(endpoints)/sizeof(endpoints[0]); ++i) {
        const struct Endpoint *ep = &endpoints[i];
        atomic_store(&physicalBufferFrames[i], SHENG_AUDIO_PERIOD_FRAMES);
        status = createPhysicalObject(create, host, kPhysicalSystemObject, 'rdev', ep->device);
        if (status) break;
        const AudioObjectID device = atomic_load(&physicalIDs[ep->device]);
        devices[created++] = device;
        status = createPhysicalObject(create, host, device, kAudioStreamClassID, ep->stream);
        if (!status && ep->volume)
            status = createPhysicalObject(create, host, device, kAudioVolumeControlClassID, ep->volume);
    }
    if (!status) {
        atomic_store(&physicalPublished, true);
        status = host->devicesCreated(host, created, devices);
        const AudioObjectPropertyAddress registration = {'pReg', kAudioObjectPropertyScopeGlobal, 0};
        trace(kPlugIn, &registration, 16, status);
        if (!status) { scheduleVoiceServerRouteProbe(); return 0; }
        atomic_store(&physicalPublished, false);
    }
    for (UInt32 i = 0; i < created; ++i) {
        const struct Endpoint *ep = &endpoints[i];
        AudioObjectID children[2];
        UInt32 count = 0;
        const AudioObjectID candidates[] = {ep->stream, ep->volume};
        for (unsigned j = 0; j < sizeof(candidates)/sizeof(candidates[0]); ++j) {
            const AudioObjectID child = atomic_load(&physicalIDs[candidates[j]]);
            if (child) children[count++] = child;
        }
        if (count) host->objectsChanged(host, devices[i], 0, NULL, count, children);
    }
    if (created) host->devicesDestroyed(host, created, devices);
    clearPhysical();
    return status;
}

static OSStatus setPhysicalRunning(const struct Endpoint *ep, bool running)
{
    const unsigned index = (unsigned)(ep-endpoints);
    pthread_mutex_lock(&physicalStateLock);
    OSStatus status = 0;
    if (running && !atomic_load(&physicalPublished)) {
        status = kAudioHardwareNotRunningError;
    } else if (physicalRunning[index] != running) {
        if (running && ep->device == kDevice)
            for (UInt32 i = 0; i < SHENG_AUDIO_RING_FRAMES; ++i)
                atomic_store_explicit(&speakerReference[i], 0, memory_order_relaxed);
        status = running ? StartIO(NULL, ep->device, 0) : StopIO(NULL, ep->device, 0);
        if (!status) physicalRunning[index] = running;
    }
    pthread_mutex_unlock(&physicalStateLock);
    return status;
}

static OSStatus setSpeakerTap(AudioObjectID device, bool enabled)
{
    pthread_mutex_lock(&speakerTapLock);
    struct PhysicalDeviceHost *host = atomic_load(&physicalHost);
    AudioObjectID stream = atomic_load(&physicalIDs[kPhysicalSpeakerTap]);
    OSStatus status = kAudioHardwareNotRunningError;
    bool requestConfig = false;
    if (!host || (enabled && !atomic_load(&physicalPublished))) goto done;
    status = 0;
    if (enabled && !stream) {
        const CreatePhysicalObject create = dlsym(RTLD_DEFAULT, "AudioObjectCreate");
        status = create ? createPhysicalObject(create, host, device, kAudioStreamClassID, kPhysicalSpeakerTap) :
            kAudioHardwareUnsupportedOperationError;
        if (status) goto done;
        stream = atomic_load(&physicalIDs[kPhysicalSpeakerTap]);
        status = host->objectsChanged(host, device, 1, &stream, 0, NULL);
        if (status) {
            host->objectsChanged(host, device, 0, NULL, 1, &stream);
            atomic_store(&physicalIDs[kPhysicalSpeakerTap], kAudioObjectUnknown);
        } else {
            requestConfig = true;
        }
    } else if (!enabled && stream) {
        atomic_store(&physicalIDs[kPhysicalSpeakerTap], kAudioObjectUnknown);
        status = host->objectsChanged(host, device, 0, NULL, 1, &stream);
        if (status) atomic_store(&physicalIDs[kPhysicalSpeakerTap], stream);
        else requestConfig = true;
    }
    if (!status && host->propertiesChanged && atomic_load(&physicalPublished)) {
        const AudioObjectPropertyAddress changes[] = {
            {'tapd', kAudioObjectPropertyScopeOutput, 0},
            {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, 0},
        };
        host->propertiesChanged(host, device, sizeof(changes)/sizeof(changes[0]), changes);
    }
done:
    pthread_mutex_unlock(&speakerTapLock);
    if (!status && requestConfig && host && host->requestConfigChange && atomic_load(&physicalPublished))
        host->requestConfigChange(host, device, (void *)(uintptr_t)(enabled ? 1 : 2));
    return status;
}

EXPORT OSStatus PhysicalDevicePlugIn_Teardown(void *unused)
{
    (void)unused;
    if (!atomic_exchange(&physicalPublished, false)) return 0;
    struct PhysicalDeviceHost *host = atomic_load(&physicalHost);
    setSpeakerTap(atomic_load(&physicalIDs[kDevice]), false);
    AudioObjectID devices[sizeof(endpoints)/sizeof(endpoints[0])];
    for (unsigned i = 0; i < sizeof(endpoints)/sizeof(endpoints[0]); ++i) {
        const struct Endpoint *ep = &endpoints[i];
        setPhysicalRunning(ep, false);
        atomic_store(&physicalHog[i], -1);
        devices[i] = atomic_load(&physicalIDs[ep->device]);
    }
    const OSStatus status = host->devicesDestroyed(host, sizeof(devices)/sizeof(devices[0]), devices);
    clearPhysical();
    return status;
}

static OSStatus physicalProperty(AudioObjectID id, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    AudioObjectID object = localPhysical(id);
    if (!object && !id && a->mSelector == kAudioDevicePropertyClockDomain &&
        a->mScope == kAudioObjectPropertyScopeGlobal && !a->mElement &&
        atomic_load(&physicalPublished)) object = kDevice;
    if (!object) return kAudioHardwareBadObjectError;
    AudioObjectPropertyAddress property = *a;
    if (object == kPlugIn && !atomic_load(&physicalPublished) &&
        property.mSelector == kAudioPlugInPropertyDeviceList) {
        *outDataSize = 0;
        return 0;
    }
    if (object == kPlugIn && property.mSelector == kAudioPlugInPropertyBundleID)
        REPLY_STR(kPlugInBundleID);
    if (property.mSelector == 'taps' && (object == kPhysicalSpeakerTap || streamEndpoint(object)))
        REPLY(UInt32, object == kPhysicalSpeakerTap);
    if (object == kPhysicalSpeakerTap) {
        switch (property.mSelector) {
        case kAudioObjectPropertyName: REPLY_STR("tapstream");
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, atomic_load(&physicalIDs[kDevice]));
        case kAudioStreamPropertyDirection: REPLY(UInt32, 1);
        case kAudioStreamPropertyTerminalType: REPLY(UInt32, kAudioStreamTerminalTypeUnknown);
        }
        if (property.mSelector == 'pfta')
            property.mSelector = kAudioStreamPropertyAvailablePhysicalFormats;
        return propertyData(kOutStream, &property, qs, q, inDataSize, outDataSize, outData);
    }
    const struct Endpoint *ep = endpoint(object);
    if (property.mSelector == kAudioObjectPropertyOwnedObjects && (object == kPlugIn || ep)) {
        if (qs % sizeof(AudioClassID) || (qs && !q)) return kAudioHardwareBadPropertySizeError;
        const AudioClassID *classes = q;
        AudioObjectID list[3];
        UInt32 count = 0;
        for (unsigned i = 0; i < sizeof(endpoints)/sizeof(endpoints[0]); ++i) {
            const struct Endpoint *child = &endpoints[i];
            if (object == kPlugIn) {
                if (atomic_load(&physicalPublished)) list[count++] = child->device;
            }
            else if (ep == child) {
                if (property.mScope != (ep->input ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput)) {
                    list[count++] = child->stream;
                    if (child->volume) list[count++] = child->volume;
                }
                if (object == kDevice && property.mScope != kAudioObjectPropertyScopeOutput &&
                    atomic_load(&physicalIDs[kPhysicalSpeakerTap]))
                    list[count++] = kPhysicalSpeakerTap;
            }
        }
        UInt32 written = 0;
        AudioObjectID *ids = outData;
        for (UInt32 i = 0; i < count; ++i) {
            const AudioClassID type = object == kPlugIn ? kAudioDeviceClassID :
                (streamEndpoint(list[i]) || list[i] == kPhysicalSpeakerTap ?
                 kAudioStreamClassID : kAudioVolumeControlClassID);
            bool matches = qs == 0;
            for (UInt32 j = 0; !matches && j < qs / sizeof(*classes); ++j)
                matches = classes[j] == kAudioObjectClassID || classes[j] == type ||
                    (type == kAudioVolumeControlClassID &&
                     (classes[j] == kAudioControlClassID || classes[j] == kAudioLevelControlClassID));
            if (matches) {
                if ((written + 1) * sizeof(*ids) > inDataSize) return kAudioHardwareBadPropertySizeError;
                ids[written++] = atomic_load(&physicalIDs[list[i]]);
            }
        }
        *outDataSize = written * sizeof(*ids);
        return 0;
    }
    if (ep) {
        const unsigned index = (unsigned)(ep-endpoints);
        const AudioObjectID speakerTap = object == kDevice && property.mScope == kAudioObjectPropertyScopeInput ?
            atomic_load(&physicalIDs[kPhysicalSpeakerTap]) : kAudioObjectUnknown;
        if (object == kDevice && property.mSelector == 'tapd' &&
            (property.mScope == kAudioObjectPropertyScopeOutput || property.mScope == kAudioObjectPropertyScopeGlobal) &&
            !property.mElement)
            REPLY(UInt32, atomic_load(&physicalIDs[kPhysicalSpeakerTap]) != kAudioObjectUnknown);
        if (object == kMic && property.mScope == kAudioObjectPropertyScopeInput && !property.mElement) {
            switch (property.mSelector) {
            case kPhysicalDataSource: {
                const UInt64 selection = atomic_load(&micSourceSelection);
                UInt32 sources[2];
                memcpy(sources, &selection, sizeof(sources));
                const UInt32 length = sources[1] ? sizeof(sources) : sources[0] ? sizeof(sources[0]) : 0;
                if (inDataSize < length) return kAudioHardwareBadPropertySizeError;
                if (length) memcpy(outData, sources, length);
                *outDataSize = length;
                return 0;
            }
            case kPhysicalDataSources:
                if (inDataSize < sizeof(micSources)) return kAudioHardwareBadPropertySizeError;
                memcpy(outData, micSources, sizeof(micSources));
                *outDataSize = sizeof(micSources);
                return 0;
            case kPhysicalDataSourceName: {
                if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
                AudioValueTranslation *translation = outData;
                if (!translation->mInputData && !translation->mOutputData) {
                    *outDataSize = sizeof(*translation);
                    return 0;
                }
                UInt32 item;
                if (!translation->mInputData || translation->mInputDataSize != sizeof(item) ||
                    !translation->mOutputData || translation->mOutputDataSize < sizeof(CFStringRef))
                    return kAudioHardwareBadPropertySizeError;
                memcpy(&item, translation->mInputData, sizeof(item));
                if (item != kPhysicalPrimaryMicSource && item != kPhysicalSecondaryMicSource)
                    return kAudioHardwareIllegalOperationError;
                const CFStringRef name = CFSTR("Bottom Microphone");
                memcpy(translation->mOutputData, &name, sizeof(name));
                translation->mOutputDataSize = sizeof(name);
                *outDataSize = sizeof(*translation);
                return 0;
            }
            }
        }
        switch (property.mSelector) {
        case 'goin':
            REPLY(UInt32, (atomic_load(&gIoActive) & ep->ioBit) != 0);
        case kPhysicalHogMode:
            REPLY(pid_t, atomic_load(&physicalHog[index]));
        case kPhysicalBufferFrameSize:
            REPLY(UInt32, atomic_load(&physicalBufferFrames[index]));
        case kPhysicalBufferFrameSizeRange:
            REPLY(AudioValueRange, ((AudioValueRange){kPhysicalMinBufferFrames, kPhysicalMaxBufferFrames}));
        case kPhysicalStreamConfiguration: {
            const bool hasStream = speakerTap || property.mScope ==
                (ep->input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
            const AudioBufferList list = {.mNumberBuffers = hasStream, .mBuffers = {{.mNumberChannels = ep->channels}}};
            const UInt32 length = hasStream ? sizeof(list) : offsetof(AudioBufferList, mBuffers);
            if (inDataSize < length) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, &list, length);
            *outDataSize = length;
            return 0;
        }
        case kAudioDevicePropertyStreams:
            if (speakerTap) REPLY(AudioObjectID, speakerTap);
            if (property.mScope == kAudioObjectPropertyScopeGlobal ||
                property.mScope != (ep->input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput)) {
                *outDataSize = 0;
                return 0;
            }
            break;
        }
    }
    if (streamEndpoint(object) && property.mSelector == 'pfta')
        property.mSelector = kAudioStreamPropertyAvailablePhysicalFormats;
    const OSStatus status = propertyData(object, &property, qs, q, inDataSize, outDataSize, outData);
    if (status) return status;
    switch (property.mSelector) {
    case kAudioObjectPropertyOwner:
    case kAudioPlugInPropertyDeviceList:
    case kAudioPlugInPropertyTranslateUIDToDevice:
    case kAudioDevicePropertyStreams:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioObjectPropertyControlList:
        for (UInt32 n = 0; n < *outDataSize / sizeof(AudioObjectID); ++n) {
            AudioObjectID *ids = outData;
            ids[n] = ids[n] <= kPhysicalSpeakerTap ? atomic_load(&physicalIDs[ids[n]]) : kAudioObjectUnknown;
        }
        break;
    }
    return 0;
}

/* Keep registration and I/O trace slots available after startup property enumeration. */
static void tracePhysicalProperty(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 kind, OSStatus status)
{
    const AudioObjectID local = localPhysical(id);
    if ((!local && id) || atomic_load(&physicalPropertyTraceCount) >= 104 ||
        (!status && a->mSelector != kAudioDevicePropertyStreams && a->mSelector != 'ptyp' &&
         a->mSelector != kAudioDevicePropertyDeviceUID && a->mSelector != kAudioDevicePropertyClockDomain &&
         a->mSelector != kAudioPlugInPropertyBundleID && a->mSelector != kAudioObjectPropertyOwnedObjects &&
         a->mSelector != 'tapd' && a->mSelector != 'taps' &&
         a->mSelector != kPhysicalDataSource && a->mSelector != kPhysicalDataSources &&
         a->mSelector != kPhysicalBufferFrameSize && a->mSelector != kPhysicalBufferFrameSizeRange) ||
        pthread_mutex_trylock(&gLock)) return;
    const ShengAudioTrace *shared = gControl ?
        (const ShengAudioTrace *)((const UInt8 *)gControl + SHENG_AUDIO_TRACE_OFFSET) : NULL;
    if (shared && shared->count < 104) {
        trace(local, a, kind, status);
        atomic_store(&physicalPropertyTraceCount, shared->count);
    }
    pthread_mutex_unlock(&gLock);
}

static OSStatus physicalPropertySize(AudioObjectID id, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 *bytes)
{
    _Alignas(max_align_t) UInt8 scratch[1024] = {0};
    return physicalProperty(id, a, qs, q, sizeof(scratch), bytes, scratch);
}

EXPORT OSStatus PhysicalDevicePlugIn_ObjectGetPropertyDataSize(AudioObjectID id, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 *bytes)
{
    const OSStatus status = physicalPropertySize(id, a, qs, q, bytes);
    tracePhysicalProperty(id, a, 0x24, status);
    return status;
}

EXPORT Boolean PhysicalDevicePlugIn_ObjectHasProperty(AudioObjectID id, const AudioObjectPropertyAddress *a)
{
    UInt32 bytes;
    const OSStatus status = physicalPropertySize(id, a, 0, NULL, &bytes);
    tracePhysicalProperty(id, a, 0x20, status);
    return status == 0;
}

EXPORT OSStatus PhysicalDevicePlugIn_ObjectIsPropertySettable(AudioObjectID id,
    const AudioObjectPropertyAddress *a, Boolean *settable)
{
    const AudioObjectID object = localPhysical(id);
    const bool micSource = object == kMic && a->mSelector == kPhysicalDataSource &&
        a->mScope == kAudioObjectPropertyScopeInput && !a->mElement;
    const bool tap = object == kDevice && a->mSelector == 'tapd' &&
        (a->mScope == kAudioObjectPropertyScopeOutput || a->mScope == kAudioObjectPropertyScopeGlobal) && !a->mElement;
    *settable = (endpoint(object) && (a->mSelector == 'goin' || a->mSelector == kPhysicalHogMode ||
                                     a->mSelector == kPhysicalBufferFrameSize)) ||
        micSource || tap ||
        (isVolume(object) && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                              a->mSelector == kAudioLevelControlPropertyDecibelValue));
    return PhysicalDevicePlugIn_ObjectHasProperty(id, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

EXPORT OSStatus PhysicalDevicePlugIn_ObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 *bytes, void *data)
{
    const OSStatus status = physicalProperty(id, a, qs, q, *bytes, bytes, data);
    tracePhysicalProperty(id, a, 0x28, status);
    return status;
}

EXPORT OSStatus PhysicalDevicePlugIn_ObjectSetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 size, const void *data)
{
    (void)qs; (void)q;
    AudioObjectID object = localPhysical(id);
    const struct Endpoint *ep = endpoint(object);
    OSStatus status = kAudioHardwareUnknownPropertyError;
    if (object == kMic && a->mSelector == kPhysicalDataSource &&
        a->mScope == kAudioObjectPropertyScopeInput && !a->mElement) {
        UInt32 sources[2] = {0};
        status = 0;
        if ((size && !data) || size > sizeof(sources) || size % sizeof(sources[0])) {
            status = kAudioHardwareBadPropertySizeError;
        } else if (size) {
            for (UInt32 i = 0; i < size / sizeof(sources[0]); ++i) {
                memcpy(&sources[i], (const UInt8 *)data + i * sizeof(sources[0]), sizeof(sources[0]));
                if (sources[i] != kPhysicalPrimaryMicSource && sources[i] != kPhysicalSecondaryMicSource)
                    status = kAudioHardwareIllegalOperationError;
            }
            if (sources[0] == sources[1]) status = kAudioHardwareIllegalOperationError;
        }
        if (!status) {
            UInt64 selection;
            memcpy(&selection, sources, sizeof(selection));
            atomic_store(&micSourceSelection, selection);
        }
        tracePhysicalProperty(id, a, size ? 0x2c : 0x34, status);
    } else if (object == kDevice && a->mSelector == 'tapd' &&
               (a->mScope == kAudioObjectPropertyScopeOutput || a->mScope == kAudioObjectPropertyScopeGlobal) &&
               !a->mElement) {
        UInt32 enabled;
        if (!data || size != sizeof(enabled)) return kAudioHardwareBadPropertySizeError;
        memcpy(&enabled, data, sizeof(enabled));
        status = setSpeakerTap(id, enabled != 0);
        tracePhysicalProperty(id, a, 0x2c, status);
        return status;
    } else if (!data) {
        return kAudioHardwareBadPropertySizeError;
    } else if (ep && a->mSelector == kPhysicalBufferFrameSize) {
        UInt32 frames;
        if (size != sizeof(frames)) return kAudioHardwareBadPropertySizeError;
        memcpy(&frames, data, sizeof(frames));
        if (frames < kPhysicalMinBufferFrames || frames > kPhysicalMaxBufferFrames)
            return kAudioHardwareIllegalOperationError;
        if (atomic_exchange(&physicalBufferFrames[ep-endpoints], frames) == frames) return 0;
        status = 0;
        tracePhysicalProperty(id, a, 0x2c, status);
    } else if (ep && a->mSelector == 'goin') {
        UInt32 running;
        if (size != sizeof(running)) return kAudioHardwareBadPropertySizeError;
        memcpy(&running, data, sizeof(running));
        const OSStatus status = setPhysicalRunning(ep, running != 0);
        trace(object, a, running ? 16 : 20, status);
        return status;
    } else if (ep && a->mSelector == kPhysicalHogMode) {
        if (size != sizeof(pid_t)) return kAudioHardwareBadPropertySizeError;
        const pid_t process = getpid();
        _Atomic(pid_t) *hog = &physicalHog[ep-endpoints];
        pid_t owner = atomic_load(hog);
        while (owner == -1 || owner == process) {
            const pid_t next = owner == -1 ? process : -1;
            if (atomic_compare_exchange_weak(hog, &owner, next)) {
                owner = next;
                break;
            }
        }
        memcpy((void *)data, &owner, sizeof(owner));
        status = 0;
    } else if (isVolume(object)) {
        status = setProperty(object, a, size, data);
    }
    struct PhysicalDeviceHost *host = atomic_load(&physicalHost);
    if (!status && host && host->propertiesChanged)
        host->propertiesChanged(host, id, 1, a);
    return status;
}

EXPORT OSStatus PhysicalDevicePlugIn_GetZeroTimeStamp(AudioObjectID id, Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed)
{
    const AudioObjectID object = localPhysical(id);
    if (!endpoint(object)) return kAudioHardwareBadObjectError;
    return GetZeroTimeStamp(NULL, object, 0, sampleTime, hostTime, seed);
}

EXPORT OSStatus PhysicalDevicePlugIn_BeginIOCycle(AudioObjectID id, UInt32 frames,
    const void *input, const void *output, Float64 rate, Float64 scalar)
{
    (void)frames; (void)input; (void)output; (void)rate; (void)scalar;
    return endpoint(localPhysical(id)) ? 0 : kAudioHardwareBadObjectError;
}

EXPORT OSStatus PhysicalDevicePlugIn_EndIOCycle(AudioObjectID id, UInt32 frames,
    const void *input, const void *output, Float64 rate, Float64 scalar)
{
    return PhysicalDevicePlugIn_BeginIOCycle(id, frames, input, output, rate, scalar);
}

static OSStatus physicalCopy(AudioObjectID device, AudioObjectID stream, UInt32 frames, const AudioTimeStamp *time,
    Float32 *samples, bool input)
{
    const struct Endpoint *ep = endpoint(localPhysical(device));
    const AudioObjectID streamObject = localPhysical(stream);
    const bool tap = ep && ep->device == kDevice && input && streamObject == kPhysicalSpeakerTap;
    if (!ep || (!tap && (ep->stream != streamObject || input != ep->input))) return kAudioHardwareBadObjectError;
    if (!samples || !frames || frames > SHENG_AUDIO_RING_FRAMES) return kAudioHardwareIllegalOperationError;
    if (!time || !(time->mFlags & kAudioTimeStampSampleTimeValid) ||
        (tap && !(atomic_load_explicit(&gIoActive, memory_order_acquire) & ep->ioBit)) ||
        (input && ep->device == kMic && !atomic_load(&micSourceSelection)) ||
        !(time->mSampleTime >= 0 && time->mSampleTime < 0x1p53)) {
        if (input) memset(samples, 0, frames * (tap ? 2 : 1) * sizeof(*samples));
        return 0;
    }
    if (tap) {
        const UInt64 first = (UInt64)time->mSampleTime;
        for (UInt32 i = 0; i < frames; ++i) {
            const UInt64 frame = first + i;
            const UInt64 word = atomic_load_explicit(&speakerReference[frame % SHENG_AUDIO_RING_FRAMES],
                                                     memory_order_relaxed);
            const bool valid = word && (UInt32)(word >> 32) == (UInt32)(frame + 1);
            samples[2 * i] = valid ? (int16_t)word / 32768.0f : 0;
            samples[2 * i + 1] = valid ? (int16_t)(word >> 16) / 32768.0f : 0;
        }
        return 0;
    }
    AudioServerPlugInIOCycleInfo cycle = {0};
    cycle.mCurrentTime = *time;
    cycle.mInputTime = *time;
    cycle.mOutputTime = *time;
    return DoIOOperation(NULL, ep->device, ep->stream, 0,
        input ? kAudioServerPlugInIOOperationReadInput : kAudioServerPlugInIOOperationWriteMix,
        frames, &cycle, samples, NULL);
}

EXPORT OSStatus PhysicalDevicePlugIn_WriteToStream(AudioObjectID device, AudioObjectID stream, UInt32 frames,
    const AudioTimeStamp *time, const Float32 *samples, Float64 rate, Float64 scalar)
{
    (void)rate; (void)scalar;
    return physicalCopy(device, stream, frames, time, (Float32 *)samples, false);
}

EXPORT OSStatus PhysicalDevicePlugIn_ReadFromStream(AudioObjectID device, AudioObjectID stream, UInt32 frames,
    const AudioTimeStamp *time, Float32 *samples, Float64 rate, Float64 scalar)
{
    (void)rate; (void)scalar;
    return physicalCopy(device, stream, frames, time, samples, true);
}

EXPORT OSStatus PhysicalDevicePlugIn_AcquireIOBufferForStream(void)
{
    return kAudioHardwareUnsupportedOperationError;
}

EXPORT OSStatus PhysicalDevicePlugIn_ReleaseIOBufferForStream(void)
{
    return 0;
}

EXPORT OSStatus PhysicalDevicePlugIn_PerformDeviceConfigChange(AudioObjectID device, void *request)
{
    (void)request;
    const AudioObjectID object = localPhysical(device);
    const OSStatus status = endpoint(object) ? 0 : kAudioHardwareBadObjectError;
    const AudioObjectPropertyAddress change = {'pCfg', kAudioObjectPropertyScopeGlobal, 0};
    trace(object ? object : kPlugIn, &change, 16, status);
    return status;
}
