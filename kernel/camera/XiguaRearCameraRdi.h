/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_RDI_H
#define XIGUA_REAR_CAMERA_RDI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    XiguaRearCameraRaw10Bytes = 5120 * 3072,
    XiguaRearCameraStreamSlots = 4,
};

typedef struct {
    void *context;
    bool (*read)(void *context, uintptr_t address, uint32_t *value);
    bool (*write)(void *context, uintptr_t address, uint32_t value);
} XiguaRearCameraRdiIo;

typedef struct {
    uint32_t csid_version;
    uint32_t ife_version;
    uint16_t lane_assignment;
    uint8_t lane_count;
    uint8_t phy_sel;       /* CSID780 phy_sel = phy_index + 1 (2=CSIPHY1, 3=CSIPHY2) */
    bool cphy;
    uint64_t iova;
    size_t mapped_bytes;
    size_t frame_bytes;    /* Exact RAW10 frame bytes (256-byte aligned) */
} XiguaRearCameraRdiInput;

typedef enum {
    XiguaCameraRdiIdle,
    XiguaCameraRdiRunning,
    XiguaCameraRdiFrame,
    XiguaCameraRdiStopped,
    XiguaCameraRdiUncertain,
} XiguaRearCameraRdiState;

typedef enum {
    XiguaCameraRdiOk,
    XiguaCameraRdiInvalid,
    XiguaCameraRdiBusy,
    XiguaCameraRdiVersion,
    XiguaCameraRdiIoError,
    XiguaCameraRdiRxError,
    XiguaCameraRdiPending,
    XiguaCameraRdiOutOfOrder,
} XiguaRearCameraRdiStatus;

typedef struct {
    XiguaRearCameraRdiState state;
    uint32_t rx_irq;
    uint32_t done_irq;
    uint32_t programmed_address;
    uint32_t queued_address;
    uint32_t consumed_address;
    uint32_t reset_irq;
    uint32_t saved_csid_top;
    uint32_t saved_csid_irq_mask;
    uint32_t saved_ife_clock_override;
    uint32_t saved_ife_test_control;
    uint64_t mapping_iova;
    size_t mapping_bytes;
    size_t frame_bytes;
} XiguaRearCameraRdi;

/*
 * Receive the verified IMX890 4096x3072 RAW10 mode on PHY2 -> CSID0 RDI0 ->
 * IFE0 write client 23. The caller owns clocks, PHY, CSID0 and IFE0, masks
 * their GIC lines, and holds the APPS SMMU lease and its buffer throughout.
 * The sensor remains in standby until start succeeds.
 */
XiguaRearCameraRdiStatus xigua_rear_camera_rdi_start(const XiguaRearCameraRdiIo *io,
    const XiguaRearCameraRdiInput *input, XiguaRearCameraRdi *rdi);
/* Append one free slot from the owned mapping. Keep its memory reserved
 * until completion identifies it or the receiver has drained. */
XiguaRearCameraRdiStatus xigua_rear_camera_rdi_queue(const XiguaRearCameraRdiIo *io,
    XiguaRearCameraRdi *rdi, uint64_t iova);
XiguaRearCameraRdiStatus xigua_rear_camera_rdi_poll(const XiguaRearCameraRdiIo *io,
    XiguaRearCameraRdi *rdi);

/*
 * Stop the sensor before stopping the receiver. On success no new frames
 * are admitted. DMA ownership still requires a bus drain or platform reset
 * before the caller retires the SMMU mapping.
 */
XiguaRearCameraRdiStatus xigua_rear_camera_rdi_stop(const XiguaRearCameraRdiIo *io,
    void (*delay_us)(void *, unsigned), XiguaRearCameraRdi *rdi);

#endif
