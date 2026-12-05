/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraClocks.h"
#include "XiguaRearCameraRegisters.h"

#ifdef XIGUA_CAM_VERBOSE_LOG
#define CLOCK_LOG(...) printf(__VA_ARGS__)
#else
#define CLOCK_LOG(...) do {} while (0)
#endif
#ifdef XIGUA27_MODEM_RUNTIME
#include <IOKit/IOLib.h>
#include <mach/mach_time.h>
extern boolean_t PE_parse_boot_argn(const char *, void *, int);
#else
#include <stdlib.h>
#endif

/* PJA110 CAMCC clocks for the low-SVS PHY2, CPAS, CSID0 and IFE0 paths.
 * Register locations, source selectors and divider encodings were resolved
 * from the live FDT and pinned OnePlus Kalama CAMCC and Lucid OLE drivers. */
enum {
    Camcc = 0x0ade0000,
    Pll3Offset = 0x3000,
    CoreAhbGate = 0x0adf406c,
    PllMode = 0,
    PllOpmode = 4,
    PllL = 0x10,
    PllAlpha = 0x14,
    PllUser = 0x18,
    PllUserUpper = 0x1c,
    PllConfig = 0x20,
    PllConfigUpper = 0x24,
    PllConfigUpper1 = 0x28,
    PllTestUpper = 0x30,
    PllTestUpper1 = 0x34,
    PllTestUpper2 = 0x38,
    PllReset = 1u << 2,
    PllOutput = 1,
    PllOutputMask = 7,
    PllFsm = 1u << 20,
    PllVoteRun = 1u << 25,
    PllPostDividerMask = (15u << 10) | (15u << 14),
    RcgHardwareControl = 1u << 20,
};
static const uint32_t PllLocked = UINT32_C(1) << 31;
static const uint32_t GdscOn = UINT32_C(1) << 31;
static const uint32_t RcgOff = UINT32_C(1) << 31;

static bool domain_ready(const XiguaRearCameraBoardIo *io, uintptr_t address)
{
    uint32_t control, status;
    return io->read(io->context, address, &control) && (control & GdscOn) &&
        io->read(io->context, address + 4, &status) && (status & (1u << 16));
}

#ifdef __APPLE__
#define CLK_TBL __attribute__((section("__DATA,__camtbl")))
#else
#define CLK_TBL
#endif

typedef struct { uint8_t offset; uint32_t value; } PllFixedReg;
static const PllFixedReg CLK_TBL kPllFixedSetup[7] = {
    {PllConfig, 0x20485699}, {PllConfigUpper, 0x00182261},
    {PllConfigUpper1, 0x82aa299c}, {PllUserUpper, 5},
    {PllTestUpper, 3}, {PllTestUpper1, 0x00009000}, {PllTestUpper2, 0x00000034},
};

static bool pll_on(XiguaRearCameraRegisters *registers, uintptr_t base,
    uint32_t integer, uint32_t alpha, uint32_t postdiv)
{
    const XiguaRearCameraBoardIo *io = registers->io;
    uint32_t mode, opmode, user, l, fraction;
    if (!io->read(io->context, base + PllMode, &mode) ||
        !io->read(io->context, base + PllOpmode, &opmode) ||
        !io->read(io->context, base + PllUser, &user) ||
        !io->read(io->context, base + PllL, &l) ||
        !io->read(io->context, base + PllAlpha, &fraction))
        return false;
    CLOCK_LOG("X27CAM CAMCC PLL addr=%08lx mode=%08x opmode=%08x user=%08x l=%08x alpha=%08x\n",
        (unsigned long)base, mode, opmode, user, l, fraction);
    if (opmode == 1 && (mode & (PllOutput | PllLocked)) == (PllOutput | PllLocked))
        return (l & 0xffffu) == integer && fraction == alpha &&
            (user & (PllPostDividerMask | PllOutputMask)) == (postdiv | PllOutputMask);
    if (opmode || (mode & (PllFsm | PllOutput | PllLocked)) || (user & PllVoteRun))
        return false;

    const bool cold_pll3 = base == Camcc + Pll3Offset && l == 0;
    unsigned before_setup = registers->count;
    bool configured =
        xigua_camera_set(registers, base + PllL, UINT32_MAX, 0x44440000u | integer, 0) &&
        xigua_camera_set(registers, base + PllAlpha, UINT32_MAX, alpha, 0) &&
        xigua_camera_set(registers, base + PllUser, UINT32_MAX, postdiv, 0);
    for (unsigned i = 0; i < 7 && configured; ++i)
        configured = xigua_camera_set(registers, base + kPllFixedSetup[i].offset, UINT32_MAX, kPllFixedSetup[i].value, 0);
    /* OnePlus initializes an unconfigured PLL3 at clock-controller probe
     * and leaves the calibration in standby. */
    if (cold_pll3)
        registers->count = before_setup;
    if (!configured)
        return false;
    if (!xigua_camera_set(registers, base + PllMode, PllReset, PllReset, 0))
        return false;
    /* The vendor's PLL3 uses standby with RESET_N released. Keep the
     * initial reset release only for the PLL3 we just initialized. */
    if (cold_pll3)
        registers->count = before_setup;
    unsigned before = registers->count;
    bool running = xigua_camera_set(registers, base + PllOpmode, UINT32_MAX, 1, 0);
    if (registers->count != before) {
        XiguaRearCameraRegisterChange *change = &registers->changes[before];
        if (base == Camcc + Pll3Offset && before == before_setup) {
            /* The vendor ends PLL3 disable with the STANDBY write.
             * Follow that sequence when no PLL3 settings remain to restore. */
            change->restore_write_only = true;
        } else if (base != Camcc + Pll3Offset) {
            change->restore_address = base + PllMode;
            change->restore_mask = PllLocked;
        }
    }
    return running && xigua_camera_wait(io, base + PllMode, PllLocked, PllLocked) &&
        xigua_camera_set(registers, base + PllUser, PllOutputMask, PllOutputMask, 0) &&
        xigua_camera_set(registers, base + PllMode, PllOutput, PllOutput, 0);
}

static bool set_root(XiguaRearCameraRegisters *registers, uintptr_t cmd, uint32_t rate)
{
    const XiguaRearCameraBoardIo *io = registers->io;
    uint32_t state, config;
    if (!io->read(io->context, cmd, &state) || (state & XiguaCameraRcgUpdate) ||
        !io->read(io->context, cmd + XiguaCameraRcgConfig, &config))
        return false;
    uint32_t current = config & (XiguaCameraRcgRateMask & ~RcgHardwareControl);
    /* An inherited HID value of zero bypasses the divider and is unity. */
    if ((current & 0x1fu) == 0)
        current |= 1;
    if (current == rate)
        return true;
    if (!(state & RcgOff)) {
        /* Titan can leave its AHB root running at the stock safe XO
         * configuration. Like the vendor's prepared clk_rcg2_set_rate
         * path, change CFG and trigger UPDATE with both parents ready.
         * The survey already holds XO and the PLL was verified above.
         * Release restores CFG before either parent can be stopped. */
        if (state != 0 || current != 1) {
            CLOCK_LOG("X27CAM CAMCC root busy addr=%08lx cmd=%08x cfg=%08x requested=%08x\n",
                (unsigned long)cmd, state, config, rate);
            return false;
        }
        CLOCK_LOG("X27CAM CAMCC active XO switch addr=%08lx cfg=%08x requested=%08x\n",
            (unsigned long)cmd, config, rate);
    }
    return xigua_camera_set(registers,
        cmd + XiguaCameraRcgConfig, XiguaCameraRcgRateMask, rate | RcgHardwareControl, cmd);
}

#ifdef XIGUA_CAM_VERBOSE_LOG
typedef struct {
    const XiguaRearCameraBoardIo *original;
    unsigned reads;
    bool paced;
} PllStandbyTrace;

static bool pll_trace_read(void *context, uintptr_t address, uint32_t *value)
{
    PllStandbyTrace *trace = context;
    bool log_read = trace->reads++ < 4;
    if (log_read) {
        CLOCK_LOG("X27CAM PLL3 standby read begin addr=%08lx\n", (unsigned long)address);
        if (trace->paced)
            IOSleep(25);
    }
    bool read = trace->original->read(trace->original->context, address, value);
    if (log_read)
        CLOCK_LOG("X27CAM PLL3 standby read result addr=%08lx ok=%u value=%08x\n",
            (unsigned long)address, read, read ? *value : 0);
    return read;
}

static bool pll_trace_write(void *context, uintptr_t address, uint32_t value)
{
    PllStandbyTrace *trace = context;
    CLOCK_LOG("X27CAM PLL3 standby write begin addr=%08lx value=%08x\n",
        (unsigned long)address, value);
    if (trace->paced)
        IOSleep(25);
    bool written = trace->original->write(trace->original->context, address, value);
    CLOCK_LOG("X27CAM PLL3 standby write result addr=%08lx ok=%u\n",
        (unsigned long)address, written);
    return written;
}

static void pll_trace_delay(void *context, unsigned microseconds)
{
    PllStandbyTrace *trace = context;
    trace->original->delay_us(trace->original->context, microseconds);
}

static bool trace_pll_standby(XiguaRearCameraRegisters *registers, unsigned keep, bool paced)
{
    PllStandbyTrace trace = {.original = registers->io, .paced = paced};
    const XiguaRearCameraBoardIo io = {
        .context = &trace, .read = pll_trace_read, .write = pll_trace_write, .delay_us = pll_trace_delay,
    };
    registers->io = &io;
    bool restored = xigua_camera_restore(registers, keep);
    registers->io = trace.original;
    return restored;
}
#endif

static bool restore_clocks(XiguaRearCameraRegisters *registers, bool receiver)
{
#ifdef XIGUA_CAM_VERBOSE_LOG
    unsigned survey = 0;
    if (receiver && PE_parse_boot_argn("x27-camera-survey", &survey, sizeof(survey)) &&
        (survey == 6 || survey == 7)) {
        unsigned pace = 0;
        (void)PE_parse_boot_argn("x27-camera-clock-pace", &pace, sizeof(pace));
        const bool paced = pace == 1;
        while (registers->count) {
            unsigned index = registers->count - 1;
            const XiguaRearCameraRegisterChange *change = &registers->changes[index];
            CLOCK_LOG("X27CAM receiver clock step begin addr=%08lx mask=%08x saved=%08x active=%08x ticks=%llu\n",
                (unsigned long)change->address, change->mask, change->saved, change->active,
                (unsigned long long)mach_absolute_time());
            if (paced)
                IOSleep(50);
            bool restored = change->address == Camcc + Pll3Offset + PllOpmode ?
                trace_pll_standby(registers, index, paced) : xigua_camera_restore(registers, index);
            if (!restored)
                return false;
            CLOCK_LOG("X27CAM receiver clock step complete addr=%08lx ticks=%llu\n",
                (unsigned long)change->address, (unsigned long long)mach_absolute_time());
        }
        return true;
    }
#else
    (void)receiver;
#endif
    return xigua_camera_restore(registers, 0);
}

static bool with_clocks(const XiguaRearCameraBoardIo *io, bool receiver, unsigned phy_index,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    if (!retain_power)
        return false;
    *retain_power = false;
    if (!io || !io->read || !io->write || !io->delay_us || !operation ||
        !domain_ready(io, 0x0adf4058) || (receiver && !domain_ready(io, 0x0adf1004)) ||
        (receiver && phy_index != 1 && phy_index != 2 && phy_index != 4))
        return false;

    const uintptr_t phy_timer_root = phy_index == 1 ? 0x0adf5ab8 :
        (phy_index == 4 ? 0x0adf5e54 : 0x0adf5bec);
    const uintptr_t phy_timer_gate = phy_index == 1 ? 0x0adf5be4 :
        (phy_index == 4 ? 0x0adf5f80 : 0x0adf5d18);
    const uintptr_t phy_clk_gate = phy_index == 1 ? 0x0adf5be8 :
        (phy_index == 4 ? 0x0adf5f84 : 0x0adf5d1c);

    typedef struct { uint32_t command; uint16_t rate; } ClkRootSpec;
    static const ClkRootSpec CLK_TBL kRoots[9] = {
        {0x0adf4070, (0u << 8) | 1u},
        {0x0adf0148, (2u << 8) | 14u}, {0x0adf0018, (2u << 8) | 3u}, {0x0adf3de0, (2u << 8) | 3u},
        {0x0adf37c4, (3u << 8) | 1u},
        {0x0adf1290, (1u << 8) | 5u}, {0u, (2u << 8) | 2u}, {0x0adf3ca8, (1u << 8) | 5u},
        {0x0adf1018, (6u << 8) | 1u},
    };
    static const uint32_t CLK_TBL kGates[14] = {
        0x0adf42d4, 0x0adf3c90, CoreAhbGate, 0x0adf42d8, 0x0adf3c9c, 0x0adf3f0c, 0x0adf38f0,
        1u, 2u, 0x0adf3dd4, 0x0adf5ab4, 0x0adf128c, 0x0adf1144, 0x0adf1150,
    };
    const unsigned root_count = receiver ? 9u : 5u;
    const unsigned gate_count = receiver ? 14u : 7u;
    const unsigned change_count = (receiver ? 2 : 1) * 14 + 2 + root_count + gate_count;
    const size_t change_bytes = change_count * sizeof(XiguaRearCameraRegisterChange);
    /* CPAS and receiver clock scopes are nested. Keep their rollback
     * journals off the kernel stack before entering IOKit DMA allocation. */
#ifdef XIGUA27_MODEM_RUNTIME
    XiguaRearCameraRegisterChange *changes = IOMallocData(change_bytes);
#else
    XiguaRearCameraRegisterChange *changes = malloc(change_bytes);
#endif
    if (!changes) {
        CLOCK_LOG("X27CAM CAMCC change journal allocation failed bytes=%lu\n", (unsigned long)change_bytes);
        return false;
    }
    XiguaRearCameraRegisters registers = {io, changes, change_count, 0};
    bool ran = false;
    uintptr_t pending = 0x00126010;
    /* Linux's GCC HF/SF branches use BRANCH_HALT_SKIP with HWCG retained. */
    if (!xigua_camera_gate(&registers, pending, false))
        goto restore;
    pending = 0x0012601c;
    if (!xigua_camera_gate(&registers, pending, false))
        goto restore;
    pending = Camcc;
    if (!pll_on(&registers, pending, 0x3e, 0x8000, 0x8400))
        goto restore;
    pending = Camcc + Pll3Offset;
    if (receiver && !pll_on(&registers, pending, 0x30, 0x8aaa, 0x0400))
        goto restore;
    for (unsigned i = 0; i < root_count; ++i) {
        pending = kRoots[i].command ? (uintptr_t)kRoots[i].command : phy_timer_root;
        if (!set_root(&registers, pending, kRoots[i].rate))
            goto restore;
    }
    for (unsigned i = 0; i < gate_count; ++i) {
        uint32_t g = kGates[i];
        pending = (g == 1u) ? phy_clk_gate : ((g == 2u) ? phy_timer_gate : (uintptr_t)g);
        if (pending == CoreAhbGate) {
            uint32_t value;
            if (!io->read(io->context, pending, &value))
                goto restore;
            /* The OEM uses BRANCH_HALT_DELAY here. Titan can already
             * supply core AHB with the software enable bit clear. Keep
             * the observed running state and check it after settling. */
            if (value == 0) {
                io->delay_us(io->context, 10);
                if (!xigua_camera_wait(io, pending, XIGUA_CAMERA_CLOCK_OFF, 0))
                    goto restore;
                CLOCK_LOG("X27CAM CAMCC core AHB already running without software vote\n");
                continue;
            }
        }
        if (!xigua_camera_gate(&registers, pending, true))
            goto restore;
    }
    pending = 0;
    ran = operation(context, retain_power);

restore:
    if (pending) {
        uint32_t value = 0;
        bool readable = io->read(io->context, pending, &value);
        CLOCK_LOG("X27CAM CAMCC enable failed addr=%08lx readable=%u value=%08x\n",
            (unsigned long)pending, readable, value);
        (void)readable;
    }
    if (!*retain_power) {
        if (receiver)
            CLOCK_LOG("X27CAM receiver clock restore begin changes=%u\n", registers.count);
        if (!restore_clocks(&registers, receiver)) {
            CLOCK_LOG("X27CAM CAMCC restore failed addr=%08lx\n",
                (unsigned long)registers.changes[registers.count - 1].address);
            *retain_power = true;
        }
        if (receiver)
            CLOCK_LOG("X27CAM receiver clock restore complete retain=%u\n", *retain_power);
    }
#ifdef XIGUA27_MODEM_RUNTIME
    IOFreeData(changes, change_bytes);
#else
    free(changes);
#endif
    return ran && !*retain_power;
}

bool xigua_rear_camera_with_cpas_clocks(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    return with_clocks(io, false, 2, operation, context, retain_power);
}

bool xigua_rear_camera_with_receiver_clocks_for_phy(const XiguaRearCameraBoardIo *io,
    unsigned phy_index, XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    return with_clocks(io, true, phy_index, operation, context, retain_power);
}

#ifndef XIGUA27_MODEM_RUNTIME
bool xigua_rear_camera_with_receiver_clocks(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    return with_clocks(io, true, 2, operation, context, retain_power);
}
#endif
