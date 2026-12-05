/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraRaw10.h"

#include <stdlib.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

typedef struct {
    unsigned red;
    unsigned green;
    unsigned blue;
} Rgb;

static bool plane_fits(size_t length, size_t stride, size_t row_bytes, size_t rows)
{
    return rows && stride >= row_bytes && length >= row_bytes &&
        rows - 1 <= (length - row_bytes) / stride;
}

static inline unsigned sample_raw10(const uint8_t *row, size_t x)
{
    const uint8_t *group = row + (x >> 2) * 5;
    unsigned offset = (unsigned)(x & 3u);
    return ((unsigned)group[offset] << 2) | ((group[4] >> (offset << 1)) & 3u);
}

/* Fast half-res 2x2 Bayer cell decode: x2 = 2*x is always even, so (x2 & 3) is 0 or 2.
 * Reading the 2 adjacent RAW10 pixels (x2, x2+1) stays inside the SAME 5-byte MIPI group! */
static inline void sample_pair_even(const uint8_t *row, size_t x2, unsigned *p0, unsigned *p1)
{
    const uint8_t *group = row + (x2 >> 2) * 5;
    unsigned off = (unsigned)(x2 & 2u); /* 0 or 2 */
    uint8_t lsb = group[4];
    *p0 = ((unsigned)group[off] << 2) | ((lsb >> (off << 1)) & 3u);
    *p1 = ((unsigned)group[off + 1u] << 2) | ((lsb >> ((off + 1u) << 1)) & 3u);
}

static inline unsigned average2(unsigned a, unsigned b)
{
    return (a + b + 1u) >> 1;
}

static inline unsigned average4(unsigned a, unsigned b, unsigned c, unsigned d)
{
    return (a + b + c + d + 2u) >> 2;
}

static inline unsigned clamp_gamma(int v)
{
    return (unsigned)(v < 0 ? 0 : (v >= (int)XIGUA_RAW10_GAMMA_SIZE ? (int)(XIGUA_RAW10_GAMMA_SIZE - 1u) : v));
}

typedef struct {
    int16_t vr[XIGUA_RAW10_LSC_COLS];
    int16_t vg[XIGUA_RAW10_LSC_COLS];
    int16_t vb[XIGUA_RAW10_LSC_COLS];
} LscRow;

static inline void lsc_interp_row(const XiguaRaw10ColorCurve *curve, size_t sy, size_t source_height, LscRow *out)
{
    size_t max_y = source_height > 1 ? source_height - 1 : 1;
    uint32_t gy_q8 = (uint32_t)(((uint64_t)sy * ((XIGUA_RAW10_LSC_ROWS - 1u) << 8)) / max_y);
    unsigned iy = gy_q8 >> 8;
    unsigned fy = gy_q8 & 255u;
    if (iy >= XIGUA_RAW10_LSC_ROWS - 1u) {
        iy = XIGUA_RAW10_LSC_ROWS - 2u;
        fy = 256u;
    }
    const uint16_t *r0 = curve->lsc_r + iy * XIGUA_RAW10_LSC_COLS;
    const uint16_t *r1 = r0 + XIGUA_RAW10_LSC_COLS;
    const uint16_t *g0 = curve->lsc_g + iy * XIGUA_RAW10_LSC_COLS;
    const uint16_t *g1 = g0 + XIGUA_RAW10_LSC_COLS;
    const uint16_t *b0 = curve->lsc_b + iy * XIGUA_RAW10_LSC_COLS;
    const uint16_t *b1 = b0 + XIGUA_RAW10_LSC_COLS;
    for (unsigned c = 0; c < XIGUA_RAW10_LSC_COLS; ++c) {
        out->vr[c] = (int16_t)((int)r0[c] + ((((int)r1[c] - (int)r0[c]) * (int)fy + 128) >> 8));
        out->vg[c] = (int16_t)((int)g0[c] + ((((int)g1[c] - (int)g0[c]) * (int)fy + 128) >> 8));
        out->vb[c] = (int16_t)((int)b0[c] + ((((int)b1[c] - (int)b0[c]) * (int)fy + 128) >> 8));
    }
}

static inline Rgb apply_color_lsc(const XiguaRaw10ColorCurve *curve, bool use_ccm,
    int white_cap, const LscRow *lsc, unsigned lsc_ix, unsigned lsc_fx,
    unsigned red, unsigned green, unsigned blue)
{
    int lr = curve->red[red];
    int lg = curve->green[green];
    int lb = curve->blue[blue];
    if (lsc) {
        int gr = lsc->vr[lsc_ix] + ((((int)lsc->vr[lsc_ix + 1] - (int)lsc->vr[lsc_ix]) * (int)lsc_fx + 128) >> 8);
        int gg = lsc->vg[lsc_ix] + ((((int)lsc->vg[lsc_ix + 1] - (int)lsc->vg[lsc_ix]) * (int)lsc_fx + 128) >> 8);
        int gb = lsc->vb[lsc_ix] + ((((int)lsc->vb[lsc_ix + 1] - (int)lsc->vb[lsc_ix]) * (int)lsc_fx + 128) >> 8);
        lr = (lr * gr + 128) >> 8;
        lg = (lg * gg + 128) >> 8;
        lb = (lb * gb + 128) >> 8;
    }
    if (lr > white_cap) lr = white_cap;
    if (lg > white_cap) lg = white_cap;
    if (lb > white_cap) lb = white_cap;
    if (use_ccm) {
        const int16_t *m = curve->ccm;
        int cr = (m[0] * lr + m[1] * lg + m[2] * lb + 128) >> 8;
        int cg = (m[3] * lr + m[4] * lg + m[5] * lb + 128) >> 8;
        int cb = (m[6] * lr + m[7] * lg + m[8] * lb + 128) >> 8;
        lr = (int)clamp_gamma(cr);
        lg = (int)clamp_gamma(cg);
        lb = (int)clamp_gamma(cb);
    } else {
        lr = (int)clamp_gamma(lr);
        lg = (int)clamp_gamma(lg);
        lb = (int)clamp_gamma(lb);
    }
    return (Rgb){curve->gamma[lr], curve->gamma[lg], curve->gamma[lb]};
}

static inline Rgb half_pixel_fast(const uint8_t *red_row, const uint8_t *blue_row,
    unsigned red_x, const XiguaRaw10ColorCurve *curve, bool use_ccm,
    int white_cap, const LscRow *lsc, unsigned lsc_ix, unsigned lsc_fx, size_t qx)
{
    size_t x2 = qx << 1;
    unsigned r0, r1, b0, b1;
    sample_pair_even(red_row, x2, &r0, &r1);
    sample_pair_even(blue_row, x2, &b0, &b1);
    if (red_x == 0u)
        return apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, r0, (r1 + b0 + 1u) >> 1, b1);
    return apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, r1, (r0 + b1 + 1u) >> 1, b0);
}

static inline Rgb full_pixel_fast(const XiguaRaw10Frame *raw, const XiguaRaw10ColorCurve *curve,
    bool use_ccm, int white_cap, const LscRow *lsc, unsigned lsc_ix, unsigned lsc_fx, size_t x, size_t y)
{
    const uint8_t *row = raw->data + y * raw->stride;
    const uint8_t *above = y ? row - raw->stride : row + raw->stride;
    const uint8_t *below = y + 1 < raw->height ? row + raw->stride : above;
    size_t left = x ? x - 1 : x + 1;
    size_t right = x + 1 < raw->width ? x + 1 : left;
    bool red_column = (x & 1u) == raw->red_x;
    bool red_row = (y & 1u) == raw->red_y;
    unsigned center = sample_raw10(row, x);
    unsigned horizontal_left = sample_raw10(row, left);
    unsigned horizontal_right = sample_raw10(row, right);
    unsigned vertical_above = sample_raw10(above, x);
    unsigned vertical_below = sample_raw10(below, x);

    if (red_column != red_row) {
        unsigned horizontal = average2(horizontal_left, horizontal_right);
        unsigned vertical = average2(vertical_above, vertical_below);
        return red_row ? apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, horizontal, center, vertical) :
            apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, vertical, center, horizontal);
    }
    unsigned green = average4(horizontal_left, horizontal_right, vertical_above, vertical_below);
    unsigned diagonal = average4(sample_raw10(above, left), sample_raw10(above, right),
        sample_raw10(below, left), sample_raw10(below, right));
    return red_row ? apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, center, green, diagonal) :
        apply_color_lsc(curve, use_ccm, white_cap, lsc, lsc_ix, lsc_fx, diagonal, green, center);
}

static inline uint8_t y709(Rgb rgb)
{
    return (uint8_t)((54u * rgb.red + 183u * rgb.green + 19u * rgb.blue + 128u) >> 8);
}

static inline uint8_t chroma8(int value)
{
    unsigned rounded = (unsigned)(32768 + 128 + value) >> 8;
    return rounded > 255u ? 255u : (uint8_t)rounded;
}

static inline uint8_t range8_vid(uint8_t value, unsigned span)
{
    return (uint8_t)(16u + (value * span + 127u) / 255u);
}

typedef struct {
    size_t start;
    uint64_t step;
} Axis;

static Axis centered_axis(size_t sensor, size_t crop, size_t output)
{
    return (Axis){(sensor - crop) / 2, ((uint64_t)crop << 32) / output};
}

static inline size_t map_pixel(Axis axis, size_t coordinate)
{
    return axis.start + (size_t)((axis.step * coordinate + (axis.step >> 1)) >> 32);
}

#ifdef __aarch64__
static inline void neon_ccm_gamma8(const XiguaRaw10ColorCurve *curve, bool use_ccm,
    const int16_t lr_in[8], const int16_t lg_in[8], const int16_t lb_in[8],
    uint8_t out_r[8], uint8_t out_g[8], uint8_t out_b[8])
{
    int16_t cr_a[8], cg_a[8], cb_a[8];
    if (use_ccm) {
        const int16_t *m = curve->ccm;
        int16x8_t vr = vld1q_s16(lr_in);
        int16x8_t vg = vld1q_s16(lg_in);
        int16x8_t vb = vld1q_s16(lb_in);
        int16x4_t vr_lo = vget_low_s16(vr), vr_hi = vget_high_s16(vr);
        int16x4_t vg_lo = vget_low_s16(vg), vg_hi = vget_high_s16(vg);
        int16x4_t vb_lo = vget_low_s16(vb), vb_hi = vget_high_s16(vb);
        int16x8_t v0 = vdupq_n_s16(0), vmax = vdupq_n_s16((int16_t)(XIGUA_RAW10_GAMMA_SIZE - 1u));

        int32x4_t rlo = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_lo, m[0]), vg_lo, m[1]), vb_lo, m[2]);
        int32x4_t rhi = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_hi, m[0]), vg_hi, m[1]), vb_hi, m[2]);
        int16x8_t or8 = vminq_s16(vmaxq_s16(vcombine_s16(vrshrn_n_s32(rlo, 8), vrshrn_n_s32(rhi, 8)), v0), vmax);

        int32x4_t glo = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_lo, m[3]), vg_lo, m[4]), vb_lo, m[5]);
        int32x4_t ghi = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_hi, m[3]), vg_hi, m[4]), vb_hi, m[5]);
        int16x8_t og8 = vminq_s16(vmaxq_s16(vcombine_s16(vrshrn_n_s32(glo, 8), vrshrn_n_s32(ghi, 8)), v0), vmax);

        int32x4_t blo = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_lo, m[6]), vg_lo, m[7]), vb_lo, m[8]);
        int32x4_t bhi = vmlal_n_s16(vmlal_n_s16(vmull_n_s16(vr_hi, m[6]), vg_hi, m[7]), vb_hi, m[8]);
        int16x8_t ob8 = vminq_s16(vmaxq_s16(vcombine_s16(vrshrn_n_s32(blo, 8), vrshrn_n_s32(bhi, 8)), v0), vmax);

        vst1q_s16(cr_a, or8);
        vst1q_s16(cg_a, og8);
        vst1q_s16(cb_a, ob8);
        const uint8_t *gam = curve->gamma;
        for (unsigned i = 0; i < 8; ++i) {
            out_r[i] = gam[cr_a[i]];
            out_g[i] = gam[cg_a[i]];
            out_b[i] = gam[cb_a[i]];
        }
    } else {
        const uint8_t *gam = curve->gamma;
        for (unsigned i = 0; i < 8; ++i) {
            out_r[i] = gam[lr_in[i]];
            out_g[i] = gam[lg_in[i]];
            out_b[i] = gam[lb_in[i]];
        }
    }
}

static inline void neon_half_row_8(const uint8_t *red_row, const uint8_t *blue_row,
    unsigned red_x, const XiguaRaw10ColorCurve *curve, bool use_ccm,
    int white_cap, const LscRow *lsc, const uint8_t *ix8, const uint8_t *fx8,
    const uint16_t *sx8, uint8_t out_r[8], uint8_t out_g[8], uint8_t out_b[8])
{
    int16_t lr[8], lg[8], lb[8];
    const uint16_t *cr = curve->red, *cg = curve->green, *cb = curve->blue;
    if (red_x == 0u) {
        for (unsigned i = 0; i < 8; ++i) {
            size_t x2 = (size_t)sx8[i] << 1;
            unsigned r0, r1, b0, b1;
            sample_pair_even(red_row, x2, &r0, &r1);
            sample_pair_even(blue_row, x2, &b0, &b1);
            int vr = cr[r0], vg = cg[(r1 + b0 + 1u) >> 1], vb = cb[b1];
            if (lsc) {
                unsigned ix = ix8[i], fx = fx8[i];
                int gr = lsc->vr[ix] + ((((int)lsc->vr[ix + 1] - (int)lsc->vr[ix]) * (int)fx + 128) >> 8);
                int gg = lsc->vg[ix] + ((((int)lsc->vg[ix + 1] - (int)lsc->vg[ix]) * (int)fx + 128) >> 8);
                int gb = lsc->vb[ix] + ((((int)lsc->vb[ix + 1] - (int)lsc->vb[ix]) * (int)fx + 128) >> 8);
                vr = (vr * gr + 128) >> 8;
                vg = (vg * gg + 128) >> 8;
                vb = (vb * gb + 128) >> 8;
            }
            if (vr > white_cap) vr = white_cap;
            if (vg > white_cap) vg = white_cap;
            if (vb > white_cap) vb = white_cap;
            lr[i] = (int16_t)vr;
            lg[i] = (int16_t)vg;
            lb[i] = (int16_t)vb;
        }
    } else {
        for (unsigned i = 0; i < 8; ++i) {
            size_t x2 = (size_t)sx8[i] << 1;
            unsigned r0, r1, b0, b1;
            sample_pair_even(red_row, x2, &r0, &r1);
            sample_pair_even(blue_row, x2, &b0, &b1);
            int vr = cr[r1], vg = cg[(r0 + b1 + 1u) >> 1], vb = cb[b0];
            if (lsc) {
                unsigned ix = ix8[i], fx = fx8[i];
                int gr = lsc->vr[ix] + ((((int)lsc->vr[ix + 1] - (int)lsc->vr[ix]) * (int)fx + 128) >> 8);
                int gg = lsc->vg[ix] + ((((int)lsc->vg[ix + 1] - (int)lsc->vg[ix]) * (int)fx + 128) >> 8);
                int gb = lsc->vb[ix] + ((((int)lsc->vb[ix + 1] - (int)lsc->vb[ix]) * (int)fx + 128) >> 8);
                vr = (vr * gr + 128) >> 8;
                vg = (vg * gg + 128) >> 8;
                vb = (vb * gb + 128) >> 8;
            }
            if (vr > white_cap) vr = white_cap;
            if (vg > white_cap) vg = white_cap;
            if (vb > white_cap) vb = white_cap;
            lr[i] = (int16_t)vr;
            lg[i] = (int16_t)vg;
            lb[i] = (int16_t)vb;
        }
    }
    neon_ccm_gamma8(curve, use_ccm, lr, lg, lb, out_r, out_g, out_b);
}

static inline uint8x8_t neon_y709_8(uint8x8_t r, uint8x8_t g, uint8x8_t b)
{
    uint16x8_t acc = vmull_u8(r, vdup_n_u8(54));
    acc = vmlal_u8(acc, g, vdup_n_u8(183));
    acc = vmlal_u8(acc, b, vdup_n_u8(19));
    return vrshrn_n_u16(acc, 8);
}

static inline void neon_uv709_4(uint8x8_t tr, uint8x8_t tg, uint8x8_t tb,
    uint8x8_t br, uint8x8_t bg, uint8x8_t bb, uint8_t *uv_dst)
{
    /* 2x2 average: pairwise sum top + pairwise sum bottom -> 4 lanes of u16, >> 2 rounded */
    uint16x4_t sr = vadd_u16(vpaddl_u8(tr), vpaddl_u8(br));
    uint16x4_t sg = vadd_u16(vpaddl_u8(tg), vpaddl_u8(bg));
    uint16x4_t sb = vadd_u16(vpaddl_u8(tb), vpaddl_u8(bb));
    int16x4_t r4 = vreinterpret_s16_u16(vrshr_n_u16(sr, 2));
    int16x4_t g4 = vreinterpret_s16_u16(vrshr_n_u16(sg, 2));
    int16x4_t b4 = vreinterpret_s16_u16(vrshr_n_u16(sb, 2));

    int32x4_t base = vdupq_n_s32(32768 + 128);
    int32x4_t u32 = vmlal_n_s16(vmlal_n_s16(vmlal_n_s16(base, r4, -29), g4, -99), b4, 128);
    int32x4_t v32 = vmlal_n_s16(vmlal_n_s16(vmlal_n_s16(base, r4, 128), g4, -116), b4, -12);
    uint16x4_t u16 = vqshrun_n_s32(u32, 8);
    uint16x4_t v16 = vqshrun_n_s32(v32, 8);
    uint8x8_t uv_u = vqmovn_u16(vcombine_u16(u16, v16));
    /* Interleave 4 U (lanes 0..3) and 4 V (lanes 4..7) into 8 bytes at uv_dst */
    uint8x8_t zip = vzip1_u8(uv_u, vext_u8(uv_u, uv_u, 4));
    vst1_u8(uv_dst, zip);
}
#endif

bool xigua_raw10_to_nv12_rows(const XiguaRaw10Frame *raw, const XiguaRaw10ColorCurve *curve,
    XiguaRaw10Scale scale, const XiguaNv12Frame *output, size_t first_row, size_t rows)
{
    if (!raw || !raw->data || !curve || !output || !output->luma.data || !output->chroma.data ||
        (scale != XiguaRaw10FullSize && scale != XiguaRaw10HalfSize) ||
        raw->red_x > 1 || raw->red_y > 1 ||
        !raw->width || raw->width % 4 || raw->width / 4 > SIZE_MAX / 5 ||
        !raw->height || raw->height % (2 * (size_t)scale) ||
        raw->width > UINT32_MAX || raw->height > UINT32_MAX ||
        !plane_fits(raw->length, raw->stride, (raw->width / 4) * 5, raw->height))
        return false;

    size_t width = output->width, height = output->height;
    const XiguaNv12Plane luma = output->luma, chroma = output->chroma;
    if (!width || !height || (width | height | first_row | rows) & 1u ||
        width > UINT32_MAX || height > UINT32_MAX ||
        !rows || first_row >= height || rows > height - first_row ||
        !plane_fits(luma.length, luma.stride, width, height) ||
        !plane_fits(chroma.length, chroma.stride, width, height / 2))
        return false;

    size_t source_width = raw->width / scale, source_height = raw->height / scale;
    size_t crop_width = source_width, crop_height = source_height;
    uint64_t horizontal = (uint64_t)source_height * width;
    uint64_t vertical = (uint64_t)source_width * height;
    if (horizontal < vertical)
        crop_width = (size_t)(horizontal / height);
    else if (vertical < horizontal)
        crop_height = (size_t)(vertical / width);
    if (curve->zoom_x256 > 256u) {
        uint32_t z = curve->zoom_x256 > 2560u ? 2560u : curve->zoom_x256;
        crop_width = (crop_width * 256u) / z;
        crop_height = (crop_height * 256u) / z;
        if (crop_width < 16) crop_width = 16;
        if (crop_height < 16) crop_height = 16;
    }
    if (!crop_width || !crop_height)
        return false;

    const Axis columns = centered_axis(source_width, crop_width, width);
    const Axis lines = centered_axis(source_height, crop_height, height);
    const bool use_ccm = (curve->ccm[0] | curve->ccm[4] | curve->ccm[8]) != 0;
    const bool use_lsc = curve->use_lsc;
    const int white_cap = (curve->white_cap > 0 && curve->white_cap < XIGUA_RAW10_GAMMA_SIZE)
        ? (int)curve->white_cap : 1023;
    const bool video_range = output->video_range;

    /* Precompute column coordinate LUT + LSC horizontal indices once per stripe. */
    uint16_t sx_stack[4096];
    uint8_t lsc_ix_stack[4096];
    uint8_t lsc_fx_stack[4096];
    uint16_t *sx_lut = sx_stack;
    uint8_t *lsc_ix = lsc_ix_stack;
    uint8_t *lsc_fx = lsc_fx_stack;
    if (width > 4096) {
        sx_lut = (uint16_t *)malloc(width * sizeof(uint16_t));
        lsc_ix = (uint8_t *)malloc(width);
        lsc_fx = (uint8_t *)malloc(width);
        if (!sx_lut || !lsc_ix || !lsc_fx) {
            if (sx_lut != sx_stack) free(sx_lut);
            if (lsc_ix != lsc_ix_stack) free(lsc_ix);
            if (lsc_fx != lsc_fx_stack) free(lsc_fx);
            return false;
        }
    }
    const size_t max_sx = source_width > 1 ? source_width - 1 : 1;
    for (size_t x = 0; x < width; ++x) {
        size_t sx = map_pixel(columns, x);
        sx_lut[x] = (uint16_t)sx;
        if (use_lsc) {
            uint32_t gx_q8 = (uint32_t)(((uint64_t)sx * ((XIGUA_RAW10_LSC_COLS - 1u) << 8)) / max_sx);
            unsigned ix = gx_q8 >> 8;
            unsigned fx = gx_q8 & 255u;
            if (ix >= XIGUA_RAW10_LSC_COLS - 1u) {
                ix = XIGUA_RAW10_LSC_COLS - 2u;
                fx = 255u;
            }
            lsc_ix[x] = (uint8_t)ix;
            lsc_fx[x] = (uint8_t)fx;
        } else {
            lsc_ix[x] = 0;
            lsc_fx[x] = 0;
        }
    }

    LscRow top_lsc_buf, bot_lsc_buf;
    if (scale == XiguaRaw10HalfSize) {
        const unsigned red_x = raw->red_x;
        const size_t r_off = raw->red_y ? raw->stride : 0;
        const size_t b_off = raw->red_y ? 0 : raw->stride;
        for (size_t y = first_row; y < first_row + rows; y += 2) {
            uint8_t *first = luma.data + y * luma.stride;
            uint8_t *second = first + luma.stride;
            uint8_t *uv = chroma.data + (y >> 1) * chroma.stride;
            size_t top_sy = map_pixel(lines, y);
            size_t bot_sy = map_pixel(lines, y + 1);
            const uint8_t *top_base = raw->data + (top_sy << 1) * raw->stride;
            const uint8_t *bot_base = raw->data + (bot_sy << 1) * raw->stride;
            const uint8_t *top_r = top_base + r_off, *top_b = top_base + b_off;
            const uint8_t *bot_r = bot_base + r_off, *bot_b = bot_base + b_off;
            const bool same_row = (top_sy == bot_sy);
            const LscRow *top_lsc = NULL, *bot_lsc = NULL;
            if (use_lsc) {
                lsc_interp_row(curve, top_sy, source_height, &top_lsc_buf);
                top_lsc = &top_lsc_buf;
                if (same_row) {
                    bot_lsc = top_lsc;
                } else {
                    lsc_interp_row(curve, bot_sy, source_height, &bot_lsc_buf);
                    bot_lsc = &bot_lsc_buf;
                }
            }

            if (!video_range) {
                size_t x = 0;
#ifdef __aarch64__
                for (; x + 8 <= width; x += 8) {
                    uint8_t tr_a[8], tg_a[8], tb_a[8];
                    neon_half_row_8(top_r, top_b, red_x, curve, use_ccm, white_cap,
                        top_lsc, lsc_ix + x, lsc_fx + x, sx_lut + x, tr_a, tg_a, tb_a);
                    uint8x8_t tr = vld1_u8(tr_a), tg = vld1_u8(tg_a), tb = vld1_u8(tb_a);
                    uint8x8_t y0 = neon_y709_8(tr, tg, tb);
                    vst1_u8(first + x, y0);
                    if (same_row) {
                        vst1_u8(second + x, y0);
                        neon_uv709_4(tr, tg, tb, tr, tg, tb, uv + x);
                    } else {
                        uint8_t br_a[8], bg_a[8], bb_a[8];
                        neon_half_row_8(bot_r, bot_b, red_x, curve, use_ccm, white_cap,
                            bot_lsc, lsc_ix + x, lsc_fx + x, sx_lut + x, br_a, bg_a, bb_a);
                        uint8x8_t br = vld1_u8(br_a), bg = vld1_u8(bg_a), bb = vld1_u8(bb_a);
                        vst1_u8(second + x, neon_y709_8(br, bg, bb));
                        neon_uv709_4(tr, tg, tb, br, bg, bb, uv + x);
                    }
                }
#endif
                for (; x < width; x += 2) {
                    size_t left = sx_lut[x], right = sx_lut[x + 1];
                    Rgb a = half_pixel_fast(top_r, top_b, red_x, curve, use_ccm, white_cap, top_lsc, lsc_ix[x], lsc_fx[x], left);
                    Rgb b = half_pixel_fast(top_r, top_b, red_x, curve, use_ccm, white_cap, top_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right);
                    Rgb c = half_pixel_fast(bot_r, bot_b, red_x, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x], lsc_fx[x], left);
                    Rgb d = half_pixel_fast(bot_r, bot_b, red_x, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right);
                    first[x] = y709(a);
                    first[x + 1] = y709(b);
                    second[x] = y709(c);
                    second[x + 1] = y709(d);
                    int r = (int)average4(a.red, b.red, c.red, d.red);
                    int g = (int)average4(a.green, b.green, c.green, d.green);
                    int blue = (int)average4(a.blue, b.blue, c.blue, d.blue);
                    uv[x] = chroma8(-29 * r - 99 * g + 128 * blue);
                    uv[x + 1] = chroma8(128 * r - 116 * g - 12 * blue);
                }
            } else {
                for (size_t x = 0; x < width; x += 2) {
                    size_t left = sx_lut[x], right = sx_lut[x + 1];
                    Rgb a = half_pixel_fast(top_r, top_b, red_x, curve, use_ccm, white_cap, top_lsc, lsc_ix[x], lsc_fx[x], left);
                    Rgb b = half_pixel_fast(top_r, top_b, red_x, curve, use_ccm, white_cap, top_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right);
                    Rgb c = half_pixel_fast(bot_r, bot_b, red_x, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x], lsc_fx[x], left);
                    Rgb d = half_pixel_fast(bot_r, bot_b, red_x, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right);
                    first[x] = range8_vid(y709(a), 219);
                    first[x + 1] = range8_vid(y709(b), 219);
                    second[x] = range8_vid(y709(c), 219);
                    second[x + 1] = range8_vid(y709(d), 219);
                    int r = (int)average4(a.red, b.red, c.red, d.red);
                    int g = (int)average4(a.green, b.green, c.green, d.green);
                    int blue = (int)average4(a.blue, b.blue, c.blue, d.blue);
                    uv[x] = range8_vid(chroma8(-29 * r - 99 * g + 128 * blue), 224);
                    uv[x + 1] = range8_vid(chroma8(128 * r - 116 * g - 12 * blue), 224);
                }
            }
        }
    } else {
        for (size_t y = first_row; y < first_row + rows; y += 2) {
            uint8_t *first = luma.data + y * luma.stride;
            uint8_t *second = first + luma.stride;
            uint8_t *uv = chroma.data + (y >> 1) * chroma.stride;
            size_t top = map_pixel(lines, y);
            size_t bottom = map_pixel(lines, y + 1);
            const LscRow *top_lsc = NULL, *bot_lsc = NULL;
            if (use_lsc) {
                lsc_interp_row(curve, top, source_height, &top_lsc_buf);
                top_lsc = &top_lsc_buf;
                if (top == bottom) {
                    bot_lsc = top_lsc;
                } else {
                    lsc_interp_row(curve, bottom, source_height, &bot_lsc_buf);
                    bot_lsc = &bot_lsc_buf;
                }
            }
            if (!video_range) {
                for (size_t x = 0; x < width; x += 2) {
                    size_t left = sx_lut[x], right = sx_lut[x + 1];
                    Rgb a = full_pixel_fast(raw, curve, use_ccm, white_cap, top_lsc, lsc_ix[x], lsc_fx[x], left, top);
                    Rgb b = full_pixel_fast(raw, curve, use_ccm, white_cap, top_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right, top);
                    Rgb c = full_pixel_fast(raw, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x], lsc_fx[x], left, bottom);
                    Rgb d = full_pixel_fast(raw, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right, bottom);
                    first[x] = y709(a);
                    first[x + 1] = y709(b);
                    second[x] = y709(c);
                    second[x + 1] = y709(d);
                    int r = (int)average4(a.red, b.red, c.red, d.red);
                    int g = (int)average4(a.green, b.green, c.green, d.green);
                    int blue = (int)average4(a.blue, b.blue, c.blue, d.blue);
                    uv[x] = chroma8(-29 * r - 99 * g + 128 * blue);
                    uv[x + 1] = chroma8(128 * r - 116 * g - 12 * blue);
                }
            } else {
                for (size_t x = 0; x < width; x += 2) {
                    size_t left = sx_lut[x], right = sx_lut[x + 1];
                    Rgb a = full_pixel_fast(raw, curve, use_ccm, white_cap, top_lsc, lsc_ix[x], lsc_fx[x], left, top);
                    Rgb b = full_pixel_fast(raw, curve, use_ccm, white_cap, top_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right, top);
                    Rgb c = full_pixel_fast(raw, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x], lsc_fx[x], left, bottom);
                    Rgb d = full_pixel_fast(raw, curve, use_ccm, white_cap, bot_lsc, lsc_ix[x + 1], lsc_fx[x + 1], right, bottom);
                    first[x] = range8_vid(y709(a), 219);
                    first[x + 1] = range8_vid(y709(b), 219);
                    second[x] = range8_vid(y709(c), 219);
                    second[x + 1] = range8_vid(y709(d), 219);
                    int r = (int)average4(a.red, b.red, c.red, d.red);
                    int g = (int)average4(a.green, b.green, c.green, d.green);
                    int blue = (int)average4(a.blue, b.blue, c.blue, d.blue);
                    uv[x] = range8_vid(chroma8(-29 * r - 99 * g + 128 * blue), 224);
                    uv[x + 1] = range8_vid(chroma8(128 * r - 116 * g - 12 * blue), 224);
                }
            }
        }
    }

    if (sx_lut != sx_stack)
        free(sx_lut);
    if (lsc_ix != lsc_ix_stack)
        free(lsc_ix);
    if (lsc_fx != lsc_fx_stack)
        free(lsc_fx);
    return true;
}
