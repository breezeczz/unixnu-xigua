/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_RAW10_H
#define XIGUA_REAR_CAMERA_RAW10_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t stride;
    size_t width;
    size_t height;
    unsigned red_x;
    unsigned red_y;
} XiguaRaw10Frame;

typedef struct {
    uint8_t *data;
    size_t length;
    size_t stride;
} XiguaNv12Plane;

#define XIGUA_RAW10_GAMMA_SIZE 4096u
#define XIGUA_RAW10_LSC_COLS 17u
#define XIGUA_RAW10_LSC_ROWS 13u
#define XIGUA_RAW10_LSC_SIZE (XIGUA_RAW10_LSC_COLS * XIGUA_RAW10_LSC_ROWS)

typedef struct {
    uint16_t red[1024];    /* Linearized + AWB-gained R (1024 = 1.0 nominal white) */
    uint16_t green[1024];  /* Linearized + AWB-gained G (1024 = 1.0 nominal white) */
    uint16_t blue[1024];   /* Linearized + AWB-gained B (1024 = 1.0 nominal white) */
    int16_t ccm[9];        /* 3x3 linear CCM scaled by 256 (0 -> identity) */
    uint8_t gamma[XIGUA_RAW10_GAMMA_SIZE]; /* GTM highlight roll-off + sRGB OETF LUT */
    uint32_t zoom_x256;    /* Digital zoom factor * 256 (<=256 means 1.0x) */
    uint16_t white_cap;    /* Per-channel highlight clamp before CCM (0 -> 1023) */
    bool use_lsc;          /* Enable 17x13 bilinear Lens Shading Correction */
    uint16_t lsc_r[XIGUA_RAW10_LSC_SIZE]; /* Q8 (256 = 1.0x) */
    uint16_t lsc_g[XIGUA_RAW10_LSC_SIZE]; /* Q8 (256 = 1.0x) */
    uint16_t lsc_b[XIGUA_RAW10_LSC_SIZE]; /* Q8 (256 = 1.0x) */
} XiguaRaw10ColorCurve;

typedef enum {
    XiguaRaw10FullSize = 1,
    XiguaRaw10HalfSize = 2,
} XiguaRaw10Scale;

typedef struct {
    size_t width;
    size_t height;
    bool video_range;
    XiguaNv12Plane luma;
    XiguaNv12Plane chroma;
} XiguaNv12Frame;

/* The curves map interpolated linear sensor samples to BT.709 R'G'B'.
 * The output uses BT.709 Y'CbCr with interleaved Cb, Cr. It center crops
 * to the requested aspect ratio. Render disjoint pairs of rows in parallel
 * when the caller owns the planes for the duration of every call. */
bool xigua_raw10_to_nv12_rows(const XiguaRaw10Frame *raw, const XiguaRaw10ColorCurve *curve,
    XiguaRaw10Scale scale, const XiguaNv12Frame *output, size_t first_row, size_t rows);

#endif
