/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// SM8550 EPSS CPU DVFS + L3 governor for xigua (modeled on UniXNU-sheng CpuFreqProbe
// mode 4, using xigua's captured EPSS LUT fingerprints and OnePlus full-core boost filter).
// Also defines PE_builtin_boot_args to disable DEVELOPMENT-only scheduler/interrupt/madvise
// validation overhead without consuming the 1024-byte boot-args line.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
// Overrides weak empty PE_builtin_boot_args in XNU bootargs.o.
// Command-line boot-args always take precedence over PE_builtin_boot_args.
char PE_builtin_boot_args[] =
    "sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x11040";

// XNU kernel helpers verified in native-gpu-sync:
// _processor_idle accesses &p->pr_recount at offset 0x598.
void *cpu_to_processor(int cpu);
void recount_processor_usage(void *pr_recount, void *usage, uint64_t *idle);

extern volatile uint32_t native_adreno_method_stats[20][4] __attribute__((weak_import));
extern volatile uint64_t xigua27_hid_accepted_reports __attribute__((weak_import));
extern volatile int32_t xigua27_battery_temp_centi_c __attribute__((weak_import));

volatile uint32_t xigua27_cpufreq_stage;
// Per domain over last 10 s: level changes, mean MHz, mean busy % of busiest CPU
volatile uint32_t xigua27_cpufreq_gov[9];
volatile uint32_t xigua27_cpufreq_boosts;
volatile uint32_t xigua27_cpufreq_frame[2];
volatile uint32_t xigua27_cpufreq_l3_mhz;

void xigua27_cpufreq_start(void);
}

namespace {
constexpr uint64_t kEpssPhysBase = 0x17d90000ull; // 0x0000: L3, 0x1000..0x3000: domains 0..2
constexpr uint64_t kEpssSpan = 0x4000ull;
constexpr uint32_t kRegEnable = 0x0;
constexpr uint32_t kRegDomainState = 0x20;
constexpr uint32_t kRegL3Vote = 0x90;
constexpr uint32_t kRegDcvsCtrl = 0xb0;
constexpr uint32_t kRegFreqLut = 0x100;
constexpr uint32_t kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;
constexpr unsigned kDomainCpus[3] = {3, 4, 1};
int gCpuDomain[8] = {0, 0, 0, 1, 1, 1, 1, 2};
uint32_t gCpuReg[8] = {0x000, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700};

void resolveCpuDomains()
{
    for (unsigned c = 0; c < 8; ++c) {
        char path[24];
        snprintf(path, sizeof(path), "/cpus/cpu%u", c);
        DTEntry entry;
        const void *val = nullptr;
        unsigned len = 0;
        if (SecureDTLookupEntry(nullptr, path, &entry) == kSuccess &&
            SecureDTGetProperty(entry, "reg", &val, &len) == kSuccess &&
            val && len >= sizeof(uint32_t)) {
            uint32_t reg = 0;
            memcpy(&reg, val, sizeof(reg));
            gCpuReg[c] = reg;
            const unsigned aff1 = (reg >> 8) & 0xffu;
            if (aff1 <= 2u) gCpuDomain[c] = 0;
            else if (aff1 <= 6u) gCpuDomain[c] = 1;
            else if (aff1 == 7u) gCpuDomain[c] = 2;
        }
    }
}
constexpr uint32_t kDomainFingerprints[3] = {0x6e13adce, 0x2519de9a, 0x0585f042};
constexpr uintptr_t kProcessorRecountOffset = 0x598;

struct DomainState {
    uintptr_t va;
    unsigned count;
    uint8_t index[kLutEntries];
    uint32_t khz[kLutEntries];
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
    bool ready;
};

IOMemoryMap *gEpssMap;
DomainState gDomain[3];
uintptr_t gL3Va;
unsigned gL3Count;
uint8_t gL3Index[kLutEntries];
uint32_t gL3KHz[kLutEntries];
unsigned gL3Cur;
uint32_t gCapKHz;
uint32_t gFloorKHz;
unsigned gBoostMs = 750;
unsigned gFrameMs = 250;
unsigned gFramePct = 65;
bool gDynamicGov = true;

uint32_t rd32(uintptr_t base, uint32_t reg)
{
    const uint32_t v = *reinterpret_cast<volatile const uint32_t *>(base + reg);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

void wr32(uintptr_t base, uint32_t reg, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t lutKHz(uint32_t row)
{
    return (row >> 30) ? kXoKHz * (row & 0xffu) : kGpllHalfKHz;
}

uint64_t cpuIdleMach(int cpu)
{
    void *p = cpu_to_processor(cpu);
    if (!p) return 0;
    uint64_t usage[32] = {};
    uint64_t idle = 0;
    recount_processor_usage(reinterpret_cast<uint8_t *>(p) + kProcessorRecountOffset, usage, &idle);
    return idle;
}

bool buildDomainLevels(unsigned d)
{
    DomainState &dom = gDomain[d];
    dom.count = 0;
    if (!dom.va || !(rd32(dom.va, kRegEnable) & 1u)) return false;

    uint32_t raw[kLutEntries] = {};
    uint32_t khz[kLutEntries] = {};
    unsigned rows = 0;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t r = rd32(dom.va, kRegFreqLut + i * 4u);
        const uint32_t k = lutKHz(r);
        if (i > 0 && k == prev) break;
        if (!k || (i > 0 && k <= prev)) return false;
        raw[rows] = r;
        khz[rows] = k;
        prev = k;
        ++rows;
    }
    if (!rows) return false;

    // Verify FNV-1a LUT fingerprint against captured xigua hardware table.
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < rows; ++i) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            h = (h ^ ((raw[i] >> shift) & 255u)) * 16777619u;
    }
    if (h != kDomainFingerprints[d]) {
        IOLog("XIGUA27 CPUFREQ: domain %u LUT fingerprint mismatch 0x%08x != 0x%08x\n",
              d, h, kDomainFingerprints[d]);
        return false;
    }

    // OnePlus EPSS marks any row with core-count < row 0's core-count as BOOST
    // (domain 1 has full_cores=5, while 2.803 GHz is count=4). Never exceed inherited
    // requested cap or non-boost full-core rows.
    const unsigned fullCores = (raw[0] >> 16) & 7u;
    if (!fullCores) return false;

    uint32_t inheritedCap = UINT32_MAX;
    const bool perCore = (rd32(dom.va, kRegDcvsCtrl) & 1u) != 0;
    const unsigned slots = perCore ? kDomainCpus[d] : 1u;
    for (unsigned c = 0; c < slots; ++c) {
        const uint32_t req = rd32(dom.va, kRegPerfState + c * 4u);
        if (req < rows && khz[req] && khz[req] < inheritedCap) inheritedCap = khz[req];
    }
    if (gCapKHz && gCapKHz < inheritedCap) inheritedCap = gCapKHz;

    for (unsigned i = 0; i < rows; ++i) {
        // Domain 2 (single Prime Cortex-X3) has UEFI-requested single-core turbo
        // row (3187.2 MHz, cores=1) which hardware EPSS safely throttles when all
        // big cores are active. Allow it up to inheritedCap on domain 2.
        if (d != 2 && ((raw[i] >> 16) & 7u) < fullCores) continue;
        if (khz[i] > inheritedCap) continue;
        dom.index[dom.count] = static_cast<uint8_t>(i);
        dom.khz[dom.count] = khz[i];
        ++dom.count;
    }
    if (!dom.count) return false;

    unsigned first = 0;
    while (first + 1 < dom.count && dom.khz[first] < gFloorKHz) ++first;
    if (first) {
        for (unsigned i = first; i < dom.count; ++i) {
            dom.khz[i - first] = dom.khz[i];
            dom.index[i - first] = dom.index[i];
        }
        dom.count -= first;
    }
    dom.preKHz = (rd32(dom.va, kRegDomainState) & 0xffu) * kXoKHz;
    return dom.count > 0;
}

void setDomainLevel(unsigned d, unsigned at)
{
    DomainState &dom = gDomain[d];
    const uint32_t level = dom.index[at];
    wr32(dom.va, kRegPerfState, level);
    if (rd32(dom.va, kRegDcvsCtrl) & 1u) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c)
            wr32(dom.va, kRegPerfState + c * 4u, level);
    }
    dom.voted = int(level);
    dom.votedKHz = dom.khz[at];
}

void initL3Levels()
{
    gL3Count = 0;
    if (!gL3Va || !(rd32(gL3Va, kRegEnable) & 1u)) return;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t r = rd32(gL3Va, kRegFreqLut + i * 4u);
        const uint32_t k = lutKHz(r);
        if (i > 0 && k == prev) break;
        if (!k || (i > 0 && k <= prev)) break;
        prev = k;
        if (gCapKHz && k > gCapKHz) continue;
        gL3Index[gL3Count] = static_cast<uint8_t>(i);
        gL3KHz[gL3Count] = k;
        ++gL3Count;
    }
    if (gL3Count > 0) {
        gL3Cur = gL3Count - 1;
        wr32(gL3Va, kRegL3Vote, uint32_t(gL3Index[gL3Cur]));
        xigua27_cpufreq_l3_mhz = gL3KHz[gL3Cur] / 1000u;
    }
}

void setL3Level(unsigned at)
{
    if (!gL3Va || !gL3Count) return;
    if (at >= gL3Count) at = gL3Count - 1;
    if (at == gL3Cur) return;
    gL3Cur = at;
    wr32(gL3Va, kRegL3Vote, uint32_t(gL3Index[at]));
    xigua27_cpufreq_l3_mhz = gL3KHz[at] / 1000u;
}

uint32_t thermalCapKHzForDomain(unsigned d, int32_t tempCentiC)
{
    // Battery temperature soft thermal envelope: prevents SM8550 from cooking into
    // hardware LMh emergency throttle cliff while preserving responsive 120 Hz UI.
    if (tempCentiC >= 4750) {
        if (d == 0) return 1300000u;
        if (d == 1) return 1800000u;
        return 2000000u;
    }
    if (tempCentiC >= 4450) {
        if (d == 0) return 1450000u;
        if (d == 1) return 2050000u;
        return 2350000u;
    }
    if (tempCentiC >= 4150) {
        if (d == 1) return 2450000u;
        if (d == 2) return 2800000u;
    }
    return 0u;
}

void governorThread(void *, wait_result_t)
{
    initL3Levels();
    uint64_t lastIdle[8] = {};
    uint64_t lastT = mach_absolute_time();
    for (unsigned c = 0; c < 8; ++c) lastIdle[c] = cpuIdleMach(int(c));

    unsigned cur[3] = {}, down[3] = {}, quiet[3] = {};
    unsigned l3Down = 0;
    uint64_t boostAbs = 0, boostEnd = 0;
    nanoseconds_to_absolutetime(uint64_t(gBoostMs) * 1000000ull, &boostAbs);
    uint64_t touches = &xigua27_hid_accepted_reports ?
        __atomic_load_n(&xigua27_hid_accepted_reports, __ATOMIC_ACQUIRE) : 0;

    uint64_t frameAbs = 0, frameEnd = 0;
    nanoseconds_to_absolutetime(uint64_t(gFrameMs) * 1000000ull, &frameAbs);
    uint32_t submits = &native_adreno_method_stats ? (native_adreno_method_stats[5][0] + native_adreno_method_stats[19][0]) : 0;
    uint32_t recent = 0;

    uint64_t winNs = 0, khzNs[3] = {}, hwKhzNs[3] = {}, busyNs[3] = {}, cpuBusyNs[8] = {};
    uint32_t changes[3] = {};
    bool announced = false;
    bool prevIdle = false;
    unsigned reports = 0;

    for (;;) {
        IOSleep(prevIdle ? 12 : 8);
        const uint64_t t = mach_absolute_time();
        const uint64_t dt = t - lastT;
        lastT = t;
        if (!dt) continue;

        if (boostAbs && &xigua27_hid_accepted_reports) {
            const uint64_t nowTouches = __atomic_load_n(&xigua27_hid_accepted_reports, __ATOMIC_ACQUIRE);
            if (nowTouches != touches) {
                touches = nowTouches;
                if (t >= boostEnd) xigua27_cpufreq_boosts = xigua27_cpufreq_boosts + 1;
                boostEnd = t + boostAbs;
            }
        }
        if (frameAbs && &native_adreno_method_stats) {
            const uint32_t nowSubmits = native_adreno_method_stats[5][0] + native_adreno_method_stats[19][0];
            recent = ((recent << 1) | (nowSubmits != submits ? 1u : 0u)) & 15u;
            submits = nowSubmits;
            if (__builtin_popcount(recent) >= 2) {
                if (t >= frameEnd) xigua27_cpufreq_frame[0] = xigua27_cpufreq_frame[0] + 1;
                frameEnd = t + frameAbs;
            }
        }
        const bool framing = t < frameEnd;
        if (framing) xigua27_cpufreq_frame[1] = xigua27_cpufreq_frame[1] + 1;
        const bool boost = t < boostEnd;

        uint64_t busy[3] = {}, cpuBusy[8] = {};
        for (unsigned c = 0; c < 8; ++c) {
            const uint64_t idle = cpuIdleMach(int(c));
            const uint64_t di = idle >= lastIdle[c] ? idle - lastIdle[c] : 0;
            lastIdle[c] = idle;
            const uint64_t b = di >= dt ? 0 : (dt - di) * 1000ull / dt;
            cpuBusy[c] = b;
            const int d = gCpuDomain[c];
            if (b > busy[d]) busy[d] = b;
        }

        uint64_t ns = 0;
        absolutetime_to_nanoseconds(dt, &ns);
        winNs += ns;
        for (unsigned c = 0; c < 8; ++c) cpuBusyNs[c] += (cpuBusy[c] * ns) / 10ull;

        const int32_t batTemp = &xigua27_battery_temp_centi_c ?
            __atomic_load_n(&xigua27_battery_temp_centi_c, __ATOMIC_RELAXED) : 0;
        bool allReady = true;
        bool allAtFloor = true;
        unsigned maxDemandPct = 0;
        for (unsigned d = 0; d < 3; ++d) {
            DomainState &dom = gDomain[d];
            if (!dom.ready) {
                if (buildDomainLevels(d)) {
                    cur[d] = dom.count - 1;
                    setDomainLevel(d, cur[d]);
                    dom.ready = true;
                } else {
                    allReady = false;
                    allAtFloor = false;
                    continue;
                }
            }
            unsigned maxAllowed = dom.count - 1;
            const uint32_t thermCap = thermalCapKHzForDomain(d, batTemp);
            if (thermCap) {
                while (maxAllowed > 0 && dom.khz[maxAllowed] > thermCap) --maxAllowed;
            }
            unsigned want = maxAllowed;
            if (gDynamicGov) {
                if (busy[d] < 850) {
                    const uint64_t need = uint64_t(dom.khz[cur[d]]) * busy[d] * 125ull / 100000ull;
                    want = 0;
                    while (want + 1 <= maxAllowed && dom.khz[want] < need) ++want;
                }
                if (framing) {
                    while (want + 1 <= maxAllowed &&
                           uint64_t(dom.khz[want]) * 100ull < uint64_t(dom.khz[maxAllowed]) * gFramePct)
                        ++want;
                }
                if (d > 0) {
                    quiet[d] = busy[d] < 100 ? quiet[d] + 1 : 0;
                    if (boost) {
                        // Touch boost to 90% of maxAllowed for snappy 120 Hz gestures & app launches.
                        while (want + 1 <= maxAllowed &&
                               uint64_t(dom.khz[want]) * 100ull < uint64_t(dom.khz[maxAllowed]) * 90ull)
                            ++want;
                    } else if (quiet[d] < 6) {
                        while (want + 1 <= maxAllowed && dom.khz[want] * 2u < dom.khz[maxAllowed]) ++want;
                    }
                }
                if (want > maxAllowed) want = maxAllowed;
            }
            if (want > cur[d]) {
                cur[d] = want;
                down[d] = 0;
                setDomainLevel(d, want);
                ++changes[d];
            } else if (want < cur[d]) {
                if (++down[d] >= 3) {
                    cur[d] = want;
                    down[d] = 0;
                    setDomainLevel(d, want);
                    ++changes[d];
                }
            } else {
                down[d] = 0;
            }
            if (cur[d] > 0 || busy[d] >= 150) allAtFloor = false;
            const unsigned pct = dom.khz[dom.count - 1] ?
                unsigned(uint64_t(dom.khz[cur[d]]) * 100ull / dom.khz[dom.count - 1]) : 0;
            if (pct > maxDemandPct) maxDemandPct = pct;
            const uint32_t hwKHz = (rd32(dom.va, kRegDomainState) & 0xffu) * kXoKHz;
            khzNs[d] += uint64_t(dom.khz[cur[d]] / 1000u) * ns;
            hwKhzNs[d] += uint64_t(hwKHz / 1000u) * ns;
            busyNs[d] += (busy[d] * ns) / 10ull;
        }
        // Scale L3 dynamically with active CPU demand instead of pinning 1804 MHz forever.
        if (gDynamicGov && gL3Count > 1) {
            unsigned wantL3 = 0;
            if (boost || framing || maxDemandPct >= 85) {
                wantL3 = gL3Count - 1;
            } else {
                wantL3 = (maxDemandPct * (gL3Count - 1) + 50u) / 100u;
                if (wantL3 >= gL3Count) wantL3 = gL3Count - 1;
            }
            if (wantL3 > gL3Cur) {
                l3Down = 0;
                setL3Level(wantL3);
            } else if (wantL3 < gL3Cur) {
                if (++l3Down >= 4) {
                    l3Down = 0;
                    setL3Level(wantL3);
                }
            } else {
                l3Down = 0;
            }
        }
        prevIdle = gDynamicGov && allReady && allAtFloor && !boost && !framing;

        if (allReady && !announced) {
            announced = true;
            xigua27_cpufreq_stage = 2;
            IOLog("XIGUA27 CPUFREQ: active gov=%u L3=%u..%uMHz(%u) d0=%u..%uMHz(%u) d1=%u..%uMHz(%u) d2=%u..%uMHz(%u) "
                  "dom=%d,%d,%d|%d,%d,%d,%d,%d\n",
                  gDynamicGov ? 1u : 0u,
                  gL3Count ? gL3KHz[0] / 1000u : 0u,
                  gL3Count ? gL3KHz[gL3Count - 1] / 1000u : 0u, gL3Count,
                  gDomain[0].khz[0] / 1000u, gDomain[0].khz[gDomain[0].count - 1] / 1000u, gDomain[0].count,
                  gDomain[1].khz[0] / 1000u, gDomain[1].khz[gDomain[1].count - 1] / 1000u, gDomain[1].count,
                  gDomain[2].khz[0] / 1000u, gDomain[2].khz[gDomain[2].count - 1] / 1000u, gDomain[2].count,
                  gCpuDomain[0], gCpuDomain[1], gCpuDomain[2],
                  gCpuDomain[3], gCpuDomain[4], gCpuDomain[5], gCpuDomain[6], gCpuDomain[7]);
        }

        if (winNs >= 10000000000ull) {
            uint32_t cpuPct[8] = {};
            uint32_t hwMHz[3] = {};
            for (unsigned c = 0; c < 8; ++c) {
                cpuPct[c] = uint32_t(cpuBusyNs[c] / winNs);
                cpuBusyNs[c] = 0;
            }
            for (unsigned d = 0; d < 3; ++d) {
                xigua27_cpufreq_gov[d * 3] = changes[d];
                xigua27_cpufreq_gov[d * 3 + 1] = uint32_t(khzNs[d] / winNs);
                xigua27_cpufreq_gov[d * 3 + 2] = uint32_t(busyNs[d] / winNs);
                hwMHz[d] = uint32_t(hwKhzNs[d] / winNs);
                changes[d] = 0;
                khzNs[d] = 0;
                hwKhzNs[d] = 0;
                busyNs[d] = 0;
            }
            winNs = 0;
            if (reports < 30) {
                ++reports;
                IOLog("XIGUA27 CPUFREQ: 10s d0=%u/%uMHz(%u%%,%u) d1=%u/%uMHz(%u%%,%u) d2=%u/%uMHz(%u%%,%u) L3=%uMHz temp=%d "
                      "cpus=%u,%u,%u|%u,%u,%u,%u|%u boosts=%u frame=%u/%u\n",
                      xigua27_cpufreq_gov[1], hwMHz[0], xigua27_cpufreq_gov[2], xigua27_cpufreq_gov[0],
                      xigua27_cpufreq_gov[4], hwMHz[1], xigua27_cpufreq_gov[5], xigua27_cpufreq_gov[3],
                      xigua27_cpufreq_gov[7], hwMHz[2], xigua27_cpufreq_gov[8], xigua27_cpufreq_gov[6],
                      xigua27_cpufreq_l3_mhz, batTemp,
                      cpuPct[0], cpuPct[1], cpuPct[2],
                      cpuPct[3], cpuPct[4], cpuPct[5], cpuPct[6], cpuPct[7],
                      xigua27_cpufreq_boosts,
                      xigua27_cpufreq_frame[0], xigua27_cpufreq_frame[1]);
            }
        }
    }
}
} // namespace

extern "C" void xigua27_cpufreq_start(void)
{
    static uint32_t started;
    unsigned enabled = 1;
    PE_parse_boot_argn("x27-cpufreq", &enabled, sizeof(enabled));
    if (!enabled) return;
    uint32_t zero = 0;
    if (!__atomic_compare_exchange_n(&started, &zero, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    unsigned capMHz = 0, minMHz = 0, boostMs = 750, frameMs = 250, framePct = 65, dynGov = 1;
    PE_parse_boot_argn("x27-cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("x27-cpufreq-min", &minMHz, sizeof(minMHz));
    PE_parse_boot_argn("x27-cpufreq-boost-ms", &boostMs, sizeof(boostMs));
    PE_parse_boot_argn("x27-cpufreq-frame-ms", &frameMs, sizeof(frameMs));
    PE_parse_boot_argn("x27-cpufreq-frame-pct", &framePct, sizeof(framePct));
    PE_parse_boot_argn("x27-cpufreq-gov", &dynGov, sizeof(dynGov));
    gCapKHz = capMHz * 1000u;
    gFloorKHz = minMHz * 1000u;
    gBoostMs = boostMs;
    gFrameMs = frameMs;
    gFramePct = framePct > 100 ? 100 : framePct;
    gDynamicGov = (dynGov == 1);

    IODeviceMemory *mem = IODeviceMemory::withRange(kEpssPhysBase, kEpssSpan);
    gEpssMap = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!gEpssMap) {
        xigua27_cpufreq_stage = 0xdead;
        IOLog("XIGUA27 CPUFREQ: EPSS map failed\n");
        return;
    }
    const uintptr_t base = static_cast<uintptr_t>(gEpssMap->getVirtualAddress());
    gL3Va = base;
    for (unsigned d = 0; d < 3; ++d) {
        gDomain[d].va = base + 0x1000u * (d + 1u);
        gDomain[d].voted = -1;
    }
    resolveCpuDomains();
    xigua27_cpufreq_stage = 1;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(governorThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        xigua27_cpufreq_stage = 0xdead;
    }
}
