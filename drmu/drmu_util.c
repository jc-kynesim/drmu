#include "drmu_util.h"

#include "drmu.h"

#include <ctype.h>
#include <errno.h>
#include <error.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libdrm/drm_mode.h>

static unsigned long
h_to_w(const unsigned long h)
{
    switch (h) {
        case 480:
        case 576:
            return 720;
        case 720:
            return 1280;
        case 1080:
            return 1920;
        case 2160:
            return 3840;
        default:
            break;
    }
    return 0;
}

char *
drmu_util_parse_mode_simple_params(const char * s, drmu_mode_simple_params_t * const p)
{
    unsigned long w = 0, h = 0, hz = 0;
    bool il = false;
    bool drmhz = false;

    memset(p , 0, sizeof(*p));

    if (isdigit(*s)) {
        h = strtoul(s, (char **)&s, 10);

        if (*s == 'p' || *s == 'i') {
            w = h_to_w(h);
        }
        else if (*s == 'x') {
            w = h;
            h = strtoul(s + 1, (char **)&s, 10);
        }
        else {
            return (char *)s;
        }
    }

    // Consume 'i' or 'p'
    // Can still have (now) optional hz separator after
    if (*s == 'p') {
        ++s;
    }
    else if (*s == 'i') {
        il = true;
        ++s;
    }

    // I've used '@' in the past to separate size from hz
    // DRM uses '-' in modetest so accept that
    if (*s == '@') {
        ++s;
    }
    else if (*s == '-') {
        drmhz = true;
        ++s;
    }

    if (isdigit(*s)) {
        hz = strtoul(s, (char **)&s, 10) * 1000;

        if (*s == '.') {
            unsigned int m = 100;
            while (isdigit(*++s)) {
                hz += (*s - '0') * m;
                m /= 10;
            }
        }
    }

    // DRM thinks in frame rate, rest of the world specifies as field rate
    if (il && !drmhz)
        hz /= 2;

    p->width  = (unsigned int)w;
    p->height = (unsigned int)h;
    p->hz_x_1000 = (unsigned int)hz;
    p->flags = !il ? 0 : DRM_MODE_FLAG_INTERLACE;

    return (char *)s;
}

char *
drmu_util_simple_param_to_mode_str(char * buf, size_t buflen, const drmu_mode_simple_params_t * const p)
{
    int hz = p->hz_x_1000;

    if ((p->flags & DRM_MODE_FLAG_INTERLACE))
        hz *= 2;

    snprintf(buf, buflen, "%dx%d%c%d.%03d",
             p->width, p->height,
             (p->flags & DRM_MODE_FLAG_INTERLACE) ? 'i' : 'p',
             hz / 1000, hz % 1000);
    return buf;
}

char *
drmu_util_parse_mode(const char * s, unsigned int * pw, unsigned int * ph, unsigned int * phz)
{
    drmu_mode_simple_params_t p;
    char * r = drmu_util_parse_mode_simple_params(s, &p);
    *pw = p.width;
    *ph = p.height;
    *phz = p.hz_x_1000;
    return r;
}

int
drmu_parse_rect(const char * s, char ** peos, drmu_rect_t * pRect)
{
    char * p;

    *pRect = (drmu_rect_t){0};

    pRect->w = (uint32_t)strtoul(s, &p, 0);
    if (*p != 'x' || p == s)
        goto fail;
    s = p + 1;
    pRect->h = (uint32_t)strtoul(s, &p, 0);
    if (p == s)
        goto fail;

    if (*p == '@') {
        s = p + 1;
        pRect->x = (int32_t)strtol(s, &p, 0);
        if (*p != ',' || p == s)
            goto fail;
        s = p + 1;
        pRect->y = (int32_t)strtol(s, &p, 0);
    }
    if (p == s)
        goto fail;

    if (peos != NULL)
        *peos = p;
    return 0;

fail:
    *pRect = (drmu_rect_t){0};
    if (peos != NULL)
        *peos = p;
    return -EINVAL;
}

unsigned int
drmu_util_str_to_rotation(const char * s, char ** peos)
{
    static const struct {
        const char * str;
        unsigned int rot;
    } str_to_rot[] = {
        {"0", DRMU_ROTATION_0},
        {"NONE", DRMU_ROTATION_0},
        {"H_FLIP", DRMU_ROTATION_H_FLIP},
        {"H", DRMU_ROTATION_H_FLIP},
        {"V_FLIP", DRMU_ROTATION_V_FLIP},
        {"V", DRMU_ROTATION_V_FLIP},
        {"180T", DRMU_ROTATION_180_TRANSPOSE},
        {"180_TRANSPOSE", DRMU_ROTATION_180_TRANSPOSE},
        {"180", DRMU_ROTATION_180},
        {"TRANSPOSE", DRMU_ROTATION_TRANSPOSE},
        {"T", DRMU_ROTATION_TRANSPOSE},
        {"90", DRMU_ROTATION_90},
        {"270", DRMU_ROTATION_270},
        {NULL, 0},
    };
    unsigned int i;

    for (i = 0; str_to_rot[i].str != NULL; ++i) {
        size_t n = strlen(str_to_rot[i].str);
        if (strncasecmp(s, str_to_rot[i].str, n) == 0) {
            if (peos != NULL)
                *peos = (char*)(s + n);
            return str_to_rot[i].rot;
        }
    }
    if (peos != NULL)
        *peos = (char*)s;
    return DRMU_ROTATION_0;
}

const char *
drmu_util_rotation_to_str(const unsigned int rot)
{
    static const char *rot_to_str[8] = {
        [DRMU_ROTATION_0] = "none",
        [DRMU_ROTATION_H_FLIP] = "H_flip",
        [DRMU_ROTATION_V_FLIP] = "V_flip",
        [DRMU_ROTATION_180_TRANSPOSE] = "180_Transpose",
        [DRMU_ROTATION_180] = "180",
        [DRMU_ROTATION_TRANSPOSE] = "Transpose",
        [DRMU_ROTATION_90] = "90",
        [DRMU_ROTATION_270] = "270"
    };
    return rot > 7 ? "???" : rot_to_str[rot];
}

drmu_ufrac_t
drmu_util_guess_par(const unsigned int w, const unsigned int h)
{
    if (((w == 720 || w == 704) && (h == 480 || h == 576)) ||
        ((w == 360 || w == 352) && (h == 240 || h == 288)))
    {
        return (drmu_ufrac_t){.num = 4, .den = 3};
    }
    return drmu_ufrac_reduce((drmu_ufrac_t){.num = w, .den = h});
}

drmu_ufrac_t
drmu_util_guess_simple_mode_par(const drmu_mode_simple_params_t * const p)
{
    if (p->par.den != 0 && p->par.num != 0)
        return p->par;
    return drmu_util_guess_par(p->width, p->height);
}

int
drmu_util_parse_rgba(const char * s, char ** peos, drmu_rgba_t * pRgba)
{
    char * p;

    *pRgba = (drmu_rgba_t){0};

    if (*s == '#') {
        // Web colour format: #RGB, #RGBA, #RRGGBB, #RRGGBBAA
        unsigned long v;

        ++s;
        v = strtoul(s, &p, 16);
        if (p == s)
            goto fail;

        switch (p - s) {
            case 3: // #RGB
                *pRgba = (drmu_rgba_t){
                    .r = (uint16_t)(((v >> 8) & 0xf) * 0x1111),
                    .g = (uint16_t)(((v >> 4) & 0xf) * 0x1111),
                    .b = (uint16_t)(((v >> 0) & 0xf) * 0x1111),
                    .a = 0xffff,
                };
                break;
            case 4: // #RGBA
                *pRgba = (drmu_rgba_t){
                    .r = (uint16_t)(((v >> 12) & 0xf) * 0x1111),
                    .g = (uint16_t)(((v >>  8) & 0xf) * 0x1111),
                    .b = (uint16_t)(((v >>  4) & 0xf) * 0x1111),
                    .a = (uint16_t)(((v >>  0) & 0xf) * 0x1111),
                };
                break;
            case 6: // #RRGGBB
                *pRgba = (drmu_rgba_t){
                    .r = (uint16_t)(((v >> 16) & 0xff) * 0x101),
                    .g = (uint16_t)(((v >>  8) & 0xff) * 0x101),
                    .b = (uint16_t)(((v >>  0) & 0xff) * 0x101),
                    .a = 0xffff,
                };
                break;
            case 8: // #RRGGBBAA
                *pRgba = (drmu_rgba_t){
                    .r = (uint16_t)(((v >> 24) & 0xff) * 0x101),
                    .g = (uint16_t)(((v >> 16) & 0xff) * 0x101),
                    .b = (uint16_t)(((v >>  8) & 0xff) * 0x101),
                    .a = (uint16_t)(((v >>  0) & 0xff) * 0x101),
                };
                break;
            default:
                goto fail;
        }
    } else {
        // Colon-separated 16-bit format: R:G:B or R:G:B:A
        // Values are decimal (0..65535) or hex with 0x prefix (0x0..0xffff)
        // (strtoul base 0 rules: 0x prefix = hex, else decimal)
        // Alpha defaults to 0xffff if omitted
        unsigned long r, g, b, a;

        r = strtoul(s, &p, 0);
        if (p == s || *p != ':')
            goto fail;
        s = p + 1;

        g = strtoul(s, &p, 0);
        if (p == s || *p != ':')
            goto fail;
        s = p + 1;

        b = strtoul(s, &p, 0);
        if (p == s)
            goto fail;

        if (*p == ':') {
            s = p + 1;
            a = strtoul(s, &p, 0);
            if (p == s)
                goto fail;
        } else {
            a = 0xffff;
        }

        if (r > 0xffff || g > 0xffff || b > 0xffff || a > 0xffff)
            goto fail;

        *pRgba = (drmu_rgba_t){
            .r = (uint16_t)r,
            .g = (uint16_t)g,
            .b = (uint16_t)b,
            .a = (uint16_t)a,
        };
    }

    if (peos != NULL)
        *peos = p;
    return 0;

fail:
    if (peos != NULL)
        *peos = (char *)s;
    return -EINVAL;
}

void
drmu_memcpy_2d(void * const dst_p, const size_t dst_stride,
               const void * const src_p, const size_t src_stride,
               const size_t width, const size_t height)
{
    if (width == 0 || height == 0)
        return;

    if (dst_stride == src_stride && dst_stride == width) {
        memcpy(dst_p, src_p, width * height);
    }
    else {
        size_t i;
        char * d = dst_p;
        const char * s = src_p;
        for (i = 0; i != height; ++i) {
            memcpy(d, s, width);
            d += dst_stride;
            s += src_stride;
        }
    }
}
