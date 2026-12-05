/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_POOL_SPEC_H
#define XIGUA_REAR_CAMERA_POOL_SPEC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t width, height, pixel_format, row_alignment;
} XiguaCameraPoolSpec;

static inline bool xigua_camera_pool_spec_valid(XiguaCameraPoolSpec s,
    uint32_t sensor_width, uint32_t sensor_height)
{
    bool fmt_ok = s.pixel_format == 0x34323066u || /* 420f */
                  s.pixel_format == 0x34323076u || /* 420v */
                  s.pixel_format == 0x78663230u || /* xf20 */
                  s.pixel_format == 0x78343230u;   /* x420 */
    if (!s.width || !s.height || ((s.width | s.height) & 1u) ||
        s.width > sensor_width || s.height > sensor_height ||
        !fmt_ok || !s.row_alignment || s.row_alignment > 65536u ||
        (s.row_alignment & (s.row_alignment - 1u)))
        return false;
    uint64_t bpp = (s.pixel_format == 0x78663230u || s.pixel_format == 0x78343230u) ? 2u : 1u;
    uint64_t stride = ((uint64_t)s.width * bpp + s.row_alignment - 1u) & ~((uint64_t)s.row_alignment - 1u);
    return stride * s.height * 3u / 2u <= 64u * 1024u * 1024u;
}

#endif
