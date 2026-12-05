/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraRdi.h"

/*
 * PJA110 FDT bases. CSID780 RX/RDI0 and VFE780 client 23 register offsets
 * come from OnePlusOSS cam_ife_csid780.h and cam_vfe780.h. The Gen3
 * frame-mode address encoding and CSID completion path are also used
 * by Linux CAMSS for SM8550.
 */
enum {
    Csid = 0x0acb7000,
    CsidTop = 0x0acb6000,
    Ife = 0x0ac62000,
    CsidResetConfig = Csid + 0x0c,
    CsidResetCommand = Csid + 0x10,
    CsidIrqCommand = Csid + 0x14,
    CsidRupAup = Csid + 0x18,
    CsidTopIrqStatus = Csid + 0x7c,
    CsidTopIrqMask = Csid + 0x80,
    CsidTopIrqClear = Csid + 0x84,
    CsidDoneIrq = Csid + 0x8c,
    CsidDoneMask = Csid + 0x90,
    CsidDoneClear = Csid + 0x94,
    CsidRxIrq = Csid + 0x9c,
    CsidRxMask = Csid + 0xa0,
    CsidRxConfig0 = Csid + 0x200,
    CsidRxConfig1 = Csid + 0x204,
    CsidRdiConfig0 = Csid + 0x500,
    CsidRdiControl = Csid + 0x504,
    CsidRdiConfig1 = Csid + 0x510,
    CsidRdiIrqPattern = Csid + 0x548,
    CsidRdiIrqPeriod = Csid + 0x54c,
    IfeBusClockOverride = Ife + 0xc08,
    IfeBusTestControl = Ife + 0xcdc,
    IfeRdiConfig = Ife + 0x2500,
    IfeRdiAddress = Ife + 0x2504,
    IfeRdiFrameIncrement = Ife + 0x2508,
    IfeRdiImageConfig0 = Ife + 0x250c,
    IfeRdiImageConfig2 = Ife + 0x2514,
    IfeRdiPacker = Ife + 0x2518,
    IfeRdiIrqPeriod = Ife + 0x2530,
    IfeRdiIrqPattern = Ife + 0x2534,
    IfeRdiDropPeriod = Ife + 0x2538,
    IfeRdiDropPattern = Ife + 0x253c,
    IfeRdiPrefetch = Ife + 0x2560,
    IfeRdiAddressOffset = Ife + 0x2570,
    IfeRdiConsumedAddress = Ife + 0x2574,

    CsidBufferDone = 1u << 14,
    CsidResetDone = 1,
    CsidPathResetImmediate = 1,
    CsidHardwareReset = 1,
    CsidResetTimeoutUs = 100000,
    CsidResetPollUs = 50,
    CsidRxFatal = 0x19fa800u | 0x1000u,
    CsidRdiUpdate = (1u << 20) | (1u << 4),
    IfeWriteEnable = 1,
    IfeFrameMode = 1u << 16,
    Raw10Packet = 0x2b,
    PayloadOnly = 0xf,
    RearPhySelect = 3, /* PHY index 2 plus the CSID780 base index. */
    FrameBytes = 5120 * 3072,
};

static const uint32_t CsidRdiEnable = UINT32_C(1) << 31;

typedef struct {
    uintptr_t address;
    uint32_t value;
} Register;

static bool valid_lanes(const XiguaRearCameraRdiInput *input)
{
    unsigned lanes = input->cphy ? 3 : 4;
    if (input->lane_count == 0 || input->lane_count > lanes)
        return false;
    unsigned seen = 0;
    unsigned assignment = input->lane_assignment;
    for (unsigned i = 0; i < input->lane_count; ++i) {
        unsigned lane = assignment & 0xfu;
        if (lane >= lanes || (seen & (1u << lane)))
            return false;
        seen |= 1u << lane;
        assignment >>= 4;
    }
    return assignment == 0;
}

#ifdef __APPLE__
#define RDI_TBL __attribute__((section("__DATA,__camtbl")))
#else
#define RDI_TBL
#endif

static XiguaRearCameraRdiStatus other_csid_paths_idle(const XiguaRearCameraRdiIo *io)
{
    static const uint16_t RDI_TBL paths[6] = {0x300, 0x600, 0x700, 0x800, 0x900, 0xb00};
    for (size_t index = 0; index < 6; ++index) {
        uint32_t config;
        if (!io->read(io->context, Csid + paths[index], &config))
            return XiguaCameraRdiIoError;
        if (config & CsidRdiEnable)
            return XiguaCameraRdiBusy;
    }
    return XiguaCameraRdiOk;
}

static XiguaRearCameraRdiStatus read_stopped(const XiguaRearCameraRdiIo *io,
    const XiguaRearCameraRdiInput *input)
{
    uint32_t csid, ife, rdi, done, rx;
    if (!io->read(io->context, Csid, &csid) || !io->read(io->context, Ife, &ife) ||
        !io->read(io->context, CsidRdiConfig0, &rdi) ||
        !io->read(io->context, CsidDoneIrq, &done) || !io->read(io->context, CsidRxIrq, &rx))
        return XiguaCameraRdiIoError;
    if (csid != input->csid_version || ife != input->ife_version)
        return XiguaCameraRdiVersion;
    if ((rdi & CsidRdiEnable) || (done & CsidBufferDone) || (rx & CsidRxFatal))
        return XiguaCameraRdiBusy;
    /* The bus clock override is common to all 27 VFE780 write clients. */
    for (uintptr_t offset = 0x0e00; offset <= 0x2800; offset += 0x100) {
        uint32_t writer;
        if (!io->read(io->context, Ife + offset, &writer))
            return XiguaCameraRdiIoError;
        if (writer & IfeWriteEnable)
            return XiguaCameraRdiBusy;
    }
    return other_csid_paths_idle(io);
}

XiguaRearCameraRdiStatus xigua_rear_camera_rdi_start(const XiguaRearCameraRdiIo *io,
    const XiguaRearCameraRdiInput *input, XiguaRearCameraRdi *rdi)
{
    const size_t fbytes = (input && input->frame_bytes) ? input->frame_bytes : FrameBytes;
    const uint32_t phy_sel = (input && input->phy_sel) ? input->phy_sel : RearPhySelect;
    if (!io || !io->read || !io->write || !input || !rdi ||
        !input->csid_version || !input->ife_version ||
        input->csid_version == UINT32_MAX || input->ife_version == UINT32_MAX ||
        !valid_lanes(input) || !input->iova || (input->iova & 0xffu) ||
        (fbytes & 0xffu) || fbytes > FrameBytes ||
        input->iova > (UINT64_C(1) << 36) - fbytes ||
        input->mapped_bytes < fbytes)
        return XiguaCameraRdiInvalid;
    if (rdi->state != XiguaCameraRdiIdle)
        return XiguaCameraRdiBusy;
    XiguaRearCameraRdiStatus status = read_stopped(io, input);
    if (status != XiguaCameraRdiOk)
        return status;
    if (!io->read(io->context, CsidTop, &rdi->saved_csid_top) ||
        !io->read(io->context, CsidTopIrqMask, &rdi->saved_csid_irq_mask) ||
        !io->read(io->context, IfeBusClockOverride, &rdi->saved_ife_clock_override) ||
        !io->read(io->context, IfeBusTestControl, &rdi->saved_ife_test_control))
        return XiguaCameraRdiIoError;

    uint32_t rx = (uint32_t)(input->lane_count - 1u) |
        ((uint32_t)input->lane_assignment << 4) | (phy_sel << 20) |
        ((uint32_t)input->cphy << 24);
    uint32_t path = (1u << 6) | (1u << 8) | (PayloadOnly << 12) | (Raw10Packet << 16);
    static const Register RDI_TBL kRdiInit[] = {
        {CsidTop, 0x101},
        {CsidRxConfig0, 0},       /* dyn: rx */
        {CsidRxConfig1, 1},
        {CsidRxMask, CsidRxFatal},
        {CsidRdiConfig0, 0},      /* dyn: path */
        {CsidRdiConfig1, (1u << 15) | (1u << 10) | (0xfu << 5)},
        {CsidRdiIrqPeriod, 0},
        {CsidRdiIrqPattern, 1},
        {CsidRdiControl, 0},
        {CsidDoneMask, CsidBufferDone},
        {IfeBusClockOverride, 0x07ffffff},
        {IfeBusTestControl, 0},
        {IfeRdiFrameIncrement, 0},/* dyn: fbytes >> 8 */
        {IfeRdiImageConfig0, 0xffff},
        {IfeRdiImageConfig2, 0xffff},
        {IfeRdiPacker, 0},
        {IfeRdiDropPeriod, 0},
        {IfeRdiDropPattern, 1},
        {IfeRdiIrqPeriod, 0},
        {IfeRdiIrqPattern, 1},
        {IfeRdiPrefetch, 0},
        {IfeRdiAddressOffset, 0},
        {IfeRdiAddress, 0},       /* dyn: iova >> 8 */
        {IfeRdiConfig, IfeWriteEnable | IfeFrameMode},
        {CsidRdiConfig0, 1},      /* dyn: path | CsidRdiEnable */
        {CsidRdiControl, 1},
        {CsidRupAup, CsidRdiUpdate},
    };
    rdi->state = XiguaCameraRdiUncertain;
    for (size_t i = 0; i < sizeof(kRdiInit) / sizeof(kRdiInit[0]); ++i) {
        uint32_t v = kRdiInit[i].value;
        uintptr_t a = kRdiInit[i].address;
        if (a == CsidRxConfig0) v = rx;
        else if (a == CsidRdiConfig0) v = v ? (path | CsidRdiEnable) : path;
        else if (a == IfeRdiFrameIncrement) v = (uint32_t)(fbytes >> 8);
        else if (a == IfeRdiAddress) v = (uint32_t)(input->iova >> 8);
        if (!io->write(io->context, a, v))
            return XiguaCameraRdiIoError;
    }
    rdi->mapping_iova = input->iova;
    rdi->mapping_bytes = input->mapped_bytes;
    rdi->programmed_address = (uint32_t)(input->iova >> 8);
    rdi->queued_address = 0;
    rdi->consumed_address = 0;
    rdi->frame_bytes = fbytes;
    rdi->state = XiguaCameraRdiRunning;
    return XiguaCameraRdiOk;
}

XiguaRearCameraRdiStatus xigua_rear_camera_rdi_queue(const XiguaRearCameraRdiIo *io,
    XiguaRearCameraRdi *rdi, uint64_t iova)
{
    if (!io || !io->write || !rdi || rdi->state != XiguaCameraRdiRunning ||
        rdi->queued_address || (iova & 0xffu) || iova < rdi->mapping_iova ||
        iova - rdi->mapping_iova > rdi->mapping_bytes - rdi->frame_bytes)
        return XiguaCameraRdiInvalid;
    uint32_t addr = (uint32_t)(iova >> 8);
    if (addr == rdi->programmed_address)
        return XiguaCameraRdiInvalid;
    if (!io->write(io->context, IfeRdiAddress, addr) ||
        !io->write(io->context, CsidRupAup, CsidRdiUpdate)) {
        rdi->state = XiguaCameraRdiUncertain;
        return XiguaCameraRdiIoError;
    }
    rdi->queued_address = addr;
    return XiguaCameraRdiOk;
}

XiguaRearCameraRdiStatus xigua_rear_camera_rdi_poll(const XiguaRearCameraRdiIo *io,
    XiguaRearCameraRdi *rdi)
{
    if (!io || !io->read || !io->write || !rdi || rdi->state != XiguaCameraRdiRunning)
        return XiguaCameraRdiInvalid;
    if (!io->read(io->context, CsidRxIrq, &rdi->rx_irq) ||
        !io->read(io->context, CsidDoneIrq, &rdi->done_irq)) {
        rdi->state = XiguaCameraRdiUncertain;
        return XiguaCameraRdiIoError;
    }
    if (rdi->rx_irq & CsidRxFatal) {
        rdi->state = XiguaCameraRdiUncertain;
        return XiguaCameraRdiRxError;
    }
    if (!(rdi->done_irq & CsidBufferDone))
        return XiguaCameraRdiPending;
    if (!io->write(io->context, CsidDoneClear, CsidBufferDone) ||
        !io->write(io->context, CsidIrqCommand, 1)) {
        rdi->state = XiguaCameraRdiUncertain;
        return XiguaCameraRdiIoError;
    }
    if (rdi->queued_address) {
        uint32_t hw_consumed = 0;
        if (!io->read(io->context, IfeRdiConsumedAddress, &hw_consumed)) {
            rdi->state = XiguaCameraRdiUncertain;
            return XiguaCameraRdiIoError;
        }
        if (hw_consumed != rdi->programmed_address) {
            rdi->consumed_address = hw_consumed;
            rdi->state = XiguaCameraRdiUncertain;
            return XiguaCameraRdiOutOfOrder;
        }
        rdi->consumed_address = rdi->programmed_address;
        rdi->programmed_address = rdi->queued_address;
        rdi->queued_address = 0;
        return XiguaCameraRdiOk;
    }
    rdi->consumed_address = rdi->programmed_address;
    rdi->state = XiguaCameraRdiFrame;
    return XiguaCameraRdiOk;
}

static bool clear_reset_irq(const XiguaRearCameraRdiIo *io)
{
    uint32_t status;
    return io->write(io->context, CsidTopIrqClear, CsidResetDone) &&
        io->write(io->context, CsidIrqCommand, 1) &&
        io->read(io->context, CsidTopIrqStatus, &status) && !(status & CsidResetDone);
}

static bool reset_path(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), XiguaRearCameraRdi *rdi)
{
    /* OnePlus stops CSID780 with a path-only immediate hardware reset.
     * Poll the same top reset-done interrupt with the GIC line masked. */
    if (other_csid_paths_idle(io) != XiguaCameraRdiOk ||
        !io->write(io->context, CsidTopIrqMask, CsidResetDone) ||
        !clear_reset_irq(io) ||
        !io->write(io->context, CsidResetConfig, CsidPathResetImmediate) ||
        !io->write(io->context, CsidResetCommand, CsidHardwareReset))
        return false;
    for (unsigned elapsed = 0; elapsed < CsidResetTimeoutUs; elapsed += CsidResetPollUs) {
        if (!io->read(io->context, CsidTopIrqStatus, &rdi->reset_irq))
            return false;
        if (rdi->reset_irq & CsidResetDone)
            return clear_reset_irq(io);
        delay_us(io->context, CsidResetPollUs);
    }
    return false;
}

XiguaRearCameraRdiStatus xigua_rear_camera_rdi_stop(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), XiguaRearCameraRdi *rdi)
{
    if (!io || !io->read || !io->write || !delay_us || !rdi ||
        (rdi->state != XiguaCameraRdiRunning && rdi->state != XiguaCameraRdiFrame &&
         rdi->state != XiguaCameraRdiUncertain))
        return XiguaCameraRdiInvalid;

    static const uint32_t RDI_TBL kStopZero[7] = {
        CsidRdiControl, CsidRdiConfig0, CsidRxConfig0, CsidRxConfig1,
        IfeRdiConfig, CsidDoneMask, CsidRxMask,
    };
    bool uncertain = rdi->state == XiguaCameraRdiUncertain;
    rdi->state = XiguaCameraRdiUncertain;
    uint32_t path, writer, clock_override;
    if (!reset_path(io, delay_us, rdi))
        return XiguaCameraRdiIoError;
    for (unsigned i = 0; i < 7; ++i)
        if (!io->write(io->context, kStopZero[i], 0))
            return XiguaCameraRdiIoError;
    if (!io->write(io->context, CsidTopIrqMask, rdi->saved_csid_irq_mask) ||
        !io->write(io->context, CsidTop, rdi->saved_csid_top) ||
        !io->write(io->context, IfeBusTestControl, rdi->saved_ife_test_control) ||
        !io->write(io->context, IfeBusClockOverride, rdi->saved_ife_clock_override) ||
        !io->read(io->context, CsidRdiConfig0, &path) || (path & CsidRdiEnable) ||
        !io->read(io->context, IfeRdiConfig, &writer) || (writer & IfeWriteEnable) ||
        !io->read(io->context, IfeBusClockOverride, &clock_override) ||
        clock_override != rdi->saved_ife_clock_override)
        return XiguaCameraRdiIoError;
    if (!uncertain)
        rdi->state = XiguaCameraRdiStopped;
    return XiguaCameraRdiOk;
}
