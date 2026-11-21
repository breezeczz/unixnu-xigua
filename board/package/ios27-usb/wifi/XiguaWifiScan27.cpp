// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include "nw_abi.h"

namespace {
constexpr uint64_t kTimeoutMs = 120000;

bool waiting;
uint64_t requestedAt;
uint32_t scansBefore;
bool callbackSeen;

void scanDone()
{
    callbackSeen = true;
}

const nw_wifi_events events = {scanDone, nullptr, nullptr, nullptr};

void recordScan(uint64_t elapsed)
{
    unsigned bands[2] = {};
    const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; ++i) {
        nw_bss_info result = {};
        if (nw_wifi_bss_get(i, &result) || result.age_ms > elapsed) {
            continue;
        }
        if (result.freq_mhz >= 2412 && result.freq_mhz <= 2484) {
            ++bands[0];
        } else if (result.freq_mhz >= 5000 && result.freq_mhz <= 5895) {
            ++bands[1];
        }
    }
    printf("XIGUA27 WIFI: BSS observed 2.4GHz=%u 5GHz=%u scans=%u error=%d\n",
           bands[0], bands[1], nw_wifi_stats.scans - scansBefore, nw_wifi_stats.last_err);
}
}

// Register before the worker's first step. nw_sta_ready queues the first
// wildcard scan as soon as firmware supplies the station interface.
extern "C" void xigua27_wifi_scan_begin(uint64_t now)
{
    nw_wifi_set_events(&events);
    scansBefore = nw_wifi_stats.scans;
    requestedAt = now;
    callbackSeen = false;
    waiting = true;
}

extern "C" void xigua27_wifi_scan_tick(uint64_t now)
{
    if (!waiting) {
        return;
    }
    const uint64_t elapsed = now - requestedAt;
    if (callbackSeen || nw_wifi_stats.scans != scansBefore) {
        recordScan(elapsed);
        waiting = false;
    } else if (elapsed >= kTimeoutMs) {
        printf("XIGUA27 WIFI: scan timeout driver_stage=%u error=%d\n",
               nw_wifi_stats.stage, nw_wifi_stats.last_err);
        waiting = false;
    }
}
