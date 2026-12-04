#include "drmu_av.h"

#include "drmu.h"
#include "drmu_fmts.h"
#include "drmu_fourcc.h"
#include "drmu_log.h"

#include <limits.h>
#include <math.h>
#include <libdrm/drm_mode.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>

static const struct {
    enum AVPixelFormat pixfmt;
    uint32_t drm_format;
    uint64_t mod; // 0 = LINEAR
} fmt_table[] = {
    // Monochrome.
#ifdef DRM_FORMAT_R8
    { AV_PIX_FMT_GRAY8,    DRM_FORMAT_R8,      DRM_FORMAT_MOD_LINEAR},
#endif
#ifdef DRM_FORMAT_R16
    { AV_PIX_FMT_GRAY16LE, DRM_FORMAT_R16,     DRM_FORMAT_MOD_LINEAR},
    { AV_PIX_FMT_GRAY16BE, DRM_FORMAT_R16      | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
#endif
    // <8-bit RGB.
    { AV_PIX_FMT_BGR8,     DRM_FORMAT_BGR233,  DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGB555LE, DRM_FORMAT_XRGB1555, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGB555BE, DRM_FORMAT_XRGB1555 | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGR555LE, DRM_FORMAT_XBGR1555, DRM_FORMAT_MOD_LINEAR},
    { AV_PIX_FMT_BGR555BE, DRM_FORMAT_XBGR1555 | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGB565LE, DRM_FORMAT_RGB565,  DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGB565BE, DRM_FORMAT_RGB565   | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGR565LE, DRM_FORMAT_BGR565,  DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGR565BE, DRM_FORMAT_BGR565   | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
    // 8-bit RGB.
    { AV_PIX_FMT_RGB24,    DRM_FORMAT_RGB888,   DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGR24,    DRM_FORMAT_BGR888,   DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_0RGB,     DRM_FORMAT_BGRX8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_0BGR,     DRM_FORMAT_RGBX8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGB0,     DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGR0,     DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_ARGB,     DRM_FORMAT_BGRA8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_ABGR,     DRM_FORMAT_RGBA8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_RGBA,     DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_BGRA,     DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR },
    // 10-bit RGB.
    { AV_PIX_FMT_X2RGB10LE, DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_X2RGB10BE, DRM_FORMAT_XRGB2101010 | DRM_FORMAT_BIG_ENDIAN, DRM_FORMAT_MOD_LINEAR },
    // 8-bit YUV 4:2:0.
    { AV_PIX_FMT_YUV420P,  DRM_FORMAT_YUV420,  DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_NV12,     DRM_FORMAT_NV12,    DRM_FORMAT_MOD_LINEAR },
    // 8-bit YUV 4:2:2.
    { AV_PIX_FMT_YUYV422,  DRM_FORMAT_YUYV,    DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_YVYU422,  DRM_FORMAT_YVYU,    DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_UYVY422,  DRM_FORMAT_UYVY,    DRM_FORMAT_MOD_LINEAR },
    // 10-bit YUV 4:2:0.
    { AV_PIX_FMT_P010LE,   DRM_FORMAT_P010,    DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_YUV420P10LE, DRM_FORMAT_S010, DRM_FORMAT_MOD_LINEAR },
    // 12 & 16-bit YUV 4:2:0.
#ifdef AV_PIX_FMT_P012
    { AV_PIX_FMT_P012LE,   DRM_FORMAT_P012,    DRM_FORMAT_MOD_LINEAR },
#endif
    { AV_PIX_FMT_YUV420P12LE, DRM_FORMAT_S012, DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_P016LE,   DRM_FORMAT_P016,    DRM_FORMAT_MOD_LINEAR },
    { AV_PIX_FMT_YUV420P16LE, DRM_FORMAT_S016, DRM_FORMAT_MOD_LINEAR },
    // Finish
    { AV_PIX_FMT_NONE,     0,                  DRM_FORMAT_MOD_INVALID }
};

uint32_t
drmu_av_fmt_to_drm(enum AVPixelFormat pixfmt, uint64_t * pMod)
{
    unsigned int i;
    for (i = 0; fmt_table[i].pixfmt != AV_PIX_FMT_NONE; ++i) {
        if (fmt_table[i].pixfmt == pixfmt)
            break;
    }
    if (pMod != NULL)
        *pMod = fmt_table[i].mod;
    return fmt_table[i].drm_format;
}

typedef struct fb_aux_buf_s {
    AVBufferRef * buf;
} fb_aux_buf_t;

static void
buf_fb_delete_cb(void * v)
{
    fb_aux_buf_t * const aux = v;

    av_buffer_unref(&aux->buf);
    free(aux);
}

// Take a paranoid approach to the rational
static inline uint_fast32_t
hdr_rat_x50000(const AVRational x, const uint_fast32_t maxval)
{
    int64_t t;
    if (x.den == 0)
        return 0;

    t = ((int64_t)x.num * 50000) / x.den;
    return (t < 0 || (uint64_t)t > maxval) ? 0 : (uint_fast32_t)t;
}

// See CEA-861_G 6.9 (Pg 84)
// Returns:
//  -ENOENT   av data doesn't appear to contain hdr_metadata
//  -EINVAL   av data contains bad (or unrecognised) data
static int
drmu_crtc_av_hdr_metadata_from_av(struct hdr_output_metadata * const out_meta,
                                  const enum AVColorTransferCharacteristic av_trans,
                                  const AVMasteringDisplayMetadata * const av_disp,
                                  const AVContentLightMetadata * const av_light)
{
    unsigned int i;
    struct hdr_metadata_infoframe *const info = &out_meta->hdmi_metadata_type1;

    memset(out_meta, 0, sizeof(*out_meta));

    out_meta->metadata_type = HDMI_STATIC_METADATA_TYPE1;

    info->metadata_type = HDMI_STATIC_METADATA_TYPE1;
    switch (av_trans) {
        case AVCOL_TRC_SMPTE2084:
            info->eotf = HDMI_EOTF_SMPTE_ST2084;
            break;
        case AVCOL_TRC_ARIB_STD_B67:
            info->eotf = HDMI_EOTF_BT_2100_HLG;
            break;
        case AVCOL_TRC_BT709:
        case AVCOL_TRC_BT2020_10:
        case AVCOL_TRC_BT2020_12:
            info->eotf = HDMI_EOTF_TRADITIONAL_GAMMA_HDR;
            return -ENOENT;
        default:
            info->eotf = HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
            return -ENOENT;
    }

    // It is legit to have partial info with the remainder full of zeros

    if (av_disp && av_disp->has_primaries) {
        // CEA-861-G says the order of these doesn't matter
        // RGB are determined by relative values
        for (i = 0; i != 3; ++i) {
            info->display_primaries[i].x = hdr_rat_x50000(av_disp->display_primaries[i][0], UINT16_MAX);
            info->display_primaries[i].y = hdr_rat_x50000(av_disp->display_primaries[i][1], UINT16_MAX);
        }
        info->white_point.x = hdr_rat_x50000(av_disp->white_point[0], UINT16_MAX);
        info->white_point.y = hdr_rat_x50000(av_disp->white_point[1], UINT16_MAX);
    }
    if (av_disp && av_disp->has_luminance) {
        info->min_display_mastering_luminance = hdr_rat_x50000(av_disp->min_luminance, UINT16_MAX * 5) / 5;
        info->max_display_mastering_luminance = hdr_rat_x50000(av_disp->max_luminance, UINT16_MAX * 50000U) / 50000U;
    }

    if (av_light) {
        info->max_cll = av_light->MaxCLL;
        info->max_fall = av_light->MaxFALL;
    }

    return 0;
}

static drmu_color_encoding_t
fb_av_color_encoding(const AVFrame * const frame)
{
    switch (frame->colorspace)
    {
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
        case AVCOL_SPC_ICTCP:
            return DRMU_COLOR_ENCODING_BT2020;

        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_SMPTE240M:
            return DRMU_COLOR_ENCODING_BT601;

        case AVCOL_SPC_BT709:
            return DRMU_COLOR_ENCODING_BT709;

        case AVCOL_SPC_RGB:
        case AVCOL_SPC_UNSPECIFIED:
        case AVCOL_SPC_FCC:
        case AVCOL_SPC_YCGCO:
        case AVCOL_SPC_SMPTE2085:
        case AVCOL_SPC_CHROMA_DERIVED_NCL:
        case AVCOL_SPC_CHROMA_DERIVED_CL:
        default:
            break;
    }

    return (frame->width > 1024 || frame->height > 600) ?
        DRMU_COLOR_ENCODING_BT709 :
        DRMU_COLOR_ENCODING_BT601;
}

// Unspecified range is treated as limited for YUV and full for everything
// else - this matches what ffmpeg (swscale) does
static drmu_color_range_t
fb_av_color_range(const drmu_fb_t * const dfb, const AVFrame * const frame)
{
    switch (frame->color_range)
    {
        case AVCOL_RANGE_MPEG:
            return DRMU_COLOR_RANGE_YCBCR_LIMITED_RANGE;

        case AVCOL_RANGE_JPEG:
            return DRMU_COLOR_RANGE_YCBCR_FULL_RANGE;

        case AVCOL_RANGE_UNSPECIFIED:
        default:
            break;
    }
    return drmu_fmt_info_is_yuv(drmu_fb_format_info_get(dfb)) ?
        DRMU_COLOR_RANGE_YCBCR_LIMITED_RANGE :
        DRMU_COLOR_RANGE_YCBCR_FULL_RANGE;
}


// Best guess at this mapping
static const char *
fb_av_colorspace(const AVFrame * const frame)
{
    switch (frame->color_primaries) {
        case AVCOL_PRI_BT709:  // = 1, also ITU-R BT1361 / IEC 61966-2-4 / SMPTE RP177 Annex B
            switch (frame->color_trc) {
                case AVCOL_TRC_IEC61966_2_4:
                    return DRMU_COLORSPACE_XVYCC_709;
                default:
                    return DRMU_COLORSPACE_BT709_YCC;
            }

        case AVCOL_PRI_BT470BG:   // 5, also ITU-R BT601-6 625 / ITU-R BT1358 625 / ITU-R BT1700 625 PAL & SECAM
        case AVCOL_PRI_SMPTE170M: // 6, also ITU-R BT601-6 525 / ITU-R BT1358 525 / ITU-R BT1700 NTSC
        case AVCOL_PRI_SMPTE240M: // 7  functionally identical to above
            switch (frame->color_trc) {
                case AVCOL_TRC_IEC61966_2_1:
                    return DRMU_COLORSPACE_SYCC_601;
                case AVCOL_TRC_IEC61966_2_4:
                    return DRMU_COLORSPACE_XVYCC_601;
                default:
                    return DRMU_COLORSPACE_SMPTE_170M_YCC;
            }

        case AVCOL_PRI_BT2020:    // ITU-R BT2020
            switch (frame->colorspace) {
                case AVCOL_SPC_BT2020_CL:
                    return DRMU_COLORSPACE_BT2020_CYCC;
                default:
                    return DRMU_COLORSPACE_BT2020_YCC;
            }

        case AVCOL_PRI_SMPTE432:  // 12, SMPTE ST 432-1 (2010) / P3 D65 / Display P3
            return DRMU_COLORSPACE_DCI_P3_RGB_D65;

        case AVCOL_PRI_SMPTE431:  // 11, SMPTE ST 431-2 (2011) / DCI P3
            return DRMU_COLORSPACE_DCI_P3_RGB_THEATER;
        case AVCOL_PRI_BT470M:    // also FCC Title 47 Code of Federal Regulations 73.682 (a)(20)
        case AVCOL_PRI_FILM:      // 8  colour filters using Illuminant C
        case AVCOL_PRI_SMPTE428:  // 10, SMPTE ST 428-1 (CIE 1931 XYZ)
        case AVCOL_PRI_EBU3213:   // 22, EBU Tech. 3213-E / JEDEC P22 phosphors
        default:
            break;
    }
    return DRMU_COLORSPACE_DEFAULT;
}

static drmu_chroma_siting_t
fb_av_chroma_siting(const enum AVChromaLocation loc)
{
    switch (loc) {
        case AVCHROMA_LOC_LEFT:
            return DRMU_CHROMA_SITING_LEFT;
        case AVCHROMA_LOC_CENTER:
            return DRMU_CHROMA_SITING_CENTER;
        case AVCHROMA_LOC_TOPLEFT:
            return DRMU_CHROMA_SITING_TOP_LEFT;
        case AVCHROMA_LOC_TOP:
            return DRMU_CHROMA_SITING_TOP;
        case AVCHROMA_LOC_BOTTOMLEFT:
            return DRMU_CHROMA_SITING_BOTTOM_LEFT;
        case AVCHROMA_LOC_BOTTOM:
            return DRMU_CHROMA_SITING_BOTTOM;
        case AVCHROMA_LOC_UNSPECIFIED:
        default:
            break;
    }
    return DRMU_CHROMA_SITING_UNSPECIFIED;
}

static inline double f2d(const int32_t x)
{
    return (double)x / 65536.0;
}

unsigned int
orientation_from_matrix(const int32_t * const matrix)
{
    double a = f2d(matrix[0]);
    double b = f2d(matrix[1]);
    double c = f2d(matrix[3]);
    double d = f2d(matrix[4]);
    double rr;
    unsigned int f = DRMU_ROTATION_0;
    unsigned int r;

    // Avoid 0/0
    if ((matrix[0] == 0 && matrix[3] == 0) ||
        (matrix[1] == 0 && matrix[4] == 0))
        return DRMU_ROTATION_INVALID;

    // Try to detect flip via signs
    if ((matrix[0] > 0) ^ (matrix[1] < 0) ^ (matrix[3] > 0) ^ (matrix[4] > 0)) {
        f = DRMU_ROTATION_H_FLIP;
        a = -a;
    }

    rr = atan2(b / hypot(b, d), a / hypot(a, c));

    // Pick nearest quadrant
    if (rr < (-3.0 * M_PI / 4.0))
        r = DRMU_ROTATION_180;
    else if (rr < (-1.0 * M_PI / 4.0))
        r = DRMU_ROTATION_270;
    else if (rr < (1.0 * M_PI / 4.0))
        r = DRMU_ROTATION_0;
    else if (rr < (3.0 * M_PI / 4.0))
        r = DRMU_ROTATION_90;
    else
        r = DRMU_ROTATION_180;

    // Combine with flip
    // * Flip still needs testing
    return drmu_rotation_add(f, r);
}

int
drmu_av_fb_frame_metadata_set(drmu_fb_t * const dfb, const AVFrame * const frame)
{
    struct hdr_output_metadata meta;
    const AVFrameSideData * const side_disp = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    const AVFrameSideData * const side_light = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    const AVFrameSideData * const display_matrix = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);

    drmu_fb_color_set(dfb,
                      fb_av_color_encoding(frame),
                      fb_av_color_range(dfb, frame),
                      fb_av_colorspace(frame));

    drmu_fb_chroma_siting_set(dfb,
                              frame->chroma_location == AVCHROMA_LOC_UNSPECIFIED ?
                                  drmu_fmt_info_chroma_siting(drmu_fb_format_info_get(dfb)) :
                                  fb_av_chroma_siting(frame->chroma_location));

    // * Metadata can turn up in container but not ES but I don't have an example of that yet
    if (drmu_crtc_av_hdr_metadata_from_av(&meta,
            frame->color_trc,
            !side_disp ? NULL : (const AVMasteringDisplayMetadata *)side_disp->data,
            !side_light ? NULL : (const AVContentLightMetadata *)side_light->data) == 0)
        drmu_fb_hdr_metadata_set(dfb, &meta);

    if (display_matrix && display_matrix->size >= 9 * sizeof(int32_t))
        drmu_fb_orientation_set(dfb, orientation_from_matrix((const int32_t *)display_matrix->data));

    return 0;
}

// Create a new fb from a VLC DRM_PRIME picture.
// Buf is held reffed by the fb until the fb is deleted
drmu_fb_t *
drmu_fb_av_new_frame_attach(drmu_env_t * const du, AVFrame * const frame)
{
    int i, j;
    unsigned int n_planes;
    uint32_t drm_format;
    drmu_fb_t * const dfb = drmu_fb_int_alloc(du);
    const AVDRMFrameDescriptor * const desc = (const AVDRMFrameDescriptor *)frame->data[0];
    fb_aux_buf_t * aux = NULL;
    const drmu_fmt_info_t * fi = NULL;

    if (dfb == NULL) {
        drmu_err(du, "%s: Alloc failure", __func__);
        return NULL;
    }

    if (desc == NULL) {
        drmu_err(du, "%s: Missing descriptor", __func__);
        goto fail;
    }
    if (desc->nb_objects < 1 || desc->nb_objects > 4 ||
        desc->nb_layers < 1 || desc->nb_layers > 4) {
        drmu_err(du, "%s: Unsupported descriptor: objects=%d, layers=%d", __func__,
                 desc->nb_objects, desc->nb_layers);
        goto fail;
    }

    // Most things produce a single layer containing all the planes, but
    // e.g. VAAPI produces a layer per plane, each with its own single-plane
    // format. Treat the planes of all the layers as the planes of one fb.
    if (desc->nb_layers == 1) {
        drm_format = desc->layers[0].format;
    }
    else {
        const enum AVPixelFormat sw_fmt = frame->hw_frames_ctx == NULL ? AV_PIX_FMT_NONE :
                ((const AVHWFramesContext *)frame->hw_frames_ctx->data)->sw_format;

        if ((fi = drmu_fmt_info_find_fmt(drmu_av_fmt_to_drm(sw_fmt, NULL))) == NULL) {
            const char * const sw_name = av_get_pix_fmt_name(sw_fmt);
            drmu_err(du, "%s: Unsupported %d layer descriptor: sw_fmt=%d (%s), [0]=%s, [1]=%s", __func__,
                     desc->nb_layers, sw_fmt, sw_name == NULL ? "none" : sw_name,
                     drmu_log_fourcc(desc->layers[0].format), drmu_log_fourcc(desc->layers[1].format));
            goto fail;
        }
        drm_format = drmu_fmt_info_fourcc(fi);
    }

    // Check that we don't overflow our (or DRMs) plane arrays and that
    // the planes reference objects that exist
    n_planes = 0;
    for (i = 0; i < desc->nb_layers; ++i) {
        const AVDRMLayerDescriptor * const layer = desc->layers + i;
        const drmu_fmt_info_t * const fi_layer = drmu_fmt_info_find_fmt(layer->format);

        if (layer->nb_planes < 1 || layer->nb_planes > 4 - (int)n_planes) {
            drmu_err(du, "%s: Bad descriptor: layer %d planes=%d (total %u)", __func__,
                     i, layer->nb_planes, n_planes);
            goto fail;
        }
        for (j = 0; j < layer->nb_planes; ++j) {
            const int obj_idx = layer->planes[j].object_index;
            if (obj_idx < 0 || obj_idx >= desc->nb_objects) {
                drmu_err(du, "%s: Bad descriptor: bad object index %d", __func__, obj_idx);
                goto fail;
            }
            // If multi-layer then the only reason we trust the layout is
            // that every layer plane matches the corresponding plane of fi
            if (fi != NULL) {
                if (fi_layer == NULL) {
                    drmu_err(du, "%s: Layer %d format %s unknown", __func__, i,
                             drmu_log_fourcc(layer->format));
                    goto fail;
                }
                if (!drmu_fmt_info_plane_is_similar(fi, n_planes + j, fi_layer, j)) {
                    drmu_err(du, "%s: Layer %d (%s) plane %d mismatch with %s plane %u", __func__,
                             i, drmu_log_fourcc(layer->format), j,
                             drmu_log_fourcc(drm_format), n_planes + j);
                    goto fail;
                }
            }
        }
        n_planes += layer->nb_planes;
    }
    if (fi != NULL && n_planes != drmu_fmt_info_plane_count(fi)) {
        drmu_err(du, "%s: Descriptor has %u planes, %s needs %u", __func__,
                 n_planes, drmu_log_fourcc(drm_format), drmu_fmt_info_plane_count(fi));
        goto fail;
    }

    drmu_fb_int_fmt_size_set(dfb,
                             drm_format,
                             frame->width,
                             frame->height,
                             (drmu_rect_t){
                                 .x = frame->crop_left,
                                 .y = frame->crop_top,
                                 .w = frame->width - (frame->crop_left + frame->crop_right),
                                 .h = frame->height - (frame->crop_top + frame->crop_bottom)});

    // Set delete callback & hold this pic
    // Aux attached to dfb immediately so no fail cleanup required
    if ((aux = calloc(1, sizeof(*aux))) == NULL) {
        drmu_err(du, "%s: Aux alloc failure", __func__);
        goto fail;
    }
    aux->buf = av_buffer_ref(frame->buf[0]);
    drmu_fb_int_on_delete_set(dfb, buf_fb_delete_cb, aux);

    for (i = 0; i < desc->nb_objects; ++i)
    {
        drmu_bo_t * bo = drmu_bo_new_fd(du, desc->objects[i].fd);
        if (bo == NULL)
            goto fail;
        drmu_fb_int_bo_set(dfb, i, bo);
    }

    n_planes = 0;
    for (i = 0; i < desc->nb_layers; ++i) {
        const AVDRMLayerDescriptor * const layer = desc->layers + i;

        for (j = 0; j < layer->nb_planes; ++j, ++n_planes) {
            const AVDRMPlaneDescriptor *const p = layer->planes + j;
            const AVDRMObjectDescriptor *const obj = desc->objects + p->object_index;

            drmu_fb_int_layer_mod_set(dfb, n_planes, p->object_index, p->pitch, p->offset, obj->format_modifier);
        }
    }

    if (drmu_fb_int_make(dfb) != 0)
        goto fail;

    drmu_av_fb_frame_metadata_set(dfb, frame);
    return dfb;

fail:
    drmu_fb_int_free(dfb);
    return NULL;
}


