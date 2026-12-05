/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraReceiverPower.h"
#include "XiguaRearCameraRegisters.h"

#ifdef XIGUA_CAM_VERBOSE_LOG
#include <kern/misc_protos.h>
#define POWER_LOG(...) printf(__VA_ARGS__)
#else
#define POWER_LOG(...) do {} while (0)
#endif

/* Live PJA110 FDT: CSIPHY2 uses ldoe3 and ldoe1, and IFE0 has its own GDSC. */
enum {
    TitanGdsc = 0x0adf4058,
    Ife0Gdsc = 0x0adf1004,
    GicEnable = 0x17100100,
    Collapse = 1,
    HardwareControl = 2,
    Override = 4,
    DownComplete = 1u << 15,
    UpComplete = 1u << 16,
    GdscTimeoutUs = 1500,
};
static const uint32_t PowerOn = UINT32_C(1) << 31;

static bool irqs_masked(const XiguaRearCameraBoardIo *io, unsigned phy_index)
{
    /* The FDT uses SPI numbers relative to INTID 32: CSIPHY1=478, CSIPHY2=479, CSIPHY4=122. */
    const unsigned phy_spi = phy_index == 1 ? 478u : (phy_index == 4 ? 122u : 479u);
    const unsigned intids[] = {459 + 32, phy_spi + 32, 601 + 32, 602 + 32};
    for (unsigned i = 0; i < sizeof(intids) / sizeof(intids[0]); ++i) {
        unsigned intid = intids[i];
        uint32_t enabled;
        if (!io->read(io->context, GicEnable + (intid / 32) * 4, &enabled) ||
            (enabled & (1u << (intid % 32))))
            return false;
    }
    return true;
}

static bool domain_on(const XiguaRearCameraBoardIo *io, uintptr_t address)
{
    uint32_t control, status;
    return io->read(io->context, address, &control) &&
        (control & (PowerOn | Collapse)) == PowerOn &&
        io->read(io->context, address + 4, &status) && (status & UpComplete);
}

static bool wait_ife(const XiguaRearCameraBoardIo *io, bool enable, uint32_t *status)
{
    uint32_t expected = enable ? UpComplete : DownComplete;
    io->delay_us(io->context, 1);
    for (unsigned poll = 0; poll < GdscTimeoutUs; ++poll) {
        if (!io->read(io->context, Ife0Gdsc + 4, status))
            return false;
        if (*status & expected)
            return true;
        io->delay_us(io->context, 1);
    }
    return false;
}

static bool restore_ife(const XiguaRearCameraBoardIo *io)
{
    /* Match the OnePlus stagger delay, write barrier/readback and CFG
     * GDSCR completion poll while the parent and AHB clock are held. */
    io->delay_us(io->context, 1);
    uint32_t control = 0, status = 0;
    if (!io->read(io->context, Ife0Gdsc, &control) || (control & (HardwareControl | Override)))
        return false;
    POWER_LOG("X27CAM receiver IFE GDSC collapse request control=%08x\n", control);
    if (!(control & Collapse) && !io->write(io->context, Ife0Gdsc, control | Collapse))
        return false;
    POWER_LOG("X27CAM receiver IFE GDSC collapse write complete\n");
    if (!io->read(io->context, Ife0Gdsc, &control) || !(control & Collapse))
        return false;
    POWER_LOG("X27CAM receiver IFE GDSC collapse request readback=%08x\n", control);
    bool off = wait_ife(io, false, &status) && io->read(io->context, Ife0Gdsc, &control) &&
        (control & (PowerOn | Collapse)) == Collapse;
    POWER_LOG("X27CAM receiver IFE GDSC restored=%08x status=%08x off=%u\n", control, status, off);
    return off;
}

bool xigua_rear_camera_with_receiver_power_for_phy(const XiguaRearCameraBoardIo *io,
    unsigned phy_index, XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    if (!retain_power)
        return false;
    *retain_power = false;
    if (!io || !io->read || !io->write || !io->delay_us || !io->set_rail || !operation ||
        (phy_index != 1 && phy_index != 2 && phy_index != 4) ||
        !domain_on(io, TitanGdsc) || !irqs_masked(io, phy_index))
        return false;

    uint32_t initial;
    if (!io->read(io->context, Ife0Gdsc, &initial) || (initial & (HardwareControl | Override)))
        return false;
    bool inherit_ife = (initial & PowerOn) != 0;
    if (inherit_ife ? !domain_on(io, Ife0Gdsc) : !(initial & Collapse))
        return false;

    POWER_LOG("X27CAM receiver PHY rails enable begin ife=%08x\n", initial);
    if (!io->set_rail(io->context, XiguaCameraPhy1200, true) ||
        !io->set_rail(io->context, XiguaCameraPhy900, true)) {
        *retain_power = true;
        return false;
    }

    XiguaRearCameraRegisterChange change;
    XiguaRearCameraRegisters registers = {io, &change, 1, 0};
    uint32_t status;
    POWER_LOG("X27CAM receiver IFE GDSC enable begin\n");
    bool ready = inherit_ife || (xigua_camera_set(&registers, Ife0Gdsc, Collapse, 0, 0) &&
        wait_ife(io, true, &status) && domain_on(io, Ife0Gdsc));
    POWER_LOG("X27CAM receiver IFE GDSC ready=%u\n", ready);
    bool ran = ready && operation(context, retain_power);
    if (*retain_power)
        return false;
    if (registers.count) {
        POWER_LOG("X27CAM receiver IFE GDSC restore begin\n");
        if (!restore_ife(io)) {
            *retain_power = true;
            return false;
        }
    }
    POWER_LOG("X27CAM receiver PHY rails restore begin\n");
    if (!io->set_rail(io->context, XiguaCameraPhy900, false) ||
        !io->set_rail(io->context, XiguaCameraPhy1200, false)) {
        *retain_power = true;
        return false;
    }
    return ran;
}

#ifndef XIGUA27_MODEM_RUNTIME
bool xigua_rear_camera_with_receiver_power(const XiguaRearCameraBoardIo *io,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    return xigua_rear_camera_with_receiver_power_for_phy(io, 2, operation, context, retain_power);
}
#endif
