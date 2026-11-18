/*
 * Copyright (c) 2020 John Cox for Raspberry Pi Trading
 */

#include <stdatomic.h>
#include "../subprojects/pollqueue/pollqueue.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <memory.h>

#include "config.h"
#include "drmu.h"
#include "drmu_fmts.h"
#include "drmu_fourcc.h"
#include "drmu_log.h"
#include "drmu_output.h"
#include "drmu_pipe.h"
#include "drmu_scan.h"
#include "drmu_util.h"
#include "drmu_writeback.h"

#include "fb_dump_bmp.h"
#include "plane16.h"
#include "md5util.h"

#define TRACE_ALL 0

#define STRIPES (7 * 4 * 2)
#define SWIDTH 256

static void
fillstripe16(uint8_t * const p,
           const unsigned int w, const unsigned int h, const unsigned int stride,
           const unsigned int r,
           const uint64_t val0, const uint64_t add_val)
{
    unsigned int i, j, k;
    for (i = 0; i != h; ++i) {
        uint64_t x = val0;
        uint64_t * p2 = (uint64_t *)( p + i * stride);
        for (j = 0; j != w; ++j) {
            for (k = 0; k != r; ++k)
                *p2++ = x;
            x += add_val;
        }
    }
}

static void
fillpin16(uint8_t * const p,
           const unsigned int w, const unsigned int h, const unsigned int stride,
           const unsigned int r,
           const uint64_t val0, const uint64_t val1)
{
    unsigned int i, j;
    for (i = 0; i != h; ++i) {
        uint64_t * p2 = (uint64_t *)( p + i * stride);
        for (j = 0; j != w; ++j) {
            *p2++ = (j % r == 0) ? val0 : val1;
        }
    }
}


static void
fillgraduated10(uint8_t * const p, unsigned int dw, unsigned int dh, unsigned int stride)
{
    unsigned int i, j;
    const unsigned int vstripes = 4;
    const unsigned int w = (1024 / vstripes);
    const unsigned int k = dw / w;
    const unsigned int h = dh / (vstripes * 2 * 8);
    const unsigned int stripestride = h * stride;

    for (i = 1; i != 8; ++i) {
        uint8_t * const p1 = p + (i - 1) * 8 * stripestride;
        for (j = 0; j != 4; ++j) {
            uint8_t * const p2 = p1  + j * 2 * stripestride;
            uint64_t inc10 = p16val(0, (i & 4) << 4, (i & 2) << 5, (i & 1) << 6);
            uint64_t inc8  = inc10 << 2;
            const uint64_t base10 = p16val(~0U, 0, 0, 0);
            uint64_t val0 =  base10 | (inc10 * w * j);
            fillstripe16(p2,
                       w / 4, h, stride, 4 * k,
                       val0,
                       inc8);
            fillstripe16(p2 + stripestride,
                       w, h, stride, k,
                       val0, inc10);
        }
    }
}

static void
fillgradgrey10(uint8_t * const p, unsigned int dw, unsigned int dh, unsigned int stride)
{
    unsigned int j;
    const unsigned int vstripes = 16;
    const unsigned int w = (1024 / vstripes);
    const unsigned int k = dw / w;
    const unsigned int h = dh / (vstripes * 2);
    const unsigned int stripestride = h * stride;
    const uint64_t base10 = p16val(~0U, 0, 0, 0);
    const uint64_t inc10 = p16val(0, 1 << 6, 1 << 6, 1 << 6);
    const uint64_t inc8  = inc10 << 2;

    for (j = 0; j != vstripes; ++j) {
        uint8_t * const p2 = p  + j * 2 * stripestride;
        uint64_t val0 =  base10 | (inc10 * w * j);
        fillstripe16(p2,
                   w / 4, h, stride, 4 * k,
                   val0,
                   inc8);
        fillstripe16(p2 + stripestride,
                   w, h, stride, k,
                   val0, inc10);
    }
}

static void
fillpin10(uint8_t * const p, unsigned int dw, unsigned int dh, unsigned int stride)
{
    unsigned int i, j;
    const unsigned int vstripes = 8;
    const unsigned int h = dh / (vstripes * 7);
    const unsigned int stripestride = h * stride;
    const uint64_t grey = p16val(~0U, 0, 0, 0);
    unsigned int v0a = 0;
    unsigned int v1a = 0x8000;
    unsigned int v0b = 0;
    unsigned int v1b = 0x8000;

    for (i = 0; i != vstripes; ++i) {
        uint8_t * const p1 = p + i * 7 * stripestride;
        for (j = 1; j != 8; ++j) {
            uint8_t * const p2 = p1 + (j - 1) * stripestride;
            uint64_t val0 = p16val(~0U, (j & 4) ? v1a : v0a, (j & 2) ? v1b : v0b, (j & 1) ? v1b : v0b);
            fillpin16(p2, dw, h, stride, i + 2, val0, grey);
        }
    }
}

static int
plane16_to_fb_generic(drmu_fb_t * const fb,
              const uint8_t * src, unsigned int stride)
{
    const drmu_fmt_info_t * fi = drmu_fb_format_info_get(fb);
    const drmu_rect_t a = drmu_fb_active(fb);
    uint8_t * dst_datas[4];
    unsigned int dst_strides[4];

    if (fi == NULL) {
        fprintf(stderr, "FB has unknown format\n");
        return -EINVAL;
    }

    if (drmu_fmt_info_fourcc(fi) == DRM_FORMAT_P030 && drmu_fb_pitch2(fb, 0) != 0)
    {
        plane16_to_sand30(drmu_fb_data(fb, 0), drmu_fb_pitch2(fb, 0),
                          drmu_fb_data(fb, 1), drmu_fb_pitch2(fb, 1),
                          src, stride, a.w, a.h);
        return 0;
    }

    for (unsigned int i = 0; i != 4; ++i) {
        dst_datas[i] = drmu_fb_data(fb, i);
        dst_strides[i] = drmu_fb_pitch(fb, i);
    }

    plane16_to_generic(dst_datas, dst_strides, fi, src, stride, a.w, a.h);
    return 0;
}

// Case insensitive test of the tail of fname against suffix
static bool
has_suffix(const char * const fname, const char * const suffix)
{
    const size_t nlen = strlen(fname);
    const size_t slen = strlen(suffix);
    return nlen >= slen && strcasecmp(fname + nlen - slen, suffix) == 0;
}

int
fb_dump_to_file(const char * fname, drmu_fb_t * const fb)
{
    unsigned int n = 0;
    const drmu_fmt_info_t * const fi = drmu_fb_fmt_info(fb);
    FILE * ff = fopen(fname, "wb");

    if (ff == NULL)
        return -errno;

    drmu_fb_read_start(fb);
    for (n = 0; n != drmu_fmt_info_plane_count(fi); ++n) {
        const uint8_t * data = drmu_fb_data(fb, n);
        const drmu_rect_t a = drmu_fb_active(fb);
        const unsigned int wdiv = drmu_fmt_info_wdiv(fi, n);
        const unsigned int hdiv = drmu_fmt_info_hdiv(fi, n);
        const unsigned int line_len = (a.w + wdiv - 1) / wdiv;
        const unsigned int h = (a.h + hdiv - 1) / hdiv;
        const unsigned int stride = drmu_fb_pitch(fb, n);
        unsigned int y;

        for (y = 0; y != h; ++y) {
            fwrite(data + stride * y, drmu_fmt_info_pixel_bits(fi) / 8, line_len, ff);
        }
    }
    drmu_fb_read_end(fb);

    fclose(ff);
    return 0;
}

static int
read_rawfile(const char * const fname, uint8_t * const p16, const unsigned int p16_stride,
             const drmu_fmt_info_t * const fi, const unsigned int w, const unsigned int h)
{
    const uint8_t * src_datas[4] = {NULL};
    unsigned int src_strides[4] = {0};
    uint8_t * plane_bufs[4] = {NULL};
    unsigned int n;
    int rv = 0;
    FILE * ff;

    if (fi == NULL) {
        fprintf(stderr, "Unknown format for rawfile\n");
        return -EINVAL;
    }

    ff = fopen(fname, "rb");
    if (ff == NULL) {
        fprintf(stderr, "Cannot open '%s': %s\n", fname, strerror(errno));
        return -errno;
    }

    printf("Reading %dx%d %s image from '%s'\n", w, h, drmu_fmt_info_name(fi), fname);

    for (n = 0; n != drmu_fmt_info_plane_count(fi); ++n) {
        const unsigned int wdiv = drmu_fmt_info_wdiv(fi, n);
        const unsigned int hdiv = drmu_fmt_info_hdiv(fi, n);
        const unsigned int pw = (w + wdiv - 1) / wdiv;
        const unsigned int ph = (h + hdiv - 1) / hdiv;
        const unsigned int bpp = drmu_fmt_info_pixel_bits(fi) / 8;
        const unsigned int stride = pw * bpp;
        const unsigned int psize = stride * ph;

        plane_bufs[n] = malloc(psize);
        if (plane_bufs[n] == NULL) {
            fprintf(stderr, "Failed to alloc plane %d buffer\n", n);
            rv = -ENOMEM;
            goto fail;
        }
        src_datas[n] = plane_bufs[n];
        src_strides[n] = stride;

        if (fread(plane_bufs[n], psize, 1, ff) != 1) {
            fprintf(stderr, "Short read on plane %d of '%s'\n", n, fname);
            rv = -EIO;
            goto fail;
        }
    }

    plane16_from_generic(p16, p16_stride, fi, src_datas, src_strides, w, h);

fail:
    for (n = 0; n != 4; ++n)
        free(plane_bufs[n]);
    fclose(ff);
    return rv;
}

#define BT2020_RGB_Y(r, g, b) ((double)(r)*0.2627+(double)(g)*0.6780+(double)(b)*0.0593)
#define BT2020_RGB_Cb(r, g, b) (((double)(b)-BT2020_RGB_Y((r),(g),(b)))/1.8814)
#define BT2020_RGB_Cr(r, g, b) (((double)(r)-BT2020_RGB_Y((r),(g),(b)))/1.4746)
#define BT2020_RGB_P16(r, g, b) p16val(~0U, BT2020_RGB_Cr((r),(g),(b))+0x8000+0.5, BT2020_RGB_Cb((r),(g),(b))+0x8000+0.5, BT2020_RGB_Y((r),(g),(b)))

static int
color_siting(drmu_atomic_t * const da, drmu_output_t * const dout,
             uint8_t * const p16, unsigned int dw, unsigned int dh, unsigned int p16_stride,
             const bool dofrac, const uint32_t rfmt)
{
    drmu_env_t * du = drmu_atomic_env(da);
    drmu_plane_t * planes[7] = {NULL};
    drmu_fb_t * fb = NULL;
    unsigned int i;
    int rv = 0;
    uint32_t fmt = DRM_FORMAT_P030;
    uint64_t mod = DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(0);
    const unsigned int w = 18; // 16 puts the TL on an odd number so don't do that
    const unsigned int h = 18;
    const uint64_t bk = p16val(~0, 0x8000, 0x8000, 0x6000);
    const uint64_t fgh = BT2020_RGB_P16(0, 0, 230*256);
    const uint64_t fgv = BT2020_RGB_P16(230*256, 0, 0);
    const unsigned int s16_stride = w * sizeof(uint64_t);
    uint8_t * s16 = malloc(h * s16_stride);
    const unsigned int patch_wh = dh / 4;
    const unsigned int patch_gap = (dh - patch_wh * 3) / 4;
    const drmu_fmt_info_t * fi = drmu_fmt_info_find_fmt(rfmt);

    static const struct {
        drmu_chroma_siting_t color_siting;
        unsigned int patch_x, patch_y;
    } sitings[7] = {
        {DRMU_CHROMA_SITING_BOTTOM_I,      1, 2},
        {DRMU_CHROMA_SITING_BOTTOM_LEFT_I, 0, 2},
        {DRMU_CHROMA_SITING_CENTER_I,      1, 1},
        {DRMU_CHROMA_SITING_LEFT_I,        0, 1},
        {DRMU_CHROMA_SITING_TOP_I,         1, 0},
        {DRMU_CHROMA_SITING_TOP_LEFT_I,    0, 0},
        {DRMU_CHROMA_SITING_UNSPECIFIED_I, 2, 2},
    };

    (void)dw;

    if (drmu_fmt_info_is_yuv(fi)) {
        fmt = rfmt;
        mod = DRM_FORMAT_MOD_LINEAR;
    }
    else {
        printf("Using sand30 for color siting\n");
    }

    if (s16 == NULL) {
        fprintf(stderr, "Failed malloc for plane16 fb\n");
        rv = -ENOMEM;
        goto fail;
    }

    plane16_fill(s16, w, h, s16_stride, bk);
    plane16_fill(p16pos(s16, s16_stride, 0, (h / 2 - 1)), w, 2, s16_stride, fgh);
    plane16_fill(p16pos(s16, s16_stride, (w / 2 - 1), 0), 2, h, s16_stride, fgv);

    for (i = 0; i != 7; ++i) {
        if ((planes[i] = drmu_output_plane_ref_other(dout)) == NULL) {
            fprintf(stderr, "Color siting test needs 8 planes, only got %d\nMaybe don't run from X?\n", i + 1);
            rv = -ENOENT;
            goto fail;
        }
    }

    if ((fb = drmu_fb_new_dumb_mod(du, w, h, fmt, mod)) == NULL) {
        fprintf(stderr, "Failed to create siting fb\n");
        rv = -ENOMEM;
        goto fail;
    }
    drmu_fb_color_set(fb, DRMU_COLOR_ENCODING_BT2020, DRMU_COLOR_RANGE_YCBCR_LIMITED_RANGE, DRMU_COLORSPACE_BT2020_RGB);

    if (dofrac)
        drmu_fb_crop_frac_set(fb, (drmu_rect_t){.x = 0x8000, .y = 0x8000, .w = (w << 16) - 0x8000, .h = (h << 16) - 0x8000});

    plane16_to_fb_generic(fb, s16, s16_stride);

    for (i = 0; i != 7; ++i) {
        const unsigned int x = patch_gap + sitings[i].patch_x * (patch_wh + patch_gap);
        const unsigned int y = patch_gap + sitings[i].patch_y * (patch_wh + patch_gap);
        plane16_fill(p16pos(p16, p16_stride, x + patch_wh / 2 - 1, y - patch_gap / 2),
                     2, patch_wh + patch_gap,
                     p16_stride, p16val(~0U, 235 << 8, 235 << 8, 235 << 8));
        plane16_fill(p16pos(p16, p16_stride, x - patch_gap / 2, y + patch_wh / 2 - 1),
                     patch_wh + patch_gap, 2,
                     p16_stride, p16val(~0U, 235 << 8, 235 << 8, 235 << 8));

        drmu_atomic_plane_add_fb(da, planes[i], fb, (drmu_rect_t){
                        .x = x,
                        .y = y,
                        .w = patch_wh,
                        .h = patch_wh});
        drmu_atomic_plane_add_chroma_siting(da, planes[i], sitings[i].color_siting);
    }


fail:
    // Would be "better" to delete planes at the end, but if we never alloc
    // another then this is, in fact, safe (nasty though)
    for (i = 0; i != 7; ++i)
        drmu_plane_unref(planes + i);
    drmu_fb_unref(&fb);
    free(s16);
    return rv;
}

static inline unsigned int
p16_vn(uint64_t a, unsigned int n)
{
    return (a >> ((3 - n) * 16)) & 0xffff;
}

static uint64_t
p16_avgx(unsigned int n, unsigned int d, uint64_t a, uint64_t b)
{
    unsigned int r = d / 2;
    unsigned int m = d - n;

    if (n == 0)
        return a;

    return p16val(
        (p16_vn(a, 0) * m + p16_vn(b, 0) * n + r) / d,
        (p16_vn(a, 1) * m + p16_vn(b, 1) * n + r) / d,
        (p16_vn(a, 2) * m + p16_vn(b, 2) * n + r) / d,
        (p16_vn(a, 3) * m + p16_vn(b, 3) * n + r) / d);
}

#if 0
static void
grad_fill(uint8_t * const p16, const unsigned int stride,
          const unsigned int w, const unsigned int h,
          const uint64_t tl, const uint64_t tr, const uint64_t bl, const uint64_t br)
{
    unsigned int x;
    unsigned int y;

    for (y = 0; y != h; ++y) {
        uint64_t * d = (uint64_t *)(p16 + stride * y);

        for (x = 0; x != w; ++x, ++d) {
            *d = p16_avgx(y, h - 1,
                            p16_avgx(x, w - 1, tl, tr),
                            p16_avgx(x, w - 1, bl, br));
        }
    }
}
#endif

#define P(a,b) p[(((y) >> 1) + (b)) & 1][(((x) >> 1) + (a)) & 1]
static void
blob_fill(uint8_t * const p16, const unsigned int stride,
          const unsigned int w, const unsigned int h,
          const uint64_t tl, const uint64_t tr, const uint64_t bl, const uint64_t br)
{
    const uint64_t p[2][2] = {{tl, tr}, {bl, br}};
    unsigned int x, y;

    for (y = 0; y != h; ++y) {
        uint64_t * d = (uint64_t *)(p16 + stride * y);

        for (x = 0; x != w; ++x, ++d) {
            *d = p16_avgx(y & 1, 2,
                          p16_avgx(x & 1, 2, P(0,0), P(1,0)),
                          p16_avgx(x & 1, 2, P(1,0), P(1,1)));
        }
    }
}
#undef P

static drmu_fb_t *
mk_wxh(drmu_env_t * const du, const uint32_t fmt, const uint64_t mod,
       const unsigned int w, const unsigned int h,
       const uint64_t tl, const uint64_t tr, const uint64_t bl, const uint64_t br)
{
    const unsigned int ww = (w + 1) & ~1;
    const unsigned int hh = (h + 1) & ~1;
    const unsigned int p16_stride = ww * sizeof(uint64_t);
    uint8_t * const p16 = malloc(p16_stride * hh);
    const drmu_fmt_info_t * fi;

    drmu_fb_t * const fb = drmu_fb_new_dumb_mod(du, ww, hh, fmt, mod);
    if (fb == NULL)
        return NULL;
    drmu_fb_chroma_siting_set(fb, DRMU_CHROMA_SITING_TOP_LEFT);

#if 1
    blob_fill(p16, p16_stride, ww, hh, tl, tr, bl, br);
#else
    grad_fill(p16, p16_stride, ww, hh, tl, tr, bl, br);
    // Edge fill if we happen to have an odd width/height so it is clearly
    // legit to crop 420/422 to this size
    if (w != ww) {
        for (unsigned int i = 0; i != h; ++i) {
            uint64_t * d = (uint64_t *)(p16 + p16_stride * i) + w;
            d[0] = d[-1];
        }
    }
    if (h != hh)
        memcpy(p16 + p16_stride * h, p16 + p16_stride * (h - 1), p16_stride);
#endif

    fi = drmu_fb_fmt_info(fb);
    if (drmu_fmt_info_is_yuv(fi)) {
        plane16_rgb_to_yuv(p16, p16_stride, ww, hh,
                           PLANE16_BT_709,  // default for dumb
                           true,
                           drmu_color_range_is_full(drmu_fb_color_range_get(fb)));
    }

    plane16_to_fb_generic(fb, p16, p16_stride);
    free(p16);

    drmu_fb_crop_frac_set(fb, drmu_rect_shl16(drmu_rect_wh(w, h)));

    fb_dump_to_file("3x3", fb);

    return fb;
}

static int
scaleup_alpha(drmu_atomic_t * const da, drmu_output_t * const dout,
              unsigned int dw, unsigned int dh, const uint32_t fmt)
{
    drmu_env_t * const du = drmu_atomic_env(da);
    drmu_plane_t * planes[8] = {NULL};
    drmu_fb_t * fb;
    int rv = 0;
    unsigned int nw = 4;
    unsigned int nh = 2;

    for (unsigned int i = 0; i != 8; ++i) {
        if ((planes[i] = drmu_output_plane_ref_other(dout)) == NULL) {
            fprintf(stderr, "Color siting test needs 8 planes, only got %d\nMaybe don't run from X?\n", i + 1);
            rv = -ENOENT;
            goto fail;
        }
    }

    for (unsigned int ny = 0; ny != nh; ++ny) {
        for (unsigned int nx = 0; nx != nw; ++nx) {
            unsigned int n = nx + ny * nw;

            unsigned int w3 = dw / (3 * nw + 1);
            unsigned int h3 = dh / (3 * nh + 1);

#if 1
            fb = mk_wxh(du, fmt, DRM_FORMAT_MOD_LINEAR,
                        n + 1, n + 1,
                        p16val(0xffff, 0xffff, 0, 0),
                        p16val(0xffff, 0, 0xffff, 0),
                        p16val(0xffff, 0, 0, 0xffff),
                        p16val(0xffff, 0xffff, 0xffff, 0xffff));
#else
            fb = mk_wxh(du, fmt, DRM_FORMAT_MOD_LINEAR,
                        1, 1,
                        p16val(0xffff, n & 1 ? 0xffff : 0, n & 2 ? 0xffff : 0, n & 4 ? 0xffff : 0),
                        p16val(0xffff, 0, 0xffff, 0),
                        p16val(0xffff, 0, 0, 0xffff),
                        p16val(0xffff, 0xffff, 0xffff, 0xffff));
#endif

            if (fb == NULL) {
                fprintf(stderr, "Failed to create patch %d\n", n);
                continue;
            }

            drmu_atomic_plane_add_fb(da, planes[n], fb, (drmu_rect_t){
                            .x = w3 * (nx * 3 + 1),
                            .y = h3 * (ny * 3 + 1),
                            .w = w3 * 2,
                            .h = h3 * 2});
            drmu_fb_unref(&fb);
        }
    }

    return 0;

fail:
    return rv;
}

static int
alpha_test(drmu_atomic_t * const da, drmu_output_t * const dout,
             unsigned int dw, unsigned int dh, const uint32_t fmt)
{
    drmu_env_t * const du = drmu_atomic_env(da);
    unsigned int i, j;
    unsigned int w = 16;
    unsigned int h = 16;
    const unsigned int s16_stride = w * sizeof(uint64_t);
    uint8_t * s16 = malloc(h * s16_stride);

    for (i = 0; i != 2; ++i) {
        for (j = 0; j != 2; ++j) {
            drmu_plane_t * plane = drmu_output_plane_ref_other(dout);
            drmu_fb_t * fb = drmu_fb_new_dumb(du, w, h, fmt);
            uint64_t col;

            switch (i * 2 + j) {
                case 0:
                    col = p16val(0x80 << 8, 0, 0, 0xff << 8);
                    break;
                case 1:
                    col = p16val(0x80 << 8, 0, 0xff << 8, 0);
                    break;
                case 2:
                    col = p16val(0x80 << 8, 0xff << 8, 0, 0);
                    break;
                case 3:
                    col = p16val(0x80 << 8, 0xff << 8, 0xff << 8, 0xff << 8);
                    break;
            }

            plane16_fill(s16, w, h, s16_stride, col);
            plane16_to_fb_generic(fb, s16, s16_stride);
            drmu_fb_pixel_blend_mode_set(fb, DRMU_FB_PIXEL_BLEND_COVERAGE);

            drmu_atomic_plane_add_fb(da, plane, fb, (drmu_rect_t){
                            .x = dw / 8 + i * (dw / 4),
                            .y = dh / 8 + j * (dh / 4),
                            .w = dw / 2,
                            .h = dh / 2});
            drmu_fb_unref(&fb);
            // * We would like to unref plane but that isn't currently refed in the atomic
        }
    }

    free(s16);
    return 0;
}

static void
planes_print_fmts(const char * const name, const unsigned int n1, const unsigned int n2,
                  const uint32_t * fmts, const unsigned int fcnt)
{
    unsigned int i;

    if (n1 >= n2)
        return;
    printf("%s %d -> %d:\n", name, n1, n2 - 1);

    if (fcnt == 0) {
        printf("  None\n");
        return;
    }

    for (i = 0; i != fcnt; ++i) {
        const drmu_fmt_info_t * const fi = drmu_fmt_info_find_fmt(fmts[i]);
        printf("%4d: %s (%s)\n", i, drmu_log_fourcc(fmts[i]), drmu_fmt_info_name(fi));
    }
}

static void
list_pipes(drmu_env_t * const du)
{
    unsigned int i;
    drmu_plane_t * dp;

    for (i = 0; (dp = drmu_env_plane_find_n(du, i)) != NULL ; ++i) {
        unsigned int j;
        uint32_t pid;
        const char * name;

        printf("Plane %d\n", i);

        for (j = 0; drmu_plane_color_pipeline(dp, j, &pid, &name) == 0; ++j) {
            drmu_pipe_t *pipe;
            drmu_colorop_seq_t *seq;

            printf("  Pipe[%d]: id=%3d  %s\n", j, pid, name);
            pipe = drmu_pipe_new_pid(du, pid);
            if (pipe == NULL) {
                printf("    None\n");
                continue;
            }

            if ((seq = drmu_pipe_colorop_seq_load(pipe)) == NULL) {
                printf("    ** Error **\n");
            }
            else {
                unsigned int k;
                drmu_colorop_t * dco;
                for (k = 0; (dco = drmu_colorop_seq_n(seq, k)) != NULL; ++k) {
                    drmu_colorop_type_t type = drmu_colorop_type(dco);
                    printf("      [%2d] %s\n", k, drmu_colorop_type_str(type));
                    printf("        Bypass: %s\n", drmu_colorop_bypass(dco) ? "True" : "False");
                    switch (type) {
                        case DRMU_COLOROP_TYPE_1D_CURVE:
                            printf("        Curve:  %s\n", drmu_colorop_1d_curve_type(dco));
                            break;
                        case DRMU_COLOROP_TYPE_MULTIPLIER:
                            printf("        Value:  %g\n", drmu_colorop_multiplier(dco));
                            break;
                        case DRMU_COLOROP_TYPE_3X4_MATRIX:
                        {
                            unsigned int x, y;
                            const double (*vals)[4] = drmu_colorop_3x4_matrix(dco);
                            for (y = 0; y != 3; ++y) {
                                printf("        %s  ", y == 0 ? "Value:" : "      ");
                                for (x = 0; x != 4; ++x)
                                    printf(" %15.8g", vals[y][x]);
                                printf("\n");
                            }
                            break;
                        }
                        default:
                            printf("        Unknown\n");
                            break;
                    }
                }
            }

            drmu_colorop_seq_unref(&seq);
            drmu_pipe_unref(&pipe);
        }

        if (j == 0)
            printf("  None\n");

    }
}

static void
list_fmts(drmu_env_t * const du)
{
    unsigned int n = 0;
    drmu_plane_t * dp;
    drmu_conn_t * dc;
    const uint32_t * prev_fmts = NULL;
    unsigned int prev_fcnt = 0;
    unsigned int prev_n = 0;

    printf("Test: List formats\n");

    for (n = 0; (dp = drmu_env_plane_find_n(du, n)) != NULL; ++n) {
        unsigned int fcnt = 0;
        const uint32_t * fmts = drmu_plane_formats(dp, &fcnt);

        if (fcnt == prev_fcnt && memcmp(fmts, prev_fmts, sizeof(*fmts) * fcnt) == 0)
            continue;

        planes_print_fmts("Render: Planes", prev_n, n, prev_fmts, prev_fcnt);
        prev_fmts = fmts;
        prev_fcnt = fcnt;
        prev_n = n;
    }
    planes_print_fmts("Render: Planes", prev_n, n, prev_fmts, prev_fcnt);

    for (n = 0; (dc = drmu_env_conn_find_n(du, n)) != NULL; ++n) {
        unsigned int fcnt = 0;
        const uint32_t * fmts = drmu_conn_writeback_formats(dc, &fcnt);

        if (fcnt == prev_fcnt && memcmp(fmts, prev_fmts, sizeof(*fmts) * fcnt) == 0)
            continue;

        planes_print_fmts("Writeback: Conns", prev_n, n, prev_fmts, prev_fcnt);
        prev_fmts = fmts;
        prev_fcnt = fcnt;
        prev_n = n;
    }
    planes_print_fmts("Writeback: Conns", prev_n, n, prev_fmts, prev_fcnt);

}

#ifndef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP	0x15
#endif

static const char *
cap_to_name(const uint64_t cap)
{
    unsigned int i;

    static const struct {
        uint64_t cap;
        const char * name;
    } a[] = {
        {DRM_CAP_DUMB_BUFFER, "DUMB_BUFFER"},
        {DRM_CAP_VBLANK_HIGH_CRTC, "VBLANK_HIGH_CRTC"},
        {DRM_CAP_DUMB_PREFERRED_DEPTH, "DUMB_PREFERRED_DEPTH"},
        {DRM_CAP_DUMB_PREFER_SHADOW, "DUMB_PREFER_SHADOW"},
        {DRM_CAP_PRIME, "PRIME"},
        {DRM_CAP_TIMESTAMP_MONOTONIC, "TIMESTAMP_MONOTONIC"},
        {DRM_CAP_ASYNC_PAGE_FLIP, "ASYNC_PAGE_FLIP"},
        {DRM_CAP_CURSOR_WIDTH, "CURSOR_WIDTH"},
        {DRM_CAP_CURSOR_HEIGHT, "CURSOR_HEIGHT"},
        {DRM_CAP_ADDFB2_MODIFIERS, "ADDFB2_MODIFIERS"},
        {DRM_CAP_PAGE_FLIP_TARGET, "PAGE_FLIP_TARGET"},
        {DRM_CAP_CRTC_IN_VBLANK_EVENT, "CRTC_IN_VBLANK_EVENT"},
        {DRM_CAP_SYNCOBJ, "SYNCOBJ"},
        {DRM_CAP_SYNCOBJ_TIMELINE, "SYNCOBJ_TIMELINE"},
        {DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, "ATOMIC_ASYNC_PAGE_FLIP"},
        {0, "????"}
    };

    for (i = 0; a[i].cap != cap && a[i].cap != 0; ++i)
        /* Loop */;
    return a[i].name;
}

#define CONNSCAN_CONNS 1
#define CONNSCAN_CAPS  2

static void
list_cardinfo(const unsigned int flags)
{
    drmu_scan_t * dscan;
    const char * path;

    printf("Test: List connectors:\n");

    for (dscan = drmu_scan_new(NULL); (path = drmu_scan_path(dscan)) != NULL; drmu_scan_next(dscan))  {
        int fd;
        drmu_env_t * du;
        drmu_conn_t * dn;
        unsigned int i;

        printf("Card %s:\n", path);

        if ((fd = open(path, O_RDWR)) == -1) {
            printf("  Cannot open: %s\n", strerror(errno));
            continue;
        }

        if ((du = drmu_env_new_fd(fd, NULL)) == NULL) {
            printf("  Cannot create drmu environment\n");
            continue;
        }

        printf("  %s %d.%d.%d (%s)\n", drmu_env_name(du),
               drmu_env_ver_major(du), drmu_env_ver_minor(du), drmu_env_ver_patch(du),
               drmu_env_desc(du));

        if ((flags & CONNSCAN_CAPS) != 0) {
            for (i = 1;; ++i) {
                uint64_t value;
                int rv = drmu_env_get_cap(du, i, &value);
                if (rv >= 0) {
                    printf("    Cap %2d : %22s = %"PRId64, i, cap_to_name(i), value);
                    switch (i) {
                        case DRM_CAP_PRIME:
                            printf(" (");
                            if ((value & DRM_PRIME_CAP_IMPORT) != 0)
                                printf(" IMPORT");
                            if ((value & DRM_PRIME_CAP_EXPORT) != 0)
                                printf(" EXPORT");
                            if ((value & ~(DRM_PRIME_CAP_EXPORT | DRM_PRIME_CAP_IMPORT)) != 0)
                                printf(" ????");
                            printf(" )");
                            break;
                        default:
                            break;
                    }
                    printf("\n");
                }
                else if (i > 64)
                    break;
            }
        }

        if ((flags & CONNSCAN_CONNS) != 0) {
            for (i = 0; (dn = drmu_env_conn_find_n(du, i)) != NULL; ++i) {
                drmu_tri_t live = drmu_conn_is_live(dn);
                unsigned int crtc_id = drmu_conn_crtc_id_get(dn);

                printf("    [%d] %-16s ", i, drmu_conn_name(dn));
                if (crtc_id == 0)
                    printf("             ");
                else
                    printf("crtc_id=%-5d", crtc_id);
                if (live != DRMU_TRI_FALSE) {
                    if (live == DRMU_TRI_TRUE)
                        printf("Connected");
                    else
                        printf("Unknown");
                }
                printf("\n");
            }
        }

        drmu_env_unref(&du);
    }
    drmu_scan_unref(&dscan);
}

typedef struct writeback_env_s {
    drmu_writeback_env_t * wbe;
    drmu_plane_t * p2;
    drmu_output_t * dout2;
    drmu_atomic_t * da;
    uint32_t xfmt;
    drmu_rect_t dest_rect;
} writeback_env_t;

static void
writeback_fb_done_cb(void * v, struct drmu_fb_s * fb)
{
    writeback_env_t * const wbe = v;
    drmu_env_t *const du = drmu_output_env(wbe->dout2);
    drmu_atomic_t * da = drmu_atomic_new(du);

    drmu_atomic_plane_add_fb(da, wbe->p2, fb, wbe->dest_rect);

    if (drmu_atomic_queue(&da) != 0)
        printf("Atomic Q 1 failed\n");
}

static void
drmu_log_stderr_cb(void * v, enum drmu_log_level_e level, const char * fmt, va_list vl)
{
    char buf[256];
    int n = vsnprintf(buf, 255, fmt, vl);

    (void)v;
    (void)level;

    if (n >= 255)
        n = 255;
    buf[n] = '\n';
    fwrite(buf, n + 1, 1, stderr);
}

static void
usage()
{
    printf("Usage: 10bittest [opt]^ [<w>x<h>][@<hz>]\n"
           "\n"
           "Run a test: default is 10 bit colour stripes\n"
           "Hit return to exit\n"
           "Sets mode to <w>x<h> @ <hz> refresh if given and appropriate for the test\n"
           "\n"
           "-8  keep max_bpc 8\n"
           "--alpha\n"
           "    Alpha blend test\n"
           "--background <r>:<g>:<b>[:<a>]|#<rr><gg><bb>[<aa>]\n"
           "    Background colour 1st form has 16-bit values decimal or (0x..) hex\n"
           "    second form is web-like hex value with 1 or 2 digit channel values\n"
           "-C <conn name>\n"
           "    Use connection name\n"
           "-c  set con colorspace to (string) <colourspace>\n"
           "--capabilities\n"
           "    list all capabilities for all the cards we can use, can be combined with other\n"
           "    cardinfo options\n"
           "--cardinfo\n"
           "    list all cardinfo we know for all cards we can use\n"
           "--connectors\n"
           "    list all connectors for all the cards we can use, can be combined with other\n"
           "    cardinfo options\n"
           "-e <encoding>\n"
           "    set encoding of frame buffer (YUV only): 609, 709, 2020 (default)\n"
           "-f <a>,<b>,<c>,<d>\n"
           "    solid a, b, c 10-bit values\n"
           "--formats\n"
           "    list supported formats\n"
           "-F  make siting patch .5 pixel smaller\n"
           "-g  grey blocks only, otherwise colour stripes\n"
           "-H  set HDR medadata (default: don't)\n"
           "-m  Use 1 buffer per plane when constructing the FB\n"
           "    rather than 1 buffer with offsets (the default)\n"
           "-M <module name>\n"
           "    drm module name\n"
           "--md5\n"
           "    Calculate the MD5 of the writeback image\n"
           "-p  pinstripes\n"
           "-P <fmt>\n"
           "    pixel format fourcc or name\n"
           "-s  colour siting test\n"
           "--rawfile <filename>\n"
           "    Read raw pixel data from file; format from --src-fmt or -P, size from --src-size\n"
           "--src-fmt <fmt>\n"
           "    Pixel format of --rawfile data (fourcc or name); overrides -P for file read\n"
           "-r <range>\n"
           "    YUV range (YUV only): full, limited (default)\n"
           "-R <range>\n"
           "    Broadcast RGB: auto, full (default), limited\n"
           "    if -r set then defaults to that\n"
           "--size <w>x<h>|<scale>%%\n"
           "    Scale test image to <w>x<h> or scale it to <scale>%% of src size\n"
           "--src-size <w>x<h>\n"
           "    Size of test image, default is same as output resolution\n"
           "-T  if using writeback transpose the result through the connector\n"
           "-v  verbose\n"
           "-w  write to writeback rather than screen, then writen to wb.rgb\n"
           "    (see --wbfile)\n"
           "-W  as -w but display the result onscreen too\n"
           "-WW Use single FB writeback rather than whole atomic\n"
           "--wbfile <filename>\n"
           "    Set writeback dump filename (default wb.rgb)\n"
           "    If it has a .bmp suffix then a BMP is written rather than raw\n"
           "    pixel data; this requires a non-subsampled RGB writeback format\n"
           "--wbfmt <fmt>\n"
           "    Set writeback buffer format (fourcc or name)\n"
           "-y  Use SAND30 frame buffer\n"
           "\n"
           "Stripes have values incrementing as for 8-bit data at the top and\n"
           "incrementing for 10-bit at the bottom\n"
           "Pinstripes iterate through the 7 easy colours and then get 1 pixel\n"
           "wider on repeat\n");
    exit(1);
}

static const struct option longopts[] =
{
#define OPT_ALPHA 256
    {
        .name = "alpha",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_ALPHA
    },
#define OPT_WBFMT 257
    {
        .name = "wbfmt",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_WBFMT
    },
#define OPT_SCALEUP 258
    {
        .name = "scaleup",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_SCALEUP
    },
#define OPT_LIST_FORMATS 259
    {
        .name = "formats",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_LIST_FORMATS
    },
#define OPT_SIZE 260
    {
        .name = "size",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_SIZE
    },
#define OPT_SRC_SIZE 261
    {
        .name = "src-size",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_SRC_SIZE
    },
#define OPT_MD5 262
    {
        .name = "md5",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_MD5
    },
#define OPT_BACKGROUND 263
    {
        .name = "background",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_BACKGROUND
    },
#define OPT_RAWFILE 264
    {
        .name = "rawfile",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_RAWFILE
    },
#define OPT_SRC_FMT 265
    {
        .name = "src-fmt",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_SRC_FMT
    },
#define OPT_LIST_CONNS 266
    {
        .name = "connectors",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_LIST_CONNS
    },
#define OPT_WBFILE 267
    {
        .name = "wbfile",
        .has_arg = 1,
        .flag = NULL,
        .val = OPT_WBFILE
    },
#define OPT_LIST_CAPS 268
    {
        .name = "capabilities",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_LIST_CAPS
    },
#define OPT_LIST_CARDINFO 269
    {
        .name = "cardinfo",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_LIST_CARDINFO
    },
#define OPT_LIST_PIPES 270
    {
        .name = "pipes",
        .has_arg = 0,
        .flag = NULL,
        .val = OPT_LIST_PIPES
    },
    {
        .name = NULL,
        .has_arg = 0,
        .flag = NULL,
        .val = 0
    }
};

enum test_type_e {
    TEST_STRIPES = 0,
    TEST_SOLID,
    TEST_PIN,
    TEST_GREY,
    TEST_SITING,
    TEST_ALPHA,
    TEST_SCALEUP,
    TEST_LIST_FORMATS,
    TEST_FILE,
    TEST_LIST_CONNS,
    TEST_LIST_PIPES,
};

int main(int argc, char *argv[])
{
    drmu_env_t * du = NULL;
    drmu_output_t * dout = NULL;
    drmu_output_t * dout2 = NULL;
    drmu_crtc_t * dc = NULL;
    drmu_conn_t * dn = NULL;
    drmu_plane_t * p1 = NULL;
    drmu_fb_t * fb1 = NULL;
    drmu_fb_t * fb_out = NULL;
    drmu_atomic_t * da = NULL;
    const drmu_fmt_info_t * fi = NULL;
    uint32_t p1fmt = DRM_FORMAT_ABGR2101010;
    uint64_t p1mod = DRM_FORMAT_MOD_LINEAR;
    const char * drm_device = NULL;
    const char * conn_name = NULL;
    drmu_mode_simple_params_t mp = {0};
    drmu_colorspace_t colorspace = DRMU_COLORSPACE_BT2020_RGB;
    drmu_color_encoding_t encoding = DRMU_COLOR_ENCODING_BT2020;
    drmu_color_range_t range = NULL;
    drmu_color_range_t default_range = DRMU_COLOR_RANGE_YCBCR_FULL_RANGE;
    drmu_broadcast_rgb_t broadcast_rgb = NULL;
    drmu_rgba_t background_rgba;
    bool background_rgba_set = false;
    enum test_type_e test_type = TEST_STRIPES;
    bool mode_req = false;
    bool hi_bpc = true;
    bool dofrac = false;
    bool try_writeback = false;
    unsigned int show_writeback = 0;
    unsigned int rotation = DRMU_ROTATION_0;
    uint32_t wbfmt = 0;
    bool multi = false;
    bool hdr_block = false;
    bool wants_md5 = false;
    int verbose = 0;
    int c;
    uint64_t fillval = p16val(~0U, 0x8000, 0x8000, 0x8000);
    uint8_t *p16 = NULL;
    unsigned int p16_stride = 0;
    writeback_env_t wbe = {0};
    drmu_rect_t size_rect;
    long size_scale = 100;
    drmu_rect_t src_rect = {0};
    const char * raw_filename = NULL;
    const char * wb_filename = "wb.rgb";
    const drmu_fmt_info_t * src_fi = 0;
    unsigned int connscan_flags = 0;

    while ((c = getopt_long(argc, argv, "8C:c:e:f:FgHpM:mP:r:R:sTvwWy", longopts, NULL)) != -1) {
        switch (c) {
            case OPT_ALPHA:
                test_type = TEST_ALPHA;
                break;
            case OPT_SCALEUP:
                test_type = TEST_SCALEUP;
                break;
            case OPT_WBFMT:
                fi = drmu_fmt_info_find_name(optarg);
                if (fi == NULL) {
                    printf("Unrecognised format '%s'\n", optarg);
                    exit(1);
                }
                wbfmt = drmu_fmt_info_fourcc(fi);
                break;
            case OPT_WBFILE:
                wb_filename = optarg;
                break;
            case OPT_LIST_FORMATS:
                test_type = TEST_LIST_FORMATS;
                break;
            case OPT_LIST_CONNS:
                test_type = TEST_LIST_CONNS;
                connscan_flags |= CONNSCAN_CONNS;
                break;
            case OPT_LIST_CAPS:
                test_type = TEST_LIST_CONNS;
                connscan_flags |= CONNSCAN_CAPS;
                break;
            case OPT_LIST_CARDINFO:
                test_type = TEST_LIST_CONNS;
                connscan_flags = ~0U; // Everything
                break;
            case OPT_LIST_PIPES:
                test_type = TEST_LIST_PIPES;
                break;
            case OPT_SIZE:
            {
                char * p;
                if (drmu_parse_rect(optarg, &p, &size_rect) == 0) {
                    size_scale = 0;
                }
                else if (*p == '%') {
                    size_scale = strtol(optarg, &p, 0);
                    if (size_scale <= 0 || *p != '%') {
                        fprintf(stderr, "Bad size percentage '%s'\n", optarg);
                        goto fail;
                    }
                    ++p;
                }
                if (*p != 0) {
                    fprintf(stderr, "Bad size string '%s'\n", optarg);
                    goto fail;
                }
                break;
            }
            case OPT_SRC_SIZE:
            {
                char * p;
                if (drmu_parse_rect(optarg, &p, &src_rect) != 0 || *p != '\0') {
                    fprintf(stderr, "Bad src-size string '%s'\n", optarg);
                    goto fail;
                }
                break;
            }
            case OPT_MD5:
                wants_md5 = true;
                break;
            case OPT_BACKGROUND:
            {
                char * p;
                if (drmu_util_parse_rgba(optarg, &p, &background_rgba) != 0 || *p != '\0') {
                    fprintf(stderr, "Bad background colour string '%s'\n", optarg);
                    goto fail;
                }
                background_rgba_set = true;
                break;
            }
            case OPT_RAWFILE:
                raw_filename = optarg;
                test_type = TEST_FILE;
                break;
            case OPT_SRC_FMT:
                src_fi = drmu_fmt_info_find_name(optarg);
                if (src_fi == NULL) {
                    fprintf(stderr, "Unrecognised src-fmt '%s'\n", optarg);
                    goto fail;
                }
                break;
            case 'C':
                conn_name = optarg;
                break;
            case 'c':
                colorspace = optarg;
                break;
            case 'e': {
                const char * s = optarg;
                if (strcmp(s, "601") == 0)
                    encoding = DRMU_COLOR_ENCODING_BT601;
                else if (strcmp(s, "709") == 0)
                    encoding = DRMU_COLOR_ENCODING_BT709;
                else if (strcmp(s, "2020") == 0)
                    encoding = DRMU_COLOR_ENCODING_BT2020;
                else {
                    printf("Unrecognised encoding - valid values are 601, 709, 2020\n");
                    exit(1);
                }
                break;
            }
            case 'g':
                test_type = TEST_GREY;
                break;
            case 'H':
                hdr_block = true;
                break;
            case 'M':
                drm_device = optarg;
                break;
            case 'm':
                multi = true;
                break;
            case 'p':
                test_type = TEST_PIN;
                break;
            case 'P':
                fi = drmu_fmt_info_find_name(optarg);
                if (fi == NULL) {
                    printf("Unrecognised format '%s'\n", optarg);
                    exit(1);
                }
                p1fmt = drmu_fmt_info_fourcc(fi);
                break;
            case 'r': {
                const char * s = optarg;
                if (strcmp(s, "full") == 0)
                    range = DRMU_COLOR_RANGE_YCBCR_FULL_RANGE;
                else if (strcmp(s, "limited") == 0)
                    range = DRMU_COLOR_RANGE_YCBCR_LIMITED_RANGE;
                else {
                    printf("Unrecognised range - valid values are limited, full\n");
                    exit(1);
                }
                break;
            }
            case 'R': {
                const char * s = optarg;
                if (strcmp(s, "full") == 0)
                    broadcast_rgb = DRMU_BROADCAST_RGB_FULL;
                else if (strcmp(s, "limited") == 0)
                    broadcast_rgb = DRMU_BROADCAST_RGB_LIMITED_16_235;
                else if (strcmp(s, "auto") == 0)
                    broadcast_rgb = DRMU_BROADCAST_RGB_AUTOMATIC;
                else {
                    printf("Unrecognised broadcast range - valid values are auto, limited, full\n");
                    exit(1);
                }
                break;
            }
            case 's':
                test_type = TEST_SITING;
                break;
            case 'T':
                rotation = DRMU_ROTATION_TRANSPOSE;
                break;
            case 'F':
                dofrac = true;
                break;
            case 'f': {
                const char * s = optarg;
                if (plane16_parse_val(s, (char**)&s, &fillval) != 0 || *s != '\0')
                    usage();
                break;
            }
            case 'y':
                p1fmt = DRM_FORMAT_P030;
                p1mod = DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(0);
                break;
            case '8':
                hi_bpc = false;
                break;
            case 'W':
                ++show_writeback;
                /* FALLTHROUGH */
            case 'w':
                try_writeback = true;
                break;
            case 'v':
                ++verbose;
                break;
            default:
                usage();
        }
    }

    if (optind < argc) {
        if (*drmu_util_parse_mode_simple_params(argv[optind], &mp) == '\0') {
            mode_req = true;
            ++optind;
        }
    }

    if (optind != argc)
        usage();

    if (range == NULL)
        range = default_range;

    if (test_type == TEST_LIST_CONNS) {
        list_cardinfo(connscan_flags);
        goto done_du_dout;
    }

    if (broadcast_rgb == NULL)
        broadcast_rgb = drmu_color_range_to_broadcast_rgb(range);

    // Try to obtain a drmu env
    {
        const drmu_log_env_t log = {
            .fn = drmu_log_stderr_cb,
            .v = NULL,
            .max_level = verbose ? DRMU_LOG_LEVEL_ALL : DRMU_LOG_LEVEL_INFO
        };
        const char * src = "DRM";

#if HAS_WAYLEASE
        if (du == NULL && getenv("WAYLAND_DISPLAY") != NULL) {
            du = drmu_env_new_waylease(&log);
            if (du != NULL)
                src= "Wayland";
        }
#endif
#if HAS_XLEASE
        if (du == NULL && getenv("DISPLAY") != NULL) {
            du = drmu_env_new_xlease(&log);
            if (du != NULL)
                src= "X";
        }
#endif
        if (drmu_scan_output2(&du, &log, drm_device, conn_name, &dout, 0) != 0) {
            printf("Failed to find %s output for module '%s' conn '%s'\n",
                   src,
                   drm_device ? drm_device : "<any>",
                   conn_name ? conn_name : "<any>");
            goto fail;
        }
    }

    if (test_type == TEST_LIST_FORMATS) {
        list_fmts(du);
        goto done_du_dout;
    }
    if (test_type == TEST_LIST_PIPES) {
        list_pipes(du);
        goto done_du_dout;
    }

    drmu_env_restore_enable(du);

    da = drmu_atomic_new(du);

    drmu_output_max_bpc_allow(dout, true);
    drmu_output_modeset_allow(dout, true);

    if (try_writeback) {
        if ((wbe.wbe = drmu_writeback_env_new(du)) == NULL) {
            fprintf(stderr, "Failed to create writeback env\n");
            goto fail;
        }
        wbe.dout2 = dout;
        if ((dout = drmu_writeback_env_output(wbe.wbe)) == NULL) {
            fprintf(stderr, "Failed to create writeback output\n");
            goto fail;
        }
    }
    else if (drmu_output_crtc(dout) == NULL) {
        if (drmu_output_add_output2(dout, conn_name, DRMU_OUTPUT_FLAG_ADD_DISCONNECTED) != 0) {
            printf("Failed to add %s connector\n", conn_name == NULL ? "any" : conn_name);
            goto fail;
        }
    }
    dc = drmu_output_crtc(dout);
    dn = drmu_output_conn(dout, 0);

    drmu_output_max_bpc_allow(dout, hi_bpc);

    if (try_writeback) {
        if (!mp.width || !mp.height) {
            mp.width = 1920;
            mp.height = 1080;
        }
        printf("Try writeback %dx%d %s\n", mp.width, mp.height, drmu_util_rotation_to_str(rotation));

        wbe.dest_rect = drmu_rect_wh(mp.width, mp.height);

        if (show_writeback != 0 && wbe.dout2 == NULL) {
            if ((wbe.dout2 = drmu_output_new(du)) == NULL) {
                printf("Failed to create output 2\n");
                goto fail;
            }
            if (drmu_output_add_output2(wbe.dout2, NULL, DRMU_OUTPUT_FLAG_ADD_DISCONNECTED) != 0) {
                printf("Failed to add conn to output 2\n");
                goto fail;
            }
        }

        if (wbfmt == 0) {
            wbe.p2 = drmu_writeback_env_fmt_plane(wbe.wbe, wbe.dout2, 0, &wbe.xfmt);
            if (wbe.xfmt == 0) {
                fprintf(stderr, "Failed to get plane/format for writeback\n");
                return -1;
            }
        }
        else {
            if (!drmu_conn_has_writeback_format(drmu_output_conn(drmu_writeback_env_output(wbe.wbe), 0), wbfmt)) {
                fprintf(stderr, "Writeback connector doesn't support format\n");
                goto fail;
            }
            if (wbe.dout2 != NULL &&
                (wbe.p2 = drmu_output_plane_ref_format(wbe.dout2, 0, wbfmt, 0)) == NULL) {
                fprintf(stderr, "Cannot get plane for writeback format\n");
                goto fail;
            }
            wbe.xfmt = wbfmt;
        }

        if (verbose != 0)
            printf("Choose format %s for writeback output\n", drmu_log_fourcc(wbe.xfmt));

        if (drmu_rotation_is_transposed(rotation)) {
            unsigned int t = mp.width;
            mp.width = mp.height;
            mp.height = t;
        }
    }
    else if (!mode_req) {
        mp = *drmu_output_mode_simple_params(dout);
        if (mp.width == 0) {
            // Mode unset - pick preferred
            int mode = drmu_output_mode_pick_simple(dout, drmu_mode_pick_simple_preferred_cb, NULL);
            mp = drmu_conn_mode_simple_params(dn, mode);
            printf("No current mode using preferred; %s\n", drmu_util_simple_mode(&mp));
            drmu_atomic_crtc_add_modeinfo(da, dc, drmu_conn_modeinfo(dn, mode));
        }
        else {
            printf("Mode %s\n", drmu_util_simple_mode(&mp));
        }
    }
    else
    {
        drmu_mode_simple_params_t pickparam = *drmu_output_mode_simple_params(dout);
        int mode;

        if (mp.width || mp.height) {
            pickparam.width = mp.width;
            pickparam.height = mp.height;
        }
        pickparam.hz_x_1000 = mp.hz_x_1000;  // 0 is legit -pick something
        pickparam.flags = mp.flags;

        mode = drmu_output_mode_pick_simple(dout, drmu_mode_pick_simple_interlace_cb, &pickparam);

        if (mode != -1) {
            mp = drmu_conn_mode_simple_params(dn, mode);
            printf("Mode requested %s; found %s\n",
                   drmu_util_simple_mode(&pickparam), drmu_util_simple_mode(&mp));

            if (mp.width != pickparam.width || mp.height != pickparam.height ||
                !(pickparam.hz_x_1000 == 0 ||
                  (pickparam.hz_x_1000 < mp.hz_x_1000 + 100 && pickparam.hz_x_1000 + 100 > mp.hz_x_1000))) {
                fprintf(stderr, "Mode not close enough\n");
                goto fail;
            }

            drmu_atomic_crtc_add_modeinfo(da, dc, drmu_conn_modeinfo(dn, mode));
        }
        else {
            fprintf(stderr, "No mode that matches request found\n");
            goto fail;
        }
    }

    // Set render size if not given explictly
    if (src_rect.w == 0 || src_rect.h == 0)
        src_rect = drmu_rect_wh(mp.width, mp.height);

    if (size_scale != 0)
        size_rect = drmu_rect_wh(src_rect.w * size_scale / 100, src_rect.h * size_scale / 100);

    printf("Src size %dx%d; Render to %dx%d@%d,%d\n", src_rect.w, src_rect.h, size_rect.w, size_rect.h, size_rect.x, size_rect.y);

    printf("Use hi bits per channel: %s\n", hi_bpc ? "yes" : "no");
    printf("Colorspace: %s, Broadcast RGB: %s\n", colorspace, broadcast_rgb);

    if ((p16 = malloc(src_rect.w * src_rect.h * 8)) == NULL) {
        printf("Failed to alloc P16 plane\n");
        goto fail;
    }
    p16_stride = src_rect.w * 8;

    if ((p1 = drmu_output_plane_ref_format(dout, 0, p1fmt, p1mod)) == NULL) {
        fprintf(stderr, "Cannot find plane to support %s mod %#" PRIx64 "\n", drmu_log_fourcc(p1fmt), p1mod);
        goto fail;
    }

    if ((fb1 = drmu_fb_new_dumb_multi(du, src_rect.w, src_rect.h, p1fmt, p1mod, multi)) == NULL) {
        fprintf(stderr, "Cannot make dumb for %s\n", drmu_log_fourcc(p1fmt));
        goto fail;
    }

    drmu_fb_color_set(fb1, encoding, range, colorspace);
    printf("%s encoding: %s, range %s\n", drmu_fmt_info_is_yuv(drmu_fb_fmt_info(fb1)) ? "YUV" : "RGB", encoding, range);

    // Start with grey fill
    plane16_fill(p16, src_rect.w, src_rect.h, p16_stride, fillval);

    switch (test_type) {
        case TEST_PIN:
            fillpin10(p16, src_rect.w, src_rect.h, p16_stride);
            break;
        case TEST_GREY:
            fillgradgrey10(p16, src_rect.w, src_rect.h, p16_stride);
            break;
        case TEST_SITING:
            if (color_siting(da, dout, p16, src_rect.w, src_rect.h, p16_stride, dofrac, p1fmt))
                goto fail;
            break;
        case TEST_SOLID:
            break;
        case TEST_STRIPES:
            fillgraduated10(p16, src_rect.w, src_rect.h, p16_stride);
            break;
        case TEST_ALPHA:
            fillpin10(p16, src_rect.w, src_rect.h, p16_stride);
            if (alpha_test(da, dout, src_rect.w, src_rect.h, p1fmt))
                goto fail;
            break;
        case TEST_SCALEUP:
            fillpin10(p16, src_rect.w, src_rect.h, p16_stride);
            if (scaleup_alpha(da, dout, src_rect.w, src_rect.h, p1fmt))
                goto fail;
            break;
        case TEST_FILE:
            if (read_rawfile(raw_filename, p16, p16_stride,
                             src_fi ? src_fi : drmu_fmt_info_find_fmt(p1fmt), src_rect.w, src_rect.h) != 0)
                goto fail;
            break;
        default:
            fprintf(stderr, "Unexpected test number: %d\n", test_type);
            goto fail;
    }

    if (drmu_fmt_info_is_yuv(drmu_fb_fmt_info(fb1)) != drmu_fmt_info_is_yuv(src_fi)) {
        const drmu_color_encoding_t d_enc = drmu_fb_color_encoding_get(fb1);
        const drmu_color_encoding_t d_range = drmu_fb_color_range_get(fb1);
        enum plane16_cenc enc = PLANE16_BT_2020;
        if (drmu_color_encoding_eq(d_enc, DRMU_COLOR_ENCODING_BT601))
            enc = PLANE16_BT_601;
        else if (drmu_color_encoding_eq(d_enc, DRMU_COLOR_ENCODING_BT709))
            enc = PLANE16_BT_709;
        plane16_rgb_to_yuv(p16, p16_stride,
                           src_rect.w, src_rect.h,
                           enc,
                           true,
                           drmu_color_range_is_full(d_range));
    }

    if (plane16_to_fb_generic(fb1, p16, p16_stride) != 0)
        goto fail;

    if (hdr_block) {
        static const struct hdr_output_metadata meta = {
            .metadata_type = HDMI_STATIC_METADATA_TYPE1,
            .hdmi_metadata_type1 = {
                .eotf = HDMI_EOTF_SMPTE_ST2084,
                .metadata_type = HDMI_STATIC_METADATA_TYPE1,
                .display_primaries = {{34000,16000},{13250,34500},{7500,3000}},
                .white_point = {15635,16450},
                .max_display_mastering_luminance = 1000,
                .min_display_mastering_luminance = 5,
                .max_cll = 1000,
                .max_fall = 400
            }
        };
        if (drmu_atomic_conn_add_hdr_metadata(da, dn, &meta) != 0) {
            fprintf(stderr, "Failed metadata set\n");
            goto fail;
        }
    }
    if (drmu_atomic_conn_add_colorspace(da, dn, colorspace) != 0) {
        fprintf(stderr, "Failed to set colorspace to '%s'\n", colorspace);
        goto fail;
    }
    if (drmu_atomic_conn_add_broadcast_rgb(da, dn, broadcast_rgb) != 0) {
        fprintf(stderr, "Failed to set broadcast_rgb to '%s'\n", broadcast_rgb);
        goto fail;
    }
    if (!try_writeback && drmu_atomic_conn_add_hi_bpc(da, dn, hi_bpc) != 0)
        fprintf(stderr, "Failed hi bpc set\n");
    if (!try_writeback && drmu_atomic_output_add_connect(da, dout) != 0)
        fprintf(stderr, "Failed connection\n");

    if (background_rgba_set) {
        if (!drmu_crtc_has_background_color(dc))
            fprintf(stderr, "CRTC does not support background color\n");
        else if (drmu_atomic_crtc_add_background_color(da, dc, background_rgba) != 0)
            fprintf(stderr, "Failed to set CRTC background color\n");
    }

    if (show_writeback == 2) {
        drmu_writeback_fb_t * wbq;

        // *** We would like to use da but it uses wb crtc currently
        drmu_atomic_unref(&da);

        // In a real app this would be allocated along with the wbe and kept around
        // rather than being used as a one-shot
        if ((wbq = drmu_writeback_fb_new(wbe.wbe, NULL)) == NULL) {
            fprintf(stderr, "Failed to get queue for writeback\n");
            return -1;
        }

        if (drmu_writeback_fb_queue(wbq, wbe.dest_rect, rotation, wbe.xfmt, writeback_fb_done_cb, &wbe, fb1) != 0) {
            fprintf(stderr, "Writeback FB Q fail\n");
            goto fail;
        }

        drmu_writeback_fb_unref(&wbq);

        getchar();
    }
    else
    {
        drmu_atomic_plane_add_fb(da, p1, fb1, size_rect);
    }

    if (try_writeback && show_writeback < 2) {
        drmu_rect_t dest_rect = drmu_rect_wh(1920, 1080);
        drmu_fb_t * fb2 = drmu_fb_new_dumb(du, dest_rect.w, dest_rect.h, wbe.xfmt);
//        unsigned int tag = drmu_writeback_env_tag_new(wbe.wbe);
        int rv;

        if (fb2 == NULL) {
            fprintf(stderr, "Failed to allocate writeback destination frame buffer\n");
            goto fail;
        }

        if (drmu_atomic_output_add_writeback_fb_rotate(da, dout, fb2, rotation) != 0)
        {
            fprintf(stderr, "Failed to add writeback fb\n");
            goto fail;
        }

#if 1
        // Ignore the Q associated with the wbe
        drmu_atomic_commit(da, DRM_MODE_ATOMIC_ALLOW_MODESET);
        drmu_atomic_unref(&da);
#else
        drmu_queue_queue_tagged(drmu_writeback_env_queue(wbe.wbe), tag, DRMU_QUEUE_MERGE_QUEUE, &da);
        // Wait Q idle - very crude sync - should fold this into fence_wait somehow
        // but have to wait for commit to finish to get fence fd
        drmu_queue_wait(drmu_writeback_env_queue(wbe.wbe));
#endif

        rv = drmu_fb_out_fence_wait(fb2, 1000);
        if (rv == 1) {
            printf("Waited OK for writeback\n");
        }
        else if (rv == 0) {
            printf("Timeout for writeback\n");
        }
        else {
            fprintf(stderr, "Failed to wait for writeback: %s\n", strerror(-rv));
            goto fail;
        }

        if (wants_md5) {
            unsigned int n = 0;
            const drmu_fmt_info_t * const fi = drmu_fb_fmt_info(fb2);

            drmu_fb_read_start(fb2);
            for (n = 0; n != drmu_fmt_info_plane_count(fi); ++n) {
                const uint8_t * data = drmu_fb_data(fb2, n);
                const drmu_rect_t a = drmu_fb_active(fb2);
                const unsigned int wdiv = drmu_fmt_info_wdiv(fi, n);
                const unsigned int hdiv = drmu_fmt_info_hdiv(fi, n);
                const unsigned int line_len = (a.w + wdiv - 1) / wdiv;
                const unsigned int h = (a.h + hdiv - 1) / hdiv;
                const unsigned int stride = drmu_fb_pitch(fb2, n);
                uint8_t digest[16];

                printf("WB MD5 plane %d: %s\n", n,
                       md5sum_str(md5sum_2d(digest, data, stride, line_len, h)));
            }
            drmu_fb_read_end(fb2);
        }

        {
            rv = has_suffix(wb_filename, ".bmp") ?
                fb_dump_to_bmp(wb_filename, fb2) :
                fb_dump_to_file(wb_filename, fb2);
            if (rv != 0)
                fprintf(stderr, "Failed to write writeback file '%s': %s\n", wb_filename, strerror(-rv));
            else
                printf("Writeback buffer written to %s\n", wb_filename);
        }

        if (show_writeback) {
            da = drmu_atomic_new(du);
            drmu_atomic_plane_add_fb(da, wbe.p2, fb2, dest_rect);
        }

        drmu_fb_unref(&fb2);
    }

    if (da) {
        drmu_atomic_queue(&da);
        getchar();
    }

fail:
    drmu_atomic_unref(&da);
    drmu_fb_unref(&fb_out);
    drmu_fb_unref(&fb1);
    drmu_plane_unref(&p1);
    drmu_output_unref(&dout2);
done_du_dout:
    drmu_output_unref(&dout);
    drmu_env_kill(&du);
    free(p16);
    return 0;
}


