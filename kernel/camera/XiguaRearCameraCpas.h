/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_CPAS_H
#define XIGUA_REAR_CAMERA_CPAS_H

#include "XiguaRearCameraRdi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The platform owns CPAS and starts it before CCI or the receiver. Finish
 * only after the owning operation has stopped all camera traffic. */
bool xigua_rear_camera_cpas_activate(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), bool *retain_power);
bool xigua_rear_camera_cpas_finish(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned));

/* Complete the Titan 780 CPAS Q-channel handshake with ICP clock held. */
bool xigua_rear_camera_camnoc_activate_for_phy(const XiguaRearCameraRdiIo *io,
    unsigned phy_index, void (*delay_us)(void *, unsigned), bool *retain_power);
bool xigua_rear_camera_camnoc_activate(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), bool *retain_power);

/* Read back the writer and lane shutdown while the receiver is clocked. */
bool xigua_rear_camera_receiver_stopped_for_phy(const XiguaRearCameraRdiIo *io,
    unsigned phy_index);
bool xigua_rear_camera_receiver_stopped(const XiguaRearCameraRdiIo *io);

#ifdef __cplusplus
}
#endif

#endif
