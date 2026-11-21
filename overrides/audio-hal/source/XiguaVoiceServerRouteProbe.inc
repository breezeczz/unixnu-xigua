/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaVoiceRouteProbe.h"
_Static_assert(SHENG_AUDIO_ROUTE_PROBE_OFFSET+sizeof(ShengAudioRouteProbe)<=XIGUA_VOICE_ROUTE_PROBE_OFFSET,
               "server voice snapshot after legacy route probe");
_Static_assert(XIGUA_VOICE_ROUTE_PROBE_OFFSET+sizeof(XiguaVoiceRouteProbe)<=SHENG_AUDIO_DIAG_OFFSET,
               "server voice snapshot in unused control-page space");
typedef Boolean (*VoiceServerHasProperty)(AudioObjectID,const AudioObjectPropertyAddress *);
typedef bool (*VoiceServerGestaltBool)(CFStringRef);
static atomic_bool voiceServerProbeStarted;
static void *voiceServerRouteProbe(void *unused)
{
    (void)unused;
    /* Outside initialization callbacks and real-time I/O. The API resolves in
     * the same server process as VirtualAudio, rather than a separate client. */
    for(unsigned n=0;n<40;++n)usleep(500000);
    XiguaVoiceRouteProbe value={0};
    value.version=XIGUA_VOICE_ROUTE_PROBE_VERSION;value.bytes=sizeof(value);value.has_baseband=-1;
    value.list_status=kAudioHardwareUnsupportedOperationError;
    VoiceServerGestaltBool mg=(VoiceServerGestaltBool)dlsym(RTLD_DEFAULT,"MGGetBoolAnswer");
    if(mg){value.mg_api=1;value.has_baseband=mg(CFSTR("HasBaseband"));}
    GetRouteProperty get=(GetRouteProperty)dlsym(RTLD_DEFAULT,"AudioObjectGetPropertyData");
    VoiceServerHasProperty has=(VoiceServerHasProperty)dlsym(RTLD_DEFAULT,"AudioObjectHasProperty");
    if(get&&has){
        const AudioObjectPropertyAddress list={'rdv#',kAudioObjectPropertyScopeGlobal,0};
        AudioObjectID devices[32]={0};UInt32 bytes=sizeof(devices);
        value.list_status=get(1,&list,0,NULL,&bytes,devices);
        if(!value.list_status&&(bytes>sizeof(devices)||bytes%sizeof(devices[0])))
            value.list_status=kAudioHardwareBadPropertySizeError;
        if(!value.list_status){
            value.raw_count=bytes/sizeof(devices[0]);
            const AudioObjectPropertyAddress uidProperty={kAudioDevicePropertyDeviceUID,kAudioObjectPropertyScopeGlobal,0};
            for(unsigned n=0;n<value.raw_count;++n){
                CFStringRef uid=NULL;UInt32 uidbytes=sizeof(uid);
                OSStatus status=get(devices[n],&uidProperty,0,NULL,&uidbytes,&uid);
                if(status||uidbytes!=sizeof(uid)||!uid){++value.uid_failures;continue;}
                if(CFEqual(uid,CFSTR("Codec"))){value.uid_mask|=XiguaVoiceUIDCodec;value.codec_id=devices[n];}
                else if(CFEqual(uid,CFSTR("Baseband Voice"))){value.uid_mask|=XiguaVoiceUIDBaseband;value.baseband_id=devices[n];}
                else if(CFEqual(uid,CFSTR("Speaker")))value.uid_mask|=XiguaVoiceUIDSpeaker;
                else if(CFEqual(uid,CFSTR("Receiver")))value.uid_mask|=XiguaVoiceUIDReceiver;
                else if(CFEqual(uid,CFSTR("HPMic")))value.uid_mask|=XiguaVoiceUIDMic;
                else if(CFEqual(uid,CFSTR("Haptics")))value.uid_mask|=XiguaVoiceUIDHaptics;
                CFRelease(uid);
            }
            if(value.codec_id){
                const AudioObjectPropertyAddress properties[]={
                    {'bb2w',kAudioObjectPropertyScopeGlobal,0},{'bb2w',kAudioObjectPropertyScopeOutput,0},
                    {'w2bb',kAudioObjectPropertyScopeGlobal,0},{'w2bb',kAudioObjectPropertyScopeInput,0}};
                value.codec_bb2w_global=has(value.codec_id,&properties[0]);
                value.codec_bb2w_output=has(value.codec_id,&properties[1]);
                value.codec_w2bb_global=has(value.codec_id,&properties[2]);
                value.codec_w2bb_input=has(value.codec_id,&properties[3]);
            }
            if(value.baseband_id){
                const AudioObjectPropertyAddress source={'csrc',kAudioObjectPropertyScopeGlobal,0};
                const AudioObjectPropertyAddress sources={'csc#',kAudioObjectPropertyScopeGlobal,0};
                value.baseband_clock_source=has(value.baseband_id,&source);
                value.baseband_clock_sources=has(value.baseband_id,&sources);
            }
        }
    }
    pthread_mutex_lock(&gLock);
    if(gControl&&atomic_load_explicit(&gPublished,memory_order_acquire)){
        XiguaVoiceRouteProbe *shared=(XiguaVoiceRouteProbe *)((UInt8 *)gControl+XIGUA_VOICE_ROUTE_PROBE_OFFSET);
        memcpy(shared,&value,sizeof(value));
        __atomic_store_n(&shared->ready,1,__ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&gLock);
    return NULL;
}
static void scheduleVoiceServerRouteProbe(void)
{
    if(atomic_exchange_explicit(&voiceServerProbeStarted,true,memory_order_relaxed))return;
    pthread_t thread;
    if(!pthread_create(&thread,NULL,voiceServerRouteProbe,NULL))pthread_detach(thread);
}
