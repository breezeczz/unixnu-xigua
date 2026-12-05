/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraPhy.h"

enum {
    PhyBytes = 0x2000,
    LaneEnable = 0x1014,
    CphyLanes = 0x2a,
    DphyLanes = 0xd5,
};

static bool valid_writes(const XiguaRearCameraPhyWrite *writes, size_t count)
{
    if (!writes || !count)
        return false;
    for (size_t index = 0; index < count; ++index)
        if ((writes[index].offset & 3u) || writes[index].offset >= PhyBytes)
            return false;
    return true;
}

static bool camphy_valid(const XiguaRearCameraRdiIo *io, void (*delay_us)(void *, unsigned),
    const XiguaRearCameraPhyProgram *program, XiguaRearCameraPhyState *state)
{
    if (!io || !io->read || !io->write || !delay_us || !program || !state || !program->phy_base)
        return false;
    const uint8_t allowed = program->cphy ? CphyLanes : DphyLanes;
    return program->lane_enable && !(program->lane_enable & ~allowed) &&
        valid_writes(program->start, program->start_count) &&
        valid_writes(program->stop, program->stop_count) &&
        program->stop[0].offset == LaneEnable && program->stop[0].value == 0;
}

static bool camphy_run(const XiguaRearCameraRdiIo *io, uintptr_t base,
    void (*delay_us)(void *, unsigned), const XiguaRearCameraPhyWrite *writes, size_t count)
{
    for (size_t index = 0; index < count; ++index) {
        if (!io->write(io->context, base + writes[index].offset, writes[index].value))
            return false;
        if (writes[index].delay_us)
            delay_us(io->context, writes[index].delay_us);
    }
    return true;
}

XiguaRearCameraPhyStatus xigua_rear_camera_phy_start(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), const XiguaRearCameraPhyProgram *program,
    XiguaRearCameraPhyState *state)
{
    if (!camphy_valid(io, delay_us, program, state))
        return XiguaCameraPhyInvalid;
    if (*state != XiguaCameraPhyIdle)
        return XiguaCameraPhyBusy;
    const uintptr_t base = program->phy_base;
    uint32_t lanes;
    if (!io->read(io->context, base + LaneEnable, &lanes))
        return XiguaCameraPhyIoError;
    if (lanes != 0)
        return XiguaCameraPhyBusy;

    *state = XiguaCameraPhyUncertain;
    if (!camphy_run(io, base, delay_us, program->start, program->start_count) ||
        !io->read(io->context, base + LaneEnable, &lanes) ||
        lanes != program->lane_enable)
        return XiguaCameraPhyIoError;
    *state = XiguaCameraPhyRunning;
    return XiguaCameraPhyOk;
}

XiguaRearCameraPhyStatus xigua_rear_camera_phy_stop(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), const XiguaRearCameraPhyProgram *program,
    XiguaRearCameraPhyState *state)
{
    if (!camphy_valid(io, delay_us, program, state) || *state == XiguaCameraPhyIdle)
        return XiguaCameraPhyInvalid;
    const uintptr_t base = program->phy_base;
    *state = XiguaCameraPhyUncertain;
    uint32_t lanes;
    if (!camphy_run(io, base, delay_us, program->stop, program->stop_count) ||
        !io->read(io->context, base + LaneEnable, &lanes) || lanes != 0)
        return XiguaCameraPhyIoError;
    *state = XiguaCameraPhyIdle;
    return XiguaCameraPhyOk;
}
