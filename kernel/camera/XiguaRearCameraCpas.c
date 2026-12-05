/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraCpas.h"

#ifdef XIGUA27_MODEM_RUNTIME
#include <kern/misc_protos.h>
#endif

/* PJA110 CPAS top and the Titan 780 / CPAS 1.0.0 Q-channel table. */
enum {
    CpasTop = 0x0ac13000,
    CameraVersion = 0x00070800,
    CpasVersion = 0x10000000,
    QChannelControl = CpasTop + 0x5c,
    QChannelStatus = CpasTop + 0x60,
    QAcceptN = 1,
    QDeny = 2,
    IcpBranch = 0x0adf38f0,
    Phy1LaneEnable = 0x0ace7014,
    Phy2LaneEnable = 0x0ace9014,
    Phy4LaneEnable = 0x0aced014,
    CsidRdi0Config = 0x0acb7500,
    Ife0WriteClient23Config = 0x0ac64500,
    PollCount = 50,
    PollIntervalUs = 200,
};

static bool cpas_ready(const XiguaRearCameraRdiIo *io)
{
    void *context = io->context;
    uint32_t camera = 0, cpas = 0, icp = 0;
    return io->read(context, CpasTop, &camera) &&
        io->read(context, CpasTop + 4, &cpas) && io->read(context, IcpBranch, &icp) &&
        camera == CameraVersion && cpas == CpasVersion && (icp & 0x80000001u) == 1;
}

bool xigua_rear_camera_receiver_stopped_for_phy(const XiguaRearCameraRdiIo *io,
    unsigned phy_index)
{
    if (!io || !io->read || (phy_index != 1 && phy_index != 2 && phy_index != 4))
        return false;
    void *context = io->context;
    const uintptr_t lane_enable = phy_index == 1 ? Phy1LaneEnable :
        (phy_index == 4 ? Phy4LaneEnable : Phy2LaneEnable);
    uint32_t phy, csid, writer;
    return
        io->read(context, lane_enable, &phy) && !phy &&
        io->read(context, CsidRdi0Config, &csid) && !(csid & 0x80000000u) &&
        io->read(context, Ife0WriteClient23Config, &writer) && !(writer & 1);
}

#ifndef XIGUA27_MODEM_RUNTIME
bool xigua_rear_camera_receiver_stopped(const XiguaRearCameraRdiIo *io)
{
    return xigua_rear_camera_receiver_stopped_for_phy(io, 2);
}
#endif

static bool wait_channel(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), uint32_t expected)
{
    for (unsigned poll = 0; poll < PollCount; ++poll) {
        uint32_t status;
        if (!io->read(io->context, QChannelStatus, &status))
            return false;
        if ((status & (QAcceptN | QDeny)) == expected)
            return true;
        delay_us(io->context, PollIntervalUs);
    }
    return false;
}

bool xigua_rear_camera_cpas_activate(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), bool *retain_power)
{
    if (!retain_power)
        return false;
    *retain_power = false;
    if (!io || !io->read || !io->write || !delay_us || !cpas_ready(io))
        return false;
    if (wait_channel(io, delay_us, QAcceptN))
        return true;

    uint32_t control;
    *retain_power = true;
    if (!io->read(io->context, QChannelControl, &control) || control ||
        !io->write(io->context, QChannelControl, 1) ||
        !io->read(io->context, QChannelControl, &control) || control != 1 ||
        !wait_channel(io, delay_us, QAcceptN))
        return false;
    *retain_power = false;
    return true;
}

bool xigua_rear_camera_camnoc_activate_for_phy(const XiguaRearCameraRdiIo *io,
    unsigned phy_index, void (*delay_us)(void *, unsigned), bool *retain_power)
{
    if (!retain_power)
        return false;
    *retain_power = false;
    return xigua_rear_camera_receiver_stopped_for_phy(io, phy_index) &&
        xigua_rear_camera_cpas_activate(io, delay_us, retain_power);
}

#ifndef XIGUA27_MODEM_RUNTIME
bool xigua_rear_camera_camnoc_activate(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), bool *retain_power)
{
    return xigua_rear_camera_camnoc_activate_for_phy(io, 2, delay_us, retain_power);
}
#endif

bool xigua_rear_camera_cpas_finish(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned))
{
    if (!io || !io->read || !io->write || !delay_us || !cpas_ready(io))
        return false;
    void *context = io->context;
    uint32_t status, control;
    if (!io->read(context, QChannelStatus, &status) || !io->read(context, QChannelControl, &control))
        return false;
    if (!(status & (QAcceptN | QDeny)) && !control)
        return true;
    if ((status & (QAcceptN | QDeny)) != QAcceptN ||
        !io->write(context, QChannelControl, 0) ||
        !io->read(context, QChannelControl, &control) || control)
        return false;

    /* QACCEPTN and QDENY both clear when CAMNOC accepts quiescence. */
    return wait_channel(io, delay_us, 0);
}

