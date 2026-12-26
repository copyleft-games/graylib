/* grl-image.c
 *
 * Copyright 2025 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * CPU-side image implementation.
 */

#include "config.h"
#include "grl-image.h"
#include "grl-png.h"
#include "grl-graphics-private.h"
#include "../math/grl-matrix.h"
#include "../resources/grl-resource-pack.h"
#include "grl-font.h"
#include "grl-pep-private.h"
#include <raylib.h>
#include <rpng.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "grl-image-font-data.h"
/* grl-path.h included after its own forward declaration; grl-types.h already
 * declares GrlPath so we can use it as a pointer type in the signatures below
 * before including the full header at the implementation site. */
#include "grl-path.h"

/**
 * SECTION:grl-image
 * @title: GrlImage
 * @short_description: CPU-side image for loading and manipulation
 *
 * #GrlImage represents an image stored in CPU memory (RAM). It can be
 * loaded from files, generated procedurally, or captured from the screen.
 *
 * Images can be manipulated (resized, cropped, color adjusted, etc.) and
 * then uploaded to the GPU as a #GrlTexture for rendering.
 *
 * Example:
 * |[<!-- language="C" -->
 * g_autoptr(GrlImage) img = grl_image_new_from_file ("sprite.png");
 *
 * // Manipulate the image
 * grl_image_resize (img, 64, 64);
 * grl_image_flip_vertical (img);
 *
 * // Create texture from image
 * g_autoptr(GrlTexture) tex = grl_texture_new_from_image (img);
 * ]|
 */

struct _GrlImage
{
    GObject parent_instance;

    Image handle;
    gboolean valid;

    /* Drawing state (see grl_image_set_blend_mode / _set_clip_rect / _set_antialias) */
    GrlImageBlendMode blend_mode;   /* default GRL_IMAGE_BLEND_REPLACE */
    gboolean          has_clip;
    gint              clip_x;        /* integer, half-open [clip_x, clip_x + clip_w) */
    gint              clip_y;
    gint              clip_w;
    gint              clip_h;
    gboolean          antialias;     /* default FALSE */
    GrlImageColorSpace blend_space;  /* default GRL_IMAGE_COLOR_SPACE_GAMMA */
    GrlMatrix         ctm;           /* current 2D affine transform (identity default) */
    GArray           *matrix_stack;  /* lazy GArray<GrlMatrix> for push/pop */
};

G_DEFINE_TYPE (GrlImage, grl_image, G_TYPE_OBJECT)

enum
{
    PROP_0,
    PROP_WIDTH,
    PROP_HEIGHT,
    PROP_FORMAT,
    PROP_MIPMAPS,
    PROP_VALID,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

/*
 * Helper macros
 */

#define GRL_TO_RAYLIB_COLOR(c) \
    ((Color){ .r = (c)->r, .g = (c)->g, .b = (c)->b, .a = (c)->a })

#define GRL_TO_RAYLIB_RECTANGLE(r) \
    ((Rectangle){ .x = (r)->x, .y = (r)->y, .width = (r)->width, .height = (r)->height })

#define GRL_TO_RAYLIB_VECTOR2(v) \
    ((Vector2){ .x = (v)->x, .y = (v)->y })

/* Tint for the image-to-image blits: %NULL means opaque white (no tint). */
#define GRL_IMAGE_TINT(t) \
    ((t) != NULL ? GRL_TO_RAYLIB_COLOR (t) : (Color){ 255, 255, 255, 255 })

/*
 * =============================================================================
 * Blend / clip / anti-alias aware software raster core
 * =============================================================================
 *
 * raylib's ImageDraw* primitives overwrite pixels (REPLACE) and honour no blend
 * mode or clip rectangle. To support GrlImageBlendMode, clipping and AA, the new
 * primitives plot through this core instead.
 *
 * Real blending requires read-modify-write of the destination. We only do that
 * for PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 (inline 4-byte access, fast and lossless);
 * on any other format a non-REPLACE mode silently degrades to REPLACE so we never
 * round-trip through the lossy/quantising GetImageColor()/ImageDrawPixel() path.
 */

typedef struct
{
    Image            *img;
    GrlImageBlendMode mode;        /* effective mode (REPLACE if blending unsupported) */
    GrlImageColorSpace space;      /* effective blend colour space (GAMMA unless rgba)  */
    gboolean          rgba;        /* TRUE if R8G8B8A8 (inline fast path available)     */
    gboolean          antialias;   /* AA enabled (requires rgba)                        */
    gint              cx0, cy0;     /* clip box, half-open: [cx0, cx1) x [cy0, cy1)      */
    gint              cx1, cy1;
} GrlDrawCtx;

/*
 * sRGB <-> linear-light conversion for colour-correct compositing.
 *
 * grl_srgb_to_linear_lut decodes an 8-bit sRGB channel to a linear float in
 * [0, 1]; grl_linear_to_srgb_lut encodes a linear value (quantised to 4096
 * buckets to avoid banding) back to an 8-bit sRGB channel. Both are built once
 * via grl_image_blend_luts_init() the first time a LINEAR draw is set up.
 */
static gfloat grl_srgb_to_linear_lut[256];
static guint8 grl_linear_to_srgb_lut[4096];

static gfloat
grl_srgb_decode (gfloat c)
{
    if (c <= 0.04045f)
        return c / 12.92f;
    return powf ((c + 0.055f) / 1.055f, 2.4f);
}

static gfloat
grl_srgb_encode (gfloat c)
{
    if (c <= 0.0031308f)
        return c * 12.92f;
    return 1.055f * powf (c, 1.0f / 2.4f) - 0.055f;
}

static void
grl_image_blend_luts_init (void)
{
    static volatile gsize once = 0;

    if (g_once_init_enter (&once))
    {
        gint i;

        for (i = 0; i < 256; i++)
            grl_srgb_to_linear_lut[i] = grl_srgb_decode ((gfloat)i / 255.0f);

        for (i = 0; i < 4096; i++)
        {
            gfloat e = grl_srgb_encode ((gfloat)i / 4095.0f) * 255.0f + 0.5f;

            if (e < 0.0f) e = 0.0f;
            if (e > 255.0f) e = 255.0f;
            grl_linear_to_srgb_lut[i] = (guint8)e;
        }

        g_once_init_leave (&once, 1);
    }
}

/* Encode a linear-light channel value in [0, 1] to an 8-bit sRGB byte. */
static guint8
grl_lin_to_srgb_byte (gfloat lin)
{
    gint idx;

    if (lin <= 0.0f)
        return 0;
    if (lin >= 1.0f)
        return 255;

    idx = (gint)(lin * 4095.0f + 0.5f);
    return grl_linear_to_srgb_lut[idx];
}

/*
 * Composite one already-clipped, coverage-folded pixel in linear light.
 * @p points at the destination R8G8B8A8 pixel and @sa is the (coverage-folded)
 * source alpha. Only the true blending modes reach here; REPLACE and opaque
 * OVER are short-circuited by the fast paths in grl_image_plot(). Alpha is a
 * coverage value and is composited unchanged (it is never gamma-transformed).
 */
static void
grl_image_plot_linear (const GrlDrawCtx *ctx,
                       guint8           *p,
                       Color             c,
                       guint             sa)
{
    gfloat sr = grl_srgb_to_linear_lut[c.r];
    gfloat sg = grl_srgb_to_linear_lut[c.g];
    gfloat sb = grl_srgb_to_linear_lut[c.b];
    gfloat dr = grl_srgb_to_linear_lut[p[0]];
    gfloat dg = grl_srgb_to_linear_lut[p[1]];
    gfloat db = grl_srgb_to_linear_lut[p[2]];
    gfloat saf = (gfloat)sa / 255.0f;
    guint  da = p[3];
    gfloat daf = (gfloat)da / 255.0f;

    switch (ctx->mode)
    {
    case GRL_IMAGE_BLEND_OVER:
        {
            gfloat iaf = 1.0f - saf;
            gfloat oaf = saf + daf * iaf;

            if (oaf <= 0.0f)
            {
                p[0] = p[1] = p[2] = p[3] = 0;
            }
            else
            {
                p[0] = grl_lin_to_srgb_byte ((sr * saf + dr * daf * iaf) / oaf);
                p[1] = grl_lin_to_srgb_byte ((sg * saf + dg * daf * iaf) / oaf);
                p[2] = grl_lin_to_srgb_byte ((sb * saf + db * daf * iaf) / oaf);
                p[3] = (guint8)(oaf * 255.0f + 0.5f);
            }
        }
        break;

    case GRL_IMAGE_BLEND_ADD:
        {
            guint a = da + sa;

            p[0] = grl_lin_to_srgb_byte (dr + sr * saf);
            p[1] = grl_lin_to_srgb_byte (dg + sg * saf);
            p[2] = grl_lin_to_srgb_byte (db + sb * saf);
            p[3] = (guint8)(a > 255u ? 255u : a);
        }
        break;

    case GRL_IMAGE_BLEND_MULTIPLY:
        {
            gfloat iaf = 1.0f - saf;

            p[0] = grl_lin_to_srgb_byte (dr * sr * saf + dr * iaf);
            p[1] = grl_lin_to_srgb_byte (dg * sg * saf + dg * iaf);
            p[2] = grl_lin_to_srgb_byte (db * sb * saf + db * iaf);
        }
        break;

    case GRL_IMAGE_BLEND_SUBTRACT:
        {
            gfloat orr = dr - sr * saf;
            gfloat og  = dg - sg * saf;
            gfloat ob  = db - sb * saf;

            p[0] = grl_lin_to_srgb_byte (orr < 0.0f ? 0.0f : orr);
            p[1] = grl_lin_to_srgb_byte (og < 0.0f ? 0.0f : og);
            p[2] = grl_lin_to_srgb_byte (ob < 0.0f ? 0.0f : ob);
        }
        break;

    default:
        break;
    }
}

/*
 * 2D affine transform stack helpers. The current transform is self->ctm (a
 * GrlMatrix; only the 2D affine part — the 2x2 linear block and the m12/m13
 * translation — is used). Drawing primitives transform their input geometry
 * through it at the API boundary.
 */

static void
grl_image_mat_set_identity (GrlMatrix *m)
{
    m->m0 = 1.0f; m->m4 = 0.0f; m->m8  = 0.0f; m->m12 = 0.0f;
    m->m1 = 0.0f; m->m5 = 1.0f; m->m9  = 0.0f; m->m13 = 0.0f;
    m->m2 = 0.0f; m->m6 = 0.0f; m->m10 = 1.0f; m->m14 = 0.0f;
    m->m3 = 0.0f; m->m7 = 0.0f; m->m11 = 0.0f; m->m15 = 1.0f;
}

static gboolean
grl_image_mat_is_identity (const GrlMatrix *m)
{
    return (m->m0 == 1.0f && m->m5 == 1.0f &&
            m->m1 == 0.0f && m->m4 == 0.0f &&
            m->m12 == 0.0f && m->m13 == 0.0f);
}

/* Apply the 2D affine part of @m to a point, in place. */
static void
grl_image_mat_apply (const GrlMatrix *m,
                     gfloat          *x,
                     gfloat          *y)
{
    gfloat ix = *x;
    gfloat iy = *y;

    *x = m->m0 * ix + m->m4 * iy + m->m12;
    *y = m->m1 * ix + m->m5 * iy + m->m13;
}

/* Mean (area-preserving) scale of the 2x2 linear part — used to scale stroke
 * thickness and circle/ellipse radii under the current transform. */
static gfloat
grl_image_mat_scale (const GrlMatrix *m)
{
    gfloat det = m->m0 * m->m5 - m->m4 * m->m1;

    if (det < 0.0f)
        det = -det;
    return sqrtf (det);
}

/* Transform an array of points by @m, in place. */
static void
grl_image_mat_apply_array (const GrlMatrix *m,
                           gfloat          *xs,
                           gfloat          *ys,
                           gint             n)
{
    gint i;

    for (i = 0; i < n; i++)
        grl_image_mat_apply (m, &xs[i], &ys[i]);
}

static void
grl_image_draw_ctx_init (GrlImage   *self,
                         GrlDrawCtx *ctx)
{
    ctx->img = &self->handle;
    ctx->rgba = (self->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    ctx->mode = self->blend_mode;

    /* Blending and AA need a real RGBA buffer to read back from. */
    if (!ctx->rgba && ctx->mode != GRL_IMAGE_BLEND_REPLACE)
        ctx->mode = GRL_IMAGE_BLEND_REPLACE;
    ctx->antialias = (self->antialias && ctx->rgba);

    /* Linear-light blending also needs an RGBA buffer; it never affects
     * REPLACE (the fast path overwrites without any colour math). */
    ctx->space = ctx->rgba ? self->blend_space : GRL_IMAGE_COLOR_SPACE_GAMMA;
    if (ctx->space == GRL_IMAGE_COLOR_SPACE_LINEAR)
        grl_image_blend_luts_init ();

    ctx->cx0 = 0;
    ctx->cy0 = 0;
    ctx->cx1 = self->handle.width;
    ctx->cy1 = self->handle.height;

    if (self->has_clip)
    {
        gint x1 = self->clip_x + self->clip_w;
        gint y1 = self->clip_y + self->clip_h;

        if (self->clip_x > ctx->cx0) ctx->cx0 = self->clip_x;
        if (self->clip_y > ctx->cy0) ctx->cy0 = self->clip_y;
        if (x1 < ctx->cx1) ctx->cx1 = x1;
        if (y1 < ctx->cy1) ctx->cy1 = y1;
    }
}

/* Plot a single pixel with the given coverage (0-255) folded into source alpha. */
static void
grl_image_plot (const GrlDrawCtx *ctx,
                gint              x,
                gint              y,
                Color             c,
                guint             coverage)
{
    guint8 *p;
    guint   sa, da, ia;

    if (x < ctx->cx0 || x >= ctx->cx1 || y < ctx->cy0 || y >= ctx->cy1)
        return;

    if (coverage < 255)
        c.a = (guint8)(((guint)c.a * coverage) / 255u);

    /* Fast paths handle every pixel format via raylib's converter. */
    if (ctx->mode == GRL_IMAGE_BLEND_REPLACE ||
        (ctx->mode == GRL_IMAGE_BLEND_OVER && c.a == 255))
    {
        ImageDrawPixel (ctx->img, x, y, c);
        return;
    }

    /* Transparent source is a no-op for additive/over/subtract. */
    if (c.a == 0 && ctx->mode != GRL_IMAGE_BLEND_MULTIPLY)
        return;

    /* Blended path: R8G8B8A8 guaranteed here (mode forced to REPLACE otherwise). */
    p = (guint8 *)ctx->img->data + ((gsize)y * ctx->img->width + x) * 4;
    sa = c.a;

    /* Linear-light compositing: decode to linear, blend, re-encode to sRGB.
     * Fixes AA-edge darkening and hue shift at partial coverage. */
    if (ctx->space == GRL_IMAGE_COLOR_SPACE_LINEAR)
    {
        grl_image_plot_linear (ctx, p, c, sa);
        return;
    }

    switch (ctx->mode)
    {
    case GRL_IMAGE_BLEND_OVER:
        {
            guint oa;

            da = p[3];
            ia = (255u - sa);
            oa = sa + da * ia / 255u;

            if (oa == 0)
            {
                p[0] = p[1] = p[2] = p[3] = 0;
            }
            else
            {
                p[0] = (guint8)(((guint)c.r * sa + (guint)p[0] * da * ia / 255u) / oa);
                p[1] = (guint8)(((guint)c.g * sa + (guint)p[1] * da * ia / 255u) / oa);
                p[2] = (guint8)(((guint)c.b * sa + (guint)p[2] * da * ia / 255u) / oa);
                p[3] = (guint8)oa;
            }
        }
        break;

    case GRL_IMAGE_BLEND_ADD:
        {
            guint r = (guint)p[0] + (guint)c.r * sa / 255u;
            guint g = (guint)p[1] + (guint)c.g * sa / 255u;
            guint b = (guint)p[2] + (guint)c.b * sa / 255u;
            guint a = (guint)p[3] + sa;

            p[0] = (guint8)(r > 255u ? 255u : r);
            p[1] = (guint8)(g > 255u ? 255u : g);
            p[2] = (guint8)(b > 255u ? 255u : b);
            p[3] = (guint8)(a > 255u ? 255u : a);
        }
        break;

    case GRL_IMAGE_BLEND_MULTIPLY:
        {
            /* Multiply, weighted by source alpha so a==0 leaves the pixel unchanged. */
            guint mr = (guint)p[0] * c.r / 255u;
            guint mg = (guint)p[1] * c.g / 255u;
            guint mb = (guint)p[2] * c.b / 255u;

            ia = (255u - sa);
            p[0] = (guint8)((mr * sa + (guint)p[0] * ia) / 255u);
            p[1] = (guint8)((mg * sa + (guint)p[1] * ia) / 255u);
            p[2] = (guint8)((mb * sa + (guint)p[2] * ia) / 255u);
        }
        break;

    case GRL_IMAGE_BLEND_SUBTRACT:
        {
            gint r = (gint)p[0] - (gint)((guint)c.r * sa / 255u);
            gint g = (gint)p[1] - (gint)((guint)c.g * sa / 255u);
            gint b = (gint)p[2] - (gint)((guint)c.b * sa / 255u);

            p[0] = (guint8)(r < 0 ? 0 : r);
            p[1] = (guint8)(g < 0 ? 0 : g);
            p[2] = (guint8)(b < 0 ? 0 : b);
        }
        break;

    case GRL_IMAGE_BLEND_REPLACE:
    default:
        ImageDrawPixel (ctx->img, x, y, c);
        break;
    }
}

/* Fill a horizontal run [x0, x1) on row y at full coverage. */
static void
grl_image_span (const GrlDrawCtx *ctx,
                gint              y,
                gint              x0,
                gint              x1,
                Color             c)
{
    gint x;

    if (y < ctx->cy0 || y >= ctx->cy1)
        return;
    if (x0 < ctx->cx0) x0 = ctx->cx0;
    if (x1 > ctx->cx1) x1 = ctx->cx1;

    for (x = x0; x < x1; x++)
        grl_image_plot (ctx, x, y, c, 255);
}

/*
 * Private helper to create GrlImage from raylib Image
 */

static GrlImage *
grl_image_new_from_handle (Image handle)
{
    GrlImage *self;

    self = g_object_new (GRL_TYPE_IMAGE, NULL);
    self->handle = handle;
    self->valid = (handle.data != NULL);

    return self;
}

/*
 * Internal constructor for use by other graphics modules.
 * Takes ownership of the raylib Image handle.
 */

GrlImage *
grl_image_new_from_raw_handle (gpointer handle)
{
    Image *img;

    g_return_val_if_fail (handle != NULL, NULL);

    img = (Image *)handle;

    return grl_image_new_from_handle (*img);
}

/*
 * GObject virtual methods
 */

static void
grl_image_get_property (GObject    *object,
                        guint       prop_id,
                        GValue     *value,
                        GParamSpec *pspec)
{
    GrlImage *self = GRL_IMAGE (object);

    switch (prop_id)
    {
    case PROP_WIDTH:
        g_value_set_int (value, self->handle.width);
        break;

    case PROP_HEIGHT:
        g_value_set_int (value, self->handle.height);
        break;

    case PROP_FORMAT:
        g_value_set_enum (value, (GrlPixelFormat)self->handle.format);
        break;

    case PROP_MIPMAPS:
        g_value_set_int (value, self->handle.mipmaps);
        break;

    case PROP_VALID:
        g_value_set_boolean (value, self->valid);
        break;

    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        break;
    }
}

static void
grl_image_finalize (GObject *object)
{
    GrlImage *self = GRL_IMAGE (object);

    if (self->valid && self->handle.data != NULL)
    {
        UnloadImage (self->handle);
        self->handle.data = NULL;
        self->valid = FALSE;
    }

    g_clear_pointer (&self->matrix_stack, g_array_unref);

    G_OBJECT_CLASS (grl_image_parent_class)->finalize (object);
}

static void
grl_image_class_init (GrlImageClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->get_property = grl_image_get_property;
    object_class->finalize = grl_image_finalize;

    /**
     * GrlImage:width:
     *
     * Width of the image in pixels.
     */
    properties[PROP_WIDTH] =
        g_param_spec_int ("width",
                          "Width",
                          "Image width in pixels",
                          0, G_MAXINT, 0,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * GrlImage:height:
     *
     * Height of the image in pixels.
     */
    properties[PROP_HEIGHT] =
        g_param_spec_int ("height",
                          "Height",
                          "Image height in pixels",
                          0, G_MAXINT, 0,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * GrlImage:format:
     *
     * Pixel format of the image.
     */
    properties[PROP_FORMAT] =
        g_param_spec_enum ("format",
                           "Format",
                           "Pixel format",
                           GRL_TYPE_PIXEL_FORMAT,
                           GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * GrlImage:mipmaps:
     *
     * Number of mipmap levels.
     */
    properties[PROP_MIPMAPS] =
        g_param_spec_int ("mipmaps",
                          "Mipmaps",
                          "Number of mipmap levels",
                          0, G_MAXINT, 1,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * GrlImage:valid:
     *
     * Whether the image data is valid.
     */
    properties[PROP_VALID] =
        g_param_spec_boolean ("valid",
                              "Valid",
                              "Whether the image is valid",
                              FALSE,
                              G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
grl_image_init (GrlImage *self)
{
    self->handle.data = NULL;
    self->handle.width = 0;
    self->handle.height = 0;
    self->handle.mipmaps = 1;
    self->handle.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    self->valid = FALSE;

    self->blend_mode = GRL_IMAGE_BLEND_REPLACE;
    self->has_clip = FALSE;
    self->clip_x = 0;
    self->clip_y = 0;
    self->clip_w = 0;
    self->clip_h = 0;
    self->antialias = FALSE;
    self->blend_space = GRL_IMAGE_COLOR_SPACE_GAMMA;
    grl_image_mat_set_identity (&self->ctm);
    self->matrix_stack = NULL;
}

/*
 * Public API - Loading
 */

/**
 * grl_image_new_from_file:
 * @filename: Path to the image file.
 *
 * Loads an image from a file into CPU memory.
 * Supported formats: PNG, BMP, TGA, JPG, GIF, QOI, PSD, DDS, HDR, KTX,
 * ASTC, PKM, PVR, and PEP (raylib 6.2's pixel-art palette format, decoded
 * losslessly by graylib).
 *
 * Returns: (transfer full): A new #GrlImage, or an invalid image if loading failed.
 */
GrlImage *
grl_image_new_from_file (const gchar *filename)
{
    Image handle;

    g_return_val_if_fail (filename != NULL, NULL);

    /* .pep: graylib's own decoder (raylib 6.2's frees its pixels) */
    if (grl_pep_is_file_type (filename))
    {
        g_autofree gchar *contents = NULL;
        gsize             length = 0;

        memset (&handle, 0, sizeof handle);
        if (g_file_get_contents (filename, &contents, &length, NULL))
            grl_pep_decode ((const guint8 *)contents, length, &handle);
        return grl_image_new_from_handle (handle);
    }

    handle = LoadImage (filename);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_from_memory:
 * @file_type: File type extension (e.g., ".png", ".jpg").
 * @data: (array length=data_size): Image data in memory.
 * @data_size: Size of the data in bytes.
 *
 * Loads an image from a memory buffer.
 *
 * Returns: (transfer full): A new #GrlImage, or an invalid image if loading failed.
 */
GrlImage *
grl_image_new_from_memory (const gchar  *file_type,
                           const guint8 *data,
                           gsize         data_size)
{
    Image handle;

    g_return_val_if_fail (file_type != NULL, NULL);
    g_return_val_if_fail (data != NULL, NULL);

    if (grl_pep_is_file_type (file_type))
    {
        grl_pep_decode (data, data_size, &handle);
        return grl_image_new_from_handle (handle);
    }

    handle = LoadImageFromMemory (file_type, data, (int)data_size);
    return grl_image_new_from_handle (handle);
}

/*
 * grl_image_new_from_pixels:
 * @width: image width in pixels (must be > 0)
 * @height: image height in pixels (must be > 0)
 * @format: pixel format of @data; currently only
 *   %GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 is supported
 * @data: (array): raw, tightly-packed pixel data (width*height*4 bytes for
 *   RGBA8).  The buffer is copied into the new image.
 *
 * Creates an image from a raw, in-memory pixel buffer with no file decoding.
 *
 * Returns: (transfer full) (nullable): A new #GrlImage, or %NULL on error
 */
GrlImage *
grl_image_new_from_pixels (gint            width,
                           gint            height,
                           GrlPixelFormat  format,
                           const guint8   *data)
{
    Image handle;
    gsize nbytes;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (data != NULL, NULL);
    g_return_val_if_fail (format == GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
                          NULL);

    /* raylib owns Image.data and frees it via UnloadImage (RL_FREE == free by
     * default), so allocate with the matching allocator and copy the pixels. */
    nbytes = (gsize) width * (gsize) height * 4;
    handle.data = malloc (nbytes);
    if (handle.data == NULL)
        return NULL;
    memcpy (handle.data, data, nbytes);
    handle.width = width;
    handle.height = height;
    handle.mipmaps = 1;
    handle.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;

    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_from_screen:
 *
 * Captures the current screen contents as an image.
 * Must be called after grl_window_begin_drawing().
 *
 * Returns: (transfer full): A new #GrlImage with screen contents.
 */
GrlImage *
grl_image_new_from_screen (void)
{
    Image handle;

    handle = LoadImageFromScreen ();
    return grl_image_new_from_handle (handle);
}

/*
 * grl_image_new_from_resource:
 * @pack: A #GrlResourcePack
 * @resource_id: The resource ID to load
 * @file_type: (nullable): File type hint (e.g., ".png"), or %NULL to auto-detect
 * @error: (nullable): Return location for error, or %NULL
 *
 * Loads an image from a resource pack.
 *
 * If @file_type is %NULL, the function will attempt to auto-detect the
 * format from the resource data. Providing a hint improves reliability.
 *
 * Returns: (transfer full) (nullable): A new #GrlImage, or %NULL on error
 */
GrlImage *
grl_image_new_from_resource (GrlResourcePack *pack,
                             guint32          resource_id,
                             const gchar     *file_type,
                             GError         **error)
{
    GrlImage *image;
    guint8 *data;
    gsize size;
    const gchar *type_hint;

    g_return_val_if_fail (GRL_IS_RESOURCE_PACK (pack), NULL);
    g_return_val_if_fail (error == NULL || *error == NULL, NULL);

    /* Load the data from the resource pack; a decoder cannot read packed data */
    data = grl_resource_pack_load_plain (pack, resource_id, &size, error);
    if (data == NULL)
        return NULL;

    /* Use provided file type or try to detect from magic bytes */
    if (file_type != NULL)
    {
        type_hint = file_type;
    }
    else
    {
        /* Try to detect format from magic bytes */
        if (size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
            type_hint = ".png";
        else if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
            type_hint = ".jpg";
        else if (size >= 4 && data[0] == 'B' && data[1] == 'M')
            type_hint = ".bmp";
        else if (size >= 6 && (memcmp (data, "GIF87a", 6) == 0 || memcmp (data, "GIF89a", 6) == 0))
            type_hint = ".gif";
        else
            type_hint = ".png"; /* Default fallback */
    }

    /* Load image from memory */
    image = grl_image_new_from_memory (type_hint, data, size);
    g_free (data);

    if (image == NULL || !grl_image_is_valid (image))
    {
        g_clear_object (&image);
        g_set_error (error,
                     GRL_RESOURCE_PACK_ERROR,
                     GRL_RESOURCE_PACK_ERROR_CORRUPTED_DATA,
                     "Failed to load image from resource %u",
                     resource_id);
        return NULL;
    }

    return image;
}

/*
 * Public API - Generation
 */

/**
 * grl_image_new_color:
 * @width: Image width.
 * @height: Image height.
 * @color: Fill color.
 *
 * Generates a solid color image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_color (gint            width,
                     gint            height,
                     const GrlColor *color)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (color != NULL, NULL);

    handle = GenImageColor (width, height, GRL_TO_RAYLIB_COLOR (color));
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_gradient_linear:
 * @width: Image width.
 * @height: Image height.
 * @direction: Gradient direction in degrees (0 = vertical).
 * @start: Start color.
 * @end: End color.
 *
 * Generates a linear gradient image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_gradient_linear (gint            width,
                               gint            height,
                               gint            direction,
                               const GrlColor *start,
                               const GrlColor *end)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (start != NULL, NULL);
    g_return_val_if_fail (end != NULL, NULL);

    handle = GenImageGradientLinear (width, height, direction,
                                     GRL_TO_RAYLIB_COLOR (start),
                                     GRL_TO_RAYLIB_COLOR (end));
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_gradient_radial:
 * @width: Image width.
 * @height: Image height.
 * @density: Gradient density factor.
 * @inner: Inner (center) color.
 * @outer: Outer (edge) color.
 *
 * Generates a radial gradient image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_gradient_radial (gint            width,
                               gint            height,
                               gfloat          density,
                               const GrlColor *inner,
                               const GrlColor *outer)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (inner != NULL, NULL);
    g_return_val_if_fail (outer != NULL, NULL);

    handle = GenImageGradientRadial (width, height, density,
                                     GRL_TO_RAYLIB_COLOR (inner),
                                     GRL_TO_RAYLIB_COLOR (outer));
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_checked:
 * @width: Image width.
 * @height: Image height.
 * @checks_x: Number of checks horizontally.
 * @checks_y: Number of checks vertically.
 * @color1: First check color.
 * @color2: Second check color.
 *
 * Generates a checkerboard pattern image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_checked (gint            width,
                       gint            height,
                       gint            checks_x,
                       gint            checks_y,
                       const GrlColor *color1,
                       const GrlColor *color2)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (color1 != NULL, NULL);
    g_return_val_if_fail (color2 != NULL, NULL);

    handle = GenImageChecked (width, height, checks_x, checks_y,
                              GRL_TO_RAYLIB_COLOR (color1),
                              GRL_TO_RAYLIB_COLOR (color2));
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_white_noise:
 * @width: Image width.
 * @height: Image height.
 * @factor: Noise factor.
 *
 * Generates a white noise image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_white_noise (gint   width,
                           gint   height,
                           gfloat factor)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);

    handle = GenImageWhiteNoise (width, height, factor);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_perlin_noise:
 * @width: Image width.
 * @height: Image height.
 * @offset_x: X offset in noise space.
 * @offset_y: Y offset in noise space.
 * @scale: Noise scale.
 *
 * Generates a Perlin noise image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_perlin_noise (gint   width,
                            gint   height,
                            gint   offset_x,
                            gint   offset_y,
                            gfloat scale)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);

    handle = GenImagePerlinNoise (width, height, offset_x, offset_y, scale);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_new_cellular:
 * @width: Image width.
 * @height: Image height.
 * @tile_size: Size of each cell.
 *
 * Generates a cellular (Voronoi-like) pattern image.
 *
 * Returns: (transfer full): A new #GrlImage.
 */
GrlImage *
grl_image_new_cellular (gint width,
                        gint height,
                        gint tile_size)
{
    Image handle;

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);
    g_return_val_if_fail (tile_size > 0, NULL);

    handle = GenImageCellular (width, height, tile_size);
    return grl_image_new_from_handle (handle);
}

/*
 * Public API - Properties
 */

/**
 * grl_image_get_width:
 * @self: A #GrlImage.
 *
 * Gets the image width.
 *
 * Returns: Width in pixels.
 */
gint
grl_image_get_width (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), 0);

    return self->handle.width;
}

/**
 * grl_image_get_height:
 * @self: A #GrlImage.
 *
 * Gets the image height.
 *
 * Returns: Height in pixels.
 */
gint
grl_image_get_height (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), 0);

    return self->handle.height;
}

/**
 * grl_image_get_mipmaps:
 * @self: A #GrlImage.
 *
 * Gets the number of mipmap levels.
 *
 * Returns: Number of mipmaps.
 */
gint
grl_image_get_mipmaps (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), 0);

    return self->handle.mipmaps;
}

/**
 * grl_image_get_format:
 * @self: A #GrlImage.
 *
 * Gets the pixel format.
 *
 * Returns: The #GrlPixelFormat.
 */
GrlPixelFormat
grl_image_get_format (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);

    return (GrlPixelFormat)self->handle.format;
}

/**
 * grl_image_is_valid:
 * @self: A #GrlImage.
 *
 * Checks if the image data is valid.
 *
 * Returns: %TRUE if the image is valid.
 */
gboolean
grl_image_is_valid (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), FALSE);

    return self->valid && self->handle.data != NULL;
}

/*
 * Public API - Copy/Extract
 */

/**
 * grl_image_copy:
 * @self: A #GrlImage.
 *
 * Creates a copy of the image.
 *
 * Returns: (transfer full): A new #GrlImage copy.
 */
GrlImage *
grl_image_copy (GrlImage *self)
{
    Image handle;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);

    handle = ImageCopy (self->handle);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_from_region:
 * @self: A #GrlImage.
 * @region: Region to extract.
 *
 * Creates a new image from a region of this image.
 *
 * Returns: (transfer full): A new #GrlImage with the extracted region.
 */
GrlImage *
grl_image_from_region (GrlImage           *self,
                       const GrlRectangle *region)
{
    Image handle;
    Rectangle rec;
    float maxw, maxh;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);
    g_return_val_if_fail (region != NULL, NULL);

    /* Clamp the region to the image bounds before extracting.  raylib's
       ImageFromImage (unlike ImageCrop) performs no bounds checking and reads
       past the source allocation for an out-of-range rectangle, so guard it
       here.  Mirrors the security clamp in raylib's own ImageCrop. */
    rec = GRL_TO_RAYLIB_RECTANGLE (region);
    if (rec.x < 0.0f) { rec.width += rec.x; rec.x = 0.0f; }
    if (rec.y < 0.0f) { rec.height += rec.y; rec.y = 0.0f; }
    maxw = (float) self->handle.width - rec.x;
    maxh = (float) self->handle.height - rec.y;
    if (rec.width > maxw) rec.width = maxw;
    if (rec.height > maxh) rec.height = maxh;
    if (rec.width <= 0.0f || rec.height <= 0.0f)
        return NULL;

    handle = ImageFromImage (self->handle, rec);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_resized:
 * @self: A #GrlImage.
 * @new_width: New width.
 * @new_height: New height.
 *
 * Returns a new image that is a scaled copy of this image, resampled as
 * grl_image_resize() describes. Unlike grl_image_resize(), the original
 * image is left unchanged.
 *
 * Returns: (transfer full): A new, resized #GrlImage.
 */
GrlImage *
grl_image_resized (GrlImage *self,
                   gint      new_width,
                   gint      new_height)
{
    Image handle;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);
    g_return_val_if_fail (new_width > 0, NULL);
    g_return_val_if_fail (new_height > 0, NULL);

    handle = ImageCopy (self->handle);
    ImageResize (&handle, new_width, new_height);
    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_scaled_nearest:
 * @self: A #GrlImage.
 * @new_width: New width.
 * @new_height: New height.
 *
 * Returns a new image that is a nearest-neighbor scaled copy of this image
 * (pixel-perfect, ideal for pixel art). Unlike grl_image_resize_nearest(), the
 * original image is left unchanged.
 *
 * Returns: (transfer full): A new, resized #GrlImage.
 */
GrlImage *
grl_image_scaled_nearest (GrlImage *self,
                          gint      new_width,
                          gint      new_height)
{
    Image handle;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);
    g_return_val_if_fail (new_width > 0, NULL);
    g_return_val_if_fail (new_height > 0, NULL);

    handle = ImageCopy (self->handle);
    ImageResizeNN (&handle, new_width, new_height);
    return grl_image_new_from_handle (handle);
}

/*
 * Public API - Export
 */

/**
 * grl_image_export:
 * @self: A #GrlImage.
 * @filename: Output file path.
 *
 * Exports the image to a file. Format is determined by extension. A
 * ".pep" file needs an image of at most 4096x4096 pixels and 256 colours.
 *
 * Returns: %TRUE on success.
 */
gboolean
grl_image_export (GrlImage    *self,
                  const gchar *filename)
{
    unsigned char raw;

    g_return_val_if_fail (GRL_IS_IMAGE (self), FALSE);
    g_return_val_if_fail (filename != NULL, FALSE);

    if (grl_pep_is_file_type (filename))
    {
        g_autofree guint8 *data = NULL;
        gsize              size = 0;

        data = grl_pep_encode (&self->handle, &size);
        return data != NULL &&
               g_file_set_contents (filename, (const gchar *)data, (gssize)size, NULL);
    }

    raw = ExportImage (self->handle, filename);
    return raw != 0;
}

/**
 * grl_image_export_to_memory:
 * @self: A #GrlImage.
 * @file_type: Output format (e.g., ".png").
 * @out_size: (out): Output size in bytes.
 *
 * Exports the image to a memory buffer.
 *
 * Returns: (transfer full) (array length=out_size): The exported data, or %NULL on failure.
 *          Free with g_free().
 */
guint8 *
grl_image_export_to_memory (GrlImage    *self,
                            const gchar *file_type,
                            gsize       *out_size)
{
    unsigned char *data;
    guint8        *result;
    int            size;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);
    g_return_val_if_fail (file_type != NULL, NULL);
    g_return_val_if_fail (out_size != NULL, NULL);

    if (grl_pep_is_file_type (file_type))
        return grl_pep_encode (&self->handle, out_size);

    data = ExportImageToMemory (self->handle, file_type, &size);
    if (data != NULL)
    {
        *out_size = (gsize)size;
        /* ExportImageToMemory uses RL_MALLOC, need to copy to g_malloc */
        result = g_memdup2 (data, size);
        RL_FREE (data);
        return result;
    }

    *out_size = 0;
    return NULL;
}

/*
 * Public API - Transformations
 */

/**
 * grl_image_resize:
 * @self: A #GrlImage.
 * @new_width: New width.
 * @new_height: New height.
 *
 * Resizes the image with raylib's ImageResize(): stb_image_resize2 on the
 * 8-bit values as stored, with its default filters (Mitchell when
 * shrinking, Catmull-Rom when enlarging; alpha-weighted for RGBA).  It is
 * not bicubic in the usual sense, and it filters the gamma-encoded sRGB
 * values directly, so shrinking darkens fine bright detail (a 1-pixel
 * black/white checkerboard halves to sRGB 128 instead of the perceptual
 * mid grey 188).  For high-quality downsampling (supersampled renders)
 * resample in linear light instead (libregnum's lrg_image_downsample()
 * does).
 * Images in formats other than 8-bit RGBA are converted first.
 */
void
grl_image_resize (GrlImage *self,
                  gint      new_width,
                  gint      new_height)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (new_width > 0);
    g_return_if_fail (new_height > 0);

    ImageResize (&self->handle, new_width, new_height);
}

/**
 * grl_image_resize_nearest:
 * @self: A #GrlImage.
 * @new_width: New width.
 * @new_height: New height.
 *
 * Resizes the image using nearest-neighbor scaling.
 * Better for pixel art.
 */
void
grl_image_resize_nearest (GrlImage *self,
                          gint      new_width,
                          gint      new_height)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (new_width > 0);
    g_return_if_fail (new_height > 0);

    ImageResizeNN (&self->handle, new_width, new_height);
}

/**
 * grl_image_resize_canvas:
 * @self: A #GrlImage.
 * @new_width: New canvas width.
 * @new_height: New canvas height.
 * @offset_x: X offset for the original image.
 * @offset_y: Y offset for the original image.
 * @fill: Fill color for new pixels.
 *
 * Resizes the canvas without scaling the image.
 */
void
grl_image_resize_canvas (GrlImage       *self,
                         gint            new_width,
                         gint            new_height,
                         gint            offset_x,
                         gint            offset_y,
                         const GrlColor *fill)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (fill != NULL);

    ImageResizeCanvas (&self->handle, new_width, new_height,
                       offset_x, offset_y, GRL_TO_RAYLIB_COLOR (fill));
}

/**
 * grl_image_crop:
 * @self: A #GrlImage.
 * @crop: Crop region.
 *
 * Crops the image to the specified region.
 */
void
grl_image_crop (GrlImage           *self,
                const GrlRectangle *crop)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (crop != NULL);

    ImageCrop (&self->handle, GRL_TO_RAYLIB_RECTANGLE (crop));
}

/**
 * grl_image_flip_vertical:
 * @self: A #GrlImage.
 *
 * Flips the image vertically.
 */
void
grl_image_flip_vertical (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageFlipVertical (&self->handle);
}

/**
 * grl_image_flip_horizontal:
 * @self: A #GrlImage.
 *
 * Flips the image horizontally.
 */
void
grl_image_flip_horizontal (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageFlipHorizontal (&self->handle);
}

/**
 * grl_image_rotate:
 * @self: A #GrlImage.
 * @degrees: Rotation angle in degrees, clockwise (-359 to 359).
 *
 * Rotates the image by an arbitrary angle. The 90, 180 and 270 degree cases use
 * exact lossless rotations; other angles use raylib's general rotation (which
 * keeps the image dimensions and may leave transparent/black corners).
 */
void
grl_image_rotate (GrlImage *self,
                  gint      degrees)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    switch (degrees)
    {
    case 0:
    case 360:
    case -360:
        break;
    case 90:
    case -270:
        ImageRotateCW (&self->handle);
        break;
    case 180:
    case -180:
        ImageRotateCW (&self->handle);
        ImageRotateCW (&self->handle);
        break;
    case 270:
    case -90:
        ImageRotateCCW (&self->handle);
        break;
    default:
        ImageRotate (&self->handle, degrees);
        break;
    }
}

/**
 * grl_image_rotate_cw:
 * @self: A #GrlImage.
 *
 * Rotates the image 90 degrees clockwise.
 */
void
grl_image_rotate_cw (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageRotateCW (&self->handle);
}

/**
 * grl_image_rotate_ccw:
 * @self: A #GrlImage.
 *
 * Rotates the image 90 degrees counter-clockwise.
 */
void
grl_image_rotate_ccw (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageRotateCCW (&self->handle);
}

/*
 * Public API - Color operations
 */

/**
 * grl_image_color_tint:
 * @self: A #GrlImage.
 * @tint: Tint color.
 *
 * Applies a color tint to the image.
 */
void
grl_image_color_tint (GrlImage       *self,
                      const GrlColor *tint)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (tint != NULL);

    ImageColorTint (&self->handle, GRL_TO_RAYLIB_COLOR (tint));
}

/**
 * grl_image_color_invert:
 * @self: A #GrlImage.
 *
 * Inverts the image colors.
 */
void
grl_image_color_invert (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageColorInvert (&self->handle);
}

/**
 * grl_image_color_grayscale:
 * @self: A #GrlImage.
 *
 * Converts the image to grayscale.
 */
void
grl_image_color_grayscale (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageColorGrayscale (&self->handle);
}

/**
 * grl_image_color_contrast:
 * @self: A #GrlImage.
 * @contrast: Contrast adjustment (-100 to 100).
 *
 * Adjusts image contrast. raylib 6.2 takes whole steps
 * (ImageColorContrast() has an int parameter since 6.2), so @contrast is
 * rounded to the nearest integer and clamped to -100..100.
 */
void
grl_image_color_contrast (GrlImage *self,
                          gfloat    contrast)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    contrast = CLAMP (contrast, -100.0f, 100.0f);
    ImageColorContrast (&self->handle, (int)lroundf (contrast));
}

/**
 * grl_image_color_brightness:
 * @self: A #GrlImage.
 * @brightness: Brightness adjustment (-255 to 255).
 *
 * Adjusts image brightness.
 */
void
grl_image_color_brightness (GrlImage *self,
                            gint      brightness)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageColorBrightness (&self->handle, brightness);
}

/**
 * grl_image_color_replace:
 * @self: A #GrlImage.
 * @color: Color to find.
 * @replace: Replacement color.
 *
 * Replaces a color with another.
 */
void
grl_image_color_replace (GrlImage       *self,
                         const GrlColor *color,
                         const GrlColor *replace)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);
    g_return_if_fail (replace != NULL);

    ImageColorReplace (&self->handle,
                       GRL_TO_RAYLIB_COLOR (color),
                       GRL_TO_RAYLIB_COLOR (replace));
}

/*
 * Public API - Mipmaps and format
 */

/**
 * grl_image_gen_mipmaps:
 * @self: A #GrlImage.
 *
 * Generates mipmap levels for the image.
 */
void
grl_image_gen_mipmaps (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageMipmaps (&self->handle);
}

/**
 * grl_image_set_format:
 * @self: A #GrlImage.
 * @format: New pixel format.
 *
 * Converts the image to a new pixel format.
 */
void
grl_image_set_format (GrlImage      *self,
                      GrlPixelFormat format)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageFormat (&self->handle, (int)format);
}

/**
 * grl_image_alpha_premultiply:
 * @self: A #GrlImage.
 *
 * Premultiplies alpha into color channels.
 */
void
grl_image_alpha_premultiply (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageAlphaPremultiply (&self->handle);
}

/**
 * grl_image_alpha_crop:
 * @self: A #GrlImage.
 * @threshold: Alpha threshold.
 *
 * Crops the image based on alpha channel.
 */
void
grl_image_alpha_crop (GrlImage *self,
                      gfloat    threshold)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    ImageAlphaCrop (&self->handle, threshold);
}

/**
 * grl_image_alpha_clear:
 * @self: A #GrlImage.
 * @color: Color to make transparent.
 * @threshold: Similarity threshold.
 *
 * Clears alpha for pixels matching the color.
 */
void
grl_image_alpha_clear (GrlImage       *self,
                       const GrlColor *color,
                       gfloat          threshold)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    ImageAlphaClear (&self->handle, GRL_TO_RAYLIB_COLOR (color), threshold);
}

/**
 * grl_image_alpha_mask:
 * @self: A #GrlImage.
 * @alpha_mask: Image to use as alpha mask.
 *
 * Applies an alpha mask to the image.
 */
void
grl_image_alpha_mask (GrlImage *self,
                      GrlImage *alpha_mask)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (alpha_mask));

    ImageAlphaMask (&self->handle, alpha_mask->handle);
}

/*
 * Public API - Drawing on image
 */

/**
 * grl_image_clear_background:
 * @self: A #GrlImage.
 * @color: Clear color.
 *
 * Clears the image with the specified color.
 */
void
grl_image_clear_background (GrlImage       *self,
                            const GrlColor *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    ImageClearBackground (&self->handle, GRL_TO_RAYLIB_COLOR (color));
}

/*
 * Blended raylib primitives
 *
 * The grl_image_draw_* wrappers below that hand straight to raylib
 * (pixel, line, line strip, circle, rectangle, rectangle lines, rotated
 * rectangle and the three gradients) store the source colour as is: raylib's
 * ImageDraw* functions have no blending.  Under GRL_IMAGE_BLEND_REPLACE, and
 * under GRL_IMAGE_BLEND_OVER with an opaque colour, that is the right
 * answer and those calls still go straight to raylib, byte for byte as
 * before.  Any other combination (a translucent colour under OVER, or ADD,
 * MULTIPLY, SUBTRACT) goes through grl_image_blend_raster(): raylib
 * rasterises the primitive into a scratch mask the size of its bounding box,
 * and every covered pixel is then blended once through grl_image_plot(),
 * which applies the blend mode, the blend colour space and the clip rect.
 * Rasterising into a mask, rather than blending raylib's spans directly,
 * keeps raylib's exact pixel coverage and blends each pixel once even where
 * raylib draws it twice (its circle spans overlap).
 */

/* Draws a primitive into @dst, whose (0, 0) is image pixel (@ox, @oy). */
typedef void (*GrlRasterFunc) (Image    *dst,
                               gint      ox,
                               gint      oy,
                               Color     color,
                               gpointer  data);

/*
 * grl_image_blend_needed:
 *
 * Whether drawing @c on @self must blend (see above) rather than store.
 */
static gboolean
grl_image_blend_needed (GrlImage *self,
                        Color     c)
{
    if (self->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return FALSE;
    if (self->blend_mode == GRL_IMAGE_BLEND_REPLACE)
        return FALSE;
    if (self->blend_mode == GRL_IMAGE_BLEND_OVER && c.a == 255)
        return FALSE;
    return TRUE;
}

/*
 * grl_image_blend_raster:
 * @self: the destination image (RGBA8, blend mode not REPLACE)
 * @x0, @y0, @x1, @y1: bounding box of the primitive in image pixels
 *   (inclusive), clipped here to the image
 * @color: the solid colour, or %NULL when @shade draws its own colours
 * @raster: draws the primitive's coverage
 * @shade: (nullable): draws the primitive's colours (gradients)
 *
 * Rasterises the primitive into a transparent mask the size of the box,
 * with @raster drawing in opaque white, and plots every covered pixel
 * through grl_image_plot(): @color for a solid primitive, or the colour
 * @shade drew at that pixel for a gradient.
 */
static void
grl_image_blend_raster (GrlImage      *self,
                        gint           x0,
                        gint           y0,
                        gint           x1,
                        gint           y1,
                        const Color   *color,
                        GrlRasterFunc  raster,
                        GrlRasterFunc  shade,
                        gpointer       data)
{
    GrlDrawCtx ctx;
    Color      white = { 255, 255, 255, 255 };
    Image      mask;
    Image      paint;
    gint       w, h, px, py;

    /* Clip the box to the image; nothing to do when it misses. */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > self->handle.width - 1) x1 = self->handle.width - 1;
    if (y1 > self->handle.height - 1) y1 = self->handle.height - 1;
    if (x1 < x0 || y1 < y0)
        return;
    w = x1 - x0 + 1;
    h = y1 - y0 + 1;

    mask.data    = g_malloc0 ((gsize) w * (gsize) h * 4);
    mask.width   = w;
    mask.height  = h;
    mask.mipmaps = 1;
    mask.format  = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    raster (&mask, x0, y0, white, data);

    paint.data = NULL;
    if (shade != NULL)
    {
        paint = mask;
        paint.data = g_malloc0 ((gsize) w * (gsize) h * 4);
        shade (&paint, x0, y0, white, data);
    }

    grl_image_draw_ctx_init (self, &ctx);
    for (py = 0; py < h; py++)
    {
        const guint8 *m = (const guint8 *) mask.data + (gsize) py * (gsize) w * 4;

        for (px = 0; px < w; px++)
        {
            Color c;

            if (m[px * 4 + 3] == 0)
                continue;
            if (shade != NULL)
            {
                const guint8 *q = (const guint8 *) paint.data
                                  + ((gsize) py * (gsize) w + (gsize) px) * 4;

                c.r = q[0]; c.g = q[1]; c.b = q[2]; c.a = q[3];
            }
            else
                c = *color;
            grl_image_plot (&ctx, x0 + px, y0 + py, c, 255);
        }
    }

    g_free (paint.data);
    g_free (mask.data);
}

/* Rasterisers for the solid primitives, each shifted by (-ox, -oy). */

typedef struct
{
    gint x0, y0, x1, y1;
} GrlRasterLine;

static void
grl_raster_line (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterLine *l = data;

    ImageDrawLine (dst, l->x0 - ox, l->y0 - oy, l->x1 - ox, l->y1 - oy, c);
}

typedef struct
{
    const Vector2 *pts;
    gint           n;
} GrlRasterStrip;

static void
grl_raster_strip (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterStrip *st = data;
    gint i;

    for (i = 0; i + 1 < st->n; i++)
    {
        Vector2 a = st->pts[i];
        Vector2 b = st->pts[i + 1];

        a.x -= (gfloat) ox; a.y -= (gfloat) oy;
        b.x -= (gfloat) ox; b.y -= (gfloat) oy;
        ImageDrawLineV (dst, a, b, c);
    }
}

typedef struct
{
    gint cx, cy, r;
} GrlRasterCircle;

static void
grl_raster_circle (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterCircle *ci = data;

    ImageDrawCircle (dst, ci->cx - ox, ci->cy - oy, ci->r, c);
}

typedef struct
{
    Rectangle rec;
    gint      thick;   /* > 0: outline (ImageDrawRectangleLinesEx) */
    Vector2   origin;
    gfloat    rotation;
    gboolean  pro;     /* ImageDrawRectanglePro */
} GrlRasterRect;

static void
grl_raster_rect (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterRect *r = data;
    Rectangle rec = r->rec;

    rec.x -= (gfloat) ox;
    rec.y -= (gfloat) oy;
    if (r->pro)
        ImageDrawRectanglePro (dst, rec, r->origin, r->rotation, c);
    else if (r->thick > 0)
        ImageDrawRectangleLinesEx (dst, rec, r->thick, c);
    else
        ImageDrawRectangleRec (dst, rec, c);
}

/* Gradients: the coverage pass draws white corners, the shade pass the
 * caller's colours. */

typedef struct
{
    Rectangle rec;
    Color     c1, c2, c3, c4;
} GrlRasterRectGrad;

static void
grl_raster_rect_grad_mask (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterRectGrad *g = data;
    Rectangle rec = g->rec;

    rec.x -= (gfloat) ox;
    rec.y -= (gfloat) oy;
    ImageDrawRectangleGradientEx (dst, rec, c, c, c, c);
}

static void
grl_raster_rect_grad (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterRectGrad *g = data;
    Rectangle rec = g->rec;

    rec.x -= (gfloat) ox;
    rec.y -= (gfloat) oy;
    ImageDrawRectangleGradientEx (dst, rec, g->c1, g->c2, g->c3, g->c4);
}

typedef struct
{
    Vector2 center;
    gfloat  radius;
    Color   inner, outer;
} GrlRasterCircleGrad;

static void
grl_raster_circle_grad_mask (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterCircleGrad *g = data;
    Vector2 ce = { g->center.x - (gfloat) ox, g->center.y - (gfloat) oy };

    ImageDrawCircleGradient (dst, ce, g->radius, c, c);
}

static void
grl_raster_circle_grad (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterCircleGrad *g = data;
    Vector2 ce = { g->center.x - (gfloat) ox, g->center.y - (gfloat) oy };

    ImageDrawCircleGradient (dst, ce, g->radius, g->inner, g->outer);
}

typedef struct
{
    Vector2 v1, v2, v3;
    Color   c1, c2, c3;
} GrlRasterTriGrad;

static void
grl_raster_tri_grad_mask (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterTriGrad *g = data;
    Vector2 a = { g->v1.x - (gfloat) ox, g->v1.y - (gfloat) oy };
    Vector2 b = { g->v2.x - (gfloat) ox, g->v2.y - (gfloat) oy };
    Vector2 d = { g->v3.x - (gfloat) ox, g->v3.y - (gfloat) oy };

    ImageDrawTriangleGradient (dst, a, b, d, c, c, c);
}

static void
grl_raster_tri_grad (Image *dst, gint ox, gint oy, Color c, gpointer data)
{
    GrlRasterTriGrad *g = data;
    Vector2 a = { g->v1.x - (gfloat) ox, g->v1.y - (gfloat) oy };
    Vector2 b = { g->v2.x - (gfloat) ox, g->v2.y - (gfloat) oy };
    Vector2 d = { g->v3.x - (gfloat) ox, g->v3.y - (gfloat) oy };

    ImageDrawTriangleGradient (dst, a, b, d, g->c1, g->c2, g->c3);
}

/* Integer bounding box of a float rectangle, widened by @pad pixels. */
static void
grl_rect_bounds (Rectangle  rec,
                 gfloat     pad,
                 gint      *x0,
                 gint      *y0,
                 gint      *x1,
                 gint      *y1)
{
    *x0 = (gint) floorf (rec.x - pad);
    *y0 = (gint) floorf (rec.y - pad);
    *x1 = (gint) ceilf (rec.x + rec.width + pad);
    *y1 = (gint) ceilf (rec.y + rec.height + pad);
}


/**
 * grl_image_draw_pixel:
 * @self: A #GrlImage.
 * @x: X position.
 * @y: Y position.
 * @color: Pixel color.
 *
 * Draws a pixel on the image.
 */
void
grl_image_draw_pixel (GrlImage       *self,
                      gint            x,
                      gint            y,
                      const GrlColor *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlDrawCtx ctx;

        grl_image_draw_ctx_init (self, &ctx);
        grl_image_plot (&ctx, x, y, GRL_TO_RAYLIB_COLOR (color), 255);
        return;
    }
    ImageDrawPixel (&self->handle, x, y, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_line:
 * @self: A #GrlImage.
 * @start_x: Start X position.
 * @start_y: Start Y position.
 * @end_x: End X position.
 * @end_y: End Y position.
 * @color: Line color.
 *
 * Draws a line on the image.
 */
void
grl_image_draw_line (GrlImage       *self,
                     gint            start_x,
                     gint            start_y,
                     gint            end_x,
                     gint            end_y,
                     const GrlColor *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterLine l = { start_x, start_y, end_x, end_y };
        Color c = GRL_TO_RAYLIB_COLOR (color);

        grl_image_blend_raster (self, MIN (start_x, end_x), MIN (start_y, end_y),
                                MAX (start_x, end_x), MAX (start_y, end_y),
                                &c, grl_raster_line, NULL, &l);
        return;
    }
    ImageDrawLine (&self->handle, start_x, start_y, end_x, end_y,
                   GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_circle:
 * @self: A #GrlImage.
 * @center_x: Center X position.
 * @center_y: Center Y position.
 * @radius: Circle radius.
 * @color: Circle color.
 *
 * Draws a filled circle on the image.
 */
void
grl_image_draw_circle (GrlImage       *self,
                       gint            center_x,
                       gint            center_y,
                       gint            radius,
                       const GrlColor *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterCircle ci = { center_x, center_y, radius };
        Color c = GRL_TO_RAYLIB_COLOR (color);

        if (radius < 0)
            return;
        grl_image_blend_raster (self, center_x - radius, center_y - radius,
                                center_x + radius, center_y + radius,
                                &c, grl_raster_circle, NULL, &ci);
        return;
    }
    ImageDrawCircle (&self->handle, center_x, center_y, radius,
                     GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_rectangle:
 * @self: A #GrlImage.
 * @rect: Rectangle to draw.
 * @color: Rectangle color.
 *
 * Draws a filled rectangle on the image.
 */
void
grl_image_draw_rectangle (GrlImage           *self,
                          const GrlRectangle *rect,
                          const GrlColor     *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (rect != NULL);
    g_return_if_fail (color != NULL);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterRect r;
        Color c = GRL_TO_RAYLIB_COLOR (color);
        gint x0, y0, x1, y1;

        memset (&r, 0, sizeof (r));
        r.rec = GRL_TO_RAYLIB_RECTANGLE (rect);
        grl_rect_bounds (r.rec, 1.0f, &x0, &y0, &x1, &y1);
        grl_image_blend_raster (self, x0, y0, x1, y1, &c, grl_raster_rect, NULL, &r);
        return;
    }
    ImageDrawRectangleRec (&self->handle,
                           GRL_TO_RAYLIB_RECTANGLE (rect),
                           GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_rectangle_lines:
 * @self: A #GrlImage.
 * @rect: Rectangle to draw.
 * @thickness: Line thickness.
 * @color: Line color.
 *
 * Draws a rectangle outline on the image.
 */
void
grl_image_draw_rectangle_lines (GrlImage           *self,
                                const GrlRectangle *rect,
                                gint                thickness,
                                const GrlColor     *color)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (rect != NULL);
    g_return_if_fail (color != NULL);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterRect r;
        Color c = GRL_TO_RAYLIB_COLOR (color);
        gint x0, y0, x1, y1;

        if (thickness <= 0)
            return;
        memset (&r, 0, sizeof (r));
        r.rec = GRL_TO_RAYLIB_RECTANGLE (rect);
        r.thick = thickness;
        grl_rect_bounds (r.rec, 1.0f, &x0, &y0, &x1, &y1);
        grl_image_blend_raster (self, x0, y0, x1, y1, &c, grl_raster_rect, NULL, &r);
        return;
    }
    /* raylib 6.2 moved the (rec, thick) form to ImageDrawRectangleLinesEx() */
    ImageDrawRectangleLinesEx (&self->handle,
                               GRL_TO_RAYLIB_RECTANGLE (rect),
                               thickness,
                               GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_image:
 * @self: A #GrlImage.
 * @src: Source image.
 * @src_rect: (nullable): Source region, or %NULL for the full source image.
 * @dst_rect: Destination region.
 * @tint: (nullable): Tint color multiplied into the source, or %NULL for white
 *   (no tint).
 *
 * Draws another image onto this image.
 *
 * Passing %NULL for @tint is equivalent to passing opaque white: the source is
 * drawn unmodified.
 */
void
grl_image_draw_image (GrlImage           *self,
                      GrlImage           *src,
                      const GrlRectangle *src_rect,
                      const GrlRectangle *dst_rect,
                      const GrlColor     *tint)
{
    Rectangle src_rec, dst_rec;
    Color     raylib_tint;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));
    g_return_if_fail (dst_rect != NULL);

    if (src_rect != NULL)
    {
        src_rec = GRL_TO_RAYLIB_RECTANGLE (src_rect);
    }
    else
    {
        src_rec = (Rectangle){
            0, 0,
            (float)src->handle.width,
            (float)src->handle.height
        };
    }

    dst_rec = GRL_TO_RAYLIB_RECTANGLE (dst_rect);

    if (tint != NULL)
        raylib_tint = GRL_TO_RAYLIB_COLOR (tint);
    else
        raylib_tint = (Color){ 255, 255, 255, 255 };

    /* raylib 6.2 renamed ImageDraw() to ImageDrawImagePro(); no rotation */
    ImageDrawImagePro (&self->handle, src->handle, src_rec, dst_rec,
                       (Vector2){ 0.0f, 0.0f }, 0.0f, raylib_tint);
}

/*
 * raylib 6.2 image-to-image blits and primitives
 *
 * raylib 6.2 aligned its Image* drawing API with the screen drawing API
 * (ImageDrawImage/Rec/Ex/Pro mirror DrawTexture/Rec/Ex/Pro). These are
 * thin wrappers: they use raylib's own drawing, so the source is alpha
 * blended over the destination by raylib, and #GrlImageBlendMode, the clip
 * rectangle and the anti-alias flag of @self do not apply.
 */

/**
 * grl_image_draw_image_at:
 * @self: A #GrlImage.
 * @src: Source image.
 * @x: Destination X of the source's top-left corner.
 * @y: Destination Y of the source's top-left corner.
 * @tint: (nullable): Tint color, or %NULL for none.
 *
 * Draws all of @src onto @self at (@x, @y), unscaled (raylib 6.2
 * ImageDrawImage(), the image counterpart of DrawTexture()).
 */
void
grl_image_draw_image_at (GrlImage       *self,
                         GrlImage       *src,
                         gint            x,
                         gint            y,
                         const GrlColor *tint)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));

    ImageDrawImage (&self->handle, src->handle, x, y, GRL_IMAGE_TINT (tint));
}

/**
 * grl_image_draw_image_rec:
 * @self: A #GrlImage.
 * @src: Source image.
 * @src_rect: Region of @src to draw.
 * @position: Destination of the region's top-left corner.
 * @tint: (nullable): Tint color, or %NULL for none.
 *
 * Draws the @src_rect part of @src onto @self at @position, unscaled
 * (raylib 6.2 ImageDrawImageRec(), like DrawTextureRec()). Useful for
 * blitting one cell of a sprite sheet or atlas.
 */
void
grl_image_draw_image_rec (GrlImage           *self,
                          GrlImage           *src,
                          const GrlRectangle *src_rect,
                          const GrlVector2   *position,
                          const GrlColor     *tint)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));
    g_return_if_fail (src_rect != NULL);
    g_return_if_fail (position != NULL);

    ImageDrawImageRec (&self->handle, src->handle,
                       GRL_TO_RAYLIB_RECTANGLE (src_rect),
                       GRL_TO_RAYLIB_VECTOR2 (position),
                       GRL_IMAGE_TINT (tint));
}

/**
 * grl_image_draw_image_ex:
 * @self: A #GrlImage.
 * @src: Source image.
 * @position: Destination of the source's top-left corner.
 * @rotation: Rotation in degrees, clockwise, around @position.
 * @scale: Uniform scale factor.
 * @tint: (nullable): Tint color, or %NULL for none.
 *
 * Draws @src onto @self rotated and scaled (raylib 6.2 ImageDrawImageEx(),
 * like DrawTextureEx()).
 */
void
grl_image_draw_image_ex (GrlImage         *self,
                         GrlImage         *src,
                         const GrlVector2 *position,
                         gfloat            rotation,
                         gfloat            scale,
                         const GrlColor   *tint)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));
    g_return_if_fail (position != NULL);

    ImageDrawImageEx (&self->handle, src->handle,
                      GRL_TO_RAYLIB_VECTOR2 (position),
                      rotation, scale, GRL_IMAGE_TINT (tint));
}

/* draw_image_pro_raw:
 * The body of grl_image_draw_image_pro() on raylib images: an origin alone
 * shifts the destination; a rotation cuts and scales the region, then
 * draws it with ImageDrawImageEx() around its top-left corner, placed so
 * that @org lands on (dst_rec.x, dst_rec.y). raylib 6.2's
 * ImageDrawImagePro() ignores origin and rotation. */
static void
draw_image_pro_raw (Image     *dst,
                    Image      src,
                    Rectangle  src_rec,
                    Rectangle  dst_rec,
                    Vector2    org,
                    gfloat     rotation,
                    Color      tint)
{
    Vector2 pos;
    Image   region;
    gfloat  c;
    gfloat  sn;

    /* No rotation: the origin only moves the destination rectangle. */
    if (rotation == 0.0f)
    {
        dst_rec.x -= org.x;
        dst_rec.y -= org.y;
        ImageDrawImagePro (dst, src, src_rec, dst_rec,
                           (Vector2){ 0.0f, 0.0f }, 0.0f, tint);
        return;
    }

    if (src.data == NULL || src_rec.width < 1.0f || src_rec.height < 1.0f ||
        dst_rec.width < 1.0f || dst_rec.height < 1.0f)
        return;

    /* Rotation: cut and scale the region first, ... */
    region = ImageFromImage (src, src_rec);
    if (region.data == NULL)
        return;
    if (region.width != (int)dst_rec.width || region.height != (int)dst_rec.height)
        ImageResize (&region, (int)dst_rec.width, (int)dst_rec.height);

    /* ... then rotate it around its top-left corner, placed at
     * P - R(origin) so the origin lands on P = (dst.x, dst.y). The
     * rotation matches ImageDrawImageEx() (clockwise in y-down image
     * space). */
    c = cosf (rotation * DEG2RAD);
    sn = sinf (rotation * DEG2RAD);
    pos.x = dst_rec.x - (org.x * c - org.y * sn);
    pos.y = dst_rec.y - (org.x * sn + org.y * c);

    ImageDrawImageEx (dst, region, pos, rotation, 1.0f, tint);
    UnloadImage (region);
}

/**
 * grl_image_draw_image_pro:
 * @self: A #GrlImage.
 * @src: Source image.
 * @src_rect: (nullable): Region of @src, or %NULL for all of it.
 * @dst_rect: Destination region (the source region is scaled to it). Its
 *   x and y are where @origin lands, as with grl_draw_texture_pro().
 * @origin: (nullable): Rotation origin relative to the scaled region's
 *   top-left corner, or %NULL for (0, 0).
 * @rotation: Rotation in degrees, clockwise, around @origin.
 * @tint: (nullable): Tint color, or %NULL for none.
 *
 * Draws a region of @src scaled into @dst_rect and rotated around @origin,
 * the image counterpart of grl_draw_texture_pro(). grl_image_draw_image()
 * is this call with no origin and no rotation.
 *
 * raylib 6.2's ImageDrawImagePro() takes an origin and a rotation but
 * ignores both, so graylib applies them itself: an origin alone shifts the
 * destination, and a rotation draws the scaled region with
 * ImageDrawImageEx() around its top-left corner, placed so that @origin
 * ends up at (@dst_rect.x, @dst_rect.y).
 */
void
grl_image_draw_image_pro (GrlImage           *self,
                          GrlImage           *src,
                          const GrlRectangle *src_rect,
                          const GrlRectangle *dst_rect,
                          const GrlVector2   *origin,
                          gfloat              rotation,
                          const GrlColor     *tint)
{
    Rectangle src_rec;
    Vector2   org;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));
    g_return_if_fail (dst_rect != NULL);

    if (src_rect != NULL)
        src_rec = GRL_TO_RAYLIB_RECTANGLE (src_rect);
    else
        src_rec = (Rectangle){ 0, 0, (float)src->handle.width, (float)src->handle.height };

    if (origin != NULL)
        org = GRL_TO_RAYLIB_VECTOR2 (origin);
    else
        org = (Vector2){ 0.0f, 0.0f };

    draw_image_pro_raw (&self->handle, src->handle, src_rec,
                        GRL_TO_RAYLIB_RECTANGLE (dst_rect), org, rotation,
                        GRL_IMAGE_TINT (tint));
}

/* rasterize_text:
 * Text drawn from @font's CPU glyph images at the font's base size, then
 * scaled to @font_size: ImageTextEx()'s glyph placement (1.5-line-height
 * line breaks, advanceX or the glyph width plus @spacing) without its two
 * window dependencies: MeasureTextEx() returns nothing for a font with no
 * GPU texture, and scaling compares against GetFontDefault(), which needs
 * a GL context. */
static Image
rasterize_text (const Font  *font,
                const gchar *text,
                gfloat       font_size,
                gfloat       spacing,
                Color        tint)
{
    Image  out;
    gint   len;
    gint   i;
    gint   x;
    gint   y;
    gint   width;
    gint   height;
    gint   line_step;
    gint   pass;

    memset (&out, 0, sizeof out);
    len = (gint)strlen (text);
    line_step = font->baseSize + font->baseSize / 2;
    width = 0;
    height = font->baseSize;

    /* pass 0 measures, pass 1 draws */
    for (pass = 0; pass < 2; pass++)
    {
        x = 0;
        y = 0;
        for (i = 0; i < len;)
        {
            gint bytes = 0;
            gint codepoint = GetCodepointNext (&text[i], &bytes);
            gint index = GetGlyphIndex (*font, codepoint);

            if (codepoint == '\n')
            {
                x = 0;
                y += line_step;
                if (pass == 0)
                    height = y + font->baseSize;
            }
            else
            {
                if (pass == 1 && codepoint != ' ' && codepoint != '\t' &&
                    font->glyphs[index].image.data != NULL)
                {
                    Rectangle src = { 0.0f, 0.0f,
                                      (float)font->glyphs[index].image.width,
                                      (float)font->glyphs[index].image.height };
                    Rectangle dst = { (float)(x + font->glyphs[index].offsetX),
                                      (float)(y + font->glyphs[index].offsetY),
                                      font->recs[index].width, font->recs[index].height };

                    ImageDrawImagePro (&out, font->glyphs[index].image, src, dst,
                                       (Vector2){ 0.0f, 0.0f }, 0.0f, tint);
                }
                if (pass == 0)
                {
                    gint right = x + font->glyphs[index].offsetX + (gint)font->recs[index].width;

                    width = MAX (width, right);
                }
                if (font->glyphs[index].advanceX == 0)
                    x += (gint)(font->recs[index].width + spacing);
                else
                    x += font->glyphs[index].advanceX + (gint)spacing;
                if (pass == 0)
                    width = MAX (width, x - (gint)spacing);
            }
            i += MAX (bytes, 1);
        }

        if (pass == 0)
        {
            if (width <= 0 || height <= 0)
                return out;
            out = GenImageColor (width, height, (Color){ 0, 0, 0, 0 });
            if (out.data == NULL)
                return out;
        }
    }

    /* scale from the base size to the requested size */
    if (font->baseSize > 0 && font_size != (gfloat)font->baseSize)
    {
        gfloat scale = font_size / (gfloat)font->baseSize;

        ImageResize (&out, MAX ((gint)(out.width * scale), 1), MAX ((gint)(out.height * scale), 1));
    }
    return out;
}

/**
 * grl_image_draw_text_pro:
 * @self: A #GrlImage.
 * @font: Font to draw with.
 * @text: UTF-8 text (newlines start new lines).
 * @position: Where @origin lands in @self.
 * @origin: (nullable): Rotation origin relative to the text's top-left
 *   corner, or %NULL for (0, 0).
 * @rotation: Rotation in degrees, clockwise, around @origin.
 * @font_size: Font size in pixels.
 * @spacing: Extra spacing between glyphs, in pixels.
 * @tint: Text color.
 *
 * Draws rotated text with @font into @self, the image counterpart of
 * grl_draw_text_pro(). raylib 6.2 declares ImageDrawTextPro() but ships it
 * as an empty stub, so graylib rasterizes the text itself (ImageTextEx()'s
 * layout: base-size glyphs scaled to @font_size, 1.5-line-height line
 * breaks) and places it like grl_image_draw_image_pro(). The glyphs come
 * from the font's CPU glyph images, so this works headless for fonts
 * loaded from files or memory; raylib's default font needs a window (use
 * grl_image_draw_text_bitmap() headless). Rotated text is resampled
 * nearest-neighbour.
 */
void
grl_image_draw_text_pro (GrlImage         *self,
                         GrlFont          *font,
                         const gchar      *text,
                         const GrlVector2 *position,
                         const GrlVector2 *origin,
                         gfloat            rotation,
                         gfloat            font_size,
                         gfloat            spacing,
                         const GrlColor   *tint)
{
    Font      *handle;
    Image      rendered;
    Vector2    org;
    Rectangle  rec;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_FONT (font));
    g_return_if_fail (text != NULL);
    g_return_if_fail (position != NULL);
    g_return_if_fail (tint != NULL);

    handle = (Font *)grl_font_get_handle (font);
    if (handle == NULL || handle->glyphs == NULL || text[0] == '\0' || font_size <= 0.0f)
        return;

    /* Rasterize on the CPU from the font's glyph images */
    rendered = rasterize_text (handle, text, font_size, spacing, GRL_TO_RAYLIB_COLOR (tint));
    if (rendered.data == NULL)
        return;

    if (origin != NULL)
        org = GRL_TO_RAYLIB_VECTOR2 (origin);
    else
        org = (Vector2){ 0.0f, 0.0f };

    rec = (Rectangle){ 0.0f, 0.0f, (float)rendered.width, (float)rendered.height };
    draw_image_pro_raw (&self->handle, rendered, rec,
                        (Rectangle){ position->x, position->y, rec.width, rec.height },
                        org, rotation, (Color){ 255, 255, 255, 255 });
    UnloadImage (rendered);
}

/**
 * grl_image_draw_line_strip:
 * @self: A #GrlImage.
 * @points: (array length=point_count): Points of the strip.
 * @point_count: Number of points (at least 2 to draw anything).
 * @color: Line color.
 *
 * Draws connected one-pixel lines through @points (raylib 6.2
 * ImageDrawLineStrip()). For thick or blended lines use
 * grl_image_draw_polyline().
 */
void
grl_image_draw_line_strip (GrlImage         *self,
                           const GrlVector2 *points,
                           gint              point_count,
                           const GrlColor   *color)
{
    g_autofree Vector2 *raw = NULL;
    gint                i;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (points != NULL || point_count == 0);
    g_return_if_fail (color != NULL);

    if (point_count < 2)
        return;

    raw = g_new (Vector2, point_count);
    for (i = 0; i < point_count; i++)
        raw[i] = GRL_TO_RAYLIB_VECTOR2 (&points[i]);

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterStrip st = { raw, point_count };
        Color c = GRL_TO_RAYLIB_COLOR (color);
        gfloat lo_x = raw[0].x, lo_y = raw[0].y, hi_x = raw[0].x, hi_y = raw[0].y;

        /* Shared joints are covered once in the mask, so blended once. */
        for (i = 1; i < point_count; i++)
        {
            lo_x = MIN (lo_x, raw[i].x); hi_x = MAX (hi_x, raw[i].x);
            lo_y = MIN (lo_y, raw[i].y); hi_y = MAX (hi_y, raw[i].y);
        }
        grl_image_blend_raster (self, (gint) floorf (lo_x) - 1, (gint) floorf (lo_y) - 1,
                                (gint) ceilf (hi_x) + 1, (gint) ceilf (hi_y) + 1,
                                &c, grl_raster_strip, NULL, &st);
        return;
    }
    ImageDrawLineStrip (&self->handle, raw, point_count, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_rectangle_pro:
 * @self: A #GrlImage.
 * @rect: Rectangle; its x and y are where @origin lands.
 * @origin: (nullable): Rotation origin relative to the rectangle's top-left
 *   corner, or %NULL for (0, 0).
 * @rotation: Rotation in degrees, clockwise, around @origin.
 * @color: Fill color.
 *
 * Draws a filled, rotated rectangle (raylib 6.2 ImageDrawRectanglePro(),
 * like DrawRectanglePro()). Pixels are filled when their centre is inside.
 */
void
grl_image_draw_rectangle_pro (GrlImage           *self,
                              const GrlRectangle *rect,
                              const GrlVector2   *origin,
                              gfloat              rotation,
                              const GrlColor     *color)
{
    Vector2 org;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (rect != NULL);
    g_return_if_fail (color != NULL);

    if (origin != NULL)
        org = GRL_TO_RAYLIB_VECTOR2 (origin);
    else
        org = (Vector2){ 0.0f, 0.0f };

    if (grl_image_blend_needed (self, GRL_TO_RAYLIB_COLOR (color)))
    {
        GrlRasterRect r;
        Color c = GRL_TO_RAYLIB_COLOR (color);
        gfloat reach;
        gfloat ox, oy;

        memset (&r, 0, sizeof (r));
        r.rec = GRL_TO_RAYLIB_RECTANGLE (rect);
        r.origin = org;
        r.rotation = rotation;
        r.pro = TRUE;
        /* Any rotation stays within the rectangle's reach of its pivot. */
        ox = r.rec.x + org.x;
        oy = r.rec.y + org.y;
        reach = fabsf (org.x) + fabsf (org.y) + r.rec.width + r.rec.height + 2.0f;
        grl_image_blend_raster (self, (gint) floorf (ox - reach), (gint) floorf (oy - reach),
                                (gint) ceilf (ox + reach), (gint) ceilf (oy + reach),
                                &c, grl_raster_rect, NULL, &r);
        return;
    }
    ImageDrawRectanglePro (&self->handle, GRL_TO_RAYLIB_RECTANGLE (rect), org,
                           rotation, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_rectangle_gradient_ex:
 * @self: A #GrlImage.
 * @rect: Rectangle to fill.
 * @top_left: Color of the top-left corner.
 * @bottom_left: Color of the bottom-left corner.
 * @top_right: Color of the top-right corner.
 * @bottom_right: Color of the bottom-right corner.
 *
 * Fills @rect with a bilinear gradient between four corner colors (raylib
 * 6.2 ImageDrawRectangleGradientEx()). The argument order matches
 * grl_draw_rectangle_gradient_ex().
 */
void
grl_image_draw_rectangle_gradient_ex (GrlImage           *self,
                                      const GrlRectangle *rect,
                                      const GrlColor     *top_left,
                                      const GrlColor     *bottom_left,
                                      const GrlColor     *top_right,
                                      const GrlColor     *bottom_right)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (rect != NULL);
    g_return_if_fail (top_left != NULL);
    g_return_if_fail (bottom_left != NULL);
    g_return_if_fail (top_right != NULL);
    g_return_if_fail (bottom_right != NULL);

    if (self->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
        && self->blend_mode != GRL_IMAGE_BLEND_REPLACE
        && !(self->blend_mode == GRL_IMAGE_BLEND_OVER
             && top_left->a == 255 && bottom_left->a == 255
             && top_right->a == 255 && bottom_right->a == 255))
    {
        GrlRasterRectGrad g;
        gint x0, y0, x1, y1;

        g.rec = GRL_TO_RAYLIB_RECTANGLE (rect);
        g.c1 = GRL_TO_RAYLIB_COLOR (top_left);
        g.c2 = GRL_TO_RAYLIB_COLOR (bottom_left);
        g.c3 = GRL_TO_RAYLIB_COLOR (bottom_right);
        g.c4 = GRL_TO_RAYLIB_COLOR (top_right);
        grl_rect_bounds (g.rec, 1.0f, &x0, &y0, &x1, &y1);
        grl_image_blend_raster (self, x0, y0, x1, y1, NULL,
                                grl_raster_rect_grad_mask, grl_raster_rect_grad, &g);
        return;
    }
    /* raylib's corners run counter-clockwise from the top left */
    ImageDrawRectangleGradientEx (&self->handle, GRL_TO_RAYLIB_RECTANGLE (rect),
                                  GRL_TO_RAYLIB_COLOR (top_left),
                                  GRL_TO_RAYLIB_COLOR (bottom_left),
                                  GRL_TO_RAYLIB_COLOR (bottom_right),
                                  GRL_TO_RAYLIB_COLOR (top_right));
}

/**
 * grl_image_draw_circle_gradient:
 * @self: A #GrlImage.
 * @center: Circle center.
 * @radius: Circle radius.
 * @inner: Color at the center.
 * @outer: Color at the edge.
 *
 * Fills a circle with a radial gradient from @inner to @outer (raylib 6.2
 * ImageDrawCircleGradient(), like DrawCircleGradient()). Unlike
 * grl_image_draw_gradient_radial() it ignores the blend mode and clip.
 */
void
grl_image_draw_circle_gradient (GrlImage         *self,
                                const GrlVector2 *center,
                                gfloat            radius,
                                const GrlColor   *inner,
                                const GrlColor   *outer)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (center != NULL);
    g_return_if_fail (inner != NULL);
    g_return_if_fail (outer != NULL);

    if (self->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
        && self->blend_mode != GRL_IMAGE_BLEND_REPLACE
        && !(self->blend_mode == GRL_IMAGE_BLEND_OVER
             && inner->a == 255 && outer->a == 255))
    {
        GrlRasterCircleGrad g;

        g.center = GRL_TO_RAYLIB_VECTOR2 (center);
        g.radius = radius;
        g.inner  = GRL_TO_RAYLIB_COLOR (inner);
        g.outer  = GRL_TO_RAYLIB_COLOR (outer);
        grl_image_blend_raster (self,
                                (gint) floorf (g.center.x - radius) - 1,
                                (gint) floorf (g.center.y - radius) - 1,
                                (gint) ceilf (g.center.x + radius) + 1,
                                (gint) ceilf (g.center.y + radius) + 1, NULL,
                                grl_raster_circle_grad_mask, grl_raster_circle_grad, &g);
        return;
    }
    ImageDrawCircleGradient (&self->handle, GRL_TO_RAYLIB_VECTOR2 (center), radius,
                             GRL_TO_RAYLIB_COLOR (inner), GRL_TO_RAYLIB_COLOR (outer));
}

/**
 * grl_image_draw_triangle_gradient:
 * @self: A #GrlImage.
 * @v1: First vertex.
 * @v2: Second vertex.
 * @v3: Third vertex.
 * @c1: Color at @v1.
 * @c2: Color at @v2.
 * @c3: Color at @v3.
 *
 * Fills a triangle with colors interpolated from its vertices (raylib 6.2
 * ImageDrawTriangleGradient(), formerly ImageDrawTriangleEx()). Vertices
 * should be in counter-clockwise order.
 */
void
grl_image_draw_triangle_gradient (GrlImage         *self,
                                  const GrlVector2 *v1,
                                  const GrlVector2 *v2,
                                  const GrlVector2 *v3,
                                  const GrlColor   *c1,
                                  const GrlColor   *c2,
                                  const GrlColor   *c3)
{
    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (v1 != NULL && v2 != NULL && v3 != NULL);
    g_return_if_fail (c1 != NULL && c2 != NULL && c3 != NULL);

    if (self->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
        && self->blend_mode != GRL_IMAGE_BLEND_REPLACE
        && !(self->blend_mode == GRL_IMAGE_BLEND_OVER
             && c1->a == 255 && c2->a == 255 && c3->a == 255))
    {
        GrlRasterTriGrad g;

        g.v1 = GRL_TO_RAYLIB_VECTOR2 (v1);
        g.v2 = GRL_TO_RAYLIB_VECTOR2 (v2);
        g.v3 = GRL_TO_RAYLIB_VECTOR2 (v3);
        g.c1 = GRL_TO_RAYLIB_COLOR (c1);
        g.c2 = GRL_TO_RAYLIB_COLOR (c2);
        g.c3 = GRL_TO_RAYLIB_COLOR (c3);
        grl_image_blend_raster (self,
                                (gint) floorf (MIN (g.v1.x, MIN (g.v2.x, g.v3.x))) - 1,
                                (gint) floorf (MIN (g.v1.y, MIN (g.v2.y, g.v3.y))) - 1,
                                (gint) ceilf (MAX (g.v1.x, MAX (g.v2.x, g.v3.x))) + 1,
                                (gint) ceilf (MAX (g.v1.y, MAX (g.v2.y, g.v3.y))) + 1, NULL,
                                grl_raster_tri_grad_mask, grl_raster_tri_grad, &g);
        return;
    }
    ImageDrawTriangleGradient (&self->handle,
                               GRL_TO_RAYLIB_VECTOR2 (v1),
                               GRL_TO_RAYLIB_VECTOR2 (v2),
                               GRL_TO_RAYLIB_VECTOR2 (v3),
                               GRL_TO_RAYLIB_COLOR (c1),
                               GRL_TO_RAYLIB_COLOR (c2),
                               GRL_TO_RAYLIB_COLOR (c3));
}

/*
 * Embedded bitmap font (headless-safe text)
 *
 * grl_image_draw_text() defers to raylib's default font when a GL context is
 * available, but raylib's LoadFontDefault() crashes headless (it lays out the
 * glyph atlas against a zero texture width). We reconstruct the same font on the
 * CPU from grl-image-font-data.h and rasterise glyphs ourselves, so text drawing
 * never needs a window. The atlas is built once, lazily, and lives for the
 * lifetime of the process (intentional one-time static allocation).
 */

typedef struct
{
    gint x;
    gint y;
    gint w;
    gint h;
} GrlGlyphRec;

static guint8      grl_font_atlas[GRL_DEFAULT_FONT_ATLAS_SIZE *
                                  GRL_DEFAULT_FONT_ATLAS_SIZE];
static GrlGlyphRec grl_font_recs[GRL_DEFAULT_FONT_GLYPH_COUNT];

static void
grl_image_font_build (void)
{
    const gint size = GRL_DEFAULT_FONT_ATLAS_SIZE;
    const gint divisor = GRL_DEFAULT_FONT_CHAR_DIVISOR;
    const gint char_h = GRL_DEFAULT_FONT_CHAR_HEIGHT;
    gint i, j, counter;
    gint current_line, current_pos_x, test_pos_x;

    /* Unpack the 1-bit glyph atlas to per-pixel coverage (0 or 255). */
    counter = 0;
    for (i = 0; i < size * size; i += 32)
    {
        for (j = 31; j >= 0; j--)
        {
            if ((grl_default_font_data[counter] & (1u << j)) != 0)
                grl_font_atlas[i + j] = 255;
            else
                grl_font_atlas[i + j] = 0;
        }
        counter++;
    }

    /* Lay out glyph rectangles against the known atlas width (128). raylib wraps
     * on defaultFont.texture.width which is 0 headless -- the bug we avoid. */
    current_line = 0;
    current_pos_x = divisor;
    test_pos_x = divisor;
    for (i = 0; i < GRL_DEFAULT_FONT_GLYPH_COUNT; i++)
    {
        gint w = grl_default_font_widths[i];

        grl_font_recs[i].x = current_pos_x;
        grl_font_recs[i].y = divisor + current_line * (char_h + divisor);
        grl_font_recs[i].w = w;
        grl_font_recs[i].h = char_h;

        test_pos_x += w + divisor;
        if (test_pos_x >= size)
        {
            current_line++;
            current_pos_x = 2 * divisor + w;
            test_pos_x = current_pos_x;
            grl_font_recs[i].x = divisor;
            grl_font_recs[i].y = divisor + current_line * (char_h + divisor);
        }
        else
        {
            current_pos_x = test_pos_x;
        }
    }
}

static void
grl_image_font_ensure (void)
{
    static gsize once = 0;

    if (g_once_init_enter (&once))
    {
        grl_image_font_build ();
        g_once_init_leave (&once, 1);
    }
}

/* Map a byte to a glyph index, or -1 for "draw nothing" (control char). */
static gint
grl_image_font_index (guchar ch)
{
    if (ch < GRL_DEFAULT_FONT_FIRST_CHAR)
        return -1;
    return (gint)ch - GRL_DEFAULT_FONT_FIRST_CHAR;
}

/* Rasterise @text through the supplied draw context (CPU bitmap font). */
static void
grl_image_blit_text (const GrlDrawCtx *ctx,
                     const gchar      *text,
                     gint              x,
                     gint              y,
                     gfloat            scale,
                     Color             color)
{
    const gint size = GRL_DEFAULT_FONT_ATLAS_SIZE;
    const gint char_h = GRL_DEFAULT_FONT_CHAR_HEIGHT;
    const guchar *p = (const guchar *)text;
    gint pen_x = x;
    gint pen_y = y;
    gint line_advance = (gint)(((gfloat)(char_h + GRL_DEFAULT_FONT_CHAR_DIVISOR)) * scale + 0.5f);

    if (line_advance < 1)
        line_advance = 1;

    for (; *p != '\0'; p++)
    {
        gint index;
        const GrlGlyphRec *rec;
        gint dst_w, dst_h, dx, dy;

        if (*p == '\n')
        {
            pen_x = x;
            pen_y += line_advance;
            continue;
        }

        index = grl_image_font_index (*p);
        if (index < 0 || index >= GRL_DEFAULT_FONT_GLYPH_COUNT)
            continue;

        rec = &grl_font_recs[index];
        dst_w = (gint)((gfloat)rec->w * scale + 0.5f);
        dst_h = (gint)((gfloat)char_h * scale + 0.5f);

        for (dy = 0; dy < dst_h; dy++)
        {
            gint src_y = rec->y + (gint)((gfloat)dy / scale);

            if (src_y < 0 || src_y >= size)
                continue;

            for (dx = 0; dx < dst_w; dx++)
            {
                gint src_x = rec->x + (gint)((gfloat)dx / scale);
                guint cov;

                if (src_x < 0 || src_x >= size)
                    continue;

                cov = grl_font_atlas[src_y * size + src_x];
                if (cov != 0)
                    grl_image_plot (ctx, pen_x + dx, pen_y + dy, color, cov);
            }
        }

        pen_x += (gint)(((gfloat)(rec->w + GRL_DEFAULT_FONT_CHAR_DIVISOR)) * scale + 0.5f);
    }
}

/**
 * grl_image_draw_text:
 * @self: A #GrlImage.
 * @text: Text to draw.
 * @x: X position.
 * @y: Y position.
 * @font_size: Font size.
 * @color: Text color.
 *
 * Draws text on the image using the default font.
 *
 * When a window/GL context is active this uses raylib's default font. When no
 * window has been created (a headless tool, an asset baker, a unit test) it
 * automatically falls back to graylib's embedded CPU bitmap font, which is what
 * grl_image_draw_text_bitmap() uses directly. This avoids the headless crash in
 * raylib's lazy default-font loader.
 *
 * The headless path honours the image's blend mode, clip rectangle and
 * anti-alias state; the windowed raylib path does not.
 */
void
grl_image_draw_text (GrlImage       *self,
                     const gchar    *text,
                     gint            x,
                     gint            y,
                     gint            font_size,
                     const GrlColor *color)
{
    unsigned char window_ready;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (text != NULL);
    g_return_if_fail (color != NULL);

    /* bool -> gboolean ABI guard (see graylib CLAUDE.md). */
    window_ready = IsWindowReady ();
    if (window_ready == 0)
    {
        grl_image_draw_text_bitmap (self, text, x, y, font_size, color);
        return;
    }

    ImageDrawText (&self->handle, text, x, y, font_size,
                   GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_text_bitmap:
 * @self: A #GrlImage.
 * @text: Text to draw.
 * @x: X position of the top-left of the text.
 * @y: Y position of the top-left of the text.
 * @font_size: Target glyph height in pixels (the base font is 10px tall).
 * @color: Text color.
 *
 * Draws text using graylib's embedded CPU bitmap font.
 *
 * Unlike grl_image_draw_text(), this never touches raylib's font system or a GL
 * context, so it is always safe in headless environments and produces identical
 * output whether or not a window exists. It honours the image's blend mode, clip
 * rectangle and anti-alias state. Newlines start a new line.
 */
void
grl_image_draw_text_bitmap (GrlImage       *self,
                            const gchar    *text,
                            gint            x,
                            gint            y,
                            gint            font_size,
                            const GrlColor *color)
{
    GrlDrawCtx ctx;
    gfloat     scale;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (text != NULL);
    g_return_if_fail (color != NULL);

    grl_image_font_ensure ();

    scale = (gfloat)font_size / (gfloat)GRL_DEFAULT_FONT_CHAR_HEIGHT;
    if (scale <= 0.0f)
        scale = 1.0f;

    grl_image_draw_ctx_init (self, &ctx);
    grl_image_blit_text (&ctx, text, x, y, scale, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_measure_text_bitmap:
 * @text: Text to measure.
 * @font_size: Target glyph height in pixels.
 *
 * Measures the pixel size of @text as it would be rendered by
 * grl_image_draw_text_bitmap(). The returned vector holds the width in @x and
 * the height in @y. Multi-line text (containing newlines) is measured across all
 * lines.
 *
 * Returns: (transfer full): A new #GrlVector2 with the text size in pixels.
 */
GrlVector2 *
grl_image_measure_text_bitmap (const gchar *text,
                               gint         font_size)
{
    const guchar *p;
    gfloat        scale;
    gfloat        line_w = 0.0f;
    gfloat        max_w = 0.0f;
    gint          lines = 1;

    g_return_val_if_fail (text != NULL, grl_vector2_new (0.0f, 0.0f));

    grl_image_font_ensure ();

    scale = (gfloat)font_size / (gfloat)GRL_DEFAULT_FONT_CHAR_HEIGHT;
    if (scale <= 0.0f)
        scale = 1.0f;

    for (p = (const guchar *)text; *p != '\0'; p++)
    {
        gint index;

        if (*p == '\n')
        {
            if (line_w > max_w)
                max_w = line_w;
            line_w = 0.0f;
            lines++;
            continue;
        }

        index = grl_image_font_index (*p);
        if (index < 0 || index >= GRL_DEFAULT_FONT_GLYPH_COUNT)
            continue;

        line_w += (gfloat)(grl_font_recs[index].w + GRL_DEFAULT_FONT_CHAR_DIVISOR) * scale;
    }

    if (line_w > max_w)
        max_w = line_w;

    return grl_vector2_new (max_w, (gfloat)lines * (gfloat)font_size);
}

/*
 * =============================================================================
 * Additional drawing primitives (blend / clip / AA aware)
 * =============================================================================
 */

/* Linear interpolation between two colors (straight, per-channel). */
static Color
grl_image_color_lerp (Color a,
                      Color b,
                      gfloat t)
{
    Color r;

    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    r.r = (guint8)((gfloat)a.r + ((gfloat)b.r - (gfloat)a.r) * t + 0.5f);
    r.g = (guint8)((gfloat)a.g + ((gfloat)b.g - (gfloat)a.g) * t + 0.5f);
    r.b = (guint8)((gfloat)a.b + ((gfloat)b.b - (gfloat)a.b) * t + 0.5f);
    r.a = (guint8)((gfloat)a.a + ((gfloat)b.a - (gfloat)a.a) * t + 0.5f);

    return r;
}

/* Round-capped thick segment via distance field; AA when enabled. */
static void
grl_image_thick_segment (const GrlDrawCtx *ctx,
                         gfloat            x0,
                         gfloat            y0,
                         gfloat            x1,
                         gfloat            y1,
                         gfloat            half,
                         Color             c)
{
    gfloat dx = x1 - x0;
    gfloat dy = y1 - y0;
    gfloat len2 = dx * dx + dy * dy;
    gint   ix0 = (gint)floorf (MIN (x0, x1) - half - 1.0f);
    gint   ix1 = (gint)ceilf (MAX (x0, x1) + half + 1.0f);
    gint   iy0 = (gint)floorf (MIN (y0, y1) - half - 1.0f);
    gint   iy1 = (gint)ceilf (MAX (y0, y1) + half + 1.0f);
    gint   px, py;
    gfloat width_atten = 1.0f;

    /* Sub-pixel widths: a stroke thinner than one pixel cannot be rasterized as
     * a 1px-wide hard line without snapping. Keep the SDF half-width at the 1px
     * floor but fade the peak coverage by the requested fraction, so a 0.5px
     * line is a faint, sub-pixel-positioned hairline instead of a snapped 1px
     * one. For thickness >= 1 (half >= 0.5) this is a no-op (width_atten == 1),
     * keeping existing output byte-identical. */
    if (half < 0.5f)
    {
        width_atten = (half <= 0.0f) ? 0.0f : (half / 0.5f);
        half = 0.5f;
    }

    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            gfloat fx = (gfloat)px + 0.5f;
            gfloat fy = (gfloat)py + 0.5f;
            gfloat cx, cy, dist;

            if (len2 <= 0.0001f)
            {
                cx = x0;
                cy = y0;
            }
            else
            {
                gfloat t = ((fx - x0) * dx + (fy - y0) * dy) / len2;

                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
                cx = x0 + t * dx;
                cy = y0 + t * dy;
            }

            dist = sqrtf ((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));

            if (ctx->antialias)
            {
                gfloat cov = half + 0.5f - dist;

                if (cov <= 0.0f)
                    continue;
                if (cov > 1.0f)
                    cov = 1.0f;
                cov *= width_atten;   /* fade sub-pixel-width hairlines */
                if (cov <= 0.0f)
                    continue;
                grl_image_plot (ctx, px, py, c, (guint)(cov * 255.0f + 0.5f));
            }
            else if (dist <= half)
            {
                grl_image_plot (ctx, px, py, c, 255);
            }
        }
    }
}

/* Annulus (ring) of the given radius and half-thickness; AA when enabled. */
static void
grl_image_ring (const GrlDrawCtx *ctx,
                gfloat            cx,
                gfloat            cy,
                gfloat            radius,
                gfloat            half,
                Color             c)
{
    gint ix0 = (gint)floorf (cx - radius - half - 1.0f);
    gint ix1 = (gint)ceilf (cx + radius + half + 1.0f);
    gint iy0 = (gint)floorf (cy - radius - half - 1.0f);
    gint iy1 = (gint)ceilf (cy + radius + half + 1.0f);
    gint px, py;

    if (half < 0.5f)
        half = 0.5f;

    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            gfloat fx = (gfloat)px + 0.5f;
            gfloat fy = (gfloat)py + 0.5f;
            gfloat dist = sqrtf ((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
            gfloat edge = fabsf (dist - radius);

            if (ctx->antialias)
            {
                gfloat cov = half + 0.5f - edge;

                if (cov <= 0.0f)
                    continue;
                if (cov > 1.0f)
                    cov = 1.0f;
                grl_image_plot (ctx, px, py, c, (guint)(cov * 255.0f + 0.5f));
            }
            else if (edge <= half)
            {
                grl_image_plot (ctx, px, py, c, 255);
            }
        }
    }
}

/* Even-odd point-in-polygon test. */
static gboolean
grl_image_point_in_poly (const gfloat *xs,
                         const gfloat *ys,
                         gint          n,
                         gfloat        px,
                         gfloat        py)
{
    gboolean inside = FALSE;
    gint     i, j;

    for (i = 0, j = n - 1; i < n; j = i++)
    {
        if (((ys[i] > py) != (ys[j] > py)) &&
            (px < (xs[j] - xs[i]) * (py - ys[i]) / (ys[j] - ys[i]) + xs[i]))
            inside = !inside;
    }

    return inside;
}

/* Filled convex/concave polygon by even-odd rule; 2x2 supersampled when AA. */
static void
grl_image_fill_poly (const GrlDrawCtx *ctx,
                     const gfloat     *xs,
                     const gfloat     *ys,
                     gint              n,
                     Color             c)
{
    gfloat minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    gint   ix0, ix1, iy0, iy1, px, py, i;

    for (i = 1; i < n; i++)
    {
        minx = MIN (minx, xs[i]);
        maxx = MAX (maxx, xs[i]);
        miny = MIN (miny, ys[i]);
        maxy = MAX (maxy, ys[i]);
    }

    ix0 = (gint)floorf (minx);
    ix1 = (gint)ceilf (maxx);
    iy0 = (gint)floorf (miny);
    iy1 = (gint)ceilf (maxy);

    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            if (ctx->antialias)
            {
                gint inside = 0, sx, sy;

                for (sy = 0; sy < 2; sy++)
                {
                    for (sx = 0; sx < 2; sx++)
                    {
                        gfloat fx = (gfloat)px + 0.25f + 0.5f * (gfloat)sx;
                        gfloat fy = (gfloat)py + 0.25f + 0.5f * (gfloat)sy;

                        if (grl_image_point_in_poly (xs, ys, n, fx, fy))
                            inside++;
                    }
                }

                if (inside > 0)
                    grl_image_plot (ctx, px, py, c, (guint)(inside * 255 / 4));
            }
            else if (grl_image_point_in_poly (xs, ys, n,
                                              (gfloat)px + 0.5f, (gfloat)py + 0.5f))
            {
                grl_image_plot (ctx, px, py, c, 255);
            }
        }
    }
}

/* Connected polyline of thick segments (internal helper). */
static void
grl_image_stroke_runs (const GrlDrawCtx *ctx,
                       const gfloat     *xs,
                       const gfloat     *ys,
                       gint              n,
                       gboolean          closed,
                       gfloat            half,
                       Color             c)
{
    gint i;

    for (i = 0; i + 1 < n; i++)
        grl_image_thick_segment (ctx, xs[i], ys[i], xs[i + 1], ys[i + 1], half, c);

    if (closed && n > 2)
        grl_image_thick_segment (ctx, xs[n - 1], ys[n - 1], xs[0], ys[0], half, c);
}

/**
 * grl_image_draw_line_ex:
 * @self: A #GrlImage.
 * @start: Start point.
 * @end: End point.
 * @thickness: Line thickness in pixels (minimum 1).
 * @color: Line color.
 *
 * Draws a line of the given thickness with round end caps. Honours the image's
 * blend mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_line_ex (GrlImage         *self,
                        const GrlVector2 *start,
                        const GrlVector2 *end,
                        gint              thickness,
                        const GrlColor   *color)
{
    GrlDrawCtx ctx;
    gfloat     x0, y0, x1, y1, half;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (start != NULL);
    g_return_if_fail (end != NULL);
    g_return_if_fail (color != NULL);

    if (thickness < 1)
        thickness = 1;

    grl_image_draw_ctx_init (self, &ctx);

    x0 = start->x; y0 = start->y;
    x1 = end->x;   y1 = end->y;
    half = (gfloat)thickness * 0.5f;
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        grl_image_mat_apply (&self->ctm, &x0, &y0);
        grl_image_mat_apply (&self->ctm, &x1, &y1);
        half *= grl_image_mat_scale (&self->ctm);
    }

    grl_image_thick_segment (&ctx, x0, y0, x1, y1, half,
                             GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_line_thin:
 * @self: A #GrlImage.
 * @start: Start point.
 * @end: End point.
 * @thickness: Line thickness in pixels; may be fractional (e.g. 0.5 for a
 *   sub-pixel hairline). Values <= 0 draw nothing.
 * @color: Line color.
 *
 * Like grl_image_draw_line_ex() but accepts a fractional @thickness with
 * sub-pixel endpoint positioning. Widths below one pixel are rendered as faded,
 * sub-pixel-positioned hairlines (the peak coverage is scaled by the requested
 * fraction) rather than snapping to a 1px line, so thin diagonals stay smooth
 * and shift continuously with fractional offsets.
 *
 * Sub-pixel hairlines require anti-aliasing; enable it with
 * grl_image_set_antialias() (the effect is only visible on coverage-based
 * rendering). Honours the image's blend mode, clip rectangle and anti-alias
 * state.
 */
void
grl_image_draw_line_thin (GrlImage         *self,
                          const GrlVector2 *start,
                          const GrlVector2 *end,
                          gfloat            thickness,
                          const GrlColor   *color)
{
    GrlDrawCtx ctx;
    gfloat     x0, y0, x1, y1, half;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (start != NULL);
    g_return_if_fail (end != NULL);
    g_return_if_fail (color != NULL);

    if (thickness <= 0.0f)
        return;

    grl_image_draw_ctx_init (self, &ctx);

    x0 = start->x; y0 = start->y;
    x1 = end->x;   y1 = end->y;
    half = thickness * 0.5f;
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        grl_image_mat_apply (&self->ctm, &x0, &y0);
        grl_image_mat_apply (&self->ctm, &x1, &y1);
        half *= grl_image_mat_scale (&self->ctm);
    }

    grl_image_thick_segment (&ctx, x0, y0, x1, y1, half,
                             GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_circle_lines:
 * @self: A #GrlImage.
 * @center_x: Center X position.
 * @center_y: Center Y position.
 * @radius: Circle radius.
 * @thickness: Outline thickness in pixels (minimum 1).
 * @color: Outline color.
 *
 * Draws a circle outline of the given thickness. Honours the image's blend
 * mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_circle_lines (GrlImage       *self,
                             gint            center_x,
                             gint            center_y,
                             gint            radius,
                             gint            thickness,
                             const GrlColor *color)
{
    GrlDrawCtx ctx;
    gfloat     cx, cy, r, half;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (thickness < 1)
        thickness = 1;

    grl_image_draw_ctx_init (self, &ctx);

    cx = (gfloat)center_x + 0.5f;
    cy = (gfloat)center_y + 0.5f;
    r = (gfloat)radius;
    half = (gfloat)thickness * 0.5f;
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        gfloat s = grl_image_mat_scale (&self->ctm);

        grl_image_mat_apply (&self->ctm, &cx, &cy);
        r *= s;
        half *= s;
    }

    grl_image_ring (&ctx, cx, cy, r, half, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_ellipse:
 * @self: A #GrlImage.
 * @center_x: Center X position.
 * @center_y: Center Y position.
 * @radius_x: Horizontal radius.
 * @radius_y: Vertical radius.
 * @color: Fill color.
 *
 * Draws a filled ellipse. Honours the image's blend mode, clip rectangle and
 * anti-alias state.
 */
void
grl_image_draw_ellipse (GrlImage       *self,
                        gint            center_x,
                        gint            center_y,
                        gint            radius_x,
                        gint            radius_y,
                        const GrlColor *color)
{
    GrlDrawCtx ctx;
    Color      c;
    gfloat     cx, cy, rx, ry;
    gint       ix0, ix1, iy0, iy1, px, py;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (radius_x <= 0 || radius_y <= 0)
        return;

    grl_image_draw_ctx_init (self, &ctx);
    c = GRL_TO_RAYLIB_COLOR (color);

    cx = (gfloat)center_x + 0.5f;
    cy = (gfloat)center_y + 0.5f;
    rx = (gfloat)radius_x;
    ry = (gfloat)radius_y;
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        gfloat s = grl_image_mat_scale (&self->ctm);

        grl_image_mat_apply (&self->ctm, &cx, &cy);
        rx *= s;
        ry *= s;
    }

    ix0 = (gint)floorf (cx - rx);
    ix1 = (gint)ceilf (cx + rx);
    iy0 = (gint)floorf (cy - ry);
    iy1 = (gint)ceilf (cy + ry);

    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            if (ctx.antialias)
            {
                gint inside = 0, sx, sy;

                for (sy = 0; sy < 2; sy++)
                {
                    for (sx = 0; sx < 2; sx++)
                    {
                        gfloat fx = (gfloat)px + 0.25f + 0.5f * (gfloat)sx;
                        gfloat fy = (gfloat)py + 0.25f + 0.5f * (gfloat)sy;
                        gfloat nx = (fx - cx) / rx;
                        gfloat ny = (fy - cy) / ry;

                        if (nx * nx + ny * ny <= 1.0f)
                            inside++;
                    }
                }

                if (inside > 0)
                    grl_image_plot (&ctx, px, py, c, (guint)(inside * 255 / 4));
            }
            else
            {
                gfloat fx = (gfloat)px + 0.5f;
                gfloat fy = (gfloat)py + 0.5f;
                gfloat nx = (fx - cx) / rx;
                gfloat ny = (fy - cy) / ry;

                if (nx * nx + ny * ny <= 1.0f)
                    grl_image_plot (&ctx, px, py, c, 255);
            }
        }
    }
}

/**
 * grl_image_draw_ellipse_lines:
 * @self: A #GrlImage.
 * @center_x: Center X position.
 * @center_y: Center Y position.
 * @radius_x: Horizontal radius.
 * @radius_y: Vertical radius.
 * @thickness: Outline thickness in pixels (minimum 1).
 * @color: Outline color.
 *
 * Draws an ellipse outline of the given thickness. Honours the image's blend
 * mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_ellipse_lines (GrlImage       *self,
                              gint            center_x,
                              gint            center_y,
                              gint            radius_x,
                              gint            radius_y,
                              gint            thickness,
                              const GrlColor *color)
{
    GrlDrawCtx ctx;
    Color      c;
    gfloat     cx, cy, rx, ry, half;
    gint       ix0, ix1, iy0, iy1, px, py;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    if (radius_x <= 0 || radius_y <= 0)
        return;
    if (thickness < 1)
        thickness = 1;

    grl_image_draw_ctx_init (self, &ctx);
    c = GRL_TO_RAYLIB_COLOR (color);
    half = (gfloat)thickness * 0.5f;

    cx = (gfloat)center_x + 0.5f;
    cy = (gfloat)center_y + 0.5f;
    rx = (gfloat)radius_x;
    ry = (gfloat)radius_y;
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        gfloat s = grl_image_mat_scale (&self->ctm);

        grl_image_mat_apply (&self->ctm, &cx, &cy);
        rx *= s;
        ry *= s;
        half *= s;
    }

    ix0 = (gint)floorf (cx - rx - half - 1.0f);
    ix1 = (gint)ceilf (cx + rx + half + 1.0f);
    iy0 = (gint)floorf (cy - ry - half - 1.0f);
    iy1 = (gint)ceilf (cy + ry + half + 1.0f);

    /* Approximate signed distance to the ellipse boundary; good enough for a
     * smooth, even-thickness outline at typical radii. */
    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            gfloat fx = (gfloat)px + 0.5f;
            gfloat fy = (gfloat)py + 0.5f;
            gfloat nx = (fx - cx) / rx;
            gfloat ny = (fy - cy) / ry;
            gfloat rr = sqrtf (nx * nx + ny * ny);
            gfloat grad, edge;

            if (rr <= 0.0001f)
                continue;

            /* Distance in pixels: (||p||/scale - 1) over the local gradient. */
            grad = sqrtf ((nx / rx) * (nx / rx) + (ny / ry) * (ny / ry));
            if (grad <= 0.0001f)
                continue;
            edge = fabsf (rr - 1.0f) / grad;

            if (ctx.antialias)
            {
                gfloat cov = half + 0.5f - edge;

                if (cov <= 0.0f)
                    continue;
                if (cov > 1.0f)
                    cov = 1.0f;
                grl_image_plot (&ctx, px, py, c, (guint)(cov * 255.0f + 0.5f));
            }
            else if (edge <= half)
            {
                grl_image_plot (&ctx, px, py, c, 255);
            }
        }
    }
}

/**
 * grl_image_draw_triangle:
 * @self: A #GrlImage.
 * @v1: First vertex.
 * @v2: Second vertex.
 * @v3: Third vertex.
 * @color: Fill color.
 *
 * Draws a filled triangle. Honours the image's blend mode, clip rectangle and
 * anti-alias state.
 */
void
grl_image_draw_triangle (GrlImage         *self,
                         const GrlVector2 *v1,
                         const GrlVector2 *v2,
                         const GrlVector2 *v3,
                         const GrlColor   *color)
{
    GrlDrawCtx ctx;
    gfloat     xs[3], ys[3];

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (v1 != NULL && v2 != NULL && v3 != NULL);
    g_return_if_fail (color != NULL);

    xs[0] = v1->x; ys[0] = v1->y;
    xs[1] = v2->x; ys[1] = v2->y;
    xs[2] = v3->x; ys[2] = v3->y;

    grl_image_draw_ctx_init (self, &ctx);
    if (!grl_image_mat_is_identity (&self->ctm))
        grl_image_mat_apply_array (&self->ctm, xs, ys, 3);
    grl_image_fill_poly (&ctx, xs, ys, 3, GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_triangle_lines:
 * @self: A #GrlImage.
 * @v1: First vertex.
 * @v2: Second vertex.
 * @v3: Third vertex.
 * @thickness: Outline thickness in pixels (minimum 1).
 * @color: Outline color.
 *
 * Draws a triangle outline of the given thickness. Honours the image's blend
 * mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_triangle_lines (GrlImage         *self,
                               const GrlVector2 *v1,
                               const GrlVector2 *v2,
                               const GrlVector2 *v3,
                               gint              thickness,
                               const GrlColor   *color)
{
    GrlDrawCtx ctx;
    gfloat     xs[3], ys[3];
    gfloat     half;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (v1 != NULL && v2 != NULL && v3 != NULL);
    g_return_if_fail (color != NULL);

    if (thickness < 1)
        thickness = 1;

    xs[0] = v1->x; ys[0] = v1->y;
    xs[1] = v2->x; ys[1] = v2->y;
    xs[2] = v3->x; ys[2] = v3->y;
    half = (gfloat)thickness * 0.5f;

    grl_image_draw_ctx_init (self, &ctx);
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        grl_image_mat_apply_array (&self->ctm, xs, ys, 3);
        half *= grl_image_mat_scale (&self->ctm);
    }
    grl_image_stroke_runs (&ctx, xs, ys, 3, TRUE, half,
                           GRL_TO_RAYLIB_COLOR (color));
}

/**
 * grl_image_draw_polygon:
 * @self: A #GrlImage.
 * @points: (array length=point_count): Polygon vertices.
 * @point_count: Number of vertices (minimum 3).
 * @color: Fill color.
 *
 * Draws a filled polygon (even-odd rule, supports concave shapes). Honours the
 * image's blend mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_polygon (GrlImage         *self,
                        const GrlVector2 *points,
                        gint              point_count,
                        const GrlColor   *color)
{
    GrlDrawCtx  ctx;
    gfloat     *xs, *ys;
    gint        i;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (points != NULL);
    g_return_if_fail (point_count >= 3);
    g_return_if_fail (color != NULL);

    xs = g_new (gfloat, point_count);
    ys = g_new (gfloat, point_count);
    for (i = 0; i < point_count; i++)
    {
        xs[i] = points[i].x;
        ys[i] = points[i].y;
    }

    grl_image_draw_ctx_init (self, &ctx);
    if (!grl_image_mat_is_identity (&self->ctm))
        grl_image_mat_apply_array (&self->ctm, xs, ys, point_count);
    grl_image_fill_poly (&ctx, xs, ys, point_count, GRL_TO_RAYLIB_COLOR (color));

    g_free (xs);
    g_free (ys);
}

/**
 * grl_image_draw_polyline:
 * @self: A #GrlImage.
 * @points: (array length=point_count): Vertices.
 * @point_count: Number of vertices (minimum 2).
 * @closed: %TRUE to connect the last point back to the first.
 * @thickness: Line thickness in pixels (minimum 1).
 * @color: Line color.
 *
 * Draws a connected sequence of thick line segments. Honours the image's blend
 * mode, clip rectangle and anti-alias state.
 */
void
grl_image_draw_polyline (GrlImage         *self,
                         const GrlVector2 *points,
                         gint              point_count,
                         gboolean          closed,
                         gint              thickness,
                         const GrlColor   *color)
{
    GrlDrawCtx  ctx;
    gfloat     *xs, *ys;
    gfloat      half;
    gint        i;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (points != NULL);
    g_return_if_fail (point_count >= 2);
    g_return_if_fail (color != NULL);

    if (thickness < 1)
        thickness = 1;

    xs = g_new (gfloat, point_count);
    ys = g_new (gfloat, point_count);
    for (i = 0; i < point_count; i++)
    {
        xs[i] = points[i].x;
        ys[i] = points[i].y;
    }
    half = (gfloat)thickness * 0.5f;

    grl_image_draw_ctx_init (self, &ctx);
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        grl_image_mat_apply_array (&self->ctm, xs, ys, point_count);
        half *= grl_image_mat_scale (&self->ctm);
    }
    grl_image_stroke_runs (&ctx, xs, ys, point_count, closed, half,
                           GRL_TO_RAYLIB_COLOR (color));

    g_free (xs);
    g_free (ys);
}

/**
 * grl_image_draw_bezier:
 * @self: A #GrlImage.
 * @p0: Start point.
 * @p1: First control point.
 * @p2: Second control point.
 * @p3: End point.
 * @thickness: Curve thickness in pixels (minimum 1).
 * @color: Curve color.
 *
 * Draws a cubic Bezier curve as a thick polyline. The number of segments is
 * chosen from the control-point span. Honours the image's blend mode, clip
 * rectangle and anti-alias state.
 */
void
grl_image_draw_bezier (GrlImage         *self,
                       const GrlVector2 *p0,
                       const GrlVector2 *p1,
                       const GrlVector2 *p2,
                       const GrlVector2 *p3,
                       gint              thickness,
                       const GrlColor   *color)
{
    GrlDrawCtx  ctx;
    gfloat     *xs, *ys;
    gfloat      span, half;
    gint        segments, i;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (p0 != NULL && p1 != NULL && p2 != NULL && p3 != NULL);
    g_return_if_fail (color != NULL);

    if (thickness < 1)
        thickness = 1;

    /* Rough chord length to pick a sensible tessellation. */
    span = fabsf (p1->x - p0->x) + fabsf (p1->y - p0->y) +
           fabsf (p2->x - p1->x) + fabsf (p2->y - p1->y) +
           fabsf (p3->x - p2->x) + fabsf (p3->y - p2->y);
    segments = (gint)(span / 4.0f);
    segments = CLAMP (segments, 8, 256);

    xs = g_new (gfloat, segments + 1);
    ys = g_new (gfloat, segments + 1);
    for (i = 0; i <= segments; i++)
    {
        gfloat t = (gfloat)i / (gfloat)segments;
        gfloat u = 1.0f - t;
        gfloat w0 = u * u * u;
        gfloat w1 = 3.0f * u * u * t;
        gfloat w2 = 3.0f * u * t * t;
        gfloat w3 = t * t * t;

        xs[i] = w0 * p0->x + w1 * p1->x + w2 * p2->x + w3 * p3->x;
        ys[i] = w0 * p0->y + w1 * p1->y + w2 * p2->y + w3 * p3->y;
    }

    half = (gfloat)thickness * 0.5f;

    grl_image_draw_ctx_init (self, &ctx);
    if (!grl_image_mat_is_identity (&self->ctm))
    {
        grl_image_mat_apply_array (&self->ctm, xs, ys, segments + 1);
        half *= grl_image_mat_scale (&self->ctm);
    }
    grl_image_stroke_runs (&ctx, xs, ys, segments + 1, FALSE, half,
                           GRL_TO_RAYLIB_COLOR (color));

    g_free (xs);
    g_free (ys);
}

/**
 * grl_image_draw_gradient_rect:
 * @self: A #GrlImage.
 * @rect: Region to fill.
 * @color_a: Start color (left for horizontal, top for vertical).
 * @color_b: End color (right for horizontal, bottom for vertical).
 * @axis: Interpolation axis.
 *
 * Fills a rectangular region of the image with a linear gradient. Unlike
 * grl_image_new_gradient_linear(), this draws onto the existing image. Honours
 * the image's blend mode and clip rectangle.
 */
void
grl_image_draw_gradient_rect (GrlImage           *self,
                              const GrlRectangle *rect,
                              const GrlColor     *color_a,
                              const GrlColor     *color_b,
                              GrlGradientAxis     axis)
{
    GrlDrawCtx ctx;
    Color      ca, cb;
    gint       x0, y0, x1, y1, px, py;
    gfloat     denom;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (rect != NULL);
    g_return_if_fail (color_a != NULL);
    g_return_if_fail (color_b != NULL);

    grl_image_draw_ctx_init (self, &ctx);
    ca = GRL_TO_RAYLIB_COLOR (color_a);
    cb = GRL_TO_RAYLIB_COLOR (color_b);

    x0 = (gint)rect->x;
    y0 = (gint)rect->y;
    x1 = x0 + (gint)rect->width;
    y1 = y0 + (gint)rect->height;

    if (axis == GRL_GRADIENT_AXIS_VERTICAL)
    {
        denom = (gfloat)(y1 - y0 - 1);
        if (denom < 1.0f)
            denom = 1.0f;
        for (py = y0; py < y1; py++)
        {
            Color c = grl_image_color_lerp (ca, cb, (gfloat)(py - y0) / denom);
            grl_image_span (&ctx, py, x0, x1, c);
        }
    }
    else
    {
        denom = (gfloat)(x1 - x0 - 1);
        if (denom < 1.0f)
            denom = 1.0f;
        for (px = x0; px < x1; px++)
        {
            Color c = grl_image_color_lerp (ca, cb, (gfloat)(px - x0) / denom);

            for (py = y0; py < y1; py++)
                grl_image_plot (&ctx, px, py, c, 255);
        }
    }
}

/**
 * grl_image_draw_gradient_radial:
 * @self: A #GrlImage.
 * @center_x: Center X position.
 * @center_y: Center Y position.
 * @radius: Outer radius.
 * @inner: Color at the center.
 * @outer: Color at the edge.
 *
 * Fills a disc with a radial gradient from @inner at the center to @outer at
 * @radius. Pixels beyond @radius are untouched. Ideal for glows and halos
 * (combine with %GRL_IMAGE_BLEND_ADD). Honours the image's blend mode, clip
 * rectangle and anti-alias state (soft outer edge).
 */
void
grl_image_draw_gradient_radial (GrlImage       *self,
                                gint            center_x,
                                gint            center_y,
                                gint            radius,
                                const GrlColor *inner,
                                const GrlColor *outer)
{
    GrlDrawCtx ctx;
    Color      ci, co;
    gfloat     cx, cy, r;
    gint       ix0, ix1, iy0, iy1, px, py;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (inner != NULL);
    g_return_if_fail (outer != NULL);

    if (radius <= 0)
        return;

    grl_image_draw_ctx_init (self, &ctx);
    ci = GRL_TO_RAYLIB_COLOR (inner);
    co = GRL_TO_RAYLIB_COLOR (outer);

    cx = (gfloat)center_x + 0.5f;
    cy = (gfloat)center_y + 0.5f;
    r = (gfloat)radius;

    ix0 = center_x - radius;
    ix1 = center_x + radius;
    iy0 = center_y - radius;
    iy1 = center_y + radius;

    for (py = iy0; py <= iy1; py++)
    {
        for (px = ix0; px <= ix1; px++)
        {
            gfloat fx = (gfloat)px + 0.5f;
            gfloat fy = (gfloat)py + 0.5f;
            gfloat dist = sqrtf ((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
            Color  c;

            if (dist > r)
                continue;

            c = grl_image_color_lerp (ci, co, dist / r);

            if (ctx.antialias && (r - dist) < 1.0f)
                grl_image_plot (&ctx, px, py, c, (guint)((r - dist) * 255.0f + 0.5f));
            else
                grl_image_plot (&ctx, px, py, c, 255);
        }
    }
}

/**
 * grl_image_flood_fill:
 * @self: A #GrlImage.
 * @x: Seed X position.
 * @y: Seed Y position.
 * @color: Replacement color.
 * @tolerance: Per-channel match tolerance (0-255) against the seed color.
 *
 * Performs a 4-connected scanline flood fill starting at (@x, @y), replacing
 * the contiguous region whose color matches the seed pixel within @tolerance.
 *
 * The fill overwrites matched pixels with @color (it does not blend), and is
 * constrained to the active clip rectangle. Requires the image to be readable
 * via pixel sampling; works on any pixel format.
 */
void
grl_image_flood_fill (GrlImage       *self,
                      gint            x,
                      gint            y,
                      const GrlColor *color,
                      gint            tolerance)
{
    GrlDrawCtx ctx;
    GArray    *stack;
    Color      fill, seed;
    gint64     packed;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (color != NULL);

    grl_image_draw_ctx_init (self, &ctx);

    if (x < ctx.cx0 || x >= ctx.cx1 || y < ctx.cy0 || y >= ctx.cy1)
        return;

    fill = GRL_TO_RAYLIB_COLOR (color);
    seed = GetImageColor (self->handle, x, y);

    /* Nothing to do if the seed already matches the fill (also avoids loops). */
    if (abs ((gint)seed.r - (gint)fill.r) <= tolerance &&
        abs ((gint)seed.g - (gint)fill.g) <= tolerance &&
        abs ((gint)seed.b - (gint)fill.b) <= tolerance &&
        abs ((gint)seed.a - (gint)fill.a) <= tolerance)
        return;

    stack = g_array_new (FALSE, FALSE, sizeof (gint64));
    packed = ((gint64)x << 32) | (guint32)y;
    g_array_append_val (stack, packed);

    while (stack->len > 0)
    {
        gint64 v = g_array_index (stack, gint64, stack->len - 1);
        gint   cx = (gint)(v >> 32);
        gint   cy = (gint)(v & 0xffffffff);
        gint   lx = cx;
        gint   rx = cx;
        gint   px;
        gint   row;

        g_array_set_size (stack, stack->len - 1);

        /* Extend the span left and right while it matches the seed. */
        while (lx - 1 >= ctx.cx0)
        {
            Color s = GetImageColor (self->handle, lx - 1, cy);

            if (abs ((gint)s.r - (gint)seed.r) > tolerance ||
                abs ((gint)s.g - (gint)seed.g) > tolerance ||
                abs ((gint)s.b - (gint)seed.b) > tolerance ||
                abs ((gint)s.a - (gint)seed.a) > tolerance)
                break;
            lx--;
        }
        while (rx + 1 < ctx.cx1)
        {
            Color s = GetImageColor (self->handle, rx + 1, cy);

            if (abs ((gint)s.r - (gint)seed.r) > tolerance ||
                abs ((gint)s.g - (gint)seed.g) > tolerance ||
                abs ((gint)s.b - (gint)seed.b) > tolerance ||
                abs ((gint)s.a - (gint)seed.a) > tolerance)
                break;
            rx++;
        }

        for (px = lx; px <= rx; px++)
            ImageDrawPixel (&self->handle, px, cy, fill);

        /* Seed the rows above and below. */
        for (row = cy - 1; row <= cy + 1; row += 2)
        {
            if (row < ctx.cy0 || row >= ctx.cy1)
                continue;

            px = lx;
            while (px <= rx)
            {
                Color s = GetImageColor (self->handle, px, row);
                gboolean match =
                    (abs ((gint)s.r - (gint)seed.r) <= tolerance &&
                     abs ((gint)s.g - (gint)seed.g) <= tolerance &&
                     abs ((gint)s.b - (gint)seed.b) <= tolerance &&
                     abs ((gint)s.a - (gint)seed.a) <= tolerance);

                if (match)
                {
                    gint64 np = ((gint64)px << 32) | (guint32)row;

                    g_array_append_val (stack, np);
                    /* Skip the rest of this matching run; it will be filled
                     * when the seed we just pushed is processed. */
                    while (px <= rx)
                    {
                        Color s2 = GetImageColor (self->handle, px, row);

                        if (abs ((gint)s2.r - (gint)seed.r) > tolerance ||
                            abs ((gint)s2.g - (gint)seed.g) > tolerance ||
                            abs ((gint)s2.b - (gint)seed.b) > tolerance ||
                            abs ((gint)s2.a - (gint)seed.a) > tolerance)
                            break;
                        px++;
                    }
                }
                else
                {
                    px++;
                }
            }
        }
    }

    g_array_free (stack, TRUE);
}

/*
 * Public API - Drawing state
 */

/**
 * grl_image_set_blend_mode:
 * @self: A #GrlImage.
 * @mode: The blend mode to use for subsequent drawing.
 *
 * Sets the blend mode applied by every grl_image_draw_* primitive.  This
 * includes the plain primitives that raylib rasterises (pixel, line, line
 * strip, circle, rectangle, rectangle lines, rotated rectangle and the
 * rectangle, circle and triangle gradients): since 0.13.2 a translucent
 * colour under %GRL_IMAGE_BLEND_OVER, or any colour under the other blend
 * modes, blends each covered pixel once, and honours the clip rect and the
 * blend colour space, as the other primitives always have.  Those
 * primitives still ignore the transform matrix.  (Before 0.13.2 they
 * stored the colour, alpha and all, under every mode.)  Images and image
 * sprites drawn with grl_image_draw_image() always blend over with their
 * tint, whatever the mode.
 *
 * The default, %GRL_IMAGE_BLEND_REPLACE, overwrites destination pixels and is
 * byte-identical to drawing with no blend mode set. Other modes blend the
 * source against the existing pixels (for example %GRL_IMAGE_BLEND_ADD gives
 * additive glow with per-channel saturation).
 *
 * Blend modes other than %GRL_IMAGE_BLEND_REPLACE require the image to be in
 * %GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 format; on any other format drawing
 * silently falls back to %GRL_IMAGE_BLEND_REPLACE.
 */
void
grl_image_set_blend_mode (GrlImage          *self,
                          GrlImageBlendMode  mode)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    self->blend_mode = mode;
}

/**
 * grl_image_get_blend_mode:
 * @self: A #GrlImage.
 *
 * Gets the current blend mode.
 *
 * Returns: The current #GrlImageBlendMode.
 */
GrlImageBlendMode
grl_image_get_blend_mode (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), GRL_IMAGE_BLEND_REPLACE);

    return self->blend_mode;
}

/**
 * grl_image_set_blend_color_space:
 * @self: A #GrlImage.
 * @space: The #GrlImageColorSpace to composite in.
 *
 * Sets the colour space used for blended drawing onto @self.
 *
 * The default is %GRL_IMAGE_COLOR_SPACE_GAMMA, which blends directly on 8-bit
 * sRGB values and is byte-for-byte identical to the historical behaviour.
 * %GRL_IMAGE_COLOR_SPACE_LINEAR decodes pixels to linear light before blending
 * and re-encodes afterwards, so anti-aliased edges and
 * %GRL_IMAGE_BLEND_OVER / _ADD / _MULTIPLY / _SUBTRACT no longer darken or
 * shift hue at partial coverage.
 *
 * Linear blending requires an %GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 image; on
 * any other format the draw silently falls back to gamma blending. The colour
 * space never affects %GRL_IMAGE_BLEND_REPLACE, which always overwrites.
 */
void
grl_image_set_blend_color_space (GrlImage           *self,
                                 GrlImageColorSpace  space)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    self->blend_space = space;
}

/**
 * grl_image_get_blend_color_space:
 * @self: A #GrlImage.
 *
 * Gets the colour space used for blended drawing.
 *
 * Returns: The current #GrlImageColorSpace.
 */
GrlImageColorSpace
grl_image_get_blend_color_space (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), GRL_IMAGE_COLOR_SPACE_GAMMA);

    return self->blend_space;
}

/**
 * grl_image_push_matrix:
 * @self: A #GrlImage.
 *
 * Saves the current transform onto the matrix stack; restore it with
 * grl_image_pop_matrix(). The stack depth is capped at 256; pushing past the
 * cap is a no-op and emits a warning.
 */
void
grl_image_push_matrix (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    if (self->matrix_stack == NULL)
        self->matrix_stack = g_array_new (FALSE, FALSE, sizeof (GrlMatrix));

    if (self->matrix_stack->len >= 256)
    {
        g_warning ("grl_image_push_matrix: stack depth cap (256) reached");
        return;
    }

    g_array_append_val (self->matrix_stack, self->ctm);
}

/**
 * grl_image_pop_matrix:
 * @self: A #GrlImage.
 *
 * Restores the transform saved by the most recent grl_image_push_matrix().
 * Popping an empty stack is a no-op and emits a warning.
 */
void
grl_image_pop_matrix (GrlImage *self)
{
    guint n;

    g_return_if_fail (GRL_IS_IMAGE (self));

    if (self->matrix_stack == NULL || self->matrix_stack->len == 0)
    {
        g_warning ("grl_image_pop_matrix: matrix stack is empty");
        return;
    }

    n = self->matrix_stack->len - 1;
    self->ctm = g_array_index (self->matrix_stack, GrlMatrix, n);
    g_array_remove_index (self->matrix_stack, n);
}

/**
 * grl_image_reset_matrix:
 * @self: A #GrlImage.
 *
 * Resets the current transform to the identity. The stack is left untouched.
 */
void
grl_image_reset_matrix (GrlImage *self)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    grl_image_mat_set_identity (&self->ctm);
}

/**
 * grl_image_translate:
 * @self: A #GrlImage.
 * @x: Translation along X, in pixels.
 * @y: Translation along Y, in pixels.
 *
 * Post-multiplies the current transform by a translation, so subsequent drawing
 * is shifted by (@x, @y).
 */
void
grl_image_translate (GrlImage *self,
                     gfloat    x,
                     gfloat    y)
{
    g_autoptr(GrlMatrix) t = NULL;
    g_autoptr(GrlMatrix) r = NULL;

    g_return_if_fail (GRL_IS_IMAGE (self));

    t = grl_matrix_new_translate (x, y, 0.0f);
    r = grl_matrix_multiply (&self->ctm, t);
    self->ctm = *r;
}

/**
 * grl_image_scale:
 * @self: A #GrlImage.
 * @sx: Scale factor along X.
 * @sy: Scale factor along Y.
 *
 * Post-multiplies the current transform by a scale. Note that filled circles
 * and circle/ellipse outlines are center-and-radius primitives: their radius is
 * scaled by the mean factor, so a non-uniform scale keeps a circle circular
 * rather than turning it into an ellipse (use grl_image_draw_ellipse() or a
 * polygon for that).
 */
void
grl_image_scale (GrlImage *self,
                 gfloat    sx,
                 gfloat    sy)
{
    g_autoptr(GrlMatrix) s = NULL;
    g_autoptr(GrlMatrix) r = NULL;

    g_return_if_fail (GRL_IS_IMAGE (self));

    s = grl_matrix_new_scale (sx, sy, 1.0f);
    r = grl_matrix_multiply (&self->ctm, s);
    self->ctm = *r;
}

/**
 * grl_image_rotate_matrix:
 * @self: A #GrlImage.
 * @radians: Rotation angle in radians (clockwise in image space).
 *
 * Post-multiplies the current transform by a rotation about the origin. Named
 * to avoid colliding with grl_image_rotate(), which rotates pixel data in place.
 */
void
grl_image_rotate_matrix (GrlImage *self,
                         gfloat    radians)
{
    g_autoptr(GrlMatrix) rot = NULL;
    g_autoptr(GrlMatrix) r = NULL;

    g_return_if_fail (GRL_IS_IMAGE (self));

    rot = grl_matrix_new_rotate_xyz (0.0f, 0.0f, radians);
    r = grl_matrix_multiply (&self->ctm, rot);
    self->ctm = *r;
}

/**
 * grl_image_set_matrix:
 * @self: A #GrlImage.
 * @matrix: (nullable): The transform to install, or %NULL for the identity.
 *
 * Replaces the current transform. Only the 2D affine part of @matrix (the 2x2
 * linear block plus the translation column) is used.
 */
void
grl_image_set_matrix (GrlImage        *self,
                      const GrlMatrix *matrix)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    if (matrix == NULL)
        grl_image_mat_set_identity (&self->ctm);
    else
        self->ctm = *matrix;
}

/**
 * grl_image_get_matrix:
 * @self: A #GrlImage.
 *
 * Gets a copy of the current transform.
 *
 * Returns: (transfer full): A newly allocated #GrlMatrix.
 */
GrlMatrix *
grl_image_get_matrix (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);

    return grl_matrix_copy (&self->ctm);
}

/**
 * grl_image_set_clip_rect:
 * @self: A #GrlImage.
 * @clip: (nullable): Clip rectangle in image space, or %NULL to clear clipping.
 *
 * Constrains subsequent grl_image_draw_* primitives to the given rectangle.
 * Pixels outside the (half-open) clip box are left untouched. Passing %NULL
 * removes the clip and drawing may again affect the whole image.
 *
 * The clip is intersected with the image bounds; fractional coordinates are
 * truncated to integer pixels.
 */
void
grl_image_set_clip_rect (GrlImage           *self,
                         const GrlRectangle *clip)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    if (clip == NULL)
    {
        self->has_clip = FALSE;
        self->clip_x = 0;
        self->clip_y = 0;
        self->clip_w = 0;
        self->clip_h = 0;
        return;
    }

    self->has_clip = TRUE;
    self->clip_x = (gint)clip->x;
    self->clip_y = (gint)clip->y;
    self->clip_w = (gint)clip->width;
    self->clip_h = (gint)clip->height;
}

/**
 * grl_image_get_clip_rect:
 * @self: A #GrlImage.
 * @out_clip: (out caller-allocates): Filled with the active clip rectangle.
 *
 * Retrieves the current clip rectangle, if any.
 *
 * Returns: %TRUE and fills @out_clip if clipping is active, %FALSE otherwise.
 */
gboolean
grl_image_get_clip_rect (GrlImage     *self,
                         GrlRectangle *out_clip)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), FALSE);

    if (!self->has_clip)
        return FALSE;

    if (out_clip != NULL)
    {
        out_clip->x = (gfloat)self->clip_x;
        out_clip->y = (gfloat)self->clip_y;
        out_clip->width = (gfloat)self->clip_w;
        out_clip->height = (gfloat)self->clip_h;
    }

    return TRUE;
}

/**
 * grl_image_set_antialias:
 * @self: A #GrlImage.
 * @enabled: %TRUE to anti-alias the edges of new primitives.
 *
 * Enables or disables edge anti-aliasing for grl_image_draw_* primitives that
 * support it (circle/ellipse outlines, thick lines, polylines and beziers).
 *
 * Anti-aliasing blends partially-covered edge pixels and therefore requires an
 * %GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 image; it is ignored on other formats.
 * Edge pixels are blended even when the blend mode is %GRL_IMAGE_BLEND_REPLACE.
 */
void
grl_image_set_antialias (GrlImage *self,
                         gboolean  enabled)
{
    g_return_if_fail (GRL_IS_IMAGE (self));

    self->antialias = enabled;
}

/**
 * grl_image_get_antialias:
 * @self: A #GrlImage.
 *
 * Gets whether edge anti-aliasing is enabled.
 *
 * Returns: %TRUE if anti-aliasing is enabled.
 */
gboolean
grl_image_get_antialias (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), FALSE);

    return self->antialias;
}

/*
 * Public API - Pixel access
 */

/**
 * grl_image_get_pixel:
 * @self: A #GrlImage.
 * @x: X position.
 * @y: Y position.
 *
 * Gets the color of a pixel.
 *
 * Returns: (transfer full): A new #GrlColor with the pixel color.
 */
GrlColor *
grl_image_get_pixel (GrlImage *self,
                     gint      x,
                     gint      y)
{
    Color color;

    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);

    color = GetImageColor (self->handle, x, y);
    return grl_color_new (color.r, color.g, color.b, color.a);
}

/*
 * grl_image_get_pixels:
 * @self: a #GrlImage
 * @out_size: (out) (optional): receives the buffer size in bytes
 *
 * Returns a pointer to the image's raw RGBA8 pixel buffer for direct
 * read/write.  Converts the image to RGBA8 in place if needed.
 *
 * Returns: (transfer none) (nullable): the pixel buffer
 */
guint8 *
grl_image_get_pixels (GrlImage *self,
                      gsize    *out_size)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);

    if (self->handle.data == NULL)
    {
        if (out_size != NULL)
            *out_size = 0;
        return NULL;
    }

    if (self->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        ImageFormat (&self->handle, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);

    if (out_size != NULL)
        *out_size = (gsize) self->handle.width * (gsize) self->handle.height * 4;

    return (guint8 *) self->handle.data;
}

/*
 * Indexed PNG functions
 */

/*
 * grl_image_new_from_png_indexed:
 * @filename: (type filename): Path to indexed PNG file
 * @palette_out: (out) (optional) (transfer full): Return location for palette
 * @error: (nullable): Return location for error
 *
 * Loads an indexed PNG image.
 *
 * Returns: (transfer full) (nullable): A new #GrlImage, or %NULL on error
 */
GrlImage *
grl_image_new_from_png_indexed (const gchar    *filename,
                                GrlPngPalette **palette_out,
                                GError        **error)
{
    GrlImage      *self;
    Image          handle;
    char          *indexed_data;
    char          *rgba_data;
    rpng_palette   rpng_pal;
    int            width;
    int            height;
    int            i;

    g_return_val_if_fail (filename != NULL, NULL);
    g_return_val_if_fail (error == NULL || *error == NULL, NULL);

    if (!g_file_test (filename, G_FILE_TEST_EXISTS))
    {
        g_set_error (error,
                     G_FILE_ERROR,
                     G_FILE_ERROR_NOENT,
                     "PNG file not found: %s",
                     filename);
        return NULL;
    }

    /* Initialize palette structure */
    rpng_pal.color_count = 0;
    rpng_pal.colors = NULL;

    /* Load indexed data and palette */
    indexed_data = rpng_load_image_indexed (filename, &width, &height, &rpng_pal);

    if (indexed_data == NULL)
    {
        g_set_error (error,
                     G_FILE_ERROR,
                     G_FILE_ERROR_FAILED,
                     "Failed to load indexed PNG (not indexed or invalid): %s",
                     filename);
        return NULL;
    }

    /* Convert indexed data to RGBA for raylib Image */
    rgba_data = rpng_unindex_image_data (indexed_data, width, height, rpng_pal);

    if (rgba_data == NULL)
    {
        RPNG_FREE (indexed_data);
        if (rpng_pal.colors != NULL)
            RPNG_FREE (rpng_pal.colors);

        g_set_error (error,
                     G_FILE_ERROR,
                     G_FILE_ERROR_FAILED,
                     "Failed to convert indexed data to RGBA");
        return NULL;
    }

    /* Create raylib Image from RGBA data */
    handle.data = rgba_data;
    handle.width = width;
    handle.height = height;
    handle.mipmaps = 1;
    handle.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;

    /* Create output palette if requested */
    if (palette_out != NULL)
    {
        GrlPngPalette *palette;

        palette = grl_png_palette_new_empty (rpng_pal.color_count);

        for (i = 0; i < rpng_pal.color_count; i++)
        {
            GrlColor *color;

            color = grl_color_new (rpng_pal.colors[i].r,
                                   rpng_pal.colors[i].g,
                                   rpng_pal.colors[i].b,
                                   rpng_pal.colors[i].a);
            grl_png_palette_set_color (palette, i, color);
            grl_color_free (color);
        }

        *palette_out = palette;
    }

    /* Clean up rpng resources */
    RPNG_FREE (indexed_data);
    if (rpng_pal.colors != NULL)
        RPNG_FREE (rpng_pal.colors);

    /* Create GrlImage wrapper */
    self = g_object_new (GRL_TYPE_IMAGE, NULL);
    self->handle = handle;
    self->valid = TRUE;

    return self;
}

/*
 * grl_image_save_as_png_indexed:
 * @self: A #GrlImage
 * @filename: (type filename): Output filename
 * @palette: The color palette to use
 * @error: (nullable): Return location for error
 *
 * Saves an image as an indexed PNG.
 *
 * Returns: %TRUE on success
 */
gboolean
grl_image_save_as_png_indexed (GrlImage       *self,
                               const gchar    *filename,
                               GrlPngPalette  *palette,
                               GError        **error)
{
    rpng_palette   rpng_pal;
    char          *indexed_data;
    gint           width;
    gint           height;
    gint           pixel_count;
    guint8        *rgba_data;
    int            result;
    int            i;

    g_return_val_if_fail (GRL_IS_IMAGE (self), FALSE);
    g_return_val_if_fail (filename != NULL, FALSE);
    g_return_val_if_fail (palette != NULL, FALSE);
    g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

    if (!self->valid || self->handle.data == NULL)
    {
        g_set_error (error,
                     G_FILE_ERROR,
                     G_FILE_ERROR_FAILED,
                     "Invalid image");
        return FALSE;
    }

    width = self->handle.width;
    height = self->handle.height;
    pixel_count = width * height;

    /* Build rpng palette from GrlPngPalette */
    rpng_pal.color_count = palette->color_count;
    rpng_pal.colors = g_new (rpng_color, palette->color_count);

    for (i = 0; i < palette->color_count; i++)
    {
        if (palette->colors != NULL && i < palette->color_count)
        {
            rpng_pal.colors[i].r = palette->colors[i].r;
            rpng_pal.colors[i].g = palette->colors[i].g;
            rpng_pal.colors[i].b = palette->colors[i].b;
            rpng_pal.colors[i].a = palette->colors[i].a;
        }
    }

    /* Use the RGBA pixels directly.  (ExportImageToMemory writes *dataSize
       unconditionally, so it must not be called with a NULL size pointer --
       that was an outright crash; and it does not support ".raw" anyway, so
       it returns NULL and we fall through to the direct-data path below.)
       NOTE: the indexed writer path (rpng_save_image_indexed) has further
       issues and is not currently reliable; callers wanting colour reduction
       should quantize + write a normal PNG. */
    {
        int export_size = 0;
        rgba_data = (guint8 *)ExportImageToMemory (self->handle, ".raw",
                                                   &export_size);
    }
    if (rgba_data == NULL)
    {
        /* Fallback: Use image data directly if RGBA */
        if (self->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
            rgba_data = (guint8 *)self->handle.data;
        else
        {
            g_free (rpng_pal.colors);
            g_set_error (error,
                         G_FILE_ERROR,
                         G_FILE_ERROR_FAILED,
                         "Cannot convert image to RGBA for indexed export");
            return FALSE;
        }
    }

    /* Create indexed data by finding closest palette color for each pixel */
    indexed_data = g_new (char, pixel_count);

    for (i = 0; i < pixel_count; i++)
    {
        guint8 r;
        guint8 g;
        guint8 b;
        guint8 a;
        int    best_idx;
        int    best_dist;
        int    j;

        r = rgba_data[i * 4 + 0];
        g = rgba_data[i * 4 + 1];
        b = rgba_data[i * 4 + 2];
        a = rgba_data[i * 4 + 3];

        /* Find closest palette color (simple Euclidean distance) */
        best_idx = 0;
        best_dist = G_MAXINT;

        for (j = 0; j < rpng_pal.color_count; j++)
        {
            int dr;
            int dg;
            int db;
            int da;
            int dist;

            dr = (int)r - (int)rpng_pal.colors[j].r;
            dg = (int)g - (int)rpng_pal.colors[j].g;
            db = (int)b - (int)rpng_pal.colors[j].b;
            da = (int)a - (int)rpng_pal.colors[j].a;

            dist = dr * dr + dg * dg + db * db + da * da;

            if (dist < best_dist)
            {
                best_dist = dist;
                best_idx = j;
            }
        }

        indexed_data[i] = (char)best_idx;
    }

    /* Save as indexed PNG */
    result = rpng_save_image_indexed (filename, indexed_data,
                                      width, height, rpng_pal);

    g_free (indexed_data);
    g_free (rpng_pal.colors);

    if (result == 0)
    {
        g_set_error (error,
                     G_FILE_ERROR,
                     G_FILE_ERROR_FAILED,
                     "Failed to save indexed PNG: %s",
                     filename);
        return FALSE;
    }

    return TRUE;
}

/*
 * =============================================================================
 * Porter-Duff compositing
 * =============================================================================
 */

/*
 * Compute Porter-Duff coverage factors (Fa, Fb) from the operator and the
 * source / destination alpha values (already in [0,1]).
 *
 * Standard table (Porter-Duff 1984):
 *   CLEAR:    Fa=0,    Fb=0
 *   SRC:      Fa=1,    Fb=0
 *   DST:      Fa=0,    Fb=1
 *   SRC_OVER: Fa=1,    Fb=1-sa
 *   DST_OVER: Fa=1-da, Fb=1
 *   SRC_IN:   Fa=da,   Fb=0
 *   DST_IN:   Fa=0,    Fb=sa
 *   SRC_OUT:  Fa=1-da, Fb=0
 *   DST_OUT:  Fa=0,    Fb=1-sa
 *   SRC_ATOP: Fa=da,   Fb=1-sa
 *   DST_ATOP: Fa=1-da, Fb=sa
 *   XOR:      Fa=1-da, Fb=1-sa
 */
static void
grl_pd_factors (GrlPorterDuffOp op,
                gfloat          sa,
                gfloat          da,
                gfloat         *fa,
                gfloat         *fb)
{
    switch (op)
    {
    case GRL_PORTER_DUFF_CLEAR:
        *fa = 0.0f; *fb = 0.0f; break;
    case GRL_PORTER_DUFF_SRC:
        *fa = 1.0f; *fb = 0.0f; break;
    case GRL_PORTER_DUFF_DST:
        *fa = 0.0f; *fb = 1.0f; break;
    case GRL_PORTER_DUFF_SRC_OVER:
        *fa = 1.0f; *fb = 1.0f - sa; break;
    case GRL_PORTER_DUFF_DST_OVER:
        *fa = 1.0f - da; *fb = 1.0f; break;
    case GRL_PORTER_DUFF_SRC_IN:
        *fa = da; *fb = 0.0f; break;
    case GRL_PORTER_DUFF_DST_IN:
        *fa = 0.0f; *fb = sa; break;
    case GRL_PORTER_DUFF_SRC_OUT:
        *fa = 1.0f - da; *fb = 0.0f; break;
    case GRL_PORTER_DUFF_DST_OUT:
        *fa = 0.0f; *fb = 1.0f - sa; break;
    case GRL_PORTER_DUFF_SRC_ATOP:
        *fa = da; *fb = 1.0f - sa; break;
    case GRL_PORTER_DUFF_DST_ATOP:
        *fa = 1.0f - da; *fb = sa; break;
    case GRL_PORTER_DUFF_XOR:
        *fa = 1.0f - da; *fb = 1.0f - sa; break;
    default:
        *fa = 1.0f; *fb = 1.0f - sa; break; /* default: SRC_OVER */
    }
}

/**
 * grl_image_composite:
 * @self: The destination #GrlImage (must be R8G8B8A8)
 * @src: The source #GrlImage (must be R8G8B8A8)
 * @op: A #GrlPorterDuffOp compositing operator
 * @dst_x: X offset in @self where the top-left of @src is placed
 * @dst_y: Y offset in @self where the top-left of @src is placed
 *
 * Composites @src onto @self at pixel offset (@dst_x, @dst_y) using the
 * standard Porter-Duff coverage algebra on premultiplied alpha. Graylib stores
 * straight (un-premultiplied) alpha; the conversion is performed internally.
 *
 * Both @self and @src must be in #GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 format.
 * If either image is in a different format the function returns silently (no
 * crash, no modification).
 *
 * @self's clip rectangle (if set) is honoured: only pixels within the effective
 * clip box are written. Pixels of @self that lie outside the mapped area of @src
 * are left completely unchanged.
 *
 * If @self's blend colour space is #GRL_IMAGE_COLOR_SPACE_LINEAR, the RGB
 * compositing is performed in linear light using the sRGB lookup tables
 * (equivalent to what the blended draw-primitives do); alpha coverage values
 * are composited directly (they are never gamma-transformed). Otherwise
 * compositing is in gamma (8-bit sRGB) space.
 *
 * Note: #GRL_PORTER_DUFF_DST_OVER places @src *behind* @self and is the key
 * operator for drop-shadows — composite the blurred shadow image under the
 * original with DST_OVER. This is sometimes documented as DEST_OVER in other
 * APIs; the two names refer to the same operation.
 */
void
grl_image_composite (GrlImage        *self,
                     GrlImage        *src,
                     GrlPorterDuffOp  op,
                     gint             dst_x,
                     gint             dst_y)
{
    GrlDrawCtx ctx;
    gint       src_w, src_h;
    gint       x, y;
    gint       sx0, sy0, sx1, sy1;  /* src pixel region to composite */
    gint       dx0, dy0;            /* corresponding dst top-left */
    gboolean   use_linear;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (src));

    /* Both images must be RGBA8 */
    if (self->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return;
    if (src->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return;

    grl_image_draw_ctx_init (self, &ctx);

    src_w = src->handle.width;
    src_h = src->handle.height;

    /* Compute source rectangle: the region of src that maps into self. */
    sx0 = 0;
    sy0 = 0;
    sx1 = src_w;
    sy1 = src_h;

    /* Corresponding destination top-left for (sx0, sy0). */
    dx0 = dst_x;
    dy0 = dst_y;

    /* Clip: left/top of src may be off-canvas */
    if (dx0 < ctx.cx0)
    {
        sx0 += (ctx.cx0 - dx0);
        dx0  = ctx.cx0;
    }
    if (dy0 < ctx.cy0)
    {
        sy0 += (ctx.cy0 - dy0);
        dy0  = ctx.cy0;
    }

    /* Clip: right/bottom of src may be off-canvas */
    if (dst_x + sx1 > ctx.cx1)
        sx1 = ctx.cx1 - dst_x;
    if (dst_y + sy1 > ctx.cy1)
        sy1 = ctx.cy1 - dst_y;

    /* Nothing to do? */
    if (sx0 >= sx1 || sy0 >= sy1)
        return;

    use_linear = (self->blend_space == GRL_IMAGE_COLOR_SPACE_LINEAR);
    if (use_linear)
        grl_image_blend_luts_init ();

    for (y = sy0; y < sy1; y++)
    {
        gint dy = dy0 + (y - sy0);

        for (x = sx0; x < sx1; x++)
        {
            gint   dx = dx0 + (x - sx0);
            guint8 *dp = (guint8 *)self->handle.data +
                         ((gsize)dy * self->handle.width + dx) * 4;
            const guint8 *sp = (const guint8 *)src->handle.data +
                               ((gsize)y * src_w + x) * 4;

            gfloat sr, sg, sb, dr, dg, db;
            gfloat sa, da, fa, fb, oa;
            gfloat out_r, out_g, out_b;
            guint  out_a_byte;

            sa = (gfloat)sp[3] / 255.0f;
            da = (gfloat)dp[3] / 255.0f;

            grl_pd_factors (op, sa, da, &fa, &fb);

            oa = fa * sa + fb * da;

            if (use_linear)
            {
                /* Decode to linear */
                sr = grl_srgb_to_linear_lut[sp[0]];
                sg = grl_srgb_to_linear_lut[sp[1]];
                sb = grl_srgb_to_linear_lut[sp[2]];
                dr = grl_srgb_to_linear_lut[dp[0]];
                dg = grl_srgb_to_linear_lut[dp[1]];
                db = grl_srgb_to_linear_lut[dp[2]];

                /* Premultiplied compositing */
                out_r = fa * sr * sa + fb * dr * da;
                out_g = fa * sg * sa + fb * dg * da;
                out_b = fa * sb * sa + fb * db * da;

                if (oa > 1e-6f)
                {
                    out_r /= oa;
                    out_g /= oa;
                    out_b /= oa;
                }
                else
                {
                    out_r = out_g = out_b = 0.0f;
                }

                if (out_r > 1.0f) out_r = 1.0f;
                if (out_g > 1.0f) out_g = 1.0f;
                if (out_b > 1.0f) out_b = 1.0f;

                out_a_byte = (guint)(oa * 255.0f + 0.5f);
                if (out_a_byte > 255) out_a_byte = 255;

                dp[0] = grl_lin_to_srgb_byte (out_r);
                dp[1] = grl_lin_to_srgb_byte (out_g);
                dp[2] = grl_lin_to_srgb_byte (out_b);
                dp[3] = (guint8)out_a_byte;
            }
            else
            {
                /* Gamma (8-bit sRGB) space */
                sr = (gfloat)sp[0];
                sg = (gfloat)sp[1];
                sb = (gfloat)sp[2];
                dr = (gfloat)dp[0];
                dg = (gfloat)dp[1];
                db = (gfloat)dp[2];

                /* Premultiplied compositing in sRGB (approximate but fast) */
                out_r = fa * sr * sa + fb * dr * da;
                out_g = fa * sg * sa + fb * dg * da;
                out_b = fa * sb * sa + fb * db * da;

                if (oa > 1e-6f)
                {
                    out_r /= oa;
                    out_g /= oa;
                    out_b /= oa;
                }
                else
                {
                    out_r = out_g = out_b = 0.0f;
                }

                if (out_r > 255.0f) out_r = 255.0f;
                if (out_g > 255.0f) out_g = 255.0f;
                if (out_b > 255.0f) out_b = 255.0f;

                out_a_byte = (guint)(oa * 255.0f + 0.5f);
                if (out_a_byte > 255) out_a_byte = 255;

                dp[0] = (guint8)(out_r + 0.5f);
                dp[1] = (guint8)(out_g + 0.5f);
                dp[2] = (guint8)(out_b + 0.5f);
                dp[3] = (guint8)out_a_byte;
            }
        }
    }
}

/*
 * =============================================================================
 * First-class alpha mask
 * =============================================================================
 */

/**
 * grl_image_new_mask:
 * @width: Mask width in pixels (must be > 0)
 * @height: Mask height in pixels (must be > 0)
 *
 * Creates a new single-channel grayscale (1 byte/pixel,
 * #GRL_PIXELFORMAT_UNCOMPRESSED_GRAYSCALE) image initialised to zero (fully
 * transparent when used as a coverage mask).
 *
 * The mask can be drawn into with the normal grl_image_draw_* primitives. The
 * drawn luminance becomes coverage when the mask is later applied with
 * grl_image_apply_mask(): white (255) means keep the destination pixel at full
 * alpha; black (0) means cut it to alpha 0.
 *
 * Returns: (transfer full): A new #GrlImage mask, or %NULL on invalid arguments.
 */
GrlImage *
grl_image_new_mask (gint width,
                    gint height)
{
    Image handle;
    Color clear = { 0, 0, 0, 0 };

    g_return_val_if_fail (width > 0, NULL);
    g_return_val_if_fail (height > 0, NULL);

    /* Allocate through raylib (GenImageColor) so the buffer is owned by the
     * same allocator that grl_image_finalize()'s UnloadImage() frees with.
     * Convert to single-channel grayscale; an all-zero RGBA image maps to
     * luminance 0, i.e. a fully-transparent coverage mask. */
    handle = GenImageColor (width, height, clear);
    ImageFormat (&handle, PIXELFORMAT_UNCOMPRESSED_GRAYSCALE);

    return grl_image_new_from_handle (handle);
}

/**
 * grl_image_apply_mask:
 * @self: A #GrlImage (must be R8G8B8A8)
 * @mask: A grayscale mask image (typically created with grl_image_new_mask())
 * @offset_x: X offset: pixel (x, y) of @self samples mask at (x - @offset_x, y - @offset_y)
 * @offset_y: Y offset (see @offset_x)
 *
 * Multiplies the alpha channel of every pixel in @self by the corresponding
 * coverage value from @mask, sampled at (x - @offset_x, y - @offset_y):
 *
 * - Pixels that map to a valid mask location: new_alpha = old_alpha * mask_value / 255
 * - Pixels of @self that map **outside** the mask region: alpha is set to 0 (cut)
 *
 * The "cut outside" contract is the standard stencil behaviour — the mask
 * defines exactly which region of @self survives. This is consistent with
 * grl_image_alpha_mask() (raylib's ImageAlphaMask), which also zeros pixels
 * outside the mask bounds.
 *
 * @self must be #GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8; if not, returns
 * silently. The mask may be any grayscale format; GRAYSCALE (1 byte/pixel) is
 * the native format returned by grl_image_new_mask(). For RGBA masks the red
 * channel is used as coverage.
 *
 * @self's clip rectangle (if set) is honoured: only pixels within the clip box
 * are modified.
 */
void
grl_image_apply_mask (GrlImage *self,
                      GrlImage *mask,
                      gint      offset_x,
                      gint      offset_y)
{
    GrlDrawCtx ctx;
    gint       x, y;
    gint       mw, mh;
    gboolean   mask_is_gray;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (mask));

    if (self->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return;

    grl_image_draw_ctx_init (self, &ctx);

    mw = mask->handle.width;
    mh = mask->handle.height;
    mask_is_gray = (mask->handle.format == PIXELFORMAT_UNCOMPRESSED_GRAYSCALE);

    for (y = ctx.cy0; y < ctx.cy1; y++)
    {
        for (x = ctx.cx0; x < ctx.cx1; x++)
        {
            gint    mx = x - offset_x;
            gint    my = y - offset_y;
            guint8 *dp = (guint8 *)self->handle.data +
                         ((gsize)y * self->handle.width + x) * 4;
            guint8  coverage;

            if (mx < 0 || mx >= mw || my < 0 || my >= mh)
            {
                /* Outside mask: cut alpha to 0 */
                dp[3] = 0;
                continue;
            }

            if (mask_is_gray)
            {
                coverage = ((const guint8 *)mask->handle.data)[
                               (gsize)my * mw + mx];
            }
            else
            {
                /* Fallback: use GetImageColor red channel as coverage */
                Color mc = GetImageColor (mask->handle, mx, my);
                coverage = mc.r;
            }

            dp[3] = (guint8)(((guint)dp[3] * (guint)coverage) / 255u);
        }
    }
}

/*
 * =============================================================================
 * Box blur
 * =============================================================================
 */

/**
 * grl_image_blur_box:
 * @self: A #GrlImage (must be R8G8B8A8)
 * @radius: Box blur radius in pixels (0 or negative is a no-op)
 *
 * Applies a separable box blur (horizontal pass then vertical pass) with a
 * kernel of size (2 * @radius + 1). All four channels (R, G, B, A) are blurred
 * so the function works correctly on shadow silhouettes (you want a soft alpha
 * edge as well as soft colour).
 *
 * Sampling near the image edges is handled by clamping to the nearest valid
 * pixel (clamp-to-edge). The result is stored back into @self in-place using
 * a temporary buffer.
 *
 * @self must be #GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8; on other formats the
 * function returns silently.
 *
 * This is a fast integer accumulator implementation (O(width * height)
 * regardless of radius) using a sliding-window sum.
 */
void
grl_image_blur_box (GrlImage *self,
                    gint      radius)
{
    gint     w, h;
    guint8  *src_data;
    guint8  *tmp;
    gsize    row_stride;
    gint     x, y;
    gint     ksize; /* kernel size = 2*radius + 1 */

    g_return_if_fail (GRL_IS_IMAGE (self));

    if (radius <= 0)
        return;

    if (self->handle.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return;

    w = self->handle.width;
    h = self->handle.height;
    src_data = (guint8 *)self->handle.data;
    row_stride = (gsize)w * 4;
    ksize = 2 * radius + 1;

    tmp = (guint8 *)g_malloc (row_stride * (gsize)h);

    /*
     * Horizontal pass: src_data -> tmp
     * For each row y, blur each pixel horizontally into tmp.
     */
    for (y = 0; y < h; y++)
    {
        guint  sum[4];
        gint   c;
        guint8 *row = src_data + (gsize)y * row_stride;
        guint8 *out = tmp      + (gsize)y * row_stride;

        /* Prime the accumulator with the leftmost kernel [-radius .. radius]
         * (clamped to [0, w-1]). */
        sum[0] = sum[1] = sum[2] = sum[3] = 0;
        for (c = -radius; c <= radius; c++)
        {
            gint sx = c;
            gint i;

            if (sx < 0)   sx = 0;
            if (sx >= w)  sx = w - 1;

            for (i = 0; i < 4; i++)
                sum[i] += row[sx * 4 + i];
        }

        for (x = 0; x < w; x++)
        {
            gint add_x = x + radius + 1;
            gint sub_x = x - radius;       /* element leaving the window at x+1 */
            gint i;

            /* Write the average for this pixel. */
            for (i = 0; i < 4; i++)
                out[x * 4 + i] = (guint8)(sum[i] / (guint)ksize);

            /* Slide the window: add the incoming column, remove the outgoing. */
            if (add_x >= w) add_x = w - 1;
            if (sub_x <  0) sub_x = 0;

            for (i = 0; i < 4; i++)
            {
                sum[i] += row[add_x * 4 + i];
                sum[i] -= row[sub_x * 4 + i];
            }
        }
    }

    /*
     * Vertical pass: tmp -> src_data
     */
    for (x = 0; x < w; x++)
    {
        guint  sum[4];
        gint   c;
        gint   i;

        sum[0] = sum[1] = sum[2] = sum[3] = 0;
        for (c = -radius; c <= radius; c++)
        {
            gint sy = c;

            if (sy < 0)   sy = 0;
            if (sy >= h)  sy = h - 1;

            for (i = 0; i < 4; i++)
                sum[i] += tmp[(gsize)sy * row_stride + x * 4 + i];
        }

        for (y = 0; y < h; y++)
        {
            gint add_y = y + radius + 1;
            gint sub_y = y - radius;       /* element leaving the window at y+1 */

            for (i = 0; i < 4; i++)
                src_data[(gsize)y * row_stride + x * 4 + i] =
                    (guint8)(sum[i] / (guint)ksize);

            if (add_y >= h) add_y = h - 1;
            if (sub_y <  0) sub_y = 0;

            for (i = 0; i < 4; i++)
            {
                sum[i] += tmp[(gsize)add_y * row_stride + x * 4 + i];
                sum[i] -= tmp[(gsize)sub_y * row_stride + x * 4 + i];
            }
        }
    }

    g_free (tmp);
}

/*
 * Internal API
 */

/**
 * grl_image_get_handle:
 * @self: A #GrlImage.
 *
 * Gets the internal raylib Image handle.
 * For internal use only.
 *
 * Returns: Pointer to the internal Image structure.
 */
gpointer
grl_image_get_handle (GrlImage *self)
{
    g_return_val_if_fail (GRL_IS_IMAGE (self), NULL);

    return &self->handle;
}

/*
 * =============================================================================
 * Winding-aware scanline fill (grl_image_fill_edges) — internal
 * =============================================================================
 *
 * Fills a multi-subpath polygon (all subpaths implicitly closed for fill)
 * using the specified winding rule.
 *
 * Edge table:
 *   - Each non-horizontal edge contributes one record: ymin, ymax,
 *     x-at-ymin, slope (dx/dy), winding sign (+1 upward / -1 downward).
 *   - For each scanline row within [clip.cy0, clip.cy1), edges active at
 *     that row are collected, sorted by x, and spans are emitted according
 *     to the fill rule.
 *
 * Anti-aliasing:
 *   When ctx->antialias, we supersample with 4 vertical sub-rows per pixel
 *   (at y + 1/8, 3/8, 5/8, 7/8). Each sub-row emits fractional spans whose
 *   partial-pixel coverage at the edges is computed from the sub-pixel x
 *   positions of the edge crossings. Coverage is accumulated per pixel and
 *   one grl_image_plot() call is made per covered pixel.
 *
 *   When antialias is off, whole-pixel spans are emitted via grl_image_span().
 * =============================================================================
 */

typedef struct
{
    gfloat ymin;
    gfloat ymax;
    gfloat x;       /* current x (starts at x-at-ymin) */
    gfloat dxdy;    /* x increment per unit y */
    gint   wind;    /* +1 or -1 */
} GrlEdge;

static gint
grl_edge_compare_x (const void *pa, const void *pb)
{
    const GrlEdge *a = (const GrlEdge *)pa;
    const GrlEdge *b = (const GrlEdge *)pb;

    if (a->x < b->x) return -1;
    if (a->x > b->x) return  1;
    return 0;
}

static void
grl_image_fill_edges (const GrlDrawCtx *ctx,
                      const gfloat     *xs,
                      const gfloat     *ys,
                      const guint      *subpath_lengths,
                      guint             n_subpaths,
                      GrlFillRule       rule,
                      Color             c)
{
    GArray *edges;
    gfloat  miny, maxy;
    gint    iy0, iy1, py;
    guint   sp, off;

    if (n_subpaths == 0 || xs == NULL)
        return;

    /* Build edge table */
    edges = g_array_new (FALSE, FALSE, sizeof (GrlEdge));

    miny =  1e30f;
    maxy = -1e30f;

    off = 0;
    for (sp = 0; sp < n_subpaths; sp++)
    {
        guint n = subpath_lengths[sp];
        guint i;

        if (n < 2)
        {
            off += n;
            continue;
        }

        for (i = 0; i < n; i++)
        {
            gfloat x0 = xs[off + i];
            gfloat y0 = ys[off + i];
            gfloat x1 = xs[off + (i + 1) % n];
            gfloat y1 = ys[off + (i + 1) % n];
            GrlEdge e;

            if (y0 < miny) miny = y0;
            if (y0 > maxy) maxy = y0;

            /* Skip horizontal edges */
            if (fabsf (y1 - y0) < 1e-6f)
                continue;

            if (y0 < y1)
            {
                e.ymin = y0;
                e.ymax = y1;
                e.x    = x0;
                e.wind = 1;
            }
            else
            {
                e.ymin = y1;
                e.ymax = y0;
                e.x    = x1;
                e.wind = -1;
            }

            e.dxdy = (y0 < y1) ? ((x1 - x0) / (y1 - y0)) : ((x0 - x1) / (y0 - y1));

            g_array_append_val (edges, e);
        }

        off += n;
    }

    if (edges->len == 0)
    {
        g_array_free (edges, TRUE);
        return;
    }

    /* Clip scanline range */
    iy0 = (gint)floorf (miny);
    iy1 = (gint)ceilf  (maxy);
    if (iy0 < ctx->cy0) iy0 = ctx->cy0;
    if (iy1 > ctx->cy1) iy1 = ctx->cy1;

    if (!ctx->antialias)
    {
        /* Non-AA: integer scanlines, full-coverage spans. */
        GrlEdge *active;
        gint     n_active;
        guint    ei;

        active   = g_new (GrlEdge, edges->len);
        n_active = 0;

        for (py = iy0; py < iy1; py++)
        {
            gfloat fy = (gfloat)py + 0.5f;
            gint   i;
            gfloat prev_x;
            gint   winding;
            gboolean inside;

            /* Add edges whose ymin <= fy < ymax */
            for (ei = 0; ei < edges->len; ei++)
            {
                GrlEdge *e = &g_array_index (edges, GrlEdge, ei);

                if (e->ymin <= fy && fy < e->ymax)
                {
                    gfloat span = fy - e->ymin;
                    GrlEdge ae;
                    ae = *e;
                    ae.x = e->x + span * e->dxdy;
                    active[n_active++] = ae;
                }
            }

            if (n_active == 0)
                continue;

            /* Sort by x */
            qsort (active, (gsize)n_active, sizeof (GrlEdge), grl_edge_compare_x);

            /* Walk spans */
            prev_x  = 0.0f;
            winding = 0;
            inside  = FALSE;

            for (i = 0; i < n_active; i++)
            {
                gfloat cur_x = active[i].x;

                if (inside)
                    grl_image_span (ctx, py, (gint)floorf (prev_x), (gint)ceilf (cur_x), c);

                winding += active[i].wind;

                if (rule == GRL_FILL_RULE_NONZERO)
                    inside = (winding != 0);
                else
                    inside = ((winding & 1) != 0);

                prev_x = cur_x;
            }

            n_active = 0;
        }

        g_free (active);
    }
    else
    {
        /* AA: 4 sub-rows per pixel, accumulate per-pixel coverage. */
        GrlEdge *active;
        gint     max_width;
        guint8  *coverage;
        gint     n_active;
        guint    ei;
        gint     sub;

        max_width = ctx->cx1 - ctx->cx0;
        if (max_width <= 0)
        {
            g_array_free (edges, TRUE);
            return;
        }

        active   = g_new  (GrlEdge, edges->len);
        coverage = g_new0 (guint8, (gsize)max_width);
        n_active = 0;

        for (py = iy0; py < iy1; py++)
        {
            memset (coverage, 0, (gsize)max_width * sizeof (guint8));

            for (sub = 0; sub < 4; sub++)
            {
                gfloat fy = (gfloat)py + (2.0f * (gfloat)sub + 1.0f) / 8.0f;
                gint   winding;
                gboolean inside;
                gint   i;

                /* Collect active edges for this sub-row */
                n_active = 0;
                for (ei = 0; ei < edges->len; ei++)
                {
                    GrlEdge *e = &g_array_index (edges, GrlEdge, ei);

                    if (e->ymin <= fy && fy < e->ymax)
                    {
                        gfloat span = fy - e->ymin;
                        GrlEdge ae;
                        ae = *e;
                        ae.x = e->x + span * e->dxdy;
                        active[n_active++] = ae;
                    }
                }

                if (n_active == 0)
                    continue;

                qsort (active, (gsize)n_active, sizeof (GrlEdge), grl_edge_compare_x);

                winding = 0;
                inside  = FALSE;

                for (i = 0; i < n_active; i++)
                {
                    gfloat cur_x = active[i].x;

                    if (inside)
                    {
                        /* Span starts at prev edge crossing, ends at cur_x.
                         * Emit fractional coverage: 64 units per sub-row (4 sub-rows => 256 max). */
                        gfloat prev_x = (i > 0) ? active[i - 1].x : cur_x;
                        gint x0i = (gint)floorf (prev_x);
                        gint x1i = (gint)ceilf  (cur_x);
                        gint px;

                        for (px = x0i; px < x1i; px++)
                        {
                            gfloat left  = (gfloat)px;
                            gfloat right = (gfloat)px + 1.0f;
                            gfloat span_left  = (prev_x > left)  ? prev_x : left;
                            gfloat span_right = (cur_x  < right) ? cur_x  : right;
                            gfloat frac;
                            guint  cov;
                            gint   cidx;

                            if (span_right <= span_left)
                                continue;

                            frac = span_right - span_left;
                            cov  = (guint)(frac * 64.0f + 0.5f);
                            cidx = px - ctx->cx0;
                            if (cidx >= 0 && cidx < max_width)
                            {
                                guint old = coverage[cidx];
                                guint nw  = old + cov;
                                coverage[cidx] = (guint8)(nw > 255u ? 255u : nw);
                            }
                        }
                    }

                    winding += active[i].wind;

                    if (rule == GRL_FILL_RULE_NONZERO)
                        inside = (winding != 0);
                    else
                        inside = ((winding & 1) != 0);
                }
            }

            /* Flush coverage row */
            {
                gint px;

                for (px = ctx->cx0; px < ctx->cx1; px++)
                {
                    guint cov = coverage[px - ctx->cx0];

                    if (cov > 0)
                        grl_image_plot (ctx, px, py, c, cov);
                }
            }
        }

        g_free (active);
        g_free (coverage);
    }

    g_array_free (edges, TRUE);
}

/* =============================================================================
 * Public API — GrlPath fill and stroke
 * =============================================================================
 */

/*
 * grl_image_fill_path:
 * @self: A #GrlImage.
 * @path: The #GrlPath to fill.
 * @rule: The winding rule controlling which regions are "inside".
 * @color: Fill color.
 *
 * Fills @path onto @self using the specified winding @rule. Curves are
 * flattened to polylines before rasterization. The image's current transform,
 * blend mode, clip rectangle, and anti-alias state are all honoured.
 *
 * %GRL_FILL_RULE_NONZERO fills regions where the signed winding count is
 * non-zero; %GRL_FILL_RULE_EVEN_ODD fills regions that are crossed an odd
 * number of times by a ray from the test point.
 */
void
grl_image_fill_path (GrlImage       *self,
                     GrlPath        *path,
                     GrlFillRule     rule,
                     const GrlColor *color)
{
    GrlDrawCtx  ctx;
    GrlVector2 *pts;
    guint      *lengths;
    guint       n_subpaths, total_points;
    gfloat     *xs, *ys;
    guint       i;
    gboolean    identity;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_PATH (path));
    g_return_if_fail (color != NULL);

    if (grl_path_is_empty (path))
        return;

    pts = grl_path_get_flattened (path, 0.25f, &lengths, &n_subpaths, &total_points);
    if (pts == NULL || total_points == 0)
    {
        g_free (pts);
        g_free (lengths);
        return;
    }

    /* Build separate xs/ys arrays (fill_edges takes separate arrays) */
    xs = g_new (gfloat, total_points);
    ys = g_new (gfloat, total_points);

    for (i = 0; i < total_points; i++)
    {
        xs[i] = pts[i].x;
        ys[i] = pts[i].y;
    }

    g_free (pts);

    /* Apply CTM */
    grl_image_draw_ctx_init (self, &ctx);
    identity = grl_image_mat_is_identity (&self->ctm);
    if (!identity)
        grl_image_mat_apply_array (&self->ctm, xs, ys, (gint)total_points);

    grl_image_fill_edges (&ctx, xs, ys, lengths, n_subpaths,
                          rule, GRL_TO_RAYLIB_COLOR (color));

    g_free (xs);
    g_free (ys);
    g_free (lengths);
}

/*
 * grl_image_stroke_path:
 * @self: A #GrlImage.
 * @path: The #GrlPath to stroke.
 * @thickness: Stroke thickness in pixels (minimum 1).
 * @color: Stroke color.
 *
 * Strokes @path onto @self with round end-caps. Each subpath is stroked
 * independently according to its closed flag. Curves are flattened before
 * rasterization. The image's current transform (thickness is scaled by the
 * matrix's area-preserving scale), blend mode, clip rectangle, and anti-alias
 * state are all honoured.
 */
void
grl_image_stroke_path (GrlImage       *self,
                       GrlPath        *path,
                       gint            thickness,
                       const GrlColor *color)
{
    GrlDrawCtx  ctx;
    GrlVector2 *pts;
    guint      *lengths;
    guint       n_subpaths, total_points;
    gfloat      half;
    gboolean    identity;
    guint       sp;
    guint       off;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_PATH (path));
    g_return_if_fail (color != NULL);

    if (grl_path_is_empty (path))
        return;

    if (thickness < 1)
        thickness = 1;

    pts = grl_path_get_flattened (path, 0.25f, &lengths, &n_subpaths, &total_points);
    if (pts == NULL || total_points == 0)
    {
        g_free (pts);
        g_free (lengths);
        return;
    }

    grl_image_draw_ctx_init (self, &ctx);
    half = (gfloat)thickness * 0.5f;
    identity = grl_image_mat_is_identity (&self->ctm);

    if (!identity)
    {
        guint i;

        for (i = 0; i < total_points; i++)
            grl_image_mat_apply (&self->ctm, &pts[i].x, &pts[i].y);

        half *= grl_image_mat_scale (&self->ctm);
    }

    off = 0;
    for (sp = 0; sp < n_subpaths; sp++)
    {
        guint n = lengths[sp];

        if (n >= 2)
        {
            gfloat *xs;
            gfloat *ys;
            guint   k;
            gboolean closed;

            xs = g_new (gfloat, n);
            ys = g_new (gfloat, n);

            for (k = 0; k < n; k++)
            {
                xs[k] = pts[off + k].x;
                ys[k] = pts[off + k].y;
            }

            /* Determine if this subpath was closed. We check by comparing
             * the first and last flattened points (flatten adds a closing
             * point for closed subpaths). */
            closed = (n >= 3 &&
                      fabsf (xs[0] - xs[n - 1]) < 1e-4f &&
                      fabsf (ys[0] - ys[n - 1]) < 1e-4f);

            grl_image_stroke_runs (&ctx, xs, ys, (gint)n, closed, half,
                                   GRL_TO_RAYLIB_COLOR (color));

            g_free (xs);
            g_free (ys);
        }

        off += n;
    }

    g_free (pts);
    g_free (lengths);
}

/* ============================================================
 * Noise overlay, bloom, stamp-along-path, and layers
 * ============================================================
 */

/* xorshift32: small deterministic PRNG, enough for noise overlay */
static guint32
xorshift32 (guint32 *state)
{
    guint32 x = *state;
    if (x == 0) x = 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static gint
clamp_i (gint v, gint lo, gint hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static guint8
apply_overlay_chan (guint8 base, guint8 over)
{
    /* Photoshop "Overlay": base < 0.5 → 2*base*over else 1-2*(1-base)*(1-over) */
    gfloat b = base / 255.0f;
    gfloat o = over / 255.0f;
    gfloat r = (b < 0.5f) ? (2.0f * b * o)
                          : (1.0f - 2.0f * (1.0f - b) * (1.0f - o));
    gint v = (gint) (r * 255.0f + 0.5f);
    return (guint8) clamp_i (v, 0, 255);
}

/**
 * grl_image_apply_noise:
 * @self: A #GrlImage.
 * @blend: How the noise blends with the existing image.
 * @amplitude: Strength of the noise effect, typically 0–255 for additive.
 * @frequency: Spatial frequency of the noise (0..1 controls smoothness;
 *             higher = noisier per-pixel).
 * @seed: PRNG seed; identical seeds produce identical output.
 *
 * Applies value noise across the image with the specified blend mode.
 * Deterministic for a given seed.
 */
void
grl_image_apply_noise (GrlImage      *self,
                       GrlNoiseBlend  blend,
                       gfloat         amplitude,
                       gfloat         frequency,
                       guint32        seed)
{
    gint w, h, x, y;
    guint32 state;

    g_return_if_fail (GRL_IS_IMAGE (self));

    if (amplitude == 0.0f)
        return;

    w = self->handle.width;
    h = self->handle.height;
    state = seed ? seed : 1u;

    /* Frequency is a perceptual knob: higher freq = more variation per pixel.
     * Implementation: scale PRNG output by amplitude * frequency clamp. */
    if (frequency < 0.0f) frequency = 0.0f;
    if (frequency > 1.0f) frequency = 1.0f;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            guint32 rnd;
            gfloat n;
            gint dn;
            Color src;
            Color out;

            rnd = xorshift32 (&state);
            /* Center on 0: range -1..+1 */
            n = ((rnd & 0xFFFF) / 65535.0f) * 2.0f - 1.0f;
            /* Scale by frequency (bias) and amplitude */
            n *= frequency;
            dn = (gint) (n * amplitude);

            src = GetImageColor (self->handle, x, y);

            switch (blend) {
            case GRL_NOISE_BLEND_ADDITIVE:
                out.r = (guint8) clamp_i ((gint) src.r + dn, 0, 255);
                out.g = (guint8) clamp_i ((gint) src.g + dn, 0, 255);
                out.b = (guint8) clamp_i ((gint) src.b + dn, 0, 255);
                out.a = src.a;
                break;
            case GRL_NOISE_BLEND_MULTIPLY:
                {
                    /* For multiply, treat noise as [0..1] factor:
                     *   factor = 1 - (frequency * amplitude * |rnd_unit|)
                     * never brightens. */
                    gfloat u = (rnd & 0xFFFF) / 65535.0f;
                    gfloat f = 1.0f - (frequency * amplitude * u);
                    if (f < 0.0f) f = 0.0f;
                    out.r = (guint8) clamp_i ((gint) (src.r * f + 0.5f), 0, 255);
                    out.g = (guint8) clamp_i ((gint) (src.g * f + 0.5f), 0, 255);
                    out.b = (guint8) clamp_i ((gint) (src.b * f + 0.5f), 0, 255);
                    out.a = src.a;
                }
                break;
            case GRL_NOISE_BLEND_OVERLAY:
                {
                    guint8 nv = (guint8) clamp_i (128 + dn, 0, 255);
                    out.r = apply_overlay_chan (src.r, nv);
                    out.g = apply_overlay_chan (src.g, nv);
                    out.b = apply_overlay_chan (src.b, nv);
                    out.a = src.a;
                }
                break;
            default:
                out = src;
                break;
            }

            ImageDrawPixel (&self->handle, x, y, out);
        }
    }
}

/**
 * grl_image_apply_bloom:
 * @self: A #GrlImage.
 * @threshold: Only pixels with min(r,g,b) >= threshold contribute to bloom.
 * @blur_radius: Gaussian blur radius applied to the threshold-extracted
 *               highlights before they're added back.
 * @intensity: Multiplier on the bloom contribution when added back to the
 *             source. 0 disables, 1.0 = normal, higher = stronger glow.
 *
 * Extracts highlights brighter than @threshold, blurs them with
 * @blur_radius, and additively composites the blurred highlights back
 * into the source image.
 */
void
grl_image_apply_bloom (GrlImage *self,
                       guint8    threshold,
                       gint      blur_radius,
                       gfloat    intensity)
{
    Image hi;
    gint w, h, x, y;
    Color *src_pixels;
    Color *hi_pixels;

    g_return_if_fail (GRL_IS_IMAGE (self));

    if (intensity <= 0.0f || blur_radius <= 0)
        return;

    w = self->handle.width;
    h = self->handle.height;

    /* Make a copy of the source for highlight extraction. */
    hi = ImageCopy (self->handle);
    /* Ensure 8-bit RGBA for direct pixel access */
    ImageFormat (&hi, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);

    hi_pixels = (Color *) hi.data;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            Color *p = &hi_pixels[y * w + x];
            guint8 m = p->r;
            if (p->g < m) m = p->g;
            if (p->b < m) m = p->b;
            if (m < threshold) {
                p->r = 0;
                p->g = 0;
                p->b = 0;
                p->a = 0;
            }
        }
    }

    /* Blur the extracted highlights */
    ImageBlurGaussian (&hi, blur_radius);

    /* Additive composite hi back into src */
    {
        Image src_copy = ImageCopy (self->handle);
        ImageFormat (&src_copy, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        src_pixels = (Color *) src_copy.data;
        hi_pixels = (Color *) hi.data;
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                Color *sp = &src_pixels[y * w + x];
                Color *hp = &hi_pixels[y * w + x];
                gint r = (gint) sp->r + (gint) (hp->r * intensity);
                gint g = (gint) sp->g + (gint) (hp->g * intensity);
                gint b = (gint) sp->b + (gint) (hp->b * intensity);
                Color out;
                out.r = (guint8) clamp_i (r, 0, 255);
                out.g = (guint8) clamp_i (g, 0, 255);
                out.b = (guint8) clamp_i (b, 0, 255);
                out.a = sp->a;
                ImageDrawPixel (&self->handle, x, y, out);
            }
        }
        UnloadImage (src_copy);
    }
    UnloadImage (hi);
}

/* ----- Stamp brush along path ----- */

/* Sample N points along a flattened path at approximately `spacing` apart.
 * Returns a GArray of GrlVector2-compat (gfloat[2]) values. */
typedef struct { gfloat x, y; } StampPoint;

static void
stamp_one (GrlImage *dst, GrlImage *brush, gint cx, gint cy)
{
    gint bw, bh, x, y;
    bw = brush->handle.width;
    bh = brush->handle.height;
    for (y = 0; y < bh; y++) {
        for (x = 0; x < bw; x++) {
            Color bp = GetImageColor (brush->handle, x, y);
            if (bp.a == 0)
                continue;
            {
                gint dx = cx + x - bw / 2;
                gint dy = cy + y - bh / 2;
                if (dx < 0 || dy < 0 ||
                    dx >= dst->handle.width || dy >= dst->handle.height)
                    continue;
                if (bp.a == 255) {
                    ImageDrawPixel (&dst->handle, dx, dy, bp);
                } else {
                    Color dp = GetImageColor (dst->handle, dx, dy);
                    gfloat a = bp.a / 255.0f;
                    gfloat ia = 1.0f - a;
                    Color out;
                    out.r = (guint8) (bp.r * a + dp.r * ia);
                    out.g = (guint8) (bp.g * a + dp.g * ia);
                    out.b = (guint8) (bp.b * a + dp.b * ia);
                    out.a = (guint8) clamp_i ((gint) (bp.a + dp.a * ia), 0, 255);
                    ImageDrawPixel (&dst->handle, dx, dy, out);
                }
            }
        }
    }
}

/**
 * grl_image_stamp_along_path:
 * @self: Destination image.
 * @brush: Brush image (alpha-blended at each stamp site, centered).
 * @path: Path along which to stamp.
 * @spacing: Distance in pixels between consecutive stamps.
 * @jitter: Maximum positional jitter (pixels) per stamp.
 * @seed: PRNG seed for jitter; identical seeds produce identical output.
 *
 * Walks the path's polyline approximation, emitting stamps at every
 * @spacing pixels of arc length, with optional perpendicular jitter.
 */
void
grl_image_stamp_along_path (GrlImage *self,
                            GrlImage *brush,
                            GrlPath  *path,
                            gfloat    spacing,
                            gfloat    jitter,
                            guint32   seed)
{
    GArray *flat;
    gfloat carry;
    guint i;
    guint32 state;

    g_return_if_fail (GRL_IS_IMAGE (self));
    g_return_if_fail (GRL_IS_IMAGE (brush));
    g_return_if_fail (path != NULL);
    g_return_if_fail (spacing > 0.0f);

    /* Flatten the path to a polyline using the public path API. master's
     * GrlPath is opaque, so we must not touch internal command storage. */
    flat = g_array_new (FALSE, FALSE, sizeof (StampPoint));
    {
        guint      *sub_lens = NULL;
        guint       n_sub = 0;
        guint       total = 0;
        GrlVector2 *pts;

        pts = grl_path_get_flattened (path, 0.0f, &sub_lens, &n_sub, &total);
        if (pts != NULL)
        {
            guint k;
            for (k = 0; k < total; k++)
            {
                StampPoint sp = { pts[k].x, pts[k].y };
                g_array_append_val (flat, sp);
            }
            g_free (pts);
        }
        g_free (sub_lens);
    }

    /* Walk the polyline, emitting stamps at `spacing` arc-length intervals. */
    state = seed ? seed : 1u;
    carry = 0.0f;
    if (flat->len > 0) {
        StampPoint first = g_array_index (flat, StampPoint, 0);
        stamp_one (self, brush, (gint) first.x, (gint) first.y);
    }
    for (i = 1; i < flat->len; i++) {
        StampPoint *p0 = &g_array_index (flat, StampPoint, i - 1);
        StampPoint *p1 = &g_array_index (flat, StampPoint, i);
        gfloat dx = p1->x - p0->x;
        gfloat dy = p1->y - p0->y;
        gfloat seg = sqrtf (dx*dx + dy*dy);
        gfloat used = -carry;
        if (seg <= 0.0f) continue;
        while (used + spacing <= seg) {
            gfloat tt;
            gfloat jx = 0.0f, jy = 0.0f;
            gint sx, sy;
            used += spacing;
            tt = used / seg;
            if (jitter > 0.0f) {
                guint32 r1 = xorshift32 (&state);
                guint32 r2 = xorshift32 (&state);
                jx = (((r1 & 0xFFFF) / 65535.0f) * 2.0f - 1.0f) * jitter;
                jy = (((r2 & 0xFFFF) / 65535.0f) * 2.0f - 1.0f) * jitter;
            }
            sx = (gint) (p0->x + dx * tt + jx);
            sy = (gint) (p0->y + dy * tt + jy);
            stamp_one (self, brush, sx, sy);
        }
        carry = seg - used;
    }

    g_array_free (flat, TRUE);
}

/* ============================================================
 * Layer system
 * ============================================================ */

struct _GrlLayer {
    gint ref_count;
    GrlImage *image;
};

G_DEFINE_BOXED_TYPE (GrlLayer, grl_layer,
                     grl_layer_ref, grl_layer_unref)

/**
 * grl_layer_new:
 * @width: Layer width in pixels.
 * @height: Layer height in pixels.
 *
 * Creates a new off-screen layer initialised to fully-transparent
 * black. Use grl_layer_get_image() to obtain the backing image and
 * draw onto it like any GrlImage, then call
 * grl_image_composite_layer() to blit the layer back to a destination.
 *
 * Returns: (transfer full): A new #GrlLayer with refcount 1.
 */
GrlLayer *
grl_layer_new (gint width, gint height)
{
    GrlLayer *self;
    g_autoptr (GrlColor) clear = grl_color_new (0, 0, 0, 0);

    self = g_new0 (GrlLayer, 1);
    self->ref_count = 1;
    self->image = grl_image_new_color (width, height, clear);
    return self;
}

GrlLayer *
grl_layer_ref (GrlLayer *self)
{
    g_return_val_if_fail (self != NULL, NULL);
    self->ref_count++;
    return self;
}

void
grl_layer_unref (GrlLayer *self)
{
    if (self == NULL)
        return;
    self->ref_count--;
    if (self->ref_count == 0) {
        if (self->image)
            g_object_unref (self->image);
        g_free (self);
    }
}

/**
 * grl_layer_get_image:
 * @self: A #GrlLayer
 *
 * Gets the pixels of the layer.  The image belongs to the layer and stays
 * valid until the layer's last reference is dropped.
 *
 * Returns: (transfer none): the layer's image
 */
GrlImage *
grl_layer_get_image (GrlLayer *self)
{
    g_return_val_if_fail (self != NULL, NULL);
    return self->image;
}

/* Blend math: all inputs/outputs in [0,1] linear space */
static gfloat
blend_chan (gfloat dst, gfloat src, GrlLayerBlendMode mode)
{
    switch (mode) {
    case GRL_LAYER_BLEND_MULTIPLY:
        return dst * src;
    case GRL_LAYER_BLEND_SCREEN:
        return 1.0f - (1.0f - dst) * (1.0f - src);
    case GRL_LAYER_BLEND_OVERLAY:
        return (dst < 0.5f) ? (2.0f * dst * src)
                            : (1.0f - 2.0f * (1.0f - dst) * (1.0f - src));
    case GRL_LAYER_BLEND_SOFT_LIGHT:
        /* W3C compositing-1 soft-light */
        if (src <= 0.5f)
            return dst - (1.0f - 2.0f * src) * dst * (1.0f - dst);
        else {
            gfloat d = (dst <= 0.25f)
                     ? ((16.0f * dst - 12.0f) * dst + 4.0f) * dst
                     : sqrtf (dst);
            return dst + (2.0f * src - 1.0f) * (d - dst);
        }
    case GRL_LAYER_BLEND_ADD:
        {
            gfloat v = dst + src;
            return v > 1.0f ? 1.0f : v;
        }
    case GRL_LAYER_BLEND_COLOR_DODGE:
        if (src >= 1.0f) return 1.0f;
        return dst / (1.0f - src) > 1.0f ? 1.0f : dst / (1.0f - src);
    case GRL_LAYER_BLEND_COLOR_BURN:
        if (src <= 0.0f) return 0.0f;
        {
            gfloat v = 1.0f - (1.0f - dst) / src;
            return v < 0.0f ? 0.0f : v;
        }
    case GRL_LAYER_BLEND_NORMAL:
    default:
        return src;
    }
}

/**
 * grl_image_composite_layer:
 * @dst: Destination image.
 * @layer: Source layer.
 * @x: Left offset to place the layer.
 * @y: Top offset to place the layer.
 * @mode: Blend mode.
 * @opacity: Global opacity for the layer (0..1).
 *
 * Composites @layer onto @dst at offset (@x, @y) using the chosen
 * @mode. Source alpha and global @opacity are both honoured.
 */
void
grl_image_composite_layer (GrlImage    *dst,
                           GrlLayer    *layer,
                           gint         x,
                           gint         y,
                           GrlLayerBlendMode mode,
                           gfloat       opacity)
{
    gint lw, lh, dw, dh, lx, ly, dx, dy;
    GrlImage *src;

    g_return_if_fail (GRL_IS_IMAGE (dst));
    g_return_if_fail (layer != NULL);

    if (opacity <= 0.0f)
        return;
    if (opacity > 1.0f) opacity = 1.0f;

    src = layer->image;
    g_return_if_fail (src != NULL);

    lw = src->handle.width;
    lh = src->handle.height;
    dw = dst->handle.width;
    dh = dst->handle.height;

    /*
     * Fast path: both images RGBA8 (every GrlLayer and every frame canvas).
     * Reads and writes the pixel buffers directly instead of going through
     * raylib's per-pixel, per-format GetImageColor()/ImageDrawPixel(), and
     * walks only the rows and columns where the layer overlaps @dst.  The
     * colour math is the slow path's, line for line, so the output is
     * byte-identical; tests/test-image-layer.c holds the two together.
     */
    if (src->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
        && dst->handle.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8
        && src->handle.data != NULL && dst->handle.data != NULL)
    {
        gint lx0 = MAX (0, -x);
        gint ly0 = MAX (0, -y);
        gint lx1 = MIN (lw, dw - x);
        gint ly1 = MIN (lh, dh - y);

        for (ly = ly0; ly < ly1; ly++)
        {
            const guint8 *sp = (const guint8 *) src->handle.data
                               + ((gsize) ly * (gsize) lw + (gsize) lx0) * 4;
            guint8 *dp = (guint8 *) dst->handle.data
                         + ((gsize) (y + ly) * (gsize) dw + (gsize) (x + lx0)) * 4;

            for (lx = lx0; lx < lx1; lx++, sp += 4, dp += 4)
            {
                gfloat sa, da, oa;
                gfloat sr, sg, sb, dr, dg, db;
                gfloat br_, bg, bb;

                if (sp[3] == 0)
                    continue;

                sa = (sp[3] / 255.0f) * opacity;
                da = dp[3] / 255.0f;
                sr = sp[0] / 255.0f;
                sg = sp[1] / 255.0f;
                sb = sp[2] / 255.0f;
                dr = dp[0] / 255.0f;
                dg = dp[1] / 255.0f;
                db = dp[2] / 255.0f;

                br_ = blend_chan (dr, sr, mode);
                bg  = blend_chan (dg, sg, mode);
                bb  = blend_chan (db, sb, mode);

                oa = sa + da * (1.0f - sa);
                if (oa <= 0.0f)
                {
                    dp[0] = 0; dp[1] = 0; dp[2] = 0; dp[3] = 0;
                }
                else
                {
                    gfloat outR = (sa * br_ + (1.0f - sa) * da * dr) / oa;
                    gfloat outG = (sa * bg  + (1.0f - sa) * da * dg) / oa;
                    gfloat outB = (sa * bb  + (1.0f - sa) * da * db) / oa;

                    dp[0] = (guint8) clamp_i ((gint) (outR * 255.0f + 0.5f), 0, 255);
                    dp[1] = (guint8) clamp_i ((gint) (outG * 255.0f + 0.5f), 0, 255);
                    dp[2] = (guint8) clamp_i ((gint) (outB * 255.0f + 0.5f), 0, 255);
                    dp[3] = (guint8) clamp_i ((gint) (oa * 255.0f + 0.5f), 0, 255);
                }
            }
        }
        return;
    }

    for (ly = 0; ly < lh; ly++) {
        for (lx = 0; lx < lw; lx++) {
            Color sp, dp;
            gfloat sa, da, oa;
            gfloat sr, sg, sb, dr, dg, db;
            gfloat br_, bg, bb;
            gfloat outR, outG, outB, outA;
            Color out;

            dx = x + lx;
            dy = y + ly;
            if (dx < 0 || dy < 0 || dx >= dw || dy >= dh)
                continue;

            sp = GetImageColor (src->handle, lx, ly);
            if (sp.a == 0)
                continue;

            dp = GetImageColor (dst->handle, dx, dy);

            sa = (sp.a / 255.0f) * opacity;
            da = dp.a / 255.0f;
            sr = sp.r / 255.0f;
            sg = sp.g / 255.0f;
            sb = sp.b / 255.0f;
            dr = dp.r / 255.0f;
            dg = dp.g / 255.0f;
            db = dp.b / 255.0f;

            /* Per-channel blend math (excluding alpha) */
            br_ = blend_chan (dr, sr, mode);
            bg  = blend_chan (dg, sg, mode);
            bb  = blend_chan (db, sb, mode);

            /* Standard SVG Porter-Duff source-over with blended colour */
            oa = sa + da * (1.0f - sa);
            if (oa <= 0.0f) {
                out.r = 0; out.g = 0; out.b = 0; out.a = 0;
            } else {
                outR = (sa * br_ + (1.0f - sa) * da * dr) / oa;
                outG = (sa * bg  + (1.0f - sa) * da * dg) / oa;
                outB = (sa * bb  + (1.0f - sa) * da * db) / oa;
                outA = oa;
                out.r = (guint8) clamp_i ((gint) (outR * 255.0f + 0.5f), 0, 255);
                out.g = (guint8) clamp_i ((gint) (outG * 255.0f + 0.5f), 0, 255);
                out.b = (guint8) clamp_i ((gint) (outB * 255.0f + 0.5f), 0, 255);
                out.a = (guint8) clamp_i ((gint) (outA * 255.0f + 0.5f), 0, 255);
            }
            ImageDrawPixel (&dst->handle, dx, dy, out);
        }
    }
}
