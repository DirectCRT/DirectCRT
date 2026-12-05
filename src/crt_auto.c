/* crt-auto for VGA, ported from DOSBox Staging (GPL-2.0-or-later):
 *
 *   Copyright (C) 2019-2026 The DOSBox Staging Team
 *   Copyright (C) 2002-2021 The DOSBox Team
 *   Translated to C and changed for DirectCRT (C) 2026 Vedran Vekić
 *
 *   - shader choice: src/gui/render/auto_shader_switcher.cpp,
 *     AutoShaderSwitcher::NotifyRenderParametersChanged and GetVgaShader
 *   - picture size: src/gui/render/render.cpp,
 *     RENDER_CalcRestrictedViewportSizeInPixels and RENDER_CalcDrawRectInPixels
 *   - the picture's shape: src/hardware/video/vga_draw.cpp, the pixel aspect
 *     ratio for each 'aspect' mode
 *   - double scanning and pixel doubling: the S3 VESA mode table in
 *     src/ints/int10_modes.cpp
 *   - settings: render.cpp (the [render] section) and window_geometry.cpp
 *   - colour: src/gui/render/auto_image_adjustments.cpp and the setting
 *     remaps in render.cpp
 *
 * DOSBox does the geometry in float (DosBox::Rect) and rounds with roundf;
 * this does the same so the results match to the pixel.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stddef.h>
#include "crt_auto.h"


static int iroundf(float x)
{
    return (int)roundf(x);
}

/* DOSBox's VGA BIOS draws its low-resolution VESA modes on a standard timing
 * by doubling: 320x200, 320x240, 400x300 and 512x384 are both pixel doubled
 * and double scanned (to 640x400, 640x480, 800x600, 1024x768); 320x400 and
 * 320x480 are pixel doubled only. Mode 13h and Mode X are both. */
static int is_pixel_doubled(int mode_width)
{
    return mode_width <= 512;
}

static int is_double_scanned(int mode_height)
{
    return mode_height <= 384;
}

/* A fraction, kept as DOSBox's Fraction class keeps it (reduced, in 64 bits),
 * so it turns into the same float */
typedef struct FRACTION
{
    long long num;
    long long den;
} FRACTION;

static long long gcd64(long long a, long long b)
{
    if (a < 0)
        a = -a;

    if (b < 0)
        b = -b;

    while (b)
    {
        long long t = a % b;
        a = b;
        b = t;
    }

    return a ? a : 1;
}

static FRACTION fraction(long long num, long long den)
{
    long long g = gcd64(num, den);
    FRACTION f = { num / g, den / g };
    return f;
}

static float fraction_float(FRACTION f)
{
    return (float)f.num / (float)f.den;
}

/* The shape of the picture on the screen. A VGA monitor shows every mode at
 * 4:3. Modes wider than 16:10 didn't exist on VGA; they're for widescreen
 * displays, so they keep square pixels (DOSBox does the same for its custom
 * VESA resolutions) */
static FRACTION display_aspect(CRT_ASPECT aspect, int mode_width, int mode_height, int viewport_w, int viewport_h)
{
    switch (aspect)
    {
    case CRT_ASPECT_SQUARE_PIXELS:
        return fraction(mode_width, mode_height);

    case CRT_ASPECT_STRETCH:
        /* The viewport's shape, in whole pixels */
        if (viewport_w > 0 && viewport_h > 0)
            return fraction(viewport_w, viewport_h);

        return fraction(mode_width, mode_height);

    default:
        /* The low resolution VGA modes (up to 720 pixels wide, below 480
         * lines and no wider than 16:10: 320x200, 320x400, 640x400, 720x400)
         * have non-square pixels and are shown at 4:3, as on a CRT. Every
         * other mode has square pixels (1:1). DOSBox shows 1280x1024 at 4:3
         * too; DirectCRT keeps its square pixels, as on the 5:4 monitors it
         * was made for */
        if (mode_width <= 720 && mode_height < 480 && mode_width * 10 <= mode_height * 16)
            return fraction(4, 3);

        return fraction(mode_width, mode_height);
    }
}

/* The pixel aspect ratio of a render_width x render_height image shown at
 * that shape */
static FRACTION pixel_aspect(FRACTION display, int render_width, int render_height)
{
    return fraction(display.num * render_height, display.den * render_width);
}

typedef struct RECTF
{
    float x;
    float y;
    float w;
    float h;
} RECTF;

/* Rect::ScaleSizeToFit */
static RECTF scale_size_to_fit(RECTF r, float dest_w, float dest_h)
{
    if (r.w <= 0 || r.h <= 0 || dest_w <= 0 || dest_h <= 0)
        return r;

    float sw = dest_w / r.w;
    float sh = dest_h / r.h;
    float s = sw < sh ? sw : sh;

    r.w *= s;
    r.h *= s;

    return r;
}

/* The desktop in logical units, as SDL gives it to DOSBox (not rounded) */
static float desktop_logical(int px, float scale)
{
    return (float)px / scale;
}

/* parse_fit_viewport_modes rejects a size larger than the desktop, compared
 * in whole units as DOSBox shows them */
static int viewport_in_bounds(const CRT_VIEWPORT* v, const CRT_AUTO_DISPLAY* d)
{
    float bw = desktop_logical(d->desktop_width, d->scale);
    float bh = desktop_logical(d->desktop_height, d->scale);

    if (v->mode == CRT_VIEWPORT_LIMIT_PX)
    {
        /* GFX_LogicalToPixels */
        bw *= d->scale;
        bh *= d->scale;
    }
    else if (v->mode != CRT_VIEWPORT_LIMIT)
    {
        return 1;
    }

    return iroundf(v->width) <= iroundf(bw) && iroundf(v->height) <= iroundf(bh);
}

/* RENDER_CalcRestrictedViewportSizeInPixels */
static RECTF restricted_viewport(const CRT_VIEWPORT* v, const CRT_AUTO_DISPLAY* d, int canvas_w, int canvas_h)
{
    RECTF canvas = { 0, 0, (float)canvas_w, (float)canvas_h };
    RECTF vp = canvas;

    switch (v->mode)
    {
    case CRT_VIEWPORT_RELATIVE:
        /* DOSBox's N% (GFX_LogicalToPixels(GFX_GetDesktopSize()).ScaleSize),
         * with its own fraction each way. Not kept within the canvas: past
         * 100% it goes past the screen's edges, like a CRT's size controls */
        vp.w = desktop_logical(d->desktop_width, d->scale) * d->scale * v->width;
        vp.h = desktop_logical(d->desktop_height, d->scale) * d->scale * v->height;
        return vp;

    case CRT_VIEWPORT_LIMIT:
        /* GFX_LogicalToPixels */
        vp.w = v->width * d->scale;
        vp.h = v->height * d->scale;
        break;

    case CRT_VIEWPORT_LIMIT_PX:
        vp.w = v->width;
        vp.h = v->height;
        break;

    default:
        return canvas;
    }

    /* Within the canvas (Rect::Intersect of two rectangles at 0,0) */
    if (vp.w > canvas.w)
        vp.w = canvas.w;

    if (vp.h > canvas.h)
        vp.h = canvas.h;

    return vp;
}

/* RENDER_CalcDrawRectInPixels, before rounding. Unlike DOSBox, whose 'auto'
 * snaps only the shaders under 'crt/' (ShaderDescriptor::
 * EnforceAutoIntegerScaling), 'auto' snaps every shader: sharp, nearest and
 * bilinear too. snap_past_5x: 'auto' keeps its half steps from 5x too */
static RECTF calc_draw_rect(
    CRT_INTEGER_SCALING integer_scaling,
    int snap_past_5x,
    RECTF viewport,
    int canvas_w,
    int canvas_h,
    int render_w,
    int render_h,
    FRACTION par)
{
    float rw = (float)render_w;
    float rh = (float)render_h;
    float par_f = fraction_float(par);

    RECTF fit = { 0, 0, rw * par_f, rh };
    fit = scale_size_to_fit(fit, viewport.w, viewport.h);

    RECTF r = fit;

    switch (integer_scaling)
    {
    case CRT_INTEGER_SCALING_HORIZONTAL:
    {
        int factor = iroundf(fit.w) / iroundf(rw);

        if (factor >= 1)
        {
            FRACTION inverse = { par.den, par.num };

            r.w = rw * (float)factor;
            r.h = rh * (float)factor * fraction_float(inverse);
        }
        break;
    }

    case CRT_INTEGER_SCALING_VERTICAL:
    case CRT_INTEGER_SCALING_AUTO:
    {
        float factor = fit.h / rh;

        if (integer_scaling == CRT_INTEGER_SCALING_VERTICAL)
        {
            factor = floorf(factor);
        }
        else if (factor >= 5.0f && !snap_past_5x)
        {
            /* No snapping from 5x */
        }
        else if (factor >= 3.0f)
        {
            /* Half steps from 3x (to 5x, as DOSBox does) */
            factor = floorf(factor * 2) / 2;
        }
        else
        {
            /* Whole steps below 3x */
            factor = floorf(factor);
        }

        /* Below 1x: fit */
        if (factor >= 1.0f)
        {
            r.w = rw * factor * par_f;
            r.h = rh * factor;
        }
        break;
    }

    default:
        break;
    }

    /* CenterTo the canvas, not the viewport */
    r.x = (float)canvas_w / 2 - r.w / 2;
    r.y = (float)canvas_h / 2 - r.h / 2;

    return r;
}

CRT_AUTO_LAYOUT crt_auto_calc_layout(
    const CRT_AUTO_SETTINGS* settings,
    const CRT_AUTO_DISPLAY* display,
    int mode_width,
    int mode_height,
    int canvas_width,
    int canvas_height)
{
    CRT_AUTO_LAYOUT layout;
    memset(&layout, 0, sizeof(layout));

    if (mode_width <= 0 || mode_height <= 0 || canvas_width <= 0 || canvas_height <= 0)
    {
        layout.render_width = mode_width > 0 ? mode_width : 1;
        layout.render_height = mode_height > 0 ? mode_height : 1;
        layout.width = canvas_width > 0 ? canvas_width : 0;
        layout.height = canvas_height > 0 ? canvas_height : 0;
        return layout;
    }

    CRT_AUTO_SETTINGS defaults;
    const CRT_AUTO_SETTINGS* s = settings;

    if (!s)
    {
        defaults = crt_auto_default_settings();
        s = &defaults;
    }

    CRT_AUTO_DISPLAY d = { canvas_width, canvas_height, 1.0f };
    if (display && display->desktop_width > 0 && display->desktop_height > 0 && display->scale > 0)
        d = *display;

    CRT_VIEWPORT vp_setting = s->viewport;
    if (!viewport_in_bounds(&vp_setting, &d))
    {
        layout.viewport_rejected = 1;
        vp_setting.mode = CRT_VIEWPORT_FIT;
    }

    RECTF viewport = restricted_viewport(&vp_setting, &d, canvas_width, canvas_height);

    /* A relative viewport grows past the screen, where the free scaling from
     * 5x would leave the slider with no effect up to 5x and then a picture
     * at any scale; it snaps all the way. Not only past 100%, so the picture
     * doesn't jump there */
    int snap_past_5x = vp_setting.mode == CRT_VIEWPORT_RELATIVE;

    FRACTION aspect =
        display_aspect(s->aspect, mode_width, mode_height, iroundf(viewport.w), iroundf(viewport.h));

    layout.double_scanned = is_double_scanned(mode_height);
    layout.pixel_doubled = is_pixel_doubled(mode_width);

    /* AutoShaderSwitcher: pixels per scanline from the video mode with
     * double scanning applied to both dimensions.
     *
     * DOSBox measures the draw rectangle it would get with the shader that's
     * active at the time. With 'integer_scaling = auto', whole and half steps
     * don't change the whole part of the scale factor, so measuring with them
     * gives the same result as DOSBox measuring without them (sharp) */
    {
        int ds = layout.double_scanned ? 2 : 1;
        int rw = mode_width * ds;
        int rh = mode_height * ds;

        RECTF r = calc_draw_rect(
            s->integer_scaling,
            snap_past_5x,
            viewport,
            canvas_width,
            canvas_height,
            rw,
            rh,
            pixel_aspect(aspect, rw, rh));

        layout.pixels_per_scanline = iroundf(r.h) / rh;
    }

    /* A fixed shader, or GetVgaShader */
    if (s->shader == CRT_SHADER_SETTING_SHARP)
    {
        layout.shader = CRT_SHADER_SHARP;
    }
    else if (s->shader == CRT_SHADER_SETTING_NEAREST)
    {
        layout.shader = CRT_SHADER_NEAREST;
    }
    else if (s->shader == CRT_SHADER_SETTING_BILINEAR)
    {
        layout.shader = CRT_SHADER_BILINEAR;
    }
    else if (layout.pixels_per_scanline >= 4)
    {
        layout.shader = CRT_SHADER_HYLLIAN_VGA_4K;
    }
    else if (layout.pixels_per_scanline >= 3)
    {
        layout.shader = CRT_SHADER_HYLLIAN_VGA_1440P;
    }
    else if (layout.pixels_per_scanline >= 2)
    {
        /* Up to 1080/5 = 216 lines: shown single scanned at 5x, with the
         * scanlines faked */
        if (layout.double_scanned && mode_height <= 1080 / 5)
            layout.shader = CRT_SHADER_VGA_1080P_FAKE_DOUBLE_SCAN;
        else
            layout.shader = CRT_SHADER_VGA_1080P;
    }
    else
    {
        layout.shader = CRT_SHADER_SHARP;
    }

    /* The image the shader gets: sharp and nearest force single scanning and
     * no pixel doubling, the fake double scan shader forces single scanning.
     * bilinear has neither pragma, so it gets the doubled image */
    {
        int single = layout.shader == CRT_SHADER_SHARP || layout.shader == CRT_SHADER_NEAREST;
        int pd = layout.pixel_doubled && !single ? 2 : 1;
        int ds =
            layout.double_scanned &&
            !single &&
            layout.shader != CRT_SHADER_VGA_1080P_FAKE_DOUBLE_SCAN ? 2 : 1;

        layout.render_width = mode_width * pd;
        layout.render_height = mode_height * ds;
    }

    /* RENDER_CalcDrawRectInPixels, rounded as in GFX_CalcDrawRectInPixels.
     * With 'viewport = relative' the picture can be larger than the canvas;
     * viewport_offset moves it, partly off the canvas too */
    {
        RECTF r = calc_draw_rect(
            s->integer_scaling,
            snap_past_5x,
            viewport,
            canvas_width,
            canvas_height,
            layout.render_width,
            layout.render_height,
            pixel_aspect(aspect, layout.render_width, layout.render_height));

        layout.x = iroundf(r.x + s->offset_x * r.w);
        layout.y = iroundf(r.y + s->offset_y * r.h);
        layout.width = iroundf(r.w);
        layout.height = iroundf(r.h);

        layout.viewport_x = iroundf((float)canvas_width / 2 - viewport.w / 2 + s->offset_x * r.w);
        layout.viewport_y = iroundf((float)canvas_height / 2 - viewport.h / 2 + s->offset_y * r.h);
        layout.viewport_width = iroundf(viewport.w);
        layout.viewport_height = iroundf(viewport.h);
    }

    return layout;
}

/* By CRT_SHADER */
static const CRT_SHADER_INFO g_shaders[CRT_SHADER_COUNT] = {
    { "interpolation/sharp", "CRT_SHARP", NULL },
    { "crt/vga-1080p", "CRT_VGA_1080P", NULL },
    { "crt/vga-1080p-fake-double-scan", "CRT_VGA_1080P_FAKE_DOUBLE_SCAN", NULL },
    { "crt/crt-hyllian:vga-1440p", "CRT_HYLLIAN", "CRT_PRESET_VGA_1440P" },
    { "crt/crt-hyllian:vga-4k", "CRT_HYLLIAN", "CRT_PRESET_VGA_4K" },
    { "interpolation/nearest", "CRT_NEAREST", NULL },
    { "interpolation/bilinear", "CRT_BILINEAR", NULL },
};

const CRT_SHADER_INFO* crt_auto_shader_info(CRT_SHADER shader)
{
    return &g_shaders[(unsigned)shader < CRT_SHADER_COUNT ? shader : CRT_SHADER_SHARP];
}

const char* crt_auto_shader_name(CRT_SHADER shader)
{
    return crt_auto_shader_info(shader)->name;
}

/* By CRT_SHADER_SETTING */
static const char* const g_shader_settings[CRT_SHADER_SETTING_COUNT] = {
    "crt-auto", "sharp", "nearest", "bilinear",
};

const char* crt_auto_shader_setting_name(CRT_SHADER_SETTING shader)
{
    return (unsigned)shader < CRT_SHADER_SETTING_COUNT ? g_shader_settings[shader] : NULL;
}


void crt_auto_params_set(CRT_AUTO_PARAMS* params, const char* name, float value)
{
    for (int i = 0; i < params->count; i++)
    {
        if (strcmp(params->param[i].name, name) == 0)
        {
            params->param[i].value = value;
            return;
        }
    }

    size_t len = strlen(name);

    if (params->count < CRT_AUTO_MAX_PARAMS && len < sizeof(params->param[0].name))
    {
        memcpy(params->param[params->count].name, name, len + 1);
        params->param[params->count].value = value;
        params->count++;
    }
}

float crt_auto_params_get(const CRT_AUTO_PARAMS* params, const char* name, float fallback)
{
    for (int i = 0; i < params->count; i++)
    {
        if (strcmp(params->param[i].name, name) == 0)
            return params->param[i].value;
    }

    return fallback;
}

static const char* skip_spaces(const char* p)
{
    while (*p == ' ' || *p == '\t')
        p++;

    return p;
}

/* Copies an identifier; returns the position after it, or NULL */
static const char* read_name(const char* p, char* name, size_t size)
{
    size_t n = 0;

    while (isalnum((unsigned char)*p) || *p == '_')
    {
        if (n + 1 >= size)
            return NULL;

        name[n++] = *p++;
    }

    name[n] = '\0';

    return n > 0 ? p : NULL;
}

void crt_auto_params_from_shader(CRT_AUTO_PARAMS* params, const char* source)
{
    static const char tag[] = "#pragma parameter";

    for (const char* p = strstr(source, tag); p; p = strstr(p, tag))
    {
        p += sizeof(tag) - 1;

        char name[32];
        const char* q = read_name(skip_spaces(p), name, sizeof(name));
        if (!q)
            continue;

        /* Skip the quoted label */
        q = skip_spaces(q);
        if (*q != '"')
            continue;

        q = strchr(q + 1, '"');
        if (!q)
            break;

        char* end;
        float value = strtof(q + 1, &end);
        if (end == q + 1)
            continue;

        crt_auto_params_set(params, name, value);
        p = end;
    }
}

int crt_auto_params_apply_preset(CRT_AUTO_PARAMS* params, const char* preset)
{
    int set = 0;

    for (const char* line = preset; line && *line; )
    {
        const char* next = strchr(line, '\n');

        char name[32];
        const char* q = read_name(skip_spaces(line), name, sizeof(name));

        if (q)
        {
            q = skip_spaces(q);

            if (*q == '=')
            {
                char* end;
                float value = strtof(q + 1, &end);

                if (end != q + 1)
                {
                    crt_auto_params_set(params, name, value);
                    set++;
                }
            }
        }

        line = next ? next + 1 : NULL;
    }

    return set;
}


/* Settings, read as DOSBox Staging reads its [render] section */

static int str_ieq(const char* a, const char* b)
{
    for (; *a && *b; a++, b++)
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    }

    return *a == *b;
}

static int starts_with_i(const char* s, const char* prefix)
{
    for (; *prefix; s++, prefix++)
    {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return 0;
    }

    return 1;
}

/* parse_bool_setting, plus 1 and 0 as for DOSBox's bool settings */
static int parse_bool(const char* v, int* out)
{
    static const char* const on[] = { "enabled", "true", "on", "yes", "1" };
    static const char* const off[] = { "disabled", "false", "off", "no", "none", "0" };

    for (size_t i = 0; i < sizeof(on) / sizeof(on[0]); i++)
    {
        if (str_ieq(v, on[i]))
        {
            *out = 1;
            return 1;
        }
    }

    for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++)
    {
        if (str_ieq(v, off[i]))
        {
            *out = 0;
            return 1;
        }
    }

    return 0;
}

/* has_true and has_false */
static int is_true(const char* v)
{
    int b;
    return parse_bool(v, &b) && b;
}

static int is_false(const char* v)
{
    int b;
    return parse_bool(v, &b) && !b;
}

/* parse_int: the whole text is the number */
static int parse_int(const char* v, int* out)
{
    char* end;

    if (!*v || isspace((unsigned char)*v))
        return 0;

    long n = strtol(v, &end, 10);
    if (*end || n < -1000000 || n > 1000000)
        return 0;

    *out = (int)n;
    return 1;
}

static int parse_float(const char* v, size_t len, float* out)
{
    char buf[32];
    char* end;

    if (len == 0 || len >= sizeof(buf) || isspace((unsigned char)*v))
        return 0;

    memcpy(buf, v, len);
    buf[len] = '\0';

    *out = strtof(buf, &end);
    return *end == '\0' && isfinite(*out);
}

/* parse_percentage_with_percent_sign: "N%" */
static int parse_percent(const char* v, size_t len, float* out)
{
    return len >= 2 && v[len - 1] == '%' && parse_float(v, len - 1, out);
}

/* "A% B%", separated by spaces */
static int parse_two_percents(const char* p, float* a, float* b)
{
    const char* parts[2] = { NULL, NULL };
    size_t lens[2] = { 0, 0 };
    int n = 0;

    while (*p)
    {
        while (*p == ' ' || *p == '\t')
            p++;

        if (!*p)
            break;

        if (n == 2)
            return 0;

        parts[n] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;

        lens[n] = (size_t)(p - parts[n]);
        n++;
    }

    return n == 2 && parse_percent(parts[0], lens[0], a) && parse_percent(parts[1], lens[1], b);
}

static int parse_int_in_range(const char* v, int min, int max, int* out)
{
    int n;

    if (!parse_int(v, &n) || n < min || n > max)
        return 0;

    *out = n;
    return 1;
}

/* WindowGeometry::ParseWindowSizeSetting's WxH and WxHpx forms (the viewport
 * setting doesn't take its percentage and named forms): two whole numbers
 * from 1 to 65535 separated by 'x' or ',' */
static int parse_size(const char* v, CRT_VIEWPORT* out)
{
    size_t len = strlen(v);
    int px = 0;

    if (len > 2 && tolower((unsigned char)v[len - 2]) == 'p' && tolower((unsigned char)v[len - 1]) == 'x')
    {
        px = 1;
        len -= 2;
    }

    char buf[32];
    if (len == 0 || len >= sizeof(buf))
        return 0;

    memcpy(buf, v, len);
    buf[len] = '\0';

    char* sep = NULL;
    for (char* p = buf; *p; p++)
    {
        if (*p == 'x' || *p == 'X' || *p == ',')
        {
            if (sep)
                return 0;

            sep = p;
        }
    }

    if (!sep)
        return 0;

    *sep = '\0';

    int w, h;
    if (!parse_int(buf, &w) || !parse_int(sep + 1, &h) || w <= 0 || h <= 0 || w > 65535 || h > 65535)
        return 0;

    out->mode = px ? CRT_VIEWPORT_LIMIT_PX : CRT_VIEWPORT_LIMIT;
    out->width = (float)w;
    out->height = (float)h;
    return 1;
}

/* parse_viewport_settings. The check against the desktop size is done in
 * crt_auto_calc_layout, where the desktop is known */
int crt_auto_parse_viewport(const char* v, CRT_VIEWPORT* out)
{
    CRT_VIEWPORT vp = { CRT_VIEWPORT_FIT, 0, 0 };

    if (starts_with_i(v, "relative"))
    {
        /* relative H% V% */
        const char* p = v + 8;
        float w, h;

        if ((*p != ' ' && *p != '\t') || !parse_two_percents(p, &w, &h))
            return 0;

        w /= 100.0f;
        h /= 100.0f;

        if (w < 0.1f || w > 2.0f || h < 0.1f || h > 2.0f)
            return 0;

        vp.mode = CRT_VIEWPORT_RELATIVE;
        vp.width = w;
        vp.height = h;
    }
    else if (str_ieq(v, "fit"))
    {
        vp.mode = CRT_VIEWPORT_FIT;
    }
    else if (!parse_size(v, &vp))
    {
        return 0;
    }

    *out = vp;
    return 1;
}

int crt_auto_parse_offset(const char* v, float* x, float* y)
{
    float dx, dy;

    if (!parse_two_percents(v, &dx, &dy))
        return 0;

    dx /= 100.0f;
    dy /= 100.0f;

    if (fabsf(dx) > CRT_AUTO_OFFSET_MAX || fabsf(dy) > CRT_AUTO_OFFSET_MAX)
        return 0;

    *x = dx;
    *y = dy;
    return 1;
}

/* The settings, with DOSBox Staging's defaults and the ranges of their
 * numbers (min = max = 0: not a number) */
static const struct
{
    const char* name;
    const char* value; /* the default, as text */
    int min, max;
} g_settings[] = {
    { "shader", "crt-auto" },
    { "aspect", "auto" },
    { "integer_scaling", "auto" },
    { "viewport", "fit" },
    { "viewport_offset", "0% 0%" },
    { "color_space", "srgb" },
    { "image_adjustments", "on" },
    { "crt_color_profile", "auto" },
    { "brightness", "45", 0, 100 },
    { "contrast", "65", 0, 100 },
    { "gamma", "0", -50, 50 },
    { "digital_contrast", "0", -50, 50 },
    { "black_level", "auto", 0, 100 },
    { "saturation", "0", -50, 50 },
    { "color_temperature", "auto", 3000, 10000 },
    { "color_temperature_luma_preserve", "0", 0, 100 },
    { "red_gain", "100", 0, 200 },
    { "green_gain", "100", 0, 200 },
    { "blue_gain", "100", 0, 200 },
};

int crt_auto_setting_count(void)
{
    return (int)(sizeof(g_settings) / sizeof(g_settings[0]));
}

const char* crt_auto_setting_name(int i)
{
    return i >= 0 && i < crt_auto_setting_count() ? g_settings[i].name : NULL;
}

const char* crt_auto_setting_default(int i)
{
    return i >= 0 && i < crt_auto_setting_count() ? g_settings[i].value : NULL;
}

int crt_auto_setting_range(int i, int* min, int* max)
{
    if (i < 0 || i >= crt_auto_setting_count() || g_settings[i].min == g_settings[i].max)
        return 0;

    *min = g_settings[i].min;
    *max = g_settings[i].max;
    return 1;
}

static int setting_index(const char* name)
{
    for (int i = 0; i < crt_auto_setting_count(); i++)
    {
        if (str_ieq(name, g_settings[i].name))
            return i;
    }

    return -1;
}

/* A number in a setting's range */
static int parse_setting_int(const char* name, const char* v, int* out)
{
    int min, max;

    if (!crt_auto_setting_range(setting_index(name), &min, &max))
        return 0;

    return parse_int_in_range(v, min, max, out);
}

/* Returns 0 for an invalid value, and changes nothing then */
static int parse_setting(CRT_AUTO_SETTINGS* s, const char* name, const char* v)
{
    if (str_ieq(name, "shader"))
    {
        for (int i = 0; i < CRT_SHADER_SETTING_COUNT; i++)
        {
            if (str_ieq(v, g_shader_settings[i]))
            {
                s->shader = (CRT_SHADER_SETTING)i;
                return 1;
            }
        }

        return 0;
    }

    if (str_ieq(name, "aspect"))
    {
        if (is_true(v) || str_ieq(v, "auto"))
            s->aspect = CRT_ASPECT_AUTO;
        else if (is_false(v) || str_ieq(v, "square-pixels"))
            s->aspect = CRT_ASPECT_SQUARE_PIXELS;
        else if (str_ieq(v, "stretch"))
            s->aspect = CRT_ASPECT_STRETCH;
        else
            return 0;

        return 1;
    }

    if (str_ieq(name, "integer_scaling"))
    {
        if (is_false(v))
            s->integer_scaling = CRT_INTEGER_SCALING_OFF;
        else if (str_ieq(v, "auto"))
            s->integer_scaling = CRT_INTEGER_SCALING_AUTO;
        else if (str_ieq(v, "vertical"))
            s->integer_scaling = CRT_INTEGER_SCALING_VERTICAL;
        else if (str_ieq(v, "horizontal"))
            s->integer_scaling = CRT_INTEGER_SCALING_HORIZONTAL;
        else
            return 0;

        return 1;
    }

    if (str_ieq(name, "viewport"))
        return crt_auto_parse_viewport(v, &s->viewport);

    if (str_ieq(name, "viewport_offset"))
        return crt_auto_parse_offset(v, &s->offset_x, &s->offset_y);

    if (str_ieq(name, "color_space"))
    {
        /* In the shader's order (DOSBox's ColorSpace enum) */
        static const char* const spaces[] = {
            "srgb", "dci-p3", "dci-p3-d65", "display-p3", "modern-p3", "adobe-rgb", "rec-2020"
        };

        for (int i = 0; i < (int)(sizeof(spaces) / sizeof(spaces[0])); i++)
        {
            if (str_ieq(v, spaces[i]))
            {
                s->color_space = i;
                return 1;
            }
        }

        return 0;
    }

    if (str_ieq(name, "image_adjustments"))
        return parse_bool(v, &s->image_adjustments);

    if (str_ieq(name, "crt_color_profile"))
    {
        /* In the shader's order: 0 none, 1 EBU, 2 P22, ... */
        static const char* const profiles[] = { "none", "ebu", "p22", "smpte-c", "philips", "trinitron" };

        if (str_ieq(v, "auto"))
        {
            s->crt_color_profile = CRT_AUTO_SETTING_AUTO;
            return 1;
        }

        if (is_false(v))
        {
            s->crt_color_profile = 0;
            return 1;
        }

        for (int i = 0; i < (int)(sizeof(profiles) / sizeof(profiles[0])); i++)
        {
            if (str_ieq(v, profiles[i]))
            {
                s->crt_color_profile = i;
                return 1;
            }
        }

        return 0;
    }

    if (str_ieq(name, "black_level"))
    {
        if (str_ieq(v, "auto"))
        {
            s->black_level = CRT_AUTO_SETTING_AUTO;
            return 1;
        }

        return parse_setting_int(name, v, &s->black_level);
    }

    if (str_ieq(name, "color_temperature"))
    {
        if (str_ieq(v, "auto"))
        {
            s->color_temperature = CRT_AUTO_SETTING_AUTO;
            return 1;
        }

        return parse_setting_int(name, v, &s->color_temperature);
    }

    /* Just a number; its range is g_settings' */
    static const struct
    {
        const char* name;
        size_t offset;
    } ints[] = {
        { "brightness", offsetof(CRT_AUTO_SETTINGS, brightness) },
        { "contrast", offsetof(CRT_AUTO_SETTINGS, contrast) },
        { "gamma", offsetof(CRT_AUTO_SETTINGS, gamma) },
        { "digital_contrast", offsetof(CRT_AUTO_SETTINGS, digital_contrast) },
        { "saturation", offsetof(CRT_AUTO_SETTINGS, saturation) },
        { "color_temperature_luma_preserve", offsetof(CRT_AUTO_SETTINGS, color_temperature_luma_preserve) },
        { "red_gain", offsetof(CRT_AUTO_SETTINGS, red_gain) },
        { "green_gain", offsetof(CRT_AUTO_SETTINGS, green_gain) },
        { "blue_gain", offsetof(CRT_AUTO_SETTINGS, blue_gain) },
    };

    for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++)
    {
        if (str_ieq(name, ints[i].name))
            return parse_setting_int(name, v, (int*)((char*)s + ints[i].offset));
    }

    return 0;
}

CRT_AUTO_SETTINGS crt_auto_default_settings(void)
{
    CRT_AUTO_SETTINGS s;
    memset(&s, 0, sizeof(s));

    for (int i = 0; i < crt_auto_setting_count(); i++)
        parse_setting(&s, g_settings[i].name, g_settings[i].value);

    return s;
}

int crt_auto_set(CRT_AUTO_SETTINGS* settings, const char* name, const char* value)
{
    int i = setting_index(name);

    if (i < 0)
        return 0;

    /* Leading and trailing spaces don't count */
    while (*value == ' ' || *value == '\t')
        value++;

    size_t len = strlen(value);
    while (len && (value[len - 1] == ' ' || value[len - 1] == '\t' || value[len - 1] == '\r' || value[len - 1] == '\n'))
        len--;

    char buf[64];
    if (len < sizeof(buf))
    {
        memcpy(buf, value, len);
        buf[len] = '\0';

        if (parse_setting(settings, g_settings[i].name, buf))
            return 1;
    }

    parse_setting(settings, g_settings[i].name, g_settings[i].value);
    return 0;
}


/* remap() in DOSBox's math_utils.h: invlerp, then std::lerp */
static float remap(float in_min, float in_max, float out_min, float out_max, float v)
{
    float t = (v - in_min) / (in_max - in_min);

    if ((out_min <= 0 && out_max >= 0) || (out_min >= 0 && out_max <= 0))
        return t * out_max + (1 - t) * out_min;

    if (t == 1)
        return out_max;

    float x = out_min + t * (out_max - out_min);

    if ((t > 1) == (out_max > out_min))
        return out_max < x ? x : out_max;

    return x < out_max ? x : out_max;
}

CRT_AUTO_COLOR crt_auto_vga_color(const CRT_AUTO_SETTINGS* settings)
{
    CRT_AUTO_SETTINGS defaults;
    const CRT_AUTO_SETTINGS* s = settings;

    if (!s)
    {
        defaults = crt_auto_default_settings();
        s = &defaults;
    }
    CRT_AUTO_COLOR c;

    c.color_space = s->color_space;
    c.enable_adjustments = s->image_adjustments ? 1 : 0;

    /* 'auto' for VGA (auto_image_adjustments.cpp): P22 phosphors */
    c.color_profile = s->crt_color_profile == CRT_AUTO_SETTING_AUTO ? CRT_COLOR_PROFILE_P22 : s->crt_color_profile;

    c.brightness = remap(0, 100, 0, 100, (float)s->brightness);
    c.contrast = remap(0, 100, 0, 100, (float)s->contrast);
    c.gamma = remap(-50, 50, -1, 1, (float)s->gamma);
    c.digital_contrast = remap(-50, 50, -2, 2, (float)s->digital_contrast);

    /* VGA_GetBlackLevelColor: neutral dark grey */
    c.black_level_color[0] = 40 / 255.0f;
    c.black_level_color[1] = 40 / 255.0f;
    c.black_level_color[2] = 40 / 255.0f;

    /* 'auto' for VGA: no black level boost (0, which DOSBox's halving for
     * the colour spaces below 2.6 gamma leaves at 0) */
    c.black_level = s->black_level == CRT_AUTO_SETTING_AUTO ? 0.0f : remap(0, 100, 0, 1, (float)s->black_level);

    c.saturation = remap(-50, 50, -1, 1, (float)s->saturation);

    /* 'auto' for VGA: 7800 K */
    c.color_temperature_kelvin =
        s->color_temperature == CRT_AUTO_SETTING_AUTO ? 7800.0f : (float)s->color_temperature;

    c.color_temperature_luma_preserve = remap(0, 100, 0, 1, (float)s->color_temperature_luma_preserve);
    c.red_gain = remap(0, 200, 0, 2, (float)s->red_gain);
    c.green_gain = remap(0, 200, 0, 2, (float)s->green_gain);
    c.blue_gain = remap(0, 200, 0, 2, (float)s->blue_gain);

    return c;
}

int crt_auto_profile_color_temperature(int profile)
{
    return profile == CRT_COLOR_PROFILE_PHILIPS || profile == CRT_COLOR_PROFILE_TRINITRON ? 6500 : 7800;
}

const CRT_AUTO_UNIFORM* crt_auto_color_uniform(int i)
{
    static const CRT_AUTO_UNIFORM uniforms[] = {
        { "COLOR_SPACE", CRT_AUTO_UNIFORM_INT, offsetof(CRT_AUTO_COLOR, color_space) },
        { "ENABLE_ADJUSTMENTS", CRT_AUTO_UNIFORM_INT, offsetof(CRT_AUTO_COLOR, enable_adjustments) },
        { "COLOR_PROFILE", CRT_AUTO_UNIFORM_INT, offsetof(CRT_AUTO_COLOR, color_profile) },
        { "BRIGHTNESS", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, brightness) },
        { "CONTRAST", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, contrast) },
        { "GAMMA", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, gamma) },
        { "DIGITAL_CONTRAST", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, digital_contrast) },
        { "BLACK_LEVEL_COLOR", CRT_AUTO_UNIFORM_VEC3, offsetof(CRT_AUTO_COLOR, black_level_color) },
        { "BLACK_LEVEL", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, black_level) },
        { "SATURATION", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, saturation) },
        { "COLOR_TEMPERATURE_KELVIN", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, color_temperature_kelvin) },
        { "COLOR_TEMPERATURE_LUMA_PRESERVE", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, color_temperature_luma_preserve) },
        { "RED_GAIN", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, red_gain) },
        { "GREEN_GAIN", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, green_gain) },
        { "BLUE_GAIN", CRT_AUTO_UNIFORM_FLOAT, offsetof(CRT_AUTO_COLOR, blue_gain) },
    };

    return i >= 0 && i < (int)(sizeof(uniforms) / sizeof(uniforms[0])) ? &uniforms[i] : NULL;
}
