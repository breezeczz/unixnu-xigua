/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraCci.h"

/*
 * CCI register and command encodings from OnePlusOSS cam_cci_hwreg.h,
 * cam_cci_dev.h, and cam_cci_core.c. Supports both CCI_MASTER_0 (rear IMX890
 * on CCI0, 8-bit data) and CCI_MASTER_1 (front S5K3P9 on CCI1, 16-bit data).
 */
enum {
    CciVersion = 0x000,
    CciReset = 0x004,
    CciStart = 0x008,
    CciHalt = 0x034,

    /* Master-relative offsets (M0 base 0x100, M1 base 0x200) */
    CciOffScl = 0x00,
    CciOffSda0 = 0x04,
    CciOffSda1 = 0x08,
    CciOffSda2 = 0x0c,
    CciOffMisc = 0x10,
    CciOffReadData = 0x18,
    CciOffReadLevel = 0x1c,
    CciOffReadThreshold = 0x20,

    CciM0Base = 0x100,
    CciM1Base = 0x200,
    CciM0Q0Count = 0x304,
    CciM0Q1Exec = 0x400,
    CciM0Q1Count = 0x404,
    CciM0Q1Load = 0x410,
    CciM1Q0Count = 0x504,
    CciM1Q1Exec = 0x600,
    CciM1Q1Count = 0x604,
    CciM1Q1Load = 0x610,
    CciM0ReadLevel = 0x11c,
    CciM1ReadLevel = 0x21c,

    CciIrqGlobalClear = 0xc00,
    CciIrqMask = 0xc04,
    CciIrqClear = 0xc08,
    CciIrqStatus = 0xc0c,

    CciVersionLegacy = 0x10020009,
    CciResetAll = 0x0f73f3f7,
    CciResetM0 = 0x3f1,
    CciResetM1 = 0x3f001,

    CciIrqResetDone = 1u << 24,

    CciM0IrqReadDone = 1u,
    CciM0IrqReport = 1u << 8,
    CciM0IrqHaltDone = 1u << 25,
    CciM0IrqNack = 1u << 28,
    CciM0IrqErrors = 0x18000ee6,

    CciM1IrqReadDone = 1u << 12,
    CciM1IrqReport = 1u << 20,
    CciM1IrqHaltDone = 1u << 26,
    CciM1IrqNack = 1u << 30,
    CciM1IrqErrors = 0x60ee6000,

    CciSetParam = 1,
    CciLockBus = 6,
    CciUnlockBus = 7,
    CciReport = 8,
    CciWrite = 9,
    CciRead = 10,
    CciWriteNoStop = 11,
    CciReportInterrupt = 1u << 8,
    CciReportClear = 1u << 9,
    CciNormalReadThreshold = 0x30,
    CciPollStepUs = 2,
    CciPollCount = 50000,
};

typedef struct {
    uint32_t mbase;
    uint32_t q1_exec;
    uint32_t q1_count;
    uint32_t q1_load;
    uint32_t start_bit;
    uint32_t halt_bit;
    uint32_t reset_master;
    uint32_t irq_read_done;
    uint32_t irq_report;
    uint32_t irq_halt_done;
    uint32_t irq_nack;
    uint32_t irq_errors;
    uint32_t owned_events;
} MasterRegs;

#ifdef __APPLE__
#define CCI_TBL __attribute__((section("__DATA,__camtbl")))
#else
#define CCI_TBL
#endif

static const MasterRegs CCI_TBL kMasters[2] = {
    {
        .mbase = CciM0Base, .q1_exec = CciM0Q1Exec, .q1_count = CciM0Q1Count, .q1_load = CciM0Q1Load,
        .start_bit = 1u << 1, .halt_bit = 1u, .reset_master = CciResetM0,
        .irq_read_done = CciM0IrqReadDone, .irq_report = CciM0IrqReport, .irq_halt_done = CciM0IrqHaltDone,
        .irq_nack = CciM0IrqNack, .irq_errors = CciM0IrqErrors,
        .owned_events = CciM0IrqReadDone | CciM0IrqReport | CciIrqResetDone | CciM0IrqHaltDone | CciM0IrqErrors,
    },
    {
        .mbase = CciM1Base, .q1_exec = CciM1Q1Exec, .q1_count = CciM1Q1Count, .q1_load = CciM1Q1Load,
        .start_bit = 1u << 3, .halt_bit = 2u, .reset_master = CciResetM1,
        .irq_read_done = CciM1IrqReadDone, .irq_report = CciM1IrqReport, .irq_halt_done = CciM1IrqHaltDone,
        .irq_nack = CciM1IrqNack, .irq_errors = CciM1IrqErrors,
        .owned_events = CciM1IrqReadDone | CciM1IrqReport | CciIrqResetDone | CciM1IrqHaltDone | CciM1IrqErrors,
    },
};

static void cci_ack(const XiguaRearCameraCciIo *io, const MasterRegs *m, uint32_t status)
{
    io->write32(io->context, CciIrqClear, status & m->owned_events);
    io->write32(io->context, CciIrqGlobalClear, 1);
}

static uint32_t cci_wait_irq(const XiguaRearCameraCciIo *io, uint32_t events)
{
    for (unsigned poll = 0; poll < CciPollCount; ++poll) {
        uint32_t status = io->read32(io->context, CciIrqStatus);
        if (status & events)
            return status;
        io->delay_us(io->context, CciPollStepUs);
    }
    return 0;
}

static bool cci_idle(const XiguaRearCameraCciIo *io)
{
    static const uint16_t CCI_TBL regs[6] = {
        CciM0Q0Count, CciM0Q1Count, CciM1Q0Count, CciM1Q1Count, CciM0ReadLevel, CciM1ReadLevel,
    };
    for (unsigned i = 0; i < 6; ++i)
        if (io->read32(io->context, regs[i]) != 0)
            return false;
    return true;
}

static bool cci_reset(const XiguaRearCameraCciIo *io, const MasterRegs *m, bool initial)
{
    cci_ack(io, m, io->read32(io->context, CciIrqStatus));
    io->write32(io->context, CciReset, initial ? CciResetAll : m->reset_master);
    if (initial)
        io->write32(io->context, CciReset, 1);
    uint32_t status = cci_wait_irq(io, CciIrqResetDone);
    if (!status)
        return false;
    cci_ack(io, m, status);
    return cci_idle(io);
}

static void cci_configure_timing(const XiguaRearCameraCciIo *io, const MasterRegs *m)
{
    /* [0]: Xigua live DTS qcom,i2c_fast_mode (37.5 MHz -> 400 kHz: thigh=0x26, tlow=0x38,
     *      tsu_sto=0x28, tsu_sta=0x28, thd_dat=0x16, thd_sta=0x23, tbuf=0x3e, misc=0x63).
     * [1]: 19.2 MHz fallback standard mode. */
    static const uint32_t CCI_TBL kTiming[2][5] = {
        {(0x26u << 16) | 0x38u, (0x28u << 16) | 0x28u, (0x16u << 16) | 0x23u, 0x3eu, 0x63u},
        {(78u << 16) | 114u, (28u << 16) | 28u, (10u << 16) | 77u, 118u, 0x161u},
    };
    const uint32_t *t = kTiming[io->clock_hz == 19200000 ? 1 : 0];
    for (unsigned i = 0; i < 5; ++i)
        io->write32(io->context, m->mbase + i * 4u, t[i]);
}

static bool cci_start_queue(const XiguaRearCameraCciIo *io, const MasterRegs *m,
    const uint32_t *commands, unsigned count)
{
    for (unsigned index = 0; index < count; ++index)
        io->write32(io->context, m->q1_load, commands[index]);
    if (io->read32(io->context, m->q1_count) != count)
        return false;
    io->write32(io->context, m->q1_exec, count);
    io->write32(io->context, CciStart, m->start_bit);
    return true;
}

static XiguaRearCameraCciStatus cci_complete(const XiguaRearCameraCciIo *io,
    const MasterRegs *m, uint32_t event, XiguaRearCameraCciResult *result)
{
    result->transfer_irq = cci_wait_irq(io, event | m->irq_errors);
    if (result->transfer_irq & m->irq_errors)
        return (result->transfer_irq & m->irq_errors) == m->irq_nack ?
            XiguaRearCameraCciNack : XiguaRearCameraCciFault;
    return (result->transfer_irq & event) ?
        XiguaRearCameraCciOk : XiguaRearCameraCciTimeout;
}

static XiguaRearCameraCciStatus cci_retire(const XiguaRearCameraCciIo *io,
    const MasterRegs *m, XiguaRearCameraCciResult *result)
{
    for (unsigned poll = 0; poll < CciPollCount; ++poll) {
        result->transfer_irq |= io->read32(io->context, CciIrqStatus);
        if (result->transfer_irq & m->irq_errors)
            return XiguaRearCameraCciFault;
        if (cci_idle(io)) {
            cci_ack(io, m, result->transfer_irq);
            return XiguaRearCameraCciOk;
        }
        io->delay_us(io->context, CciPollStepUs);
    }
    return XiguaRearCameraCciTimeout;
}

static uint32_t cci_address(uint16_t reg)
{
    return ((uint32_t)(reg >> 8) << 8) | ((uint32_t)(reg & 0xffu) << 16);
}

static XiguaRearCameraCciStatus cci_read_reg16(const XiguaRearCameraCciIo *io,
    const MasterRegs *m, uint16_t reg, uint16_t *out_value, XiguaRearCameraCciResult *result)
{
    const uint32_t commands[5] = {
        CciSetParam | ((uint32_t)io->slave_addr7 << 4),
        CciLockBus,
        CciWriteNoStop | (2u << 4) | cci_address(reg),
        CciRead | (2u << 4),
        CciUnlockBus,
    };
    if (!cci_start_queue(io, m, commands, 5))
        return XiguaRearCameraCciFault;
    XiguaRearCameraCciStatus status = cci_complete(io, m, m->irq_read_done, result);
    if (status != XiguaRearCameraCciOk)
        return status;
    if (io->read32(io->context, m->mbase + CciOffReadLevel) != 1)
        return XiguaRearCameraCciFifo;

    /* The low byte is the SID tag. The next two bytes arrive MSB first. */
    uint32_t data = io->read32(io->context, m->mbase + CciOffReadData);
    status = cci_retire(io, m, result);
    if (status != XiguaRearCameraCciOk)
        return status;
    *out_value = (uint16_t)(((data >> 8) & 0xffu) << 8 | ((data >> 16) & 0xffu));
    return XiguaRearCameraCciOk;
}

static XiguaRearCameraCciStatus cci_read_id(const XiguaRearCameraCciIo *io,
    const MasterRegs *m, XiguaRearCameraCciResult *result)
{
    uint16_t id = 0;
    XiguaRearCameraCciStatus status = cci_read_reg16(io, m, io->id_reg, &id, result);
    if (status != XiguaRearCameraCciOk)
        return status;
    result->value = id;
    return id == io->expected_id ?
        XiguaRearCameraCciOk : XiguaRearCameraCciUnexpectedSensor;
}

static XiguaRearCameraCciStatus cci_write_batch(const XiguaRearCameraCciIo *io,
    const MasterRegs *m, uint8_t slave_addr7, bool reg8,
    const XiguaRearCameraCciWrite *writes, size_t count, size_t *consumed,
    XiguaRearCameraCciResult *result)
{
    /* Pack up to 8 writes into a single CCI Q1 burst (max 20 words << 64-word Q1 FIFO). */
    uint32_t commands[24];
    unsigned words = 0;
    size_t n = 0;
    unsigned tail_delay = 0;
    commands[words++] = CciSetParam | ((uint32_t)slave_addr7 << 4);
    commands[words++] = CciLockBus;
    while (n < count && n < 8u && words + 2u <= 20u) {
        const XiguaRearCameraCciWrite *w = &writes[n];
        if (reg8) {
            if (w->width == 2) {
                commands[words++] = CciWrite | (3u << 4) |
                    ((uint32_t)(w->reg & 0xffu) << 8) |
                    ((uint32_t)((w->value >> 8) & 0xffu) << 16) |
                    ((uint32_t)(w->value & 0xffu) << 24);
            } else {
                commands[words++] = CciWrite | (2u << 4) |
                    ((uint32_t)(w->reg & 0xffu) << 8) |
                    ((uint32_t)(w->value & 0xffu) << 16);
            }
        } else if (w->width == 2) {
            commands[words++] = CciWrite | (4u << 4) | cci_address(w->reg) |
                ((uint32_t)(w->value >> 8) << 24);
            commands[words++] = (uint32_t)(w->value & 0xffu);
        } else {
            commands[words++] = CciWrite | (3u << 4) | cci_address(w->reg) |
                ((uint32_t)(w->value & 0xffu) << 24);
        }
        ++n;
        if (w->delay_us) {
            tail_delay = w->delay_us;
            break;
        }
    }
    commands[words++] = CciUnlockBus;
    commands[words++] = CciReport | CciReportInterrupt | CciReportClear;

    if (!cci_start_queue(io, m, commands, words))
        return XiguaRearCameraCciFault;
    if (!reg8)
        result->requires_sensor_reset = true;
    XiguaRearCameraCciStatus status = cci_complete(io, m, m->irq_report, result);
    if (status == XiguaRearCameraCciOk)
        status = cci_retire(io, m, result);
    if (status == XiguaRearCameraCciOk) {
        result->writes_completed += n;
        if (tail_delay)
            io->delay_us(io->context, tail_delay);
    }
    *consumed = n;
    return status;
}

static bool valid_cci_io(const XiguaRearCameraCciIo *io)
{
    return io && io->read32 && io->write32 && io->delay_us &&
        io->master <= 1 && io->slave_addr7 != 0 && io->expected_id != 0 &&
        (io->clock_hz == 19200000 || io->clock_hz == 37500000);
}

static XiguaRearCameraCciResult cci_run_session(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    uint8_t slave_addr7, bool reg8,
    const XiguaRearCameraCciWrite *writes1, size_t count1,
    const XiguaRearCameraCciWrite *writes2, size_t count2,
    uint16_t expected_width, uint16_t expected_height)
{
    XiguaRearCameraCciResult result = {.status = XiguaRearCameraCciInvalid};
    if (!valid_cci_io(io) || !expected_version || expected_version == UINT32_MAX ||
        !slave_addr7 || slave_addr7 > 0x7fu ||
        (count1 && !writes1) || (count2 && !writes2))
        return result;

    const MasterRegs *m = &kMasters[io->master];
    result.version = io->read32(io->context, CciVersion);
    if (result.version != expected_version) {
        result.status = XiguaRearCameraCciWrongVersion;
        return result;
    }
    if (!cci_idle(io) || io->read32(io->context, CciIrqStatus)) {
        result.status = XiguaRearCameraCciBusy;
        return result;
    }

    uint32_t saved_mask = io->read32(io->context, CciIrqMask);
    io->write32(io->context, CciIrqMask, m->owned_events);
    if (!cci_reset(io, m, true)) {
        result.status = XiguaRearCameraCciTimeout;
        result.requires_reset = true;
        return result;
    }

    io->write32(io->context, CciIrqMask, m->owned_events);
    if (result.version != CciVersionLegacy)
        io->write32(io->context, m->mbase + CciOffReadThreshold, CciNormalReadThreshold);
    cci_configure_timing(io, m);
    result.status = reg8 ? XiguaRearCameraCciOk : cci_read_id(io, m, &result);
    for (size_t i = 0; i < count1 && result.status == XiguaRearCameraCciOk; ) {
        size_t done = 0;
        result.status = cci_write_batch(io, m, slave_addr7, reg8, &writes1[i], count1 - i, &done, &result);
        i += done ? done : 1u;
    }
    for (size_t i = 0; i < count2 && result.status == XiguaRearCameraCciOk; ) {
        size_t done = 0;
        result.status = cci_write_batch(io, m, slave_addr7, reg8, &writes2[i], count2 - i, &done, &result);
        i += done ? done : 1u;
    }
    if (!reg8 && result.status == XiguaRearCameraCciOk && expected_width && expected_height) {
        uint16_t w = 0, h = 0;
        result.status = cci_read_reg16(io, m, 0x034cu, &w, &result);
        if (result.status == XiguaRearCameraCciOk)
            result.status = cci_read_reg16(io, m, 0x034eu, &h, &result);
        if (result.status == XiguaRearCameraCciOk && (w != expected_width || h != expected_height))
            result.status = XiguaRearCameraCciModeMismatch;
    }

    if (result.status != XiguaRearCameraCciOk &&
        result.status != XiguaRearCameraCciUnexpectedSensor) {
        io->write32(io->context, CciHalt, m->halt_bit);
        (void)cci_wait_irq(io, m->irq_halt_done);
    }
    result.requires_reset = !cci_reset(io, m, false);
    if (result.requires_reset) {
        if (result.status == XiguaRearCameraCciOk)
            result.status = XiguaRearCameraCciTimeout;
        result.value = 0;
        return result;
    }
    io->write32(io->context, CciIrqMask, saved_mask);
    if (result.status == XiguaRearCameraCciOk && !expected_width)
        result.requires_sensor_reset = false;
    return result;
}

XiguaRearCameraCciResult xigua_rear_camera_cci_apply(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    const XiguaRearCameraCciWrite *writes, size_t count)
{
    return cci_run_session(io, expected_version, io ? io->slave_addr7 : 0, false,
        writes, count, NULL, 0, 0, 0);
}

#ifndef XIGUA27_MODEM_RUNTIME
XiguaRearCameraCciResult xigua_rear_camera_cci_probe(
    const XiguaRearCameraCciIo *io, uint32_t expected_version)
{
    return xigua_rear_camera_cci_apply(io, expected_version, NULL, 0);
}
#endif

XiguaRearCameraCciResult xigua_rear_camera_cci_write_device(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    uint8_t slave_addr7, const XiguaRearCameraCciWrite *writes, size_t count)
{
    return cci_run_session(io, expected_version, slave_addr7, true,
        writes, count, NULL, 0, 0, 0);
}

XiguaRearCameraCciResult xigua_rear_camera_cci_configure(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    const XiguaRearCameraCciWrite *init_writes, size_t init_count,
    const XiguaRearCameraCciWrite *mode_writes, size_t mode_count,
    uint16_t expected_width, uint16_t expected_height)
{
    return cci_run_session(io, expected_version, io ? io->slave_addr7 : 0, false,
        init_writes, init_count, mode_writes, mode_count, expected_width, expected_height);
}
