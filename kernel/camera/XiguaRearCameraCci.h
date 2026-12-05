/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_CCI_H
#define XIGUA_REAR_CAMERA_CCI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *context;
    uint32_t (*read32)(void *context, uint32_t offset);
    void (*write32)(void *context, uint32_t offset, uint32_t value);
    void (*delay_us)(void *context, unsigned microseconds);
    uint32_t clock_hz;
    uint8_t master;        /* 0 = CCI_MASTER_0, 1 = CCI_MASTER_1 */
    uint8_t slave_addr7;   /* 7-bit I2C address (0x1a IMX890, 0x10 S5K3P9) */
    uint16_t id_reg;       /* 0x0016 IMX890, 0x0000 S5K3P9 */
    uint16_t expected_id;  /* 0x0890 IMX890, 0x3109 S5K3P9 */
} XiguaRearCameraCciIo;

typedef enum {
    XiguaRearCameraCciOk,
    XiguaRearCameraCciInvalid,
    XiguaRearCameraCciWrongVersion,
    XiguaRearCameraCciBusy,
    XiguaRearCameraCciTimeout,
    XiguaRearCameraCciNack,
    XiguaRearCameraCciFault,
    XiguaRearCameraCciFifo,
    XiguaRearCameraCciUnexpectedSensor,
    XiguaRearCameraCciModeMismatch,
} XiguaRearCameraCciStatus;

typedef struct {
    XiguaRearCameraCciStatus status;
    uint32_t version;
    uint32_t transfer_irq;
    uint16_t value;
    size_t writes_completed;
    bool requires_reset;
    bool requires_sensor_reset;
} XiguaRearCameraCciResult;

XiguaRearCameraCciResult xigua_rear_camera_cci_probe(
    const XiguaRearCameraCciIo *io, uint32_t expected_version);

typedef struct {
    uint16_t reg;
    uint16_t value;
    uint8_t width;      /* 1 = 8-bit value, 2 = 16-bit big-endian value */
    uint32_t delay_us;
} XiguaRearCameraCciWrite;

XiguaRearCameraCciResult xigua_rear_camera_cci_apply(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    const XiguaRearCameraCciWrite *writes, size_t count);

/* Write 8-bit-addressed registers (1- or 2-byte big-endian data) to an auxiliary
 * I2C slave on the active CCI master (e.g., JD5516W AF actuator at 7-bit 0x0c). */
XiguaRearCameraCciResult xigua_rear_camera_cci_write_device(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    uint8_t slave_addr7, const XiguaRearCameraCciWrite *writes, size_t count);

XiguaRearCameraCciResult xigua_rear_camera_cci_configure(
    const XiguaRearCameraCciIo *io, uint32_t expected_version,
    const XiguaRearCameraCciWrite *init_writes, size_t init_count,
    const XiguaRearCameraCciWrite *mode_writes, size_t mode_count,
    uint16_t expected_width, uint16_t expected_height);

#endif
