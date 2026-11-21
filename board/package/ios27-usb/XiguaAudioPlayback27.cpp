/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "XiguaRuntimePhases27.h"

extern "C" {
int xigua27_adsp_start(void);
void xigua27_adsp_request_stop(void);
uint32_t xigua27_adsp_finish_status(void);
void xigua_audio_pcm_start(uint32_t, uint32_t);
bool xigua_audio_pcm_owner_running(void);
#ifdef XIGUA27_AUDIO_EARLY_CHANNEL
int xigua27_adsp_start_with_client(int (*)(void));
int xigua_audio_pcm_prepare_channel(void);
bool xigua_audio_pcm_channel_ready(void);
#endif
void vermeer_debug_append(const char *, int);
extern volatile int32_t native_adsp_stats[16], xigua_audio_pcm_stats[32];
extern volatile uint32_t xigua_audio_pcm_amps[2][4];
extern volatile int32_t xigua_audio_amp_stats[24];
extern volatile uint64_t xigua_audio_pcm_fault;
#ifdef XIGUA27_AUDIO_CAPTURE
extern volatile uint64_t xigua_audio_capture_stats[8];
#endif
#ifdef XIGUA27_AUDIO_DUPLEX
void xigua_audio_request_service_stop(void);
void xigua27_adsp_retain_until_reset(void);
void xigua_audio_service_counters(uint64_t *, uint64_t *, uint32_t *);
extern volatile int32_t native_audio_service[8];
#ifdef XIGUA27_AUDIO_APP_IO
void xigua_audio_report_app_io(const char *);
#endif
#endif
extern uint32_t system_inshutdown;
void xigua27_audio_playback_probe(uint32_t stage);
}

namespace {
uint64_t deadline(unsigned seconds)
{
    uint64_t limit;
    clock_interval_to_deadline(seconds, NSEC_PER_SEC, &limit);
    return limit;
}

bool running(uint64_t limit)
{
    return mach_absolute_time() < limit &&
        !__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE);
}

void reportAdsp(const char *operation, int result)
{
    char line[160];
    int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: adsp %s result=%d stage=%d error=%d links=%x unknown=%d stop_flags=%x\n",
        operation, result, native_adsp_stats[0], native_adsp_stats[1],
        unsigned(native_adsp_stats[11]), native_adsp_stats[12], xigua27_adsp_finish_status());
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
}

void reportFailure()
{
    char line[280];
    int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: failure pcm=%d gpr=%d opcode=%x sent=%d done=%d "
        "smmu=%x mmio=%llx amp=%d/%d bus=%x phase=%d\n",
        xigua_audio_pcm_stats[0], xigua_audio_pcm_stats[1], unsigned(xigua_audio_pcm_stats[12]),
        xigua_audio_pcm_stats[4], xigua_audio_pcm_stats[5], unsigned(xigua_audio_pcm_stats[10]),
        (unsigned long long)xigua_audio_pcm_fault, xigua_audio_amp_stats[0],
        xigua_audio_pcm_stats[11], unsigned(xigua_audio_amp_stats[15]), xigua_audio_pcm_stats[31]);
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
#ifdef XIGUA27_AUDIO_CAPTURE
    n = snprintf(line, sizeof(line),
        "XIGUA27 audio: capture failure phase=%llu asked=%llu returned=%llu nonzero=%llu cleanup=%llu\n",
        xigua_audio_capture_stats[0], xigua_audio_capture_stats[1], xigua_audio_capture_stats[2],
        xigua_audio_capture_stats[5], xigua_audio_capture_stats[7]);
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
#endif
}

#ifdef XIGUA27_AUDIO_DUPLEX
uint32_t duplexOwner;
uint32_t duplexClosing; /* 0 running, 1 PCM quiesce, 2 subsystem shutdown */

struct DuplexLifetime {
    bool service;
    ~DuplexLifetime()
    {
        if (service) __atomic_store_n(&duplexOwner, 2u, __ATOMIC_RELEASE);
    }
};

void reportService(const char *phase, int error, uint32_t stopped)
{
    uint64_t played = 0, captured = 0;
    uint32_t route = 0;
    xigua_audio_service_counters(&played, &captured, &route);
    char line[260];
    int n = snprintf(line, sizeof(line),
        "XIGUA27 audio: service %s status=%d stage=%d published=%d opens=%d maps=%d "
        "requests=%d played=%llu captured=%llu route=%u stop_flags=%x\n",
        phase, error, xigua_audio_pcm_stats[0], native_audio_service[0], native_audio_service[1],
        native_audio_service[5], native_audio_service[3], played, captured, route, stopped);
    if (n > 0 && static_cast<size_t>(n) < sizeof(line)) vermeer_debug_append(line, n);
#ifdef XIGUA27_AUDIO_APP_IO
    xigua_audio_report_app_io(phase);
#endif
}
#endif

void report(uint32_t mode, int error, uint32_t stopped)
{
    if (error) reportFailure();
#ifdef XIGUA27_AUDIO_DUPLEX
    if (mode >= 7) {
        reportService("end", error, stopped);
        return;
    }
#endif
    char line[280];
#ifdef XIGUA27_AUDIO_CAPTURE
    if (mode == 6) {
        int length = snprintf(line, sizeof(line),
            "XIGUA27 audio: capture status=%d phase=%llu asked=%llu returned=%llu bytes=%llu "
            "peak=%llu nonzero=%llu energy=%llu cleanup=%llu stop_flags=%x\n",
            error, xigua_audio_capture_stats[0], xigua_audio_capture_stats[1], xigua_audio_capture_stats[2],
            xigua_audio_capture_stats[3], xigua_audio_capture_stats[4], xigua_audio_capture_stats[5],
            xigua_audio_capture_stats[6], xigua_audio_capture_stats[7], stopped);
        if (length > 0 && static_cast<size_t>(length) < sizeof(line)) vermeer_debug_append(line, length);
        return;
    }
#endif
    int length = snprintf(line, sizeof(line),
        "XIGUA27 audio: pcm route=%s status=%d stage=%d "
        "adsp=%d/%d smmu=%x faults=%x,%x,%x amp_status=%x,%x stop_flags=%x\n",
        mode == 4 ? "speaker" : "receiver", error, xigua_audio_pcm_stats[0],
        native_adsp_stats[0], native_adsp_stats[1], unsigned(xigua_audio_pcm_stats[10]),
        unsigned(xigua_audio_pcm_stats[22]), unsigned(xigua_audio_pcm_stats[23]),
        unsigned(xigua_audio_pcm_stats[24]), xigua_audio_pcm_amps[0][2],
        xigua_audio_pcm_amps[1][2], stopped);
    if (length > 0 && static_cast<size_t>(length) < sizeof(line)) vermeer_debug_append(line, length);
}
}

extern "C" void xigua27_audio_playback_probe(uint32_t stage)
{
#ifdef XIGUA27_AUDIO_DUPLEX
    const bool duplex = stage >= 7;
    if (duplex) __atomic_store_n(&duplexOwner, 1u, __ATOMIC_RELEASE);
    DuplexLifetime lifetime = {duplex};
#endif
#ifdef XIGUA27_AUDIO_EARLY_CHANNEL
    int result = xigua27_adsp_start_with_client(xigua_audio_pcm_prepare_channel);
#else
    int result = xigua27_adsp_start();
#endif
    reportAdsp("start", result);
    if (result) {
        report(stage, result, 0);
        return;
    }
    const uint64_t startupLimit = deadline(90);
    int adspStage = native_adsp_stats[0];
    while (running(startupLimit) && native_adsp_stats[0] >= 0 && !xigua27_adsp_finish_status()) {
#ifdef XIGUA27_AUDIO_EARLY_CHANNEL
        if (native_adsp_stats[0] >= 12 && xigua_audio_pcm_channel_ready()) break;
#else
        if (native_adsp_stats[0] >= 12) break;
#endif
        IOSleep(100);
        if (native_adsp_stats[0] != adspStage) {
            adspStage = native_adsp_stats[0];
            reportAdsp("startup", 0);
        }
    }

    uint32_t token = 0;
    bool linkReady = native_adsp_stats[0] >= 12 && !xigua27_adsp_finish_status();
#ifdef XIGUA27_AUDIO_EARLY_CHANNEL
    linkReady = linkReady && xigua_audio_pcm_channel_ready();
#endif
    result = linkReady ? EBUSY : EIO;
    while (result == EBUSY && running(startupLimit)) {
        result = xigua27_runtime_phase_begin("adsp", 30000, &token);
        if (result == EBUSY) IOSleep(100);
    }
    reportAdsp("pcm-phase", result);
    if (!result) {
        xigua_audio_pcm_start(stage, token);
        const uint64_t pcmLimit = deadline(60);
        int pcmStage;
        do {
            pcmStage = xigua_audio_pcm_stats[0];
            if (pcmStage < 0 || pcmStage == 70 || pcmStage >= 80) break;
            IOSleep(100);
        } while (running(pcmLimit));
#ifdef XIGUA27_AUDIO_DUPLEX
        if (duplex && xigua_audio_pcm_stats[0] >= 80) {
            reportService("ready", 0, 0);
#ifdef XIGUA27_AUDIO_APP_IO
            uint64_t nextReport = deadline(15);
#endif
            while (!__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE) &&
                   xigua_audio_pcm_owner_running() && !xigua27_adsp_finish_status()) {
#ifdef XIGUA27_AUDIO_APP_IO
                if (mach_absolute_time() >= nextReport) {
                    xigua_audio_report_app_io("running");
                    nextReport = deadline(15);
                }
#endif
                IOSleep(100);
            }
        }
#endif
        result = xigua_audio_pcm_stats[0] == 70 ? 0 :
                 xigua_audio_pcm_stats[0] < 0 ? EIO : ETIMEDOUT;
        if (result == ETIMEDOUT) {
            report(stage, result, 0);
            return; // The PCM owner retains its DMA until it stops or the watchdog resets.
        }
    }

    bool retainAdsp = false;
#ifdef XIGUA27_AUDIO_DUPLEX
    if (duplex && !result && __atomic_load_n(&duplexClosing, __ATOMIC_ACQUIRE) == 1) {
        const uint64_t limit = deadline(20);
        reportAdsp("pcm-quiesced", 0);
        while (running(limit) && __atomic_load_n(&duplexClosing, __ATOMIC_ACQUIRE) == 1 &&
               !xigua27_adsp_finish_status()) IOSleep(50);
    }
    // A scheduled SoC reboot can retain the firmware after every PCM graph
    // and its DMA mapping has acknowledged teardown. A live PAS shutdown
    // here caused the device to enter Sahara before the restart marker.
    retainAdsp = duplex && !result && __atomic_load_n(&duplexClosing, __ATOMIC_ACQUIRE) == 2;
    if (retainAdsp) xigua27_adsp_retain_until_reset();
#endif
    reportAdsp(retainAdsp ? "retain-request" : "stop-request", result);
    if (!retainAdsp) xigua27_adsp_request_stop();
    const uint64_t stopLimit = deadline(5);
    uint32_t stopped = xigua27_adsp_finish_status();
    while (!stopped && running(stopLimit)) {
        IOSleep(100);
        stopped = xigua27_adsp_finish_status();
    }
    const uint32_t expected = retainAdsp ? 9u : 1u;
    report(stage, result ? result : stopped == expected ? 0 : EIO, stopped);
}

#ifdef XIGUA27_AUDIO_DUPLEX
extern "C" void xigua27_audio_service_prepare_quiesce(void)
{
    uint32_t running = 0;
    if (__atomic_compare_exchange_n(&duplexClosing, &running, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        xigua_audio_request_service_stop();
}
extern "C" int xigua27_audio_service_quiesce(void)
{
    __atomic_store_n(&duplexClosing, 2u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&duplexOwner, __ATOMIC_ACQUIRE) != 1) return 0;
    xigua_audio_request_service_stop();
    const uint64_t limit = deadline(8);
    while (running(limit) && __atomic_load_n(&duplexOwner, __ATOMIC_ACQUIRE) == 1)
        IOSleep(50);
    return __atomic_load_n(&duplexOwner, __ATOMIC_ACQUIRE) == 2 ? 0 : ETIMEDOUT;
}
#endif
