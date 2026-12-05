/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_REGISTERS_H
#define XIGUA_REAR_CAMERA_REGISTERS_H

#include "XiguaRearCameraBoard.h"

enum {
    XiguaCameraRcgConfig = 4,
    XiguaCameraRcgUpdate = 1,
    XiguaCameraRcgRateMask = 0x1f | (7u << 8) | (3u << 12) | (1u << 20),
};
#define XIGUA_CAMERA_CLOCK_OFF (UINT32_C(1) << 31)

typedef struct {
    uintptr_t address;
    uint32_t saved;
    uint32_t active;
    uint32_t mask;
    uintptr_t update;
    uintptr_t restore_address;
    uint32_t restore_mask;
    uint32_t restore_value;
    bool restore_write_only;
} XiguaRearCameraRegisterChange;

typedef struct {
    const XiguaRearCameraBoardIo *io;
    XiguaRearCameraRegisterChange *changes;
    unsigned capacity;
    unsigned count;
} XiguaRearCameraRegisters;

bool xigua_camera_wait(const XiguaRearCameraBoardIo *io,
    uintptr_t address, uint32_t mask, uint32_t expected);
bool xigua_camera_update_root(const XiguaRearCameraBoardIo *io, uintptr_t cmd);
bool xigua_camera_set(XiguaRearCameraRegisters *registers, uintptr_t address,
    uint32_t mask, uint32_t bits, uintptr_t update);
bool xigua_camera_gate(XiguaRearCameraRegisters *registers, uintptr_t address,
    bool verify_clock);
bool xigua_camera_restore(XiguaRearCameraRegisters *registers, unsigned keep);

#endif
