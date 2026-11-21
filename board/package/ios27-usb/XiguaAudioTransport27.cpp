/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/systm.h>

extern "C" {
int xigua27_adsp_start(void);
void xigua27_adsp_request_stop(void);
uint32_t xigua27_adsp_finish_status(void);
void xigua_audio_gpr_start(void);
void vermeer_debug_append(const char *, int);
extern volatile int32_t native_adsp_stats[16], xigua_audio_gpr_stats[16];
extern uint32_t system_inshutdown;
void xigua27_audio_transport_probe(void);
}

namespace {
uint64_t deadline(unsigned seconds)
{
    uint64_t limit;
    clock_interval_to_deadline(seconds, NSEC_PER_SEC, &limit);
    return limit;
}

void report(const char *phase, int status, uint32_t stopped)
{
    char line[240];
    int length = snprintf(line, sizeof(line),
        "XIGUA27 audio: transport %s status=%d adsp_stage=%d adsp_error=%d "
        "gpr_state=%d queries=%d answers=%d token=%x stop_flags=%x\n",
        phase, status, native_adsp_stats[0], native_adsp_stats[1],
        xigua_audio_gpr_stats[0], xigua_audio_gpr_stats[1], xigua_audio_gpr_stats[2],
        static_cast<unsigned>(xigua_audio_gpr_stats[8]), stopped);
    if (length > 0 && static_cast<size_t>(length) < sizeof(line)) {
        vermeer_debug_append(line, length);
    }
}
}

extern "C" void xigua27_audio_transport_probe(void)
{
    int status = xigua27_adsp_start();
    report("start", status, 0);
    if (status) return;
    xigua_audio_gpr_start();

    const uint64_t limit = deadline(90);
    status = ETIMEDOUT;
    while (mach_absolute_time() < limit &&
           !__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) {
        const int adsp = native_adsp_stats[0], gpr = xigua_audio_gpr_stats[0];
        if (adsp < 0 || gpr < 0 || xigua27_adsp_finish_status()) {
            status = EIO;
            break;
        }
        if (adsp == 13 && gpr == 3 && xigua_audio_gpr_stats[2] > 0) {
            status = 0;
            break;
        }
        IOSleep(100);
    }
    report("apm-ready", status, 0);

    xigua27_adsp_request_stop();
    const uint64_t stopLimit = deadline(5);
    uint32_t stopped = xigua27_adsp_finish_status();
    while (!stopped && mach_absolute_time() < stopLimit) {
        IOSleep(100);
        stopped = xigua27_adsp_finish_status();
    }
    report("stop", stopped == 1 ? 0 : EIO, stopped);
}
