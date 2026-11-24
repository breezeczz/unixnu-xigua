/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xigua output bring-up. Uses the pinned upstream GPR/AudioReach encoders,
 * exclusive SMMU planner and NXP register profiles extracted from this phone.
 * Stage4 is a bounded PCM test; it does not publish an iOS device. */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include "ShengAdsp.h"
#include "ShengGpr.h"
#include "XiguaVoiceAmdbLoad.h"
#include "ShengAudioReach.h"
#include "XiguaAudioAmp.h"
#include "XiguaAudioPcmCore.h"
#include "XiguaRuntimePhases27.h"
#include "XiguaAudioReceiverPlan.h"
#include "XiguaMicHardware27.h"
#include "XiguaAudioNxpPlan.h"
#include "XiguaAudioFirmwarePolicy.h"
#include "SmmuTakeover.h"
#ifndef XIGUA_AUDIO_SERVICE
#define XIGUA_AUDIO_SERVICE 0
#endif
#if XIGUA_AUDIO_SERVICE
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "XiguaIOA2Audio.h"
extern "C" void vermeer_debug_append(const char *, int);
extern "C" volatile int32_t native_audio_service[8];
#endif

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *, uint32_t, uint32_t, int, const ShengAdspClient *, void *);
extern "C" int sheng_adsp_send(ShengAdspChannel *, const void *, uint32_t);
extern "C" unsigned fuxi_gpu_access(uintptr_t, uint64_t *, unsigned, unsigned);
extern "C" uint32_t system_inshutdown;
extern "C" int xigua_apps_smmu_audio_begin(void);
extern "C" int xigua_audio_mic_rail(void);
extern "C" int xigua_apps_smmu_audio_finish(bool, bool);
extern "C" volatile uint32_t xigua_audio_adsp_proxy_ready;
#ifndef XIGUA_AUDIO_MAINLINE
#define XIGUA_AUDIO_MAINLINE 0
#endif
extern "C" kern_return_t thread_terminate(thread_t);
extern "C" {
volatile int32_t xigua_audio_pcm_stats[32];
volatile uint64_t xigua_audio_capture_stats[8];
volatile uint32_t xigua_audio_pcm_amps[2][4];
volatile uint64_t xigua_audio_pcm_pa, xigua_audio_pcm_fault;
volatile uint32_t xigua_audio_pcm_render[8]; /* request token, reply token, source, module, status, wait_ms, run_ms, verified_frames */
volatile uint32_t xigua_audio_pcm_eos_wire[19]; /* wire bytes, header bytes, packet bytes, up to16 raw words */
volatile uint32_t xigua_audio_pcm_eos_mode; /* 1 explicit rendered endpoint; 2 pinned legacy notification without endpoint status */
volatile uint16_t xigua_audio_pcm_amp_snapshot[2][2][24];
}
namespace {
constexpr uint32_t kPort = 0x2001, kFrames = 480, kBytes = kFrames * 2 * 4;
constexpr unsigned kSlots = 8, kFlight = 4, kQueue = 32, kMessage = 128;
constexpr uint16_t kStreams[] = {0x1001, 0x1081, 0x1061};
/* 750Hz at 48kHz. -36dB digital amplitude, with ten-ms linear ramps. */
constexpr int16_t sine[64] = {0,3212,6393,9512,12539,15446,18204,20787,23170,25329,27245,28898,30273,31356,32137,32609,
32767,32609,32137,31356,30273,28898,27245,25329,23170,20787,18204,15446,12539,9512,6393,3212,0,-3212,-6393,-9512,
-12539,-15446,-18204,-20787,-23170,-25329,-27245,-28898,-30273,-31356,-32137,-32609,-32767,-32609,-32137,-31356,
-30273,-28898,-27245,-25329,-23170,-20787,-18204,-15446,-12539,-9512,-6393,-3212};
struct Window {IOMemoryMap *map; uintptr_t va; uint64_t pa; uint32_t bytes;};
Window smmu, buffer;
ShengAdspChannel *channel;
IOSimpleLock *queueLock;
struct Message {uint32_t bytes; uint64_t rx_host; uint8_t data[kMessage];} queue[kQueue];
uint32_t head, count, token, handle, up, disconnected, overflow;
XiguaAmdbLoad voiceAmdbLoadResult;
uint32_t voiceAmdbLoadToken, voiceAmdbLoadMid;
bool voiceAmdbLoadPending, voiceAmdbLoadMalformed;
XiguaPcmSlot slots[kSlots];
uint64_t dspAddress;
unsigned sent, returned, inFlight;
bool mmioFault, speakerOpen, streamOpen, graphTouched, playbackFailed;
UfsSmmuPlan plans[3];
uint32_t selectedMode;
uint32_t diagnosticToneDivisor = 64;
uint32_t diagnosticSpeakerDivisor = 64, diagnosticReceiverDivisor = 64;
uint32_t recoveryPhase, workerRunning;
#if XIGUA_AUDIO_SERVICE
#include "XiguaVoiceCallState.h"
XiguaVoiceCallTable voiceCalls;
XiguaVoiceCall pendingVoiceCall;
bool voiceDemandEnabled, voiceHandoffRequested, ordinaryGraphUncertain;
constexpr uint32_t kCaptureOffset = 0x8000, kCaptureBytes = kFrames * sizeof(int16_t);
constexpr unsigned kCaptureSlots = 4;
static_assert(kSlots * kBytes <= kCaptureOffset && kCaptureOffset + kCaptureSlots * kCaptureBytes <= 65536);
struct CaptureSlot {
    uint32_t token, offset, bytes;
    uint64_t address;
    bool complete;
};
CaptureSlot captureSlots[kCaptureSlots];
uint64_t captureAsked, captureRead, capturePosition;
bool inputRunning, inputStopping;
void captureCompletion(const ArAnswer &, uint64_t rxHost = 0);
uint32_t serving, serviceStop;
uint64_t activeOutAnchor, activeInAnchor, outReadFrame, lastWriteDoneHost, prevWriteDoneHost, prevReadDoneHost;
uint32_t activeOutEpoch, activeInEpoch;
unsigned pacedWriteStreak, pacedReadStreak;
uint64_t appOutFramesTotal, appInFramesTotal, appInNonzeroTotal;
constexpr uint32_t kOutReadLagFrames = 2720; // 56.7ms initial lag -> absorbs 1280-frame ZTS slew -> 1440 (30.0ms) steady lag on 4096 (16KB) ring
bool outputRunning, outDmaLatched, outFadeInPending, outFadeOutPending, outIdleSilence, inDmaLatched, inputGraphTouched;
uint64_t lastInputProgress, lastOutputProgress;
uint32_t appOutputPeak[2];
struct AppOutputSlot { uint32_t peak, route; };
AppOutputSlot appOutputSlots[kSlots];
uint64_t framesSinceAt(uint64_t anchor, uint64_t now) {
    if (!anchor || now <= anchor) return 0;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - anchor, &ns);
    return ns / NSEC_PER_SEC * XIGUA_IOA2_RATE +
        (ns % NSEC_PER_SEC) * XIGUA_IOA2_RATE / NSEC_PER_SEC;
}
uint64_t framesSince(uint64_t anchor) {
    return framesSinceAt(anchor, mach_absolute_time());
}

bool acousticSelected()
{
#if XIGUA_AUDIO_FUNCTIONAL_ONLY
    return false;
#else
    DTEntry chosen;
    const void *data = nullptr;
    unsigned size = 0;
    uint32_t enabled = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-audio-acoustic-test", &data, &size) != kSuccess ||
        !data || size != sizeof(enabled)) return false;
    memcpy(&enabled, data, sizeof(enabled));
    return enabled == 1;
#endif
}
#endif

uint64_t ms() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
bool shuttingDown() {return __atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE) != 0;}

#if XIGUA_AUDIO_SERVICE
void pcmTrace(const char *checkpoint, int result = 0)
{
    char line[208];
    const int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: checkpoint %s mode=%u pcm=%d result=%d smmu=%x sent=%u returned=%u fault=%llx\n",
        checkpoint, selectedMode, xigua_audio_pcm_stats[0], result,
        unsigned(xigua_audio_pcm_stats[10]), sent, returned,
        (unsigned long long)xigua_audio_pcm_fault);
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
}
#else
void pcmTrace(const char *, int = 0) {}
#endif

bool progress() {
    if (shuttingDown()) return true;
#if XIGUA_AUDIO_SERVICE
    // The recovery thread has asked us to close. Close acknowledgements
    // still count even if the global watchdog lease has reached its end.
    if (__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE)) return true;
#endif
    const int error = xigua27_runtime_phase_heartbeat(recoveryPhase);
    xigua_audio_pcm_stats[31] = error;
    if (error) playbackFailed = true;
    return !error;
}
bool map(Window &w, uint64_t pa, uint32_t bytes) {
    IODeviceMemory *memory = IODeviceMemory::withRange(pa, bytes);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? w.map->getVirtualAddress() : 0; w.pa = pa; w.bytes = bytes;
    return w.va != 0;
}
bool dmaWord(uint32_t offset, uint64_t &value, bool write) {
    if (mmioFault || (offset & 7) || offset > buffer.bytes - 8 ||
        fuxi_gpu_access(buffer.va + offset, &value, write ? 1 : 0, 1)) {
        if (!mmioFault) xigua_audio_pcm_fault = buffer.pa + offset;
        mmioFault = true; return false;
    }
    return true;
}
uint32_t readSmmu(unsigned offset) {
    uint64_t value = 0;
    if (mmioFault || (offset & 3) || offset > smmu.bytes - 4 ||
        fuxi_gpu_access(smmu.va + offset, &value, 0, 0)) {
        if (!mmioFault) xigua_audio_pcm_fault = smmu.pa + offset;
        mmioFault = true; return 0;
    }
    return (uint32_t)value;
}
void writeSmmu(unsigned offset, uint32_t value) {
    uint64_t word = value;
    if (mmioFault || (offset & 3) || offset > smmu.bytes - 4 ||
        fuxi_gpu_access(smmu.va + offset, &word, 1, 0)) {
        if (!mmioFault) xigua_audio_pcm_fault = smmu.pa + offset;
        mmioFault = true;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
bool lowRange(DTEntry chosen, const char *key, uint64_t (&range)[2]) {
    const void *raw = nullptr;
    unsigned length = 0;
    if (SecureDTGetProperty(chosen, key, &raw, &length) != kSuccess ||
        !raw || length != sizeof(range)) return false;
    memcpy(range, raw, sizeof(range));
    return true;
}
#include "XiguaVoiceRpcMemory.inc"

bool setupMemory() {
    DTEntry chosen;
    uint64_t owned[2] = {}, mpss[2] = {}, gpu[2] = {};
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        !lowRange(chosen, "darwinboot-audio-dma32-buffer", owned) ||
        !lowRange(chosen, "darwinboot-dma32-buffer", mpss) ||
        !lowRange(chosen, "darwinboot-ipa-dma32-buffer", gpu) ||
        !xigua_pcm_mainline_buffers_valid(owned[0], owned[1], mpss[0], mpss[1]) ||
        gpu[1] != 0x4000 || (gpu[0] & 0x3fff) || gpu[0] < 0xbab00000ULL || gpu[0] > 0xc7cbc000ULL ||
        !(owned[0] + owned[1] <= gpu[0] || gpu[0] + gpu[1] <= owned[0]))
        return false;
    if(voiceGraphProbeMode()==9){
        __atomic_store_n(&voiceRpcEnabled,true,__ATOMIC_RELEASE);
        if(!voiceRpcWaitTransport()||!voiceRpcPrepareMemory(chosen,owned,mpss,gpu))return false;
    }
    xigua_audio_pcm_pa = owned[0];
    xigua_audio_pcm_stats[0] = 11;
    pcmTrace("dma-map");
    if (!xigua_pcm_buffer_valid(owned[0], owned[1]) || !map(buffer, owned[0], (uint32_t)owned[1])) return false;
    xigua_audio_pcm_stats[0] = 12;
    pcmTrace("dma-clear");
    /* IOKit maps this low reserved range as device memory. The kernel's
     * general memset may issue DC ZVA, which is not valid for that mapping.
     * Use aligned guarded stores and check both ends of the allocation. */
    for (uint32_t offset = 0; offset < buffer.bytes; offset += 8) {
        uint64_t zero = 0; if (!dmaWord(offset, zero, true)) return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t check = 1;
    if (!dmaWord(0, check, false) || check || !dmaWord(buffer.bytes - 8, check, false) || check) return false;
    xigua_audio_pcm_stats[25] = 1;
    dspAddress = owned[0] | (1ULL << 32);  /* DSP audio stream index 1 */
    xigua_audio_pcm_stats[0] = 13;
    pcmTrace("smmu-map");
    if (!map(smmu, 0x15000000, 0xd0000)) return false;
    xigua_audio_pcm_stats[0] = 14;
    const int admission = xigua_apps_smmu_audio_begin();
    pcmTrace("smmu-lease", admission);
    if (admission) return false;
    struct Lease {
        bool changed = false;
        bool held = true;
        ~Lease() { if (held) xigua_apps_smmu_audio_finish(changed, false); }
        int finish(bool verified) {
            held = false;
            return xigua_apps_smmu_audio_finish(changed, verified);
        }
    } lease;
    const uint32_t ufsSmr = readSmmu(0x800), ufsS2cr = readSmmu(0xc00);
    const uint32_t ufsSctlr = readSmmu(0x80000), ufsCbar = readSmmu(0x1000), ufsCba = readSmmu(0x1800);
    for (unsigned i = 0; i < 3; ++i) {
        plans[i] = planUfsSmmu(kStreams[i], owned[0], owned[1], readSmmu);
        const UfsSmmuPlan &p = plans[i];
        xigua_audio_pcm_stats[16 + i] = (int32_t)p.bank;
        xigua_audio_pcm_stats[19 + i] = (int32_t)p.slot;
        if (mmioFault || p.error || p.bank == 0 || p.slot == 0 || p.reuse) return false;
        pcmTrace("smmu-stream", kStreams[i]);
        lease.changed = true;
        if (configureUfsSmmu(p, kStreams[i], readSmmu, writeSmmu) || mmioFault) return false;
        xigua_audio_pcm_stats[10] |= 1u << i;
    }
    if(voiceRpcEnabled&&!voiceRpcConfigureSmmu(lease.changed))return false;
    /* The native root's stream and bank are neither reused nor changed. */
    const bool ufsUnchanged = readSmmu(0x800) == ufsSmr && readSmmu(0xc00) == ufsS2cr &&
        readSmmu(0x80000) == ufsSctlr && readSmmu(0x1000) == ufsCbar && readSmmu(0x1800) == ufsCba;
    const bool verified = ufsUnchanged && !mmioFault;
    const int released = lease.finish(verified);
    pcmTrace("smmu-verified", released);
    if(voiceRpcEnabled)voiceRpcMemoryReady=verified&&!released&&voiceRpcStreams==7;
    return verified && !released;
}
void state(void *, int ready) {
    if (!ready && __atomic_load_n(&up, __ATOMIC_ACQUIRE)) __atomic_store_n(&disconnected, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&up, ready ? 1u : 0u, __ATOMIC_RELEASE);
}
void receive(void *, const uint8_t *data, uint32_t bytes) {
    const uint64_t rxHost = mach_absolute_time();
    IOSimpleLockLock(queueLock);
    if (bytes > kMessage || count == kQueue) __atomic_store_n(&overflow, 1u, __ATOMIC_RELEASE);
    else {Message &m = queue[(head + count) % kQueue]; m.bytes = bytes; m.rx_host = rxHost; memcpy(m.data, data, bytes); ++count;}
    IOSimpleLockUnlock(queueLock);
}
bool answer(ArAnswer &a, uint32_t timeout, uint64_t *rxHost = nullptr) {
    const uint64_t end = ms() + timeout;
    do {
        Message m = {};
        if (__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE) || __atomic_load_n(&overflow, __ATOMIC_ACQUIRE)) {
            playbackFailed = true; xigua_audio_pcm_stats[7] = 1; return false;
        }
        IOSimpleLockLock(queueLock);
        if (count) {m = queue[head]; head = (head + 1) % kQueue; --count;}
        IOSimpleLockUnlock(queueLock);
        if (m.bytes) {
            GprPacket p = {};
            if (gpr_decode(m.data, m.bytes, &p) != GprOk || p.dst_domain != GPR_DOMAIN_APPS ||
                p.src_domain != GPR_DOMAIN_ADSP ||
                (p.dst_port != kPort && !(selectedMode >= 6 && p.dst_port == AR_PRM_IID &&
                                         p.src_port == AR_PRM_IID))) {
                xigua_audio_pcm_stats[6]++; continue;
            }
            if (voiceAmdbLoadPending) {
                const auto reply=xigua_amdb_load_reply(p,kPort,voiceAmdbLoadToken,voiceAmdbLoadMid,voiceAmdbLoadResult);
                if(reply!=XiguaAmdbLoadUnrelated){
                    voiceAmdbLoadMalformed=reply==XiguaAmdbLoadMalformed;
                    voiceAmdbLoadPending=false;
                    continue;
                }
            }
            if (p.opcode==AR_OP_EOS_RENDERED) {
                xigua_audio_pcm_eos_wire[0]=m.bytes;xigua_audio_pcm_eos_wire[1]=p.header_bytes;xigua_audio_pcm_eos_wire[2]=p.size;
                for (unsigned i=0;i<16;++i) {uint32_t word=0;if (i*4+4<=m.bytes) memcpy(&word,m.data+i*4,4);xigua_audio_pcm_eos_wire[3+i]=word;}
            }
#if XIGUA_AUDIO_SERVICE
            static bool recordedReadLayout;
            if (p.opcode == AR_OP_READ_DONE && !recordedReadLayout) {
                recordedReadLayout = true;
                char line[112];
                const int n = snprintf(line, sizeof(line),
                    "XIGUA27 audio: read layout payload=%u src=%x token=%x\n",
                    p.payload_bytes, p.src_port, p.token);
                if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
            }
#endif
            if (ar_parse(m.data,m.bytes,&a)==ArBad) {xigua_audio_pcm_stats[6]++;continue;}
            xigua_audio_pcm_stats[2]++; xigua_audio_pcm_stats[12] = (int32_t)a.opcode;
            if (rxHost) *rxHost = m.rx_host;
            return true;
        }
        if (!timeout || shuttingDown()) return false;
        /* A bounded poll avoids the upstream callback's check/sleep lost-wake race. */
        IOSleep(1);
    } while (ms() < end);
    return false;
}
bool send(const uint8_t *packet, uint32_t bytes) {
    return bytes && __atomic_load_n(&up, __ATOMIC_ACQUIRE) && !__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE) &&
        sheng_adsp_send(channel, packet, bytes) == 0;
}
void completion(const ArAnswer &a) {
    const int index = xigua_pcm_complete(slots, kSlots, handle, &a);
    if (index < 0) {xigua_audio_pcm_stats[6]++; return;}
    --inFlight; ++returned; xigua_audio_pcm_stats[5] = returned;
#if XIGUA_AUDIO_SERVICE
    const auto &sample = appOutputSlots[index];
    if (!a.status && (sample.route == XIGUA_IOA2_ROUTE_SPEAKER || sample.route == XIGUA_IOA2_ROUTE_RECEIVER)) {
        auto *maximum = &appOutputPeak[sample.route - XIGUA_IOA2_ROUTE_SPEAKER];
        if (sample.peak > __atomic_load_n(maximum, __ATOMIC_RELAXED))
            __atomic_store_n(maximum, sample.peak, __ATOMIC_RELAXED);
    }
    lastOutputProgress = ms();
#endif
    progress();
    if (a.status) {xigua_audio_pcm_stats[1] = (int32_t)a.status; playbackFailed = true;}
}
bool command(const uint8_t *packet, uint32_t bytes) {
    GprPacket request = {};
    if (gpr_decode(packet, bytes, &request) != GprOk || !send(packet, bytes)) return false;
    xigua_audio_pcm_stats[13] = (int32_t)request.token;
    const uint64_t end = ms() + 2000; ArAnswer a;
    while (ms() < end) {
        if (!answer(a, 100)) continue;
        if (a.opcode == AR_OP_WRITE_DONE) {completion(a); continue;}
#if XIGUA_AUDIO_SERVICE
        if (a.opcode == AR_OP_READ_DONE && captureAsked != captureRead) {
            captureCompletion(a);
            continue;
        }
#endif
        if (a.token != request.token || a.src_port != request.dst_port) continue;
        if (a.opcode == AR_OP_MEM_MAP_DONE && request.opcode == AR_OP_MEM_MAP && a.handle) {
            handle = a.handle; xigua_audio_pcm_stats[3] = (int32_t)handle; return progress();
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == request.opcode) {
            xigua_audio_pcm_stats[1] = (int32_t)a.status; return progress() && !a.status;
        }
        if ((request.opcode == AR_OP_PRM_REQUEST && a.opcode == AR_OP_PRM_REQUEST_DONE) ||
            (request.opcode == AR_OP_PRM_RELEASE && a.opcode == AR_OP_PRM_RELEASE_DONE)) {
            xigua_audio_pcm_stats[1] = static_cast<int32_t>(a.status);
            return progress() && !a.status;
        }
    }
    xigua_audio_pcm_stats[1] = -ETIMEDOUT; return false;
}
bool ready() {
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned query = 0; query < 20 && !shuttingDown(); ++query) {
        GprPacket q = {}; q.dst_domain = GPR_DOMAIN_ADSP; q.src_domain = GPR_DOMAIN_APPS;
        q.src_port = kPort; q.dst_port = GPR_PORT_APM; q.token = ++token; q.opcode = GPR_OP_APM_GET_SPF_STATE;
        if (!send(b, gpr_encode(b, sizeof b, &q, nullptr, 0))) return false;
        const uint64_t end = ms() + 1000; ArAnswer a;
        while (ms() < end && answer(a, 100)) {
            if (a.token == q.token && a.src_port == GPR_PORT_APM && a.opcode == GPR_OP_APM_SPF_STATE && a.status == 1) return progress();
        }
        IOSleep(100);
    }
    return false;
}
bool graph(uint32_t opcode, uint32_t sg) {
    uint8_t b[GPR_MAX_PACKET];
    return command(b, ar_graph_command(b, sizeof b, kPort, ++token, opcode, sg));
}
bool openGraphs() {
    uint8_t b[GPR_MAX_PACKET]; const ArFormat f = {48000, 32, 2};
    uint32_t line = 1;
    DTEntry chosen;
    const void *selector = nullptr;
    unsigned bytes = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "xigua27-audio-i2s-data", &selector, &bytes) == kSuccess &&
        selector && bytes == sizeof(line)) memcpy(&line, selector, sizeof(line));
    if (line > 1) return false;
    uint32_t peak = 512;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "xigua27-audio-tone-peak", &selector, &bytes) == kSuccess) {
        if (!selector || bytes != sizeof(peak)) return false;
        memcpy(&peak, selector, sizeof(peak));
    }
    if (peak != 512 && peak != 2048) return false;
    uint32_t receiverPeak = peak;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "xigua27-audio-rx-tone-peak", &selector, &bytes) == kSuccess) {
        if (!selector || bytes != sizeof(receiverPeak)) return false;
        memcpy(&receiverPeak, selector, sizeof(receiverPeak));
    }
    if (receiverPeak != 512 && receiverPeak != 2048 && receiverPeak != 4096) return false;
    diagnosticSpeakerDivisor = 32768 / peak;
    diagnosticReceiverDivisor = 32768 / receiverPeak;
    diagnosticToneDivisor = selectedMode == 5 || selectedMode == 8 ? diagnosticReceiverDivisor : diagnosticSpeakerDivisor;
    pcmTrace("mi2s-data", static_cast<int>(line));
    pcmTrace("tone-peak", static_cast<int>(peak));
    pcmTrace("receiver-tone-peak", static_cast<int>(receiverPeak));
    xigua_audio_pcm_stats[0] = 54;
    if (!command(b, ar_open_speaker_device(b, sizeof b, kPort, ++token))) return false;
    speakerOpen = true; xigua_audio_pcm_stats[0] = 55;
    if (!command(b, ar_config_speaker_device_line(b, sizeof b, kPort, ++token, &f, line))) return false;
    xigua_audio_pcm_stats[0] = 56;
    if (!command(b, ar_open_playback_stream(b, sizeof b, kPort, ++token))) return false;
    streamOpen = true; xigua_audio_pcm_stats[0] = 57;
    if (!command(b, ar_config_playback_stream(b, sizeof b, kPort, ++token, &f))) return false;
    xigua_audio_pcm_stats[0] = 58;
    if (!command(b, ar_config_playback_shmem(b, sizeof b, kPort, ++token, &f))) return false;
    xigua_audio_pcm_stats[0] = 59;
    return command(b, ar_map(b, sizeof b, kPort, ++token, dspAddress, buffer.bytes));
}
bool submit(uint64_t period, bool test = true) {
    unsigned index = 0;
    while (index < kSlots && slots[index].busy) ++index;
    if (index == kSlots) return false;
    for (unsigned i = 0; i < kFrames; ++i) {
        const uint64_t frame = period * kFrames + i;
        int32_t left = period < 100 ? sine[frame % 64] / static_cast<int32_t>(diagnosticToneDivisor) : 0;
        if (period == 0) left = left * (int32_t)i / (int32_t)kFrames;
        if (period == 99) left = left * (int32_t)(kFrames - 1 - i) / (int32_t)kFrames;
        int32_t right = left;
        (void)test;
        uint64_t stereo = (uint32_t)xigua_pcm_expand((int16_t)left) |
                          ((uint64_t)(uint32_t)xigua_pcm_expand((int16_t)right) << 32);
        if (!dmaWord(index * kBytes + i * 8, stereo, true)) return false;
        if (test && period == 0) {
            uint64_t observed=0;
            if (!dmaWord(index*kBytes+i*8,observed,false) || observed!=stereo) return false;
            xigua_audio_pcm_render[7]=i+1;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    XiguaPcmSlot &slot = slots[index]; slot.token = ++token; slot.address = dspAddress + index * kBytes;
    uint8_t b[GPR_MAX_PACKET];
    if (!send(b, ar_write(b, sizeof b, kPort, slot.token, slot.address, handle, kBytes))) return false;
#if XIGUA_AUDIO_SERVICE
    appOutputSlots[index] = {0, 0};
#endif
    slot.busy = 1; ++sent; ++inFlight; xigua_audio_pcm_stats[4] = sent; return true;
}
#if XIGUA_AUDIO_SERVICE
bool submitSilence() {
    unsigned index = 0;
    while (index < kSlots && slots[index].busy) ++index;
    if (index == kSlots) return false;
    for (unsigned i = 0; i < kFrames; ++i) {
        uint64_t zero = 0;
        if (!dmaWord(index * kBytes + i * 8, zero, true)) return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    XiguaPcmSlot &slot = slots[index]; slot.token = ++token; slot.address = dspAddress + index * kBytes;
    uint8_t b[GPR_MAX_PACKET];
    if (!send(b, ar_write(b, sizeof b, kPort, slot.token, slot.address, handle, kBytes))) return false;
    appOutputSlots[index] = {0, __atomic_load_n(&g_xigua_ioa2_state.active_route, __ATOMIC_ACQUIRE)};
    slot.busy = 1; ++sent; ++inFlight; xigua_audio_pcm_stats[4] = sent; return true;
}
bool submitFromFrame(uint64_t startFrame, bool fadeIn = false, bool fadeOut = false) {
    unsigned index = 0;
    while (index < kSlots && slots[index].busy) ++index;
    if (index == kSlots) return false;
    uint32_t peak = 0;
    const uint32_t route = __atomic_load_n(&g_xigua_ioa2_state.active_route, __ATOMIC_ACQUIRE);
    const bool isReceiver = (route == XIGUA_IOA2_ROUTE_RECEIVER);
    const uint32_t volRaw = isReceiver
        ? __atomic_load_n(&g_xigua_ioa2_state.receiver_volume, __ATOMIC_RELAXED)
        : __atomic_load_n(&g_xigua_ioa2_state.speaker_volume, __ATOMIC_RELAXED);
    const int32_t volQ15 = static_cast<int32_t>(xigua_ioa2_volume_q15(volRaw));
    int16_t *const ring = isReceiver ? g_xigua_ioa2_state.receiver_ring : g_xigua_ioa2_state.speaker_ring;
    // VoiceProcessor applies ~-20 dB downlink software volume at 50% call volume,
    // and xiguaNxpReceiver runs TFA9874 in DCA=0 follower earpiece mode with
    // hardware attenuation. Boost receiver 4x (+12 dB, clamped to full scale)
    // and pass speaker at unity 1x (clamped to +/-24576, -2.5 dBFS ceiling).
    const int32_t gainNum = isReceiver ? 4 : 1;
    const int32_t limit = isReceiver ? 32767 : 24576;
    for (unsigned i = 0; i < kFrames; ++i) {
        const uint64_t frame = startFrame + i;
        int32_t left = 0, right = 0;
        if (ring) {
            const uint32_t slotIdx = static_cast<uint32_t>(frame % XIGUA_IOA2_RING_FRAMES);
            if (isReceiver) {
                const int16_t mono = __atomic_load_n(&ring[slotIdx], __ATOMIC_RELAXED);
                __atomic_store_n(&ring[slotIdx], int16_t(0), __ATOMIC_RELAXED);
                left = right = mono;
            } else {
                const uint32_t at = slotIdx * 2u;
                left = __atomic_load_n(&ring[at], __ATOMIC_RELAXED);
                right = __atomic_load_n(&ring[at + 1u], __ATOMIC_RELAXED);
                __atomic_store_n(&ring[at], int16_t(0), __ATOMIC_RELAXED);
                __atomic_store_n(&ring[at + 1u], int16_t(0), __ATOMIC_RELAXED);
            }
        }
        left = static_cast<int32_t>((int64_t(left) * volQ15) >> 15);
        right = static_cast<int32_t>((int64_t(right) * volQ15) >> 15);
        left *= gainNum;
        right *= gainNum;
        if (fadeIn) {
            left = left * static_cast<int32_t>(i) / static_cast<int32_t>(kFrames);
            right = right * static_cast<int32_t>(i) / static_cast<int32_t>(kFrames);
        } else if (fadeOut) {
            const int32_t rem = static_cast<int32_t>(kFrames - 1u - i);
            left = left * rem / static_cast<int32_t>(kFrames);
            right = right * rem / static_cast<int32_t>(kFrames);
        }
        if (left > limit) left = limit;
        else if (left < -limit) left = -limit;
        if (right > limit) right = limit;
        else if (right < -limit) right = -limit;
        const uint32_t a = left < 0 ? -left : left;
        const uint32_t b = right < 0 ? -right : right;
        if (a > peak) peak = a;
        if (b > peak) peak = b;
        uint64_t stereo = (uint32_t)xigua_pcm_expand((int16_t)left) |
                          ((uint64_t)(uint32_t)xigua_pcm_expand((int16_t)right) << 32);
        if (!dmaWord(index * kBytes + i * 8, stereo, true)) return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    XiguaPcmSlot &slot = slots[index]; slot.token = ++token; slot.address = dspAddress + index * kBytes;
    uint8_t b[GPR_MAX_PACKET];
    if (!send(b, ar_write(b, sizeof b, kPort, slot.token, slot.address, handle, kBytes))) return false;
    appOutputSlots[index] = {peak, route};
    slot.busy = 1; ++sent; ++inFlight; xigua_audio_pcm_stats[4] = sent; return true;
}
#endif
bool drain() {
    /* The firmware API echoes the token and names the final rendering module.
     * Render status1 means rendered; status2 is dropped, not a basic result. */
    uint8_t packet[GPR_MAX_PACKET];
    const uint32_t expected=++token;
    const uint64_t start=ms(), end=start+4000;
    if (!send(packet,ar_eos(packet,sizeof packet,kPort,expected,AR_EOS_EACH))) return false;
    xigua_audio_pcm_render[0]=expected;
    while (ms()<end && !shuttingDown() && !playbackFailed) {
        ArAnswer a;if (!answer(a,100)) continue;
        if (a.opcode==AR_OP_WRITE_DONE) {completion(a);continue;}
        if (a.opcode==AR_OP_EOS_RENDERED) {
            xigua_audio_pcm_render[1]=a.token;xigua_audio_pcm_render[2]=a.src_port;
            xigua_audio_pcm_render[3]=a.module_id;xigua_audio_pcm_render[4]=a.status;
            xigua_audio_pcm_render[5]=(uint32_t)(ms()-start);
            if (a.token!=expected || a.src_port!=AR_IID_PLAY_SHMEM) continue;
            if (xigua_pcm_rendered(&a,expected)) {xigua_audio_pcm_eos_mode=1;return progress();}
            if (xigua_pcm_legacy_eos(&a,expected,xigua_audio_pcm_eos_wire[0],xigua_audio_pcm_eos_wire[1],
                                   xigua_audio_pcm_eos_wire[2],XIGUA_AUDIO_LEGACY_EOS)) {
                xigua_audio_pcm_eos_mode=2;return progress();
            }
            return false;
        }
        if (a.token==expected && a.opcode==GPR_OP_BASIC_RESULT && a.result_opcode==AR_OP_EOS && a.status) {
            xigua_audio_pcm_render[4]=a.status;return false;
        }
    }
    return false;
}
// Keep cold initialization/diagnostics inside the retained text mapping.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
__attribute__((unused)) bool tone() {
    const uint64_t startedAt=ms();
    xigua_audio_pcm_stats[0] = 60; graphTouched = true;
    pcmTrace("tone-graph-start");
    if (!graph(AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) || !graph(AR_OP_GRAPH_PREPARE, AR_SG_PLAY) ||
        !graph(AR_OP_GRAPH_START, AR_SG_SPEAKER)) return false;
    xigua_audio_pcm_stats[8] = 1;
    if (!graph(AR_OP_GRAPH_START, AR_SG_PLAY)) return false;
    xigua_audio_pcm_stats[8] = 3;
    for (unsigned i = 0; i < kFlight; ++i) if (!submit(sent)) return false;
    xigua_audio_pcm_stats[0] = 61;
    pcmTrace("tone-amp-start");
    const int rc = xigua_audio_amp_start(); xigua_audio_pcm_stats[11] = rc;
    pcmTrace("tone-amp-result", rc);
    uint32_t status[2][4] = {}; xigua_audio_amp_status(status);
    for (unsigned i = 0; i < 2; ++i) for (unsigned j = 0; j < 4; ++j) xigua_audio_pcm_amps[i][j] = status[i][j];
    uint16_t snapshot[2][24] = {}; xigua_audio_amp_snapshot(snapshot);
    for (unsigned i=0; i<2; ++i) for (unsigned j=0; j<24; ++j) xigua_audio_pcm_amp_snapshot[0][i][j]=snapshot[i][j];
    if (rc) return false;
    xigua_audio_pcm_stats[0] = 62;
    const uint64_t end = ms() + 4000;
    bool sampled = false;
    while (returned < 110 && ms() < end && !playbackFailed && !shuttingDown()) {
        ArAnswer a;
        if (answer(a, 100) && a.opcode == AR_OP_WRITE_DONE) completion(a);
        if (!sampled && returned >= 30) {
            xigua_audio_amp_snapshot(snapshot);
            for (unsigned i=0; i<2; ++i) for (unsigned j=0; j<24; ++j) xigua_audio_pcm_amp_snapshot[1][i][j]=snapshot[i][j];
            sampled = true;
        }
        while (!playbackFailed && inFlight < kFlight && sent < 110) if (!submit(sent)) return false;
    }
    if (returned != 110 || playbackFailed) return false;
    xigua_audio_pcm_stats[0]=63;
    const bool rendered=drain();
    pcmTrace("tone-drain", rendered ? 0 : EIO);
    xigua_audio_pcm_render[6]=(uint32_t)(ms()-startedAt);
    return rendered;
}
#if XIGUA_AUDIO_SERVICE
bool stopOutput() {
    outputRunning = false;
    xigua_audio_amp_stop();
    const bool a = graph(AR_OP_GRAPH_STOP, AR_SG_PLAY), b = graph(AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
    xigua_audio_pcm_stats[14] = (a ? 1 : 0) | (b ? 2 : 0);
    const uint64_t end = ms() + 500;
    while (inFlight && ms() < end) {
        ArAnswer reply;
        if (!answer(reply, 20)) continue;
        if (reply.opcode == AR_OP_WRITE_DONE) completion(reply);
        if (reply.opcode == AR_OP_READ_DONE) captureCompletion(reply);
    }
    ++xigua_audio_pcm_stats[27];
    if (a && b) graphTouched = false;
    return a && b && !inFlight && !playbackFailed;
}
bool startOutput(uint32_t route, uint32_t outEpoch) {
    if (inFlight || playbackFailed) return false;
    graphTouched = true;
    activeOutEpoch = outEpoch;
    activeOutAnchor = (route == XIGUA_IOA2_ROUTE_RECEIVER)
        ? __atomic_load_n(&g_xigua_ioa2_state.receiver_anchor_host, __ATOMIC_ACQUIRE)
        : __atomic_load_n(&g_xigua_ioa2_state.speaker_anchor_host, __ATOMIC_ACQUIRE);
    if (!activeOutAnchor) activeOutAnchor = mach_absolute_time();
    outReadFrame = 0;
    outDmaLatched = false;
    outFadeInPending = true;
    outFadeOutPending = false;
    outIdleSilence = false;
    lastWriteDoneHost = 0;
    prevWriteDoneHost = 0;
    pacedWriteStreak = 0;
    if (!graph(AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) || !graph(AR_OP_GRAPH_PREPARE, AR_SG_PLAY) ||
        !graph(AR_OP_GRAPH_START, AR_SG_SPEAKER) || !graph(AR_OP_GRAPH_START, AR_SG_PLAY)) return false;
    // Prime the ADSP DMA pipeline with silence so we never race CoreAudio's write cursor at startup.
    while (inFlight < kFlight) {if (!submitSilence()) return false;}
    if (xigua_audio_amp_start()) return false;
    // Drain any WRITE_DONE packets that completed while xigua_audio_amp_start() ran,
    // refill with silence, and reset pacing counters so pacedWriteStreak measures ONLY
    // steady post-amp real-time ADSP DMA intervals.
    {
        ArAnswer reply;
        while (answer(reply, 0)) {
            if (reply.opcode == AR_OP_WRITE_DONE) completion(reply);
            else if (reply.opcode == AR_OP_READ_DONE) captureCompletion(reply);
        }
        while (inFlight < kFlight) {if (!submitSilence()) return false;}
        lastWriteDoneHost = 0;
        prevWriteDoneHost = 0;
        pacedWriteStreak = 0;
    }
    outputRunning = true;
    lastOutputProgress = ms();
    ++xigua_audio_pcm_stats[26];
    return true;
}
bool submitCapture()
{
    auto &slot = captureSlots[captureAsked % kCaptureSlots];
    const uint32_t offset = kCaptureOffset + (captureAsked % kCaptureSlots) * kCaptureBytes;
    slot = {};
    slot.token = ++token;
    slot.address = dspAddress + offset;
    uint8_t b[GPR_MAX_PACKET];
    if (!send(b, ar_read(b, sizeof(b), kPort, slot.token, slot.address, handle, kCaptureBytes)))
        return false;
    ++captureAsked;
    return true;
}

void captureCompletion(const ArAnswer &a, uint64_t rxHost)
{
    if (a.src_port != AR_IID_CAP_SHMEM || a.handle != handle) return;
    for (uint64_t i = captureRead; i < captureAsked; ++i) {
        auto &slot = captureSlots[i % kCaptureSlots];
        if (slot.complete || slot.token != a.token || slot.address != a.address) continue;
        if (!inputStopping && (a.status || !a.data_bytes || (a.offset & 1) || (a.data_bytes & 1) ||
            a.offset > kCaptureBytes || a.data_bytes > kCaptureBytes - a.offset)) {
            playbackFailed = true;
            return;
        }
        slot.offset = a.offset;
        slot.bytes = a.data_bytes;
        slot.complete = true;
        break;
    }
    const uint64_t doneHost = rxHost ? rxHost : mach_absolute_time();
    bool wroteAny = false;
    while (captureRead < captureAsked) {
        auto &slot = captureSlots[captureRead % kCaptureSlots];
        if (!slot.complete) break;
        if (inputRunning && !inputStopping) {
            const uint32_t slotFrames = slot.bytes / sizeof(int16_t);
            if (!inDmaLatched) {
                if (prevReadDoneHost && doneHost > prevReadDoneHost) {
                    uint64_t dtNs = 0;
                    absolutetime_to_nanoseconds(doneHost - prevReadDoneHost, &dtNs);
                    if (dtNs >= 7000000ULL) ++pacedReadStreak;
                    else pacedReadStreak = 0;
                }
                prevReadDoneHost = doneHost;
                const uint64_t elapsed = framesSinceAt(activeInAnchor, doneHost);
                if (pacedReadStreak >= 1 || elapsed >= 4800) {
                    capturePosition = elapsed >= slotFrames ? (elapsed - slotFrames) : 0;
                    inDmaLatched = true;
                }
            }
            if (inDmaLatched) {
                __asm__ volatile("dmb oshld" ::: "memory");
                int16_t *const micRing = g_xigua_ioa2_state.mic_ring;
                uint32_t byte = static_cast<uint32_t>(slot.address - dspAddress) + slot.offset;
                const uint32_t end = byte + slot.bytes;
                uint64_t word = 0;
                uint64_t nonzero = 0;
                for (const uint32_t first = byte; byte < end; byte += sizeof(int16_t)) {
                    if ((byte == first || !(byte & 7)) && !dmaWord(byte & ~7u, word, false)) {
                        playbackFailed = true;
                        return;
                    }
                    const auto sample = static_cast<int16_t>(word >> ((byte & 7) * 8));
                    if (sample != 0) ++nonzero;
                    if (micRing) {
                        __atomic_store_n(&micRing[capturePosition % XIGUA_IOA2_RING_FRAMES], sample, __ATOMIC_RELAXED);
                    }
                    ++capturePosition;
                }
                wroteAny = true;
                __atomic_add_fetch(&appInFramesTotal, slotFrames, __ATOMIC_RELAXED);
                if (nonzero) __atomic_add_fetch(&appInNonzeroTotal, nonzero, __ATOMIC_RELAXED);
            }
        }
        ++captureRead;
        lastInputProgress = ms();
        if (!progress()) return;
    }
    if (wroteAny && inputRunning && !inputStopping) {
        xigua_ioa2_on_input_dma(capturePosition, doneHost);
    }
}

bool startInput(uint32_t inEpoch)
{
    if (captureRead != captureAsked || playbackFailed) return false;
    activeInEpoch = inEpoch;
    activeInAnchor = __atomic_load_n(&g_xigua_ioa2_state.mic_anchor_host, __ATOMIC_ACQUIRE);
    if (!activeInAnchor) activeInAnchor = mach_absolute_time();
    if (g_xigua_ioa2_state.mic_ring) {
        memset(g_xigua_ioa2_state.mic_ring, 0, XIGUA_IOA2_RING_FRAMES * sizeof(int16_t));
    }
    inputGraphTouched = true;
    if (!graph(AR_OP_GRAPH_PREPARE, AR_SG_MIC) || !graph(AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE) ||
        !graph(AR_OP_GRAPH_START, AR_SG_MIC) || !graph(AR_OP_GRAPH_START, AR_SG_CAPTURE))
        return false;
    if (xigua27_mic_hardware_unmute()) return false;
    capturePosition = framesSince(activeInAnchor);
    inDmaLatched = false;
    prevReadDoneHost = 0;
    pacedReadStreak = 0;
    inputRunning = true;
    lastInputProgress = ms();
    return true;
}

bool stopInput()
{
    inputStopping = true;
    const bool muted = xigua27_mic_hardware_set_muted(1) == 0;
    const bool stream = graph(AR_OP_GRAPH_STOP, AR_SG_CAPTURE);
    const bool source = graph(AR_OP_GRAPH_STOP, AR_SG_MIC);
    const uint64_t limit = ms() + 500;
    while (captureRead != captureAsked && ms() < limit) {
        ArAnswer reply;
        if (!answer(reply, 20)) continue;
        if (reply.opcode == AR_OP_READ_DONE) captureCompletion(reply);
        if (reply.opcode == AR_OP_WRITE_DONE) completion(reply);
    }
    inputRunning = false;
    inputStopping = false;
    if (stream && source && captureRead == captureAsked) inputGraphTouched = false;
    if (g_xigua_ioa2_state.mic_ring) {
        memset(g_xigua_ioa2_state.mic_ring, 0, XIGUA_IOA2_RING_FRAMES * sizeof(int16_t));
    }
    return muted && stream && source && captureRead == captureAsked && !playbackFailed;
}

int configureOutputRoute(uint32_t route)
{
    if (route == XIGUA_IOA2_ROUTE_RECEIVER) {
        diagnosticToneDivisor = diagnosticReceiverDivisor;
        return xigua_audio_amp_configure(xiguaNxpReceiver, sizeof(xiguaNxpReceiver) / sizeof(*xiguaNxpReceiver),
                                         nullptr, 0);
    }
    if (route == XIGUA_IOA2_ROUTE_SPEAKER) {
        diagnosticToneDivisor = diagnosticSpeakerDivisor;
        return xigua_audio_amp_configure(xiguaNxpLeft, sizeof(xiguaNxpLeft) / sizeof(*xiguaNxpLeft),
                                         xiguaNxpRight, sizeof(xiguaNxpRight) / sizeof(*xiguaNxpRight));
    }
    return EINVAL;
}

void withdrawService()
{
    __atomic_store_n(&serving, 0u, __ATOMIC_RELEASE);
    xigua_ioa2_audio_withdraw();
}

bool publishService(uint32_t mode)
{
    if (__atomic_load_n(&serving, __ATOMIC_ACQUIRE)) return true;
    const uint32_t route = mode == 8 ? XIGUA_IOA2_ROUTE_RECEIVER : XIGUA_IOA2_ROUTE_SPEAKER;
    if (xigua_ioa2_audio_publish(route) != 0) {
        withdrawService();
        return false;
    }
    __atomic_store_n(&serving, 1u, __ATOMIC_RELEASE);
    return true;
}

bool quiesceOrdinaryIOS() {
    if (outputRunning && !stopOutput()) playbackFailed = true;
    if (inputRunning && !stopInput()) playbackFailed = true;
    if (voiceDemandEnabled && playbackFailed) ordinaryGraphUncertain = true;
    if (!voiceHandoffRequested || playbackFailed) withdrawService();
    return !playbackFailed;
}

bool serveIOS() {
    xigua_audio_pcm_stats[0] = 72;
    if (!publishService(selectedMode) || !progress()) return false;
    uint32_t route = __atomic_load_n(&g_xigua_ioa2_state.active_route, __ATOMIC_ACQUIRE);
    xigua_audio_pcm_stats[0] = 73;
    xigua_audio_pcm_stats[0] = 80;
    uint64_t stopAt = 0;
    while (!shuttingDown() && !playbackFailed && !__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE)) {
        xigua_ioa2_audio_tick();
        if (voiceDemandEnabled && xigua_voice_call_select(voiceCalls, &pendingVoiceCall)) {
            voiceHandoffRequested = true;
            break;
        }
        const uint64_t now = ms();
        if ((inputRunning && now - lastInputProgress >= 1000) ||
            (outputRunning && now - lastOutputProgress >= 1000)) {
            playbackFailed = true;
            break;
        }
        const uint32_t requestedRoute = __atomic_load_n(&g_xigua_ioa2_state.wanted_route, __ATOMIC_ACQUIRE);
        if (requestedRoute != route) {
            if ((outputRunning && !stopOutput()) || configureOutputRoute(requestedRoute)) {
                playbackFailed = true;
                break;
            }
            route = requestedRoute;
            __atomic_store_n(&g_xigua_ioa2_state.active_route, route, __ATOMIC_RELEASE);
        }
        const bool speakerActive = __atomic_load_n(&g_xigua_ioa2_state.speaker_running, __ATOMIC_ACQUIRE) != 0;
        const bool receiverActive = __atomic_load_n(&g_xigua_ioa2_state.receiver_running, __ATOMIC_ACQUIRE) != 0;
        const bool outputRequested = (route == XIGUA_IOA2_ROUTE_RECEIVER) ? receiverActive : speakerActive;
        const uint32_t outEpoch = __atomic_load_n(&g_xigua_ioa2_state.output_epoch, __ATOMIC_ACQUIRE);
        const bool inputRequested = __atomic_load_n(&g_xigua_ioa2_state.mic_running, __ATOMIC_ACQUIRE) != 0;
        const uint32_t inEpoch = __atomic_load_n(&g_xigua_ioa2_state.input_epoch, __ATOMIC_ACQUIRE);
        if (outputRequested) {
            stopAt = 0;
            outFadeOutPending = false;
            outIdleSilence = false;
            if (outputRunning && outEpoch != activeOutEpoch) {
                // Warm restart on the same route: keep the ADSP graph and TFA9874 amps
                // smoothly powered on (zero amp DC pop!), re-latch onto the new startIO anchor.
                activeOutEpoch = outEpoch;
                activeOutAnchor = (route == XIGUA_IOA2_ROUTE_RECEIVER)
                    ? __atomic_load_n(&g_xigua_ioa2_state.receiver_anchor_host, __ATOMIC_ACQUIRE)
                    : __atomic_load_n(&g_xigua_ioa2_state.speaker_anchor_host, __ATOMIC_ACQUIRE);
                if (!activeOutAnchor) activeOutAnchor = mach_absolute_time();
                outReadFrame = 0;
                outDmaLatched = false;
                outFadeInPending = true;
                pacedWriteStreak = 2; // ADSP FIFO is already full and hardware-paced.
            }
            if (!outputRunning && !startOutput(route, outEpoch)) {playbackFailed = true; break;}
        } else if (outputRunning) {
            if (!stopAt) {
                stopAt = ms() + 2500; // Keep TFA9874 amps warm for 2.5s between sounds (zero on/off pop).
                if (outDmaLatched && !outIdleSilence) outFadeOutPending = true;
                else outIdleSilence = true;
            }
            if (ms() >= stopAt && !stopOutput()) {playbackFailed = true; break;}
        }
        if (inputRequested) {
            if (inputRunning && inEpoch != activeInEpoch) {
                if (!stopInput()) {playbackFailed = true; break;}
            }
            if (!inputRunning && !startInput(inEpoch)) {
                playbackFailed = true;
                break;
            }
        } else if (inputRunning && !stopInput()) {
            playbackFailed = true;
            break;
        }
        while (inputRunning && !playbackFailed && captureAsked - captureRead < kCaptureSlots) {
            if (!submitCapture()) playbackFailed = true;
        }
        ArAnswer a;
        uint64_t rxHost = 0;
        const bool received = answer(a, 5, &rxHost);
        xigua_ioa2_audio_tick();
        if (received && a.opcode == AR_OP_READ_DONE) captureCompletion(a, rxHost);
        else if (received && a.opcode == AR_OP_WRITE_DONE) {
            const unsigned before = returned;
            completion(a);
            if (returned != before && outputRunning) {
                ++xigua_audio_pcm_stats[28];
                __atomic_add_fetch(&appOutFramesTotal, kFrames, __ATOMIC_RELAXED);
                const uint64_t doneHost = rxHost ? rxHost : mach_absolute_time();
                if (!outDmaLatched && prevWriteDoneHost && doneHost > prevWriteDoneHost) {
                    uint64_t dtNs = 0;
                    absolutetime_to_nanoseconds(doneHost - prevWriteDoneHost, &dtNs);
                    if (dtNs >= 7000000ULL) ++pacedWriteStreak;
                    else pacedWriteStreak = 0;
                }
                prevWriteDoneHost = doneHost;
                lastWriteDoneHost = doneHost;
            }
        }
        /* A completed bounded idle poll proves the owner thread is alive.
         * With outstanding DMA, only matching DSP completions/acks count. */
        if (!outputRunning && !inFlight && !inputRunning && captureAsked == captureRead && !progress()) break;
        while (outputRunning && !playbackFailed && inFlight < kFlight) {
            if (!outputRequested) {
                if (outFadeOutPending && outDmaLatched) {
                    if (!submitFromFrame(outReadFrame, false, true)) {playbackFailed = true; break;}
                    outReadFrame += kFrames;
                    outFadeOutPending = false;
                    outIdleSilence = true;
                } else {
                    if (!submitSilence()) {playbackFailed = true; break;}
                }
                continue;
            }
            const uint64_t submitHost = (inFlight + 1 == kFlight && lastWriteDoneHost)
                ? lastWriteDoneHost : mach_absolute_time();
            if (!outDmaLatched) {
                const uint64_t elapsed = framesSinceAt(activeOutAnchor, submitHost);
                // Ignore the initial ADSP internal FIFO prefill burst (<7ms per completion)
                // by submitting silence until 2 consecutive hardware-paced (>=7ms) completions arrive
                // and at least kOutReadLagFrames (640 frames = 13.3ms) have elapsed.
                if (elapsed < kOutReadLagFrames || (pacedWriteStreak < 2 && elapsed < 19200)) {
                    if (!submitSilence()) {playbackFailed = true; break;}
                    continue;
                }
                // Latch outReadFrame = elapsed - 2720 (56.7ms initial lag). As the 3-wrap slewed ZTS
                // absorbs 1280 frames (26.7ms) of 24MHz->19.2MHz convergence, steady-state lag lands at
                // 1440 frames (30.0ms) on the exact 16KB (4096-frame) ring — identical steady-state
                // geometry to proven-clean d21f896c, safe for both 1x and 2x 1024-frame write-ahead!
                outReadFrame = elapsed - kOutReadLagFrames;
                outDmaLatched = true;
            }
            if (!submitFromFrame(outReadFrame, outFadeInPending, false)) {playbackFailed = true; break;}
            outFadeInPending = false;
            outReadFrame += kFrames;
            xigua_ioa2_on_output_dma(route, outReadFrame + (kOutReadLagFrames - kFrames), submitHost);
        }
    }
    return quiesceOrdinaryIOS();
}
#endif
#if XIGUA_AUDIO_SERVICE
struct TonePower {
    uint64_t bin, total, energy, nonzero;
    int64_t real, imaginary;
    unsigned windows, frames, peak;

    void add(int32_t sample)
    {
        // A 750 Hz cycle spans 64 frames at 48 kHz. The DSP may return
        // short reads, so preserve the phase across packet boundaries.
        real += sample * sine[frames];
        imaginary += sample * sine[(frames + 16) % 64];
        energy += sample * sample;
        const auto magnitude = static_cast<unsigned>(sample < 0 ? -sample : sample);
        if (magnitude > peak) peak = magnitude;
        nonzero += sample != 0;
        if (++frames != 64) return;
        // Normalize after the whole window, retaining 8 fractional bits
        // in the correlation and 16 in the resulting power.
        const int64_t inPhase = real / 128, quadrature = imaginary / 128;
        bin += 2 * uint64_t(inPhase * inPhase + quadrature * quadrature) / (64 * 64);
        total += (energy << 16) / 64;
        ++windows;
        real = imaginary = 0;
        energy = frames = 0;
    }
};

bool pumpAcousticOutput(unsigned first)
{
    while (!playbackFailed && inFlight < kFlight && sent - first < 110) {
        if (!submit(sent - first)) return false;
    }
    return !playbackFailed;
}

// Keep cold initialization/diagnostics inside the retained text mapping.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
bool measureCapturePeriod(unsigned slot, const unsigned *first, TonePower *power)
{
    const uint32_t at = kCaptureOffset + (slot % kCaptureSlots) * kCaptureBytes;
    const uint64_t address = dspAddress + at;
    const uint32_t request = ++token;
    uint8_t b[GPR_MAX_PACKET];
    if (!send(b, ar_read(b, sizeof(b), kPort, request, address, handle, kCaptureBytes))) return false;
    const uint64_t limit = ms() + 500;
    while (ms() < limit && !shuttingDown()) {
        ArAnswer a;
        if (!answer(a, 20)) continue;
        if (a.opcode == AR_OP_WRITE_DONE && first) {
            completion(a);
            if (!pumpAcousticOutput(*first)) return false;
            continue;
        }
        if (a.opcode != AR_OP_READ_DONE || a.token != request || a.src_port != AR_IID_CAP_SHMEM) continue;
        if (a.status || a.handle != handle || a.address != address ||
            !a.data_bytes || (a.offset & 1) || (a.data_bytes & 1) ||
            a.offset > kCaptureBytes || a.data_bytes > kCaptureBytes - a.offset) return false;
        if (power) {
            __asm__ volatile("dmb oshld" ::: "memory");
            const uint32_t samples = a.data_bytes / sizeof(int16_t);
            uint64_t word = 0;
            for (uint32_t n = 0; n < samples; ++n) {
                const uint32_t byte = at + a.offset + n * sizeof(int16_t);
                if ((!n || !(byte & 7)) && !dmaWord(byte & ~7u, word, false)) return false;
                power->add(static_cast<int16_t>(word >> ((byte & 7) * 8)));
            }
        }
        return progress();
    }
    return false;
}

extern "C" void xigua_audio_amp_report_active(uint32_t);

// Keep cold initialization/diagnostics inside the retained text mapping.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
bool measureAcousticRoute(uint32_t route)
{
    TonePower silent = {}, sounding = {};
    for (unsigned n = 0; n < 16; ++n) {
        if (!measureCapturePeriod(n, nullptr, n >= 8 ? &silent : nullptr)) return false;
    }
    if (!silent.windows || configureOutputRoute(route)) return false;
    const unsigned first = sent;
    const unsigned firstDone = returned;
    graphTouched = true;
    const bool started = graph(AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER) &&
        graph(AR_OP_GRAPH_PREPARE, AR_SG_PLAY) && graph(AR_OP_GRAPH_START, AR_SG_SPEAKER) &&
        graph(AR_OP_GRAPH_START, AR_SG_PLAY) && pumpAcousticOutput(first) && !xigua_audio_amp_start();

    bool complete = started;
    bool ampReported = false;
    const uint64_t playbackLimit = ms() + 4000;
    for (unsigned n = 0; complete && ms() < playbackLimit && returned - firstDone < 110; ++n) {
        const unsigned outputPeriods = returned - firstDone;
        if (!ampReported && outputPeriods >= 12) {
            xigua_audio_amp_report_active(route);
            ampReported = true;
        }
        TonePower *measure = outputPeriods >= 12 && outputPeriods < 86 ? &sounding : nullptr;
        complete = measureCapturePeriod(n, &first, measure);
    }
    complete = complete && sent - first == 110 && returned - firstDone == 110 && sounding.windows;
    const bool stopped = stopOutput();
    if (stopped) graphTouched = false;
    if (!complete || !stopped) return false;

    const uint64_t noise = silent.bin / silent.windows;
    const uint64_t tone = sounding.bin / sounding.windows;
    const uint64_t energy = sounding.total / sounding.windows;
    const unsigned detected = tone >= 6 * (noise + (UINT64_C(1) << 16)) && tone * 8 >= energy;
    char line[270];
    int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: acoustic route=%s detected=%u control_q16=%llu tone_q16=%llu energy_q16=%llu "
        "windows=%u quiet_peak=%u signal_peak=%u quiet_nonzero=%llu signal_nonzero=%llu\n",
        route == XIGUA_IOA2_ROUTE_SPEAKER ? "speaker" : "receiver", detected,
        (unsigned long long)noise, (unsigned long long)tone, (unsigned long long)energy,
        sounding.windows, silent.peak, sounding.peak,
        (unsigned long long)silent.nonzero, (unsigned long long)sounding.nonzero);
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
    return true;
}
#endif

#if XIGUA_AUDIO_SERVICE
void captureTrace(const char *step, uint32_t request, uint64_t address, uint32_t length, const ArAnswer *answer = nullptr)
{
    char line[256];
    int n;
    if (answer) {
        n = snprintf(line, sizeof(line),
            "XIGUA27 audio: read %s expected=%x op=%x cmd=%x src=%x token=%x status=%x address=%llx handle=%x bytes=%u offset=%u\n",
            step, request, answer->opcode, answer->result_opcode, answer->src_port, answer->token, answer->status,
            (unsigned long long)answer->address, answer->handle, answer->data_bytes, answer->offset);
    } else {
        n = snprintf(line, sizeof(line),
            "XIGUA27 audio: read %s token=%x address=%llx handle=%x bytes=%u\n",
            step, request, (unsigned long long)address, handle, length);
    }
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
}
#else
void captureTrace(const char *, uint32_t, uint64_t, uint32_t, const ArAnswer * = nullptr) {}
#endif

#include "XiguaAudioMicrophoneOwner.inc"

bool captureMic(bool duplex = false) {
#if XIGUA_AUDIO_FUNCTIONAL_ONLY
    if(!duplex)return false;
#endif
    uint8_t packet[GPR_MAX_PACKET];
    const ArFormat format = {48000, 16, 1};
    bool micGraph = false, streamGraph = false, prepared = false;
    bool ok = false;
    xigua_audio_capture_stats[0] = 1;
    xigua_audio_capture_stats[0] = 2;
    if (!microphoneAcquire()) goto finish;
    xigua_audio_capture_stats[0] = 3;
    micGraph = true;
    if (!command(packet, ar_open_mic_device(packet, sizeof(packet), kPort, ++token)) ||
        !command(packet, ar_config_mic_device(packet, sizeof(packet), kPort, ++token, &format, 1)))
        goto finish;
    streamGraph = true;
    if (!command(packet, ar_open_capture_stream(packet, sizeof(packet), kPort, ++token))) goto finish;
    if (!command(packet, ar_config_capture_stream(packet, sizeof(packet), kPort, ++token, &format)) ||
        (!handle && !command(packet, ar_map(packet, sizeof(packet), kPort, ++token, dspAddress, buffer.bytes)))) goto finish;
#if XIGUA_AUDIO_SERVICE
    if (duplex && !acousticSelected()) {
        ok = serveIOS();
        prepared = inputGraphTouched || captureRead != captureAsked;
        goto finish;
    }
#endif
    prepared = true;
    if (!graph(AR_OP_GRAPH_PREPARE, AR_SG_MIC) || !graph(AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE) ||
        !graph(AR_OP_GRAPH_START, AR_SG_MIC) || !graph(AR_OP_GRAPH_START, AR_SG_CAPTURE)) goto finish;
    IOSleep(300);
    if (xigua27_mic_hardware_unmute()) goto finish;
    xigua27_mic_hardware_report("unmuted");

    xigua_audio_capture_stats[0] = 4;
    for (unsigned period = 0; period < 100; ++period) {
        constexpr uint32_t periodBytes = 480 * sizeof(int16_t);
        uint32_t at = (period % 4) * periodBytes;
#if XIGUA_AUDIO_SERVICE
        if (duplex) at += kCaptureOffset;
#endif
        const uint64_t address = dspAddress + at;
        const uint32_t request = ++token;
        constexpr uint64_t marker = 0xa6ce59d3e817172bULL;
        if (!period) {
            for (uint32_t offset = 0; offset < periodBytes; offset += sizeof(marker)) {
                uint64_t word = marker;
                if (!dmaWord(at + offset, word, true)) goto finish;
            }
            __asm__ volatile("dsb oshst" ::: "memory");
            uint64_t word = 0;
            if (!dmaWord(at, word, false) || word != marker) goto finish;
            captureTrace("request", request, address, periodBytes);
        }
        if (shuttingDown() || !send(packet, ar_read(packet, sizeof(packet), kPort, request, address, handle, periodBytes)))
            goto finish;
        xigua_audio_capture_stats[1]++;
        ArAnswer answerPacket;
        const uint64_t limit = ms() + 300;
        bool matched = false;
        unsigned logged = 0;
        while (ms() < limit && !shuttingDown()) {
            if (!answer(answerPacket, 50)) continue;
            const auto &a = answerPacket;
            if (!period && logged < 8) {
                captureTrace("response", request, address, periodBytes, &a);
                ++logged;
            }
            if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == AR_OP_READ &&
                a.token == request && a.status) {
                if (period || !logged) captureTrace("rejected", request, address, periodBytes, &a);
                goto finish;
            }
            if (a.opcode != AR_OP_READ_DONE || a.token != request || a.src_port != AR_IID_CAP_SHMEM)
                continue;
            if (a.status || a.handle != handle || a.address != address ||
                (a.offset & 1) || (a.data_bytes & 1) || !a.data_bytes ||
                a.offset > periodBytes || a.data_bytes > periodBytes - a.offset) {
                captureTrace("invalid-completion", request, address, periodBytes, &a);
                goto finish;
            }
            __asm__ volatile("dmb oshld" ::: "memory");
            uint64_t word = 0;
            uint32_t untouched = 0;
            for (uint32_t byte = at + a.offset; byte < at + a.offset + a.data_bytes; byte += 2) {
                if ((byte == at + a.offset || !(byte & 7)) && !dmaWord(byte & ~7u, word, false)) goto finish;
                const unsigned shift = (byte & 7) * 8;
                const auto value = static_cast<uint16_t>(word >> shift);
                if (!period && value == static_cast<uint16_t>(marker >> shift)) {
                    ++untouched;
                    continue;
                }
                int sample = static_cast<int16_t>(value);
                unsigned magnitude = sample < 0 ? -sample : sample;
                if (magnitude > xigua_audio_capture_stats[4]) xigua_audio_capture_stats[4] = magnitude;
                xigua_audio_capture_stats[5] += magnitude != 0;
                xigua_audio_capture_stats[6] += uint64_t(magnitude) * magnitude;
            }
            if (!period) {
                char line[160];
                const int length = snprintf(line, sizeof(line),
                    "XIGUA27 audio: capture dma-write bytes=%u offset=%u untouched_samples=%u\n",
                    a.data_bytes, a.offset, untouched);
                if (length > 0 && static_cast<size_t>(length) < sizeof(line)) vermeer_debug_append(line, length);
                for (uint32_t offset = 0; offset < periodBytes; offset += sizeof(marker)) {
                    uint64_t zero = 0;
                    if (!dmaWord(at + offset, zero, true)) goto finish;
                }
                __asm__ volatile("dsb oshst" ::: "memory");
            }
            xigua_audio_capture_stats[2]++;
            xigua_audio_capture_stats[3] += a.data_bytes;
            matched = true;
            break;
        }
        if (!matched) {
            captureTrace("timeout", request, address, periodBytes);
            goto finish;
        }
        if (!progress()) goto finish;
    }
    xigua27_mic_hardware_report("after-capture");
    // A silent signal fails the standalone capture test. Keep the duplex
    // diagnostics available after a completed capture with valid buffers.
    ok = xigua_audio_capture_stats[2] == 100 && (duplex || xigua_audio_capture_stats[5] != 0);
#if XIGUA_AUDIO_SERVICE
    {
        char line[166];
        const int n = snprintf(line, sizeof(line),
            "XIGUA27 audio: capture selftest periods=%llu bytes=%llu peak=%llu nonzero=%llu energy=%llu\n",
            (unsigned long long)xigua_audio_capture_stats[2], (unsigned long long)xigua_audio_capture_stats[3],
            (unsigned long long)xigua_audio_capture_stats[4], (unsigned long long)xigua_audio_capture_stats[5],
            (unsigned long long)xigua_audio_capture_stats[6]);
        if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
    }
    if (duplex && ok) {
        const uint32_t initial = selectedMode == 8 ? XIGUA_IOA2_ROUTE_RECEIVER : XIGUA_IOA2_ROUTE_SPEAKER;
        ok = measureAcousticRoute(XIGUA_IOA2_ROUTE_SPEAKER) && measureAcousticRoute(XIGUA_IOA2_ROUTE_RECEIVER) &&
            configureOutputRoute(initial) == 0;
        const bool stream = graph(AR_OP_GRAPH_STOP, AR_SG_CAPTURE);
        const bool source = graph(AR_OP_GRAPH_STOP, AR_SG_MIC);
        prepared = !(stream && source);
        const bool muted = xigua27_mic_hardware_set_muted(1) == 0;
        ok = ok && muted && !prepared && serveIOS();
        if (inputGraphTouched || captureRead != captureAsked) prepared = true;
    }
#endif

finish:
    if (voiceDemandEnabled && ordinaryGraphUncertain) {
        xigua_audio_capture_stats[7] = 0;
        return false;
    }
    bool closed = !microphoneOwner.uncertain;
    if (prepared) {
        const bool input = graph(AR_OP_GRAPH_STOP, AR_SG_CAPTURE);
        const bool device = graph(AR_OP_GRAPH_STOP, AR_SG_MIC);
        closed = input && device;
    }
    if (streamGraph) closed = graph(AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE) && closed;
    if (micGraph) closed = graph(AR_OP_GRAPH_CLOSE, AR_SG_MIC) && closed;
    if (handle && closed && !duplex)
        closed = command(packet, ar_unmap(packet, sizeof(packet), kPort, ++token, handle));
    if (closed) closed = duplex && voiceHandoffRequested
        ? microphoneRetainForVoice() : microphoneRelease();
    xigua_audio_capture_stats[7] = closed;
    xigua_audio_capture_stats[0] = ok && closed ? 5 : xigua_audio_capture_stats[0];
    return ok && closed;
}

#include "XiguaVoiceAmdbLoad.inc"
#include "XiguaVoiceFastrpc.inc"
#include "XiguaVoiceRpc.inc"
#include "XiguaVoiceGraphProbe.inc"
#include "XiguaVoiceDemand.inc"

bool cleanup() {
    if (voiceProbeUncertain || ordinaryGraphUncertain || voiceAmdbReferencesHeld() || voiceRpcUncertain || voiceRpcProcessHeld || voiceRpcPending) {
        xigua_audio_amp_stop();
        printf("XIGUA voice graph: operation=retain success=0 handle=%u\n", handle);
        return false;
    }
    if (selectedMode == 6) return xigua_audio_capture_stats[7] || !xigua_audio_capture_stats[0];
    xigua_audio_amp_stop();
    bool ok = selectedMode < 7 || !xigua_audio_capture_stats[0] || xigua_audio_capture_stats[7];
    if (graphTouched) {
        const bool a = graph(AR_OP_GRAPH_STOP, AR_SG_PLAY), b = graph(AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
        xigua_audio_pcm_stats[14] = (a ? 1 : 0) | (b ? 2 : 0); ok = a && b && ok;
    }
    if (streamOpen) {const bool r = graph(AR_OP_GRAPH_CLOSE, AR_SG_PLAY); if (r) xigua_audio_pcm_stats[9] |= 1; ok = r && ok;}
    if (speakerOpen) {const bool r = graph(AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER); if (r) xigua_audio_pcm_stats[9] |= 2; ok = r && ok;}
    if (inFlight) ok = false;
    if (handle && ok) {
        uint8_t b[GPR_MAX_PACKET];
        ok = command(b, ar_unmap(b, sizeof b, kPort, ++token, handle)); xigua_audio_pcm_stats[15] = ok ? 1 : -1;
    }
    if (ok) ok = microphoneRelease();
    /* Reserved DMA memory and stream mappings are retained until reset,
     * including a failed STOP/CLOSE. Never release a possibly live DSP buffer. */
    xigua_audio_amp_close();
    for (unsigned i = 0; i < 3; ++i) if (xigua_audio_pcm_stats[10] & (1u << i))
        xigua_audio_pcm_stats[22 + i] = readSmmu((plans[i].pages + plans[i].bank) * 4096 + 0x58);
    return ok;
}
// Keep cold initialization/diagnostics inside the retained text mapping.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "xigua-audio-pcm");
    __atomic_store_n(&workerRunning, 1u, __ATOMIC_RELEASE);
    bool ok = false;
    xigua_audio_pcm_stats[0] = 10;
    pcmTrace("pcm-start");
    if (!setupMemory()) goto done;
    pcmTrace("dma-ready");
    if (!progress()) goto done;
#if XIGUA_AUDIO_MAINLINE && (!defined(XIGUA_AUDIO_PARENT_POWER) || !XIGUA_AUDIO_PARENT_POWER)
    {
        // ADSP and the amplifier share audio's TCS2 sequentially. MPSS keeps1.
        xigua_audio_pcm_stats[0]=19;
        const uint64_t end=ms()+10000;
        while (!__atomic_load_n(&xigua_audio_adsp_proxy_ready,__ATOMIC_ACQUIRE) && ms()<end && !shuttingDown()) IOSleep(2);
        if (!__atomic_load_n(&xigua_audio_adsp_proxy_ready,__ATOMIC_ACQUIRE)) goto done;
    }
#endif
    xigua_audio_pcm_stats[0] = 20;
#if XIGUA_AUDIO_SERVICE
    if (selectedMode != 6) {
        const bool receiver = selectedMode == 5 || selectedMode == 8;
        pcmTrace("amp-configure");
        const int result = configureOutputRoute(receiver ? XIGUA_IOA2_ROUTE_RECEIVER : XIGUA_IOA2_ROUTE_SPEAKER);
        pcmTrace("amp-configured", result);
        if (result) goto done;
    }
#else
    if (selectedMode == 5) {
        if (xigua_audio_amp_configure(xiguaNxpReceiver, sizeof(xiguaNxpReceiver) / sizeof(*xiguaNxpReceiver),
                                      nullptr, 0)) goto done;
    } else if (selectedMode == 4 && xigua_audio_amp_configure(xiguaNxpLeft, sizeof(xiguaNxpLeft) / sizeof(*xiguaNxpLeft),
                                        xiguaNxpRight, sizeof(xiguaNxpRight) / sizeof(*xiguaNxpRight))) {
        goto done;
    }
#endif
    if (!progress()) goto done;
    xigua_audio_pcm_stats[0] = 50;
    if (!queueLock || !channel || !__atomic_load_n(&up, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&disconnected, __ATOMIC_ACQUIRE)) goto done;
    xigua_audio_pcm_stats[0] = 51;
    pcmTrace("channel-ready");
    if (!ready()) goto done;
    pcmTrace("apm-ready");
    if (const unsigned mode = voiceGraphProbeMode()) {
#if XIGUA_AUDIO_SERVICE
        if (mode == 3) {
            if (selectedMode < 7 || !publishService(selectedMode)) goto done;
            voiceDemandEnabled = true;
            ok = serveVoiceDemand();
            goto done;
        }
#endif
        if (!voiceGraphProbe(mode)) goto done;
#if XIGUA_AUDIO_SERVICE
        if (mode == 4 || mode == 5 || mode == 7 || mode == 8 || mode == 9) {
            if (selectedMode < 7 || !publishService(selectedMode)) goto done;
            voiceDemandEnabled = true;
            ok = serveVoiceDemand();
            goto done;
        }
        if (mode == 2 && (__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE) || shuttingDown())) {
            ok = true;
            goto done;
        }
        // The call selected the receiver amplifier profile. Return the
        // ordinary service to the physical route its startup state reports.
        if (mode == 2 && selectedMode >= 7 &&
            configureOutputRoute(selectedMode == 8 ? XIGUA_IOA2_ROUTE_RECEIVER : XIGUA_IOA2_ROUTE_SPEAKER)) goto done;
#endif
    }
#if !XIGUA_AUDIO_FUNCTIONAL_ONLY
    if (selectedMode == 6) {
        ok = captureMic();
        goto done;
    }
#endif
    pcmTrace("playback-graph");
    if (!openGraphs()) goto done;
    pcmTrace("playback-graph-ready");
#if XIGUA_AUDIO_FUNCTIONAL_ONLY
    ok=captureMic(true);
#elif XIGUA_AUDIO_SERVICE
    if (selectedMode >= 7) {
        if (acousticSelected()) {
            if (!tone() || !stopOutput()) goto done;
            graphTouched = false;
        }
        ok = captureMic(true);
    } else
#endif
#if !XIGUA_AUDIO_FUNCTIONAL_ONLY
    {
        ok = tone();
    }
#endif
done:
#if XIGUA_AUDIO_SERVICE
    if (selectedMode >= 7) withdrawService();
#endif
    const int32_t last = xigua_audio_pcm_stats[0];
    pcmTrace("cleanup", ok ? 0 : EIO);
    const bool closed = cleanup();
    pcmTrace("cleanup-result", closed ? 0 : EIO);
    xigua_audio_pcm_stats[0] = ok && closed ? 70 : -last;
    if (closed) xigua27_runtime_phase_end(recoveryPhase);
    __atomic_store_n(&workerRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread()); thread_block(THREAD_CONTINUE_NULL);
}
}
extern "C" void xigua_audio_modem_call_state(uint32_t state)
{
    __atomic_store_n(&voiceModemState, state, __ATOMIC_RELEASE);
}
extern "C" bool xigua_audio_pcm_owner_running(void)
{
    return __atomic_load_n(&workerRunning, __ATOMIC_ACQUIRE) != 0;
}
extern "C" void xigua_audio_modem_call_list(const uint32_t *calls, uint32_t count)
{
    if (!xigua_voice_calls_snapshot(voiceCalls, calls, count)) return;
    XiguaVoiceCall selected = {};
    const uint32_t state = xigua_voice_call_select(voiceCalls, &selected)
        ? selected.state : count ? calls[1] : 0;
    __atomic_store_n(&voiceModemState, state, __ATOMIC_RELEASE);
}
extern "C" int xigua_audio_pcm_prepare_channel(void)
{
    if (queueLock || channel) return EALREADY;
    queueLock = IOSimpleLockAlloc();
    if (!queueLock) return ENOMEM;
    static const ShengAdspClient client = {state, receive};
    channel = sheng_adsp_channel("adsp_apps", GPR_MAX_PACKET, 20, 1, &client, nullptr);
    if(channel&&(voiceGraphProbeMode()==8||voiceGraphProbeMode()==9)){
        __atomic_store_n(&voiceRpcEnabled,voiceGraphProbeMode()==9,__ATOMIC_RELEASE);
        (void)voicePrepareFastRpc();
    }
    return channel ? 0 : ENOMEM;
}

extern "C" bool xigua_audio_pcm_channel_ready(void)
{
    return __atomic_load_n(&up, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE);
}

extern "C" void xigua_audio_pcm_start(uint32_t mode, uint32_t phase) {
#if XIGUA_AUDIO_FUNCTIONAL_ONLY
    if(mode!=7&&mode!=8)return;
#elif XIGUA_AUDIO_SERVICE
    if (mode < 4 || mode > 8) return;
#else
    if (mode < 4 || mode > 6) return;
#endif
    selectedMode = mode;
    recoveryPhase = phase; xigua_audio_pcm_stats[30] = phase;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else xigua_audio_pcm_stats[0] = -1;
}
#if XIGUA_AUDIO_SERVICE
extern "C" int xigua_audio_prepare_service(void)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned length = 0;
    uint32_t enabled = 0, stage = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-audio-early-publish", &value, &length) != kSuccess ||
        !value || length != sizeof(enabled)) return ENODEV;
    memcpy(&enabled, value, sizeof(enabled));
    if (enabled != 1 || SecureDTGetProperty(chosen, "xigua27-audio-stage", &value, &length) != kSuccess ||
        !value || length != sizeof(stage)) return ENODEV;
    memcpy(&stage, value, sizeof(stage));
    if (stage != 7 && stage != 8) return ENODEV;
    return publishService(stage) ? 0 : EIO;
}
extern "C" void xigua_audio_request_service_stop(void)
{
    __atomic_store_n(&serviceStop, 1u, __ATOMIC_RELEASE);
}
extern "C" void xigua_audio_service_counters(uint64_t *played, uint64_t *captured, uint32_t *route)
{
    if (!__atomic_load_n(&g_xigua_ioa2_state.published, __ATOMIC_ACQUIRE)) return;
    *played = __atomic_load_n(&appOutFramesTotal, __ATOMIC_ACQUIRE);
    *captured = __atomic_load_n(&appInFramesTotal, __ATOMIC_ACQUIRE);
    *route = __atomic_load_n(&g_xigua_ioa2_state.active_route, __ATOMIC_ACQUIRE);
}
extern "C" void xigua_audio_report_app_io(const char *phase)
{
    if (!__atomic_load_n(&g_xigua_ioa2_state.published, __ATOMIC_ACQUIRE)) return;
    const uint32_t route = __atomic_load_n(&g_xigua_ioa2_state.active_route, __ATOMIC_ACQUIRE);
    const uint64_t clientOut = xigua_ioa2_client_output_pos(route);
    const uint64_t rd = __atomic_load_n(&outReadFrame, __ATOMIC_RELAXED);
    char line[288];
    const int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: app %s mixed=%llu speaker_peak=%u receiver_peak=%u "
        "input=%llu input_nonzero=%llu ioa2=spk:%u,rcvr:%u,mic:%u,act:%u,env:%u,apk:%u,ctrl:%u cpos=%llu rd=%llu gap=%lld gain=rx4_spk1\n",
        phase,
        (unsigned long long)__atomic_load_n(&appOutFramesTotal, __ATOMIC_RELAXED),
        __atomic_load_n(&appOutputPeak[0], __ATOMIC_RELAXED),
        __atomic_load_n(&appOutputPeak[1], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&appInFramesTotal, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&appInNonzeroTotal, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.speaker_starts, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.receiver_starts, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.mic_starts, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.actuator_starts, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.actuator_envelopes, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.actuator_peak, __ATOMIC_RELAXED),
        __atomic_load_n(&g_xigua_ioa2_state.control_sets, __ATOMIC_RELAXED),
        (unsigned long long)clientOut, (unsigned long long)rd,
        static_cast<long long>(clientOut - rd));
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
}
#endif
