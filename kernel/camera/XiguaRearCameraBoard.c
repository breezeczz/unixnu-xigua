/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraBoard.h"
#include "XiguaRearCameraRegisters.h"

#ifdef XIGUA27_MODEM_RUNTIME
#include <kern/misc_protos.h>
#define BOARD_LOG(...) printf(__VA_ARGS__)
#else
#define BOARD_LOG(...) do {} while (0)
#endif

/*
 * Register layout from pinned OnePlus Kalama CAMCC, pinctrl-kalama, and
 * xigua_camera_overlay_common.dtsi / live PJA110 FDT:
 *   Rear Main (IMX890): CCI0 M0 (0xac15000), MCLK2 (GPIO102), RST1 (GPIO117),
 *                       AF (GPIO52), SDA0/SCL0 (GPIO110/111), L3M/L5M/L1M/L10B/L7M.
 *   Front (S5K3P9):     CCI1 M1 (0xac16000), MCLK4 (GPIO104), RST4 (GPIO120),
 *                       AON_CCI (GPIO208/209), L4M / PM8550VS_C GPIO4 / L10B.
 */
enum {
    TitanGdscr = 0x0adf4058,
    TitanStatus = 0x0adf405c,

    RearCciRoot = 0x0adf3900,
    RearCciGate = 0x0adf3a2c,
    RearMclkRoot = 0x0adf5260,
    RearMclkGate = 0x0adf538c,
    RearCciBase = 0x0ac15000,
    RearCciEnableWord = 0x17100138,
    RearCciEnableBit = 1u << 10,     /* SPI 426 -> INTID 458 */
    RearResetControl = 0x0f175000,   /* GPIO 117 */
    RearAfControl = 0x0f134000,      /* GPIO 52 */
    RearMclkControl = 0x0f166000,    /* GPIO 102 */
    RearSdaControl = 0x0f16e000,     /* GPIO 110 */
    RearSclControl = 0x0f16f000,     /* GPIO 111 */

    FrontCciRoot = 0x0adf3a30,
    FrontCciGate = 0x0adf3b5c,
    FrontMclkRoot = 0x0adf54c0,
    FrontMclkGate = 0x0adf55ec,
    FrontCciBase = 0x0ac16000,
    FrontCciEnableWord = 0x17100138,
    FrontCciEnableBit = 1u << 11,    /* SPI 427 -> INTID 459 */
    FrontResetControl = 0x0f178000,  /* GPIO 120 */
    FrontMclkControl = 0x0f168000,   /* GPIO 104 (cam_aon_mclk4) */
    FrontSdaControl = 0x0f1d0000,    /* GPIO 208 (aon_cci) */
    FrontSclControl = 0x0f1d1000,    /* GPIO 209 (aon_cci) */

    UltraWideMclkRoot = 0x0adf5130,
    UltraWideMclkGate = 0x0adf525c,
    UltraWideResetControl = 0x0f176000, /* GPIO 118 (RST2) */
    UltraWideMclkControl = 0x0f165000,  /* GPIO 101 (MCLK1) */
    UltraWideSdaControl = 0x0f170000,   /* GPIO 112 (CCI0 M1 SDA) */
    UltraWideSclControl = 0x0f171000,   /* GPIO 113 (CCI0 M1 SCL) */

    PinMux = 0xfu << 2,
    PinDrive = 7u << 6,
    PinOutput = 1u << 9,
    PinPull = 3u,
    PinEgpioPresent = 1u << 11,
    PinEgpioEnable = 1u << 12,
    GpioHigh = 1u << 1,
    RcgHardwareControl = 1u << 20,
};

typedef struct {
    const XiguaRearCameraBoardIo *io;
    uintptr_t cci_base;
    XiguaRearCameraRegisterChange changes[16];
    XiguaRearCameraRegisters registers;
    uint32_t rails;
    bool cci_fault;
} Board;

bool xigua_camera_wait(const XiguaRearCameraBoardIo *io,
    uintptr_t address, uint32_t mask, uint32_t expected)
{
    for (unsigned poll = 0; poll < 200; ++poll) {
        uint32_t value;
        if (!io->read(io->context, address, &value))
            return false;
        if ((value & mask) == expected)
            return true;
        io->delay_us(io->context, 10);
    }
    return false;
}

bool xigua_camera_update_root(const XiguaRearCameraBoardIo *io, uintptr_t cmd)
{
    uint32_t value;
    return io->read(io->context, cmd, &value) && !(value & XiguaCameraRcgUpdate) &&
        io->write(io->context, cmd, value | XiguaCameraRcgUpdate) &&
        xigua_camera_wait(io, cmd, XiguaCameraRcgUpdate, 0);
}

bool xigua_camera_set(XiguaRearCameraRegisters *registers, uintptr_t address,
    uint32_t mask, uint32_t bits, uintptr_t update)
{
    const XiguaRearCameraBoardIo *io = registers->io;
    uint32_t before, after;
    if (registers->count == registers->capacity || (bits & ~mask) ||
        !io->read(io->context, address, &before))
        return false;
    uint32_t value = (before & ~mask) | bits;
    if (value == before)
        return true;

    registers->changes[registers->count++] = (XiguaRearCameraRegisterChange){
        .address = address, .saved = before, .active = value, .mask = mask, .update = update,
    };
    return io->write(io->context, address, value) &&
        (!update || xigua_camera_update_root(io, update)) &&
        io->read(io->context, address, &after) && (after & mask) == bits;
}

bool xigua_camera_gate(XiguaRearCameraRegisters *registers, uintptr_t address,
    bool verify_clock)
{
    unsigned before = registers->count;
    bool enabled = xigua_camera_set(registers, address, 1, 1, 0);
    if (verify_clock && registers->count != before) {
        XiguaRearCameraRegisterChange *gate = &registers->changes[before];
        gate->restore_address = address;
        gate->restore_mask = XIGUA_CAMERA_CLOCK_OFF;
        gate->restore_value = gate->saved & XIGUA_CAMERA_CLOCK_OFF;
    }
    return enabled && (!verify_clock ||
        xigua_camera_wait(registers->io, address, XIGUA_CAMERA_CLOCK_OFF, 0));
}

bool xigua_camera_restore(XiguaRearCameraRegisters *registers, unsigned keep)
{
    const XiguaRearCameraBoardIo *io = registers->io;
    while (registers->count > keep) {
        const XiguaRearCameraRegisterChange *change = &registers->changes[registers->count - 1];
        uint32_t before, after;
        if ((change->update && !xigua_camera_wait(io, change->update, XiguaCameraRcgUpdate, 0)) ||
            !io->read(io->context, change->address, &before))
            return false;
        uint32_t value = (before & ~change->mask) | (change->saved & change->mask);
        if (before != value && ((before & change->mask) != (change->active & change->mask) ||
            !io->write(io->context, change->address, value) ||
            (change->update && !xigua_camera_update_root(io, change->update)) ||
            (!change->restore_write_only &&
                (!io->read(io->context, change->address, &after) ||
                 (after & change->mask) != (change->saved & change->mask)))))
            return false;
        if (change->restore_mask && !xigua_camera_wait(io, change->restore_address,
            change->restore_mask, change->restore_value))
            return false;
        --registers->count;
    }
    return true;
}

static bool clock_on(Board *board, uintptr_t root, uintptr_t gate, uint32_t rate_cfg)
{
    const XiguaRearCameraBoardIo *io = board->io;
    uint32_t gate_before, root_before;
    if (!io->read(io->context, gate, &gate_before) ||
        (gate_before & (XIGUA_CAMERA_CLOCK_OFF | 1u)) != XIGUA_CAMERA_CLOCK_OFF ||
        !io->read(io->context, root, &root_before) || (root_before & XiguaCameraRcgUpdate))
        return false;
    return xigua_camera_set(&board->registers, root + XiguaCameraRcgConfig,
            XiguaCameraRcgRateMask, rate_cfg, root) &&
        xigua_camera_gate(&board->registers, gate, true);
}

static bool pin_set_apps(Board *board, uintptr_t ctl, uint32_t value)
{
    uint32_t cur = 0;
    if (!board->io->read(board->io->context, ctl, &cur))
        return false;
    uint32_t mask = PinMux | PinPull | PinDrive | PinOutput;
    if (cur & PinEgpioPresent) {
        mask |= PinEgpioEnable;
        value |= PinEgpioEnable;
    }
    return xigua_camera_set(&board->registers, ctl, mask, value, 0);
}

static uint32_t cci_read(void *context, uint32_t offset)
{
    Board *board = context;
    uint32_t value;
    if (!board->cci_fault &&
        board->io->read(board->io->context, board->cci_base + offset, &value))
        return value;
    board->cci_fault = true;
    return UINT32_MAX;
}

static void cci_write(void *context, uint32_t offset, uint32_t value)
{
    Board *board = context;
    if (!board->cci_fault &&
        !board->io->write(board->io->context, board->cci_base + offset, value))
        board->cci_fault = true;
}

static void cci_delay(void *context, unsigned microseconds)
{
    Board *board = context;
    if (!board->cci_fault)
        board->io->delay_us(board->io->context, microseconds);
}

static bool rail(Board *board, XiguaRearCameraRail id, bool enable)
{
    if (!board->io->set_rail(board->io->context, id, enable))
        return false;
    if (enable)
        board->rails |= 1u << id;
    else
        board->rails &= ~(1u << id);
    return true;
}

#ifdef __APPLE__
#define BOARD_TBL __attribute__((section("__DATA,__camtbl")))
#else
#define BOARD_TBL
#endif

enum {
    BoardStepEnd = 0xffu,
    BoardStepAfHigh = 0xfeu,
};

typedef struct {
    uint8_t op;      /* XiguaRearCameraRail, BoardStepAfHigh, or BoardStepEnd */
    uint8_t delay_ms;
} BoardStep;

typedef struct {
    uintptr_t cci_base, cci_root, cci_gate, mclk_root, mclk_gate;
    uintptr_t irq_word, rst_ctl, mclk_ctl, sda_ctl, scl_ctl;
    uint32_t irq_bit;
    uint16_t id_reg, expected_id;
    uint8_t master, slave_addr7;
    uint8_t has_af, mclk_first;
    BoardStep on_steps[7];
    uint8_t off_rails[6];
} BoardSpec;

static const BoardSpec BOARD_TBL kBoardSpecs[XiguaCameraCount] = {
    [XiguaCameraIdRear] = {
        RearCciBase, RearCciRoot, RearCciGate, RearMclkRoot, RearMclkGate,
        RearCciEnableWord, RearResetControl, RearMclkControl, RearSdaControl, RearSclControl,
        RearCciEnableBit, 0x0016u, 0x0890u, 0u, 0x1au, 1u, 1u,
        {
            {XiguaCameraAnalog, 1}, {XiguaCameraAuxiliary1, 0}, {XiguaCameraDigital, 0},
            {XiguaCameraIo, 0}, {BoardStepAfHigh, 1}, {XiguaCameraAuxiliary2, 1}, {BoardStepEnd, 0},
        },
        {XiguaCameraAuxiliary2, XiguaCameraIo, XiguaCameraDigital, XiguaCameraAnalog, XiguaCameraAuxiliary1, BoardStepEnd},
    },
    [XiguaCameraIdFront] = {
        FrontCciBase, FrontCciRoot, FrontCciGate, FrontMclkRoot, FrontMclkGate,
        FrontCciEnableWord, FrontResetControl, FrontMclkControl, FrontSdaControl, FrontSclControl,
        FrontCciEnableBit, 0x0000u, 0x3109u, 1u, 0x10u, 0u, 0u,
        {
            {XiguaCameraFrontAnalog, 0}, {XiguaCameraFrontDigital, 0}, {XiguaCameraIo, 1},
            {BoardStepEnd, 0},
        },
        {XiguaCameraIo, XiguaCameraFrontDigital, XiguaCameraFrontAnalog, BoardStepEnd},
    },
    [XiguaCameraIdUltraWide] = {
        RearCciBase, RearCciRoot, RearCciGate, UltraWideMclkRoot, UltraWideMclkGate,
        RearCciEnableWord, UltraWideResetControl, UltraWideMclkControl, UltraWideSdaControl, UltraWideSclControl,
        RearCciEnableBit, 0x0016u, 0x0355u, 1u, 0x1au, 0u, 1u,
        {
            {XiguaCameraUltraWideAnalog, 1}, {XiguaCameraUltraWideDigital, 1}, {XiguaCameraIo, 1},
            {BoardStepEnd, 0},
        },
        {XiguaCameraIo, XiguaCameraUltraWideDigital, XiguaCameraUltraWideAnalog, BoardStepEnd},
    },
};

XiguaRearCameraBoardResult xigua_rear_camera_board_run_camera(
    const XiguaRearCameraBoardIo *io, uint32_t camera_id, uint32_t cci_clock_hz,
    XiguaRearCameraSensorOperation operation, void *context)
{
    XiguaRearCameraBoardResult result = {.status = XiguaCameraBoardInvalid,
        .cci.status = XiguaRearCameraCciInvalid};
    if (!io || !io->read || !io->write || !io->delay_us || !io->set_rail || !operation ||
        camera_id >= XiguaCameraCount ||
        (cci_clock_hz != 19200000u && cci_clock_hz != 37500000u))
        return result;

    const BoardSpec *sp = &kBoardSpecs[camera_id];
    uint32_t titan, power, irq;
    result.status = XiguaCameraBoardUnpowered;
    if (!io->read(io->context, TitanGdscr, &titan) || !(titan & XIGUA_CAMERA_CLOCK_OFF) ||
        !io->read(io->context, TitanStatus, &power) || !(power & (1u << 16)))
        return result;
    result.status = XiguaCameraBoardIrqOwned;
    if (!io->read(io->context, sp->irq_word, &irq) || (irq & sp->irq_bit))
        return result;

    Board board = {.io = io, .cci_base = sp->cci_base};
    board.registers = (XiguaRearCameraRegisters){io, board.changes,
        (unsigned)(sizeof(board.changes) / sizeof(board.changes[0])), 0};

    result.status = XiguaCameraBoardPins;
    if (!xigua_camera_set(&board.registers, sp->rst_ctl + 4, GpioHigh, 0, 0) ||
        !pin_set_apps(&board, sp->rst_ctl, PinOutput))
        goto restore_pads;
    if (sp->has_af) {
        if (!xigua_camera_set(&board.registers, RearAfControl + 4, GpioHigh, 0, 0) ||
            !pin_set_apps(&board, RearAfControl, PinOutput))
            goto restore_pads;
    }
    if (!pin_set_apps(&board, sp->mclk_ctl, (1u << 2) | (1u << 6)) ||
        !pin_set_apps(&board, sp->sda_ctl, (1u << 2) | (2u << 6) | 3u) ||
        !pin_set_apps(&board, sp->scl_ctl, (1u << 2) | (2u << 6) | 3u))
        goto restore_pads;

    result.status = XiguaCameraBoardClock;
    const uint32_t cci_cfg = cci_clock_hz == 37500000u ?
        ((1u << 8) | 31u | RcgHardwareControl) : 1u;
    if (!clock_on(&board, sp->cci_root, sp->cci_gate, cci_cfg))
        goto restore_pads;
    unsigned before_power = board.registers.count;

    for (unsigned i = 0; sp->on_steps[i].op != BoardStepEnd; ++i) {
        if (sp->on_steps[i].op == BoardStepAfHigh) {
            result.status = XiguaCameraBoardPins;
            if (!xigua_camera_set(&board.registers, RearAfControl + 4, GpioHigh, GpioHigh, 0))
                goto power_down;
        } else {
            result.status = XiguaCameraBoardSupply;
            if (!rail(&board, (XiguaRearCameraRail)sp->on_steps[i].op, true))
                goto retain;
        }
        if (sp->on_steps[i].delay_ms)
            io->delay_us(io->context, (unsigned)sp->on_steps[i].delay_ms * 1000u);
    }

    for (unsigned step = 0; step < 2; ++step) {
        const bool do_mclk = (step == 0) ? (sp->mclk_first != 0) : (sp->mclk_first == 0);
        if (do_mclk) {
            result.status = XiguaCameraBoardClock;
            if (!clock_on(&board, sp->mclk_root, sp->mclk_gate, 1u))
                goto power_down;
        } else {
            result.status = XiguaCameraBoardPins;
            if (!xigua_camera_set(&board.registers, sp->rst_ctl + 4, GpioHigh, GpioHigh, 0))
                goto power_down;
        }
        io->delay_us(io->context, 2000);
    }

    result.status = XiguaCameraBoardController;
    uint32_t version = cci_read(&board, 0);
    if (board.cci_fault || version == 0 || version == UINT32_MAX) {
        result.cci_access_fault = board.cci_fault;
        goto power_down;
    }
    const XiguaRearCameraCciIo cci = {
        .context = &board,
        .read32 = cci_read,
        .write32 = cci_write,
        .delay_us = cci_delay,
        .clock_hz = cci_clock_hz,
        .master = sp->master,
        .slave_addr7 = sp->slave_addr7,
        .id_reg = sp->id_reg,
        .expected_id = sp->expected_id,
    };
    bool op_retain = false;
    result.cci = operation(context, &cci, version, &op_retain);
    result.cci_access_fault = board.cci_fault;
    if (board.cci_fault || result.cci.requires_reset || op_retain)
        goto retain;
    result.status = result.cci.status == XiguaRearCameraCciOk ?
        XiguaCameraBoardOk : XiguaCameraBoardSensor;

power_down:
    if (!xigua_camera_restore(&board.registers, before_power))
        goto restore_failed;
    for (unsigned i = 0; sp->off_rails[i] != BoardStepEnd; ++i) {
        XiguaRearCameraRail r = (XiguaRearCameraRail)sp->off_rails[i];
        if ((board.rails & (1u << r)) && !rail(&board, r, false))
            goto retain;
    }

restore_pads:
    if (!xigua_camera_restore(&board.registers, 0))
        goto restore_failed;
    return result;
restore_failed:
    result.status = XiguaCameraBoardRestore;
retain:
    result.retain_power = true;
    return result;
}

#ifndef XIGUA27_MODEM_RUNTIME
XiguaRearCameraBoardResult xigua_rear_camera_board_run_at_rate(
    const XiguaRearCameraBoardIo *io, uint32_t cci_clock_hz,
    XiguaRearCameraSensorOperation operation, void *context)
{
    return xigua_rear_camera_board_run_camera(io, XiguaCameraIdRear, cci_clock_hz,
        operation, context);
}

XiguaRearCameraBoardResult xigua_rear_camera_board_run(
    const XiguaRearCameraBoardIo *io,
    XiguaRearCameraSensorOperation operation, void *context)
{
    return xigua_rear_camera_board_run_camera(io, XiguaCameraIdRear, 19200000u,
        operation, context);
}

static XiguaRearCameraCciResult probe_op(void *context, const XiguaRearCameraCciIo *cci,
    uint32_t version, bool *retain_power)
{
    (void)context;
    *retain_power = false;
    return xigua_rear_camera_cci_probe(cci, version);
}

XiguaRearCameraBoardResult xigua_rear_camera_board_probe(
    const XiguaRearCameraBoardIo *io)
{
    return xigua_rear_camera_board_run(io, probe_op, NULL);
}
#endif
