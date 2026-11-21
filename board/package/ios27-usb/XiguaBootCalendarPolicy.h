/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_BOOT_CALENDAR_POLICY_H
#define XIGUA_BOOT_CALENDAR_POLICY_H
#include <stdint.h>

/* A fresh host handoff fills a missing calendar only. Preserve an existing
 * plausible RTC/user clock and leave monotonic time and watchdogs alone. */
static int xigua_boot_calendar_target(uint64_t seed, uint64_t elapsed_ns,
                                     uint64_t current, uint64_t *seconds,
                                     uint32_t *microseconds) {
    const uint64_t first = 1577836800ULL; /* 2020-01-01 UTC */
    const uint64_t last = 4102444800ULL;  /* 2100-01-01 UTC */
    if (!seconds || !microseconds || seed < first || seed >= last ||
        current >= first || elapsed_ns > 600000000000ULL) return 0;
    uint64_t target = seed + elapsed_ns / 1000000000ULL;
    if (target >= last) return 0;
    *seconds = target;
    *microseconds = (uint32_t)((elapsed_ns % 1000000000ULL) / 1000ULL);
    return 1;
}
#endif
