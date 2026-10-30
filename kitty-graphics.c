#include "kitty-graphics.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <png.h>
#include <zlib.h>
#include <pixman.h>
#include <tllist.h>

#define LOG_MODULE "kitty-graphics"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "base64.h"
#include "debug.h"
#include "render.h"
#include "sixel.h"
#include "srgb.h"
#include "terminal.h"
#include "util.h"
#include "wayland.h"
#include "xmalloc.h"
#include "xsnprintf.h"

/* The base64 payload of one picture (all its chunks) */
#define MAX_PAYLOAD ((size_t)64 << 20)

/* What the pictures kept for a=p may take, decoded; the oldest go first */
#define MAX_STORED ((size_t)256 << 20)

struct command {
    char action;              /* a: t (default), T, p, q, d */
    char medium;              /* t: d (direct) is the only one */
    char compression;         /* o: '\0', or z (zlib) */
    char delete_what;         /* d: a, A, i, I (others ignored) */
    unsigned format;          /* f: 32 (default), 24, 100 */
    unsigned width, height;   /* s, v: a raw picture's size */
    unsigned id;              /* i */
    unsigned number;          /* I */
    unsigned placement;       /* p */
    unsigned quiet;           /* q: 1 no OK, 2 no errors either */
    unsigned cols, rows;      /* c, r: the cells to fit the picture in */
    unsigned no_cursor;       /* C=1: the cursor does not move */
    unsigned unicode;         /* U=1: unicode placeholders */
    unsigned more;            /* m=1: more chunks follow */
};

struct picture {
    unsigned id;
    int width;
    int height;
    uint32_t *argb;           /* premultiplied a8r8g8b8 */
    bool opaque;
};

struct kitty_graphics {
    bool chunking;
    struct command first;     /* the first chunk's keys */
    char *payload;
    size_t len;
    size_t size;
    bool too_big;

    tll(struct picture) pictures;
    size_t stored;            /* bytes the pictures take */
};

static struct kitty_graphics *
state(struct terminal *term)
{
    if (term->kitty_graphics == NULL)
        term->kitty_graphics = xcalloc(1, sizeof(*term->kitty_graphics));
    return term->kitty_graphics;
}

static size_t
picture_bytes(const struct picture *pic)
{
    return (size_t)pic->width * pic->height * sizeof(uint32_t);
}

static void
forget(struct kitty_graphics *k, unsigned id)
{
    tll_foreach(k->pictures, it) {
        if (id == 0 || it->item.id == id) {
            k->stored -= picture_bytes(&it->item);
            free(it->item.argb);
            tll_remove(k->pictures, it);
        }
    }
}

void
kitty_graphics_fini(struct terminal *term)
{
    struct kitty_graphics *k = term->kitty_graphics;
    if (k == NULL)
        return;

    forget(k, 0);
    free(k->payload);
    free(k);
    term->kitty_graphics = NULL;
}

/* key=value[,key=value...][;payload] */
static bool
parse(const char *s, size_t len, struct command *cmd,
      const char **payload, size_t *payload_len)
{
    const char *end = s + len;
    const char *semi = memchr(s, ';', len);
    const char *keys_end = semi != NULL ? semi : end;

    *payload = semi != NULL ? semi + 1 : end;
    *payload_len = end - *payload;

    for (const char *p = s; p < keys_end;) {
        const char *comma = memchr(p, ',', keys_end - p);
        const char *item_end = comma != NULL ? comma : keys_end;

        if (item_end - p < 3 || p[1] != '=')
            return false;

        const char key = p[0];
        const char *v = p + 2;
        const size_t vlen = item_end - v;

        switch (key) {
        case 'a': case 't': case 'o': case 'd':
            if (vlen != 1)
                return false;
            if (key == 'a') cmd->action = v[0];
            else if (key == 't') cmd->medium = v[0];
            else if (key == 'o') cmd->compression = v[0];
            else cmd->delete_what = v[0];
            break;

        default: {
            /* numbers; z, H and V may be negative (and are not used) */
            const bool may_be_negative = key == 'z' || key == 'H' || key == 'V';
            size_t i = may_be_negative && vlen > 1 && v[0] == '-' ? 1 : 0;
            unsigned long n = 0;

            if (vlen == 0 || vlen > 11)
                return false;
            for (; i < vlen; i++) {
                if (v[i] < '0' || v[i] > '9')
                    return false;
                n = n * 10 + (unsigned long)(v[i] - '0');
            }
            if (n > UINT_MAX)
                return false;

            switch (key) {
            case 'f': cmd->format = n; break;
            case 's': cmd->width = n; break;
            case 'v': cmd->height = n; break;
            case 'i': cmd->id = n; break;
            case 'I': cmd->number = n; break;
            case 'p': cmd->placement = n; break;
            case 'q': cmd->quiet = n; break;
            case 'c': cmd->cols = n; break;
            case 'r': cmd->rows = n; break;
            case 'C': cmd->no_cursor = n; break;
            case 'U': cmd->unicode = n; break;
            case 'm': cmd->more = n; break;
            default: break;  /* x y w h X Y z S O P Q H V: accepted, not used */
            }
            break;
        }
        }

        p = item_end + 1;
    }

    return true;
}

/* Responses go only to commands with an id (i or I), as in kitty */
static void
reply(struct terminal *term, const struct command *cmd, const char *msg)
{
    const bool ok = strcmp(msg, "OK") == 0;

    if (cmd->id == 0 && cmd->number == 0)
        return;
    if ((ok && cmd->quiet >= 1) || (!ok && cmd->quiet >= 2))
        return;

    char buf[256];
    size_t n;

    if (cmd->id == 0)
        n = xsnprintf(buf, sizeof(buf), "\033_GI=%u;%s\033\\", cmd->number, msg);
    else if (cmd->placement != 0)
        n = xsnprintf(buf, sizeof(buf), "\033_Gi=%u,p=%u;%s\033\\",
                      cmd->id, cmd->placement, msg);
    else
        n = xsnprintf(buf, sizeof(buf), "\033_Gi=%u;%s\033\\", cmd->id, msg);

    term_to_slave(term, buf, n);
}

static bool
too_large(const struct terminal *term, unsigned width, unsigned height)
{
    return width == 0 || height == 0 ||
        width > term->sixel.max_width || height > term->sixel.max_height;
}

/* RGB or RGBA (sRGB) to premultiplied a8r8g8b8, in linear light when
 * the terminal blends in linear light (as the sixel colours are) */
static uint32_t *
to_argb(const struct terminal *term, const uint8_t *src, int width, int height,
        int channels, bool *opaque)
{
    const bool linear = wayl_do_linear_blending(term->wl, term->conf);
    const size_t count = (size_t)width * height;
    uint32_t *out = xmalloc(count * sizeof(uint32_t));
    bool all_opaque = true;

    for (size_t i = 0; i < count; i++, src += channels) {
        unsigned r = src[0], g = src[1], b = src[2];
        const unsigned a = channels == 4 ? src[3] : 0xff;

        if (linear) {
            r = srgb_decode_8_to_8(r);
            g = srgb_decode_8_to_8(g);
            b = srgb_decode_8_to_8(b);
        }

        if (a != 0xff) {
            all_opaque = false;
            r = (r * a + 127) / 255;
            g = (g * a + 127) / 255;
            b = (b * a + 127) / 255;
        }

        out[i] = a << 24 | r << 16 | g << 8 | b;
    }

    *opaque = all_opaque;
    return out;
}

/* The picture's pixels from the decoded payload; NULL, or an error */
static const char *
decode(const struct terminal *term, const struct command *cmd,
       const uint8_t *data, size_t len, struct picture *pic)
{
    uint8_t *inflated = NULL;
    const char *err = NULL;

    if (cmd->compression == 'z') {
        if (cmd->format == 100)
            return "EINVAL:zlib-compressed PNG is not supported";
        if (cmd->width == 0 || cmd->height == 0)
            return "EINVAL:s and v are needed for raw pixels";
        if (too_large(term, cmd->width, cmd->height))
            return "EINVAL:the picture is too large";

        uLongf want = (uLongf)cmd->width * cmd->height * (cmd->format / 8);
        uLongf got = want;
        inflated = xmalloc(want);

        if (uncompress(inflated, &got, data, len) != Z_OK || got != want) {
            free(inflated);
            return "EINVAL:bad zlib data";
        }

        data = inflated;
        len = want;
    } else if (cmd->compression != '\0')
        return "EINVAL:unknown compression";

    switch (cmd->format) {
    case 24:
    case 32: {
        const int channels = cmd->format / 8;

        if (cmd->width == 0 || cmd->height == 0)
            err = "EINVAL:s and v are needed for raw pixels";
        else if (too_large(term, cmd->width, cmd->height))
            err = "EINVAL:the picture is too large";
        else if (len != (size_t)cmd->width * cmd->height * channels)
            err = "EINVAL:the data does not match s and v";
        else {
            pic->width = cmd->width;
            pic->height = cmd->height;
            pic->argb = to_argb(term, data, pic->width, pic->height,
                                channels, &pic->opaque);
        }
        break;
    }

    case 100: {
        png_image png;
        memset(&png, 0, sizeof(png));
        png.version = PNG_IMAGE_VERSION;

        if (!png_image_begin_read_from_memory(&png, data, len)) {
            err = "EBADPNG:not a PNG";
            break;
        }

        if (too_large(term, png.width, png.height)) {
            png_image_free(&png);
            err = "EINVAL:the picture is too large";
            break;
        }

        png.format = PNG_FORMAT_RGBA;
        uint8_t *rgba = xmalloc(PNG_IMAGE_SIZE(png));

        if (!png_image_finish_read(&png, NULL, rgba, 0, NULL)) {
            free(rgba);
            png_image_free(&png);
            err = "EBADPNG:the PNG cannot be decoded";
            break;
        }

        pic->width = png.width;
        pic->height = png.height;
        pic->argb = to_argb(term, rgba, pic->width, pic->height, 4, &pic->opaque);
        free(rgba);
        break;
    }

    default:
        err = "EINVAL:unsupported format";
        break;
    }

    free(inflated);
    return err;
}

/*
 * The pixels to place: the picture as it is, or scaled into c x r
 * cells. With one of c and r the other follows the aspect ratio; with
 * both the picture is letterboxed (centred, transparent around it).
 */
static uint32_t *
fitted(const struct terminal *term, const struct command *cmd,
       const struct picture *pic, int *width, int *height, bool *opaque)
{
    const size_t stride = (size_t)pic->width * sizeof(uint32_t);

    if (cmd->cols == 0 && cmd->rows == 0) {
        uint32_t *copy = xmalloc(stride * pic->height);
        memcpy(copy, pic->argb, stride * pic->height);
        *width = pic->width;
        *height = pic->height;
        *opaque = pic->opaque;
        return copy;
    }

    const double pw = pic->width, ph = pic->height;
    int box_w, box_h, w, h;

    if (cmd->rows == 0) {
        box_w = w = cmd->cols * term->cell_width;
        box_h = h = max(1, (int)(ph * w / pw + 0.5));
    } else if (cmd->cols == 0) {
        box_h = h = cmd->rows * term->cell_height;
        box_w = w = max(1, (int)(pw * h / ph + 0.5));
    } else {
        box_w = cmd->cols * term->cell_width;
        box_h = cmd->rows * term->cell_height;
        const double scale = min(box_w / pw, box_h / ph);
        w = max(1, (int)(pw * scale + 0.5));
        h = max(1, (int)(ph * scale + 0.5));
    }

    box_w = min(box_w, (int)term->sixel.max_width);
    box_h = min(box_h, (int)term->sixel.max_height);
    w = min(w, box_w);
    h = min(h, box_h);

    uint32_t *out = xcalloc((size_t)box_w * box_h, sizeof(uint32_t));
    pixman_image_t *src = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, pic->width, pic->height, pic->argb, stride);
    pixman_image_t *dst = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, box_w, box_h, out, box_w * sizeof(uint32_t));

    const double sx = pw / w, sy = ph / h;
    pixman_transform_t scale;
    pixman_transform_init_scale(
        &scale, pixman_double_to_fixed(sx), pixman_double_to_fixed(sy));
    pixman_image_set_transform(src, &scale);

    if (sx > 1. || sy > 1.) {
        /* shrinking: average the source pixels each output pixel covers */
        int n_params;
        pixman_fixed_t *params = pixman_filter_create_separable_convolution(
            &n_params,
            pixman_double_to_fixed(max(sx, 1.)), pixman_double_to_fixed(max(sy, 1.)),
            PIXMAN_KERNEL_LINEAR, PIXMAN_KERNEL_LINEAR,
            PIXMAN_KERNEL_BOX, PIXMAN_KERNEL_BOX, 4, 4);
        pixman_image_set_filter(
            src, PIXMAN_FILTER_SEPARABLE_CONVOLUTION, params, n_params);
        free(params);
    } else
        pixman_image_set_filter(src, PIXMAN_FILTER_BILINEAR, NULL, 0);

    pixman_image_composite32(
        PIXMAN_OP_SRC, src, NULL, dst, 0, 0, 0, 0,
        (box_w - w) / 2, (box_h - h) / 2, w, h);

    pixman_image_unref(src);
    pixman_image_unref(dst);

    *width = box_w;
    *height = box_h;
    *opaque = pic->opaque && w == box_w && h == box_h;
    return out;
}

/*
 * Draw the picture at the cursor. It goes in as a sixel image would
 * (sixel_unhook() takes the pixels from term->sixel.image), so it
 * scrolls with the text and is kept in the scrollback. The cursor ends
 * to the right of the picture on its last row, unless C=1.
 */
static const char *
place(struct terminal *term, const struct command *cmd, const struct picture *pic)
{
    if (term->sixel.image.data != NULL)
        return "EBUSY:a sixel picture is being received";

    int width, height;
    bool opaque;
    uint32_t *pixels = fitted(term, cmd, pic, &width, &height, &opaque);

    const struct coord cursor = term->grid->cursor.point;
    const bool scrolling = term->sixel.scrolling;
    const bool cursor_right = term->sixel.cursor_right_of_graphics;
    const bool transparent_bg = term->sixel.transparent_bg;
    const pixman_format_code_t fmt = term->sixel.pixman_fmt;

    term->sixel.image.data = pixels;
    term->sixel.image.p = NULL;
    term->sixel.image.width = width;
    term->sixel.image.height = height;
    term->sixel.image.alloc_height = height;
    term->sixel.image.bottom_pixel = 0;
    term->sixel.pos = (struct coord){0, height};
    term->sixel.pan = 1;
    term->sixel.pad = 1;
    term->sixel.transparent_bg = !opaque;
    term->sixel.scrolling = true;
    term->sixel.cursor_right_of_graphics = true;
    term->sixel.pixman_fmt = PIXMAN_a8r8g8b8;

    sixel_unhook(term);

    term->sixel.scrolling = scrolling;
    term->sixel.cursor_right_of_graphics = cursor_right;
    term->sixel.transparent_bg = transparent_bg;
    term->sixel.pixman_fmt = fmt;

    if (cmd->no_cursor)
        term_cursor_to(term, min(cursor.row, term->rows - 1), cursor.col);

    return NULL;
}

static void
keep(struct kitty_graphics *k, struct picture pic)
{
    forget(k, pic.id);
    tll_push_back(k->pictures, pic);
    k->stored += picture_bytes(&pic);

    while (k->stored > MAX_STORED && tll_length(k->pictures) > 1) {
        struct picture old = tll_pop_front(k->pictures);
        k->stored -= picture_bytes(&old);
        free(old.argb);
    }
}

static const struct picture *
find(const struct kitty_graphics *k, unsigned id)
{
    tll_foreach(k->pictures, it) {
        if (it->item.id == id)
            return &it->item;
    }
    return NULL;
}

static void
execute(struct terminal *term, struct kitty_graphics *k,
        const struct command *cmd, const uint8_t *data, size_t len)
{
    switch (cmd->action) {
    case 'd':
        /* delete the stored pictures (what is on screen stays: phase 3) */
        if (cmd->delete_what == '\0' || cmd->delete_what == 'a' || cmd->delete_what == 'A')
            forget(k, 0);
        else if ((cmd->delete_what == 'i' || cmd->delete_what == 'I') && cmd->id != 0)
            forget(k, cmd->id);
        return;

    case 'p': {
        if (cmd->unicode) {
            reply(term, cmd, "EINVAL:unicode placeholders are not supported yet");
            return;
        }
        const struct picture *pic = find(k, cmd->id);
        if (cmd->id == 0 || pic == NULL) {
            reply(term, cmd, "ENOENT:no such picture");
            return;
        }
        const char *err = place(term, cmd, pic);
        reply(term, cmd, err != NULL ? err : "OK");
        return;
    }

    case 't':
    case 'T':
    case 'q': {
        if (cmd->medium != 'd') {
            reply(term, cmd, "EINVAL:only direct transmission (t=d) is supported");
            return;
        }
        if (cmd->id != 0 && cmd->number != 0) {
            reply(term, cmd, "EINVAL:i and I together");
            return;
        }
        if (cmd->number != 0) {
            reply(term, cmd, "EINVAL:picture numbers (I) are not supported");
            return;
        }
        if (cmd->unicode) {
            reply(term, cmd, "EINVAL:unicode placeholders are not supported yet");
            return;
        }

        struct picture pic = {.id = cmd->id};
        const char *err = decode(term, cmd, data, len, &pic);
        if (err != NULL) {
            reply(term, cmd, err);
            return;
        }

        if (cmd->action == 'q') {
            free(pic.argb);
            reply(term, cmd, "OK");
            return;
        }

        if (cmd->action == 'T')
            err = place(term, cmd, &pic);

        if (cmd->id != 0)
            keep(k, pic);
        else
            free(pic.argb);

        reply(term, cmd, err != NULL ? err : "OK");
        return;
    }

    default:
        reply(term, cmd, "EINVAL:unknown action");
        return;
    }
}

static void
append(struct kitty_graphics *k, const char *data, size_t len)
{
    if (k->too_big || len == 0)
        return;

    if (k->len + len > MAX_PAYLOAD) {
        k->too_big = true;
        return;
    }

    if (k->len + len + 4 > k->size) {   /* room for padding and the NUL */
        size_t size = max(k->size * 2, (size_t)4096);
        while (size < k->len + len + 4)
            size *= 2;
        k->payload = xrealloc(k->payload, size);
        k->size = size;
    }

    memcpy(&k->payload[k->len], data, len);
    k->len += len;
}

void
kitty_graphics_apc(struct terminal *term, const char *s, size_t len)
{
    struct kitty_graphics *k = state(term);
    struct command cmd = {.action = 't', .medium = 'd', .format = 32};
    const char *payload;
    size_t payload_len;

    if (!parse(s, len, &cmd, &payload, &payload_len)) {
        k->chunking = false;
        k->len = 0;
        k->too_big = false;
        reply(term, &cmd, "EINVAL:bad control data");
        return;
    }

    if (k->chunking) {
        /* a later chunk: only its m (and q) count */
        const unsigned more = cmd.more;
        cmd = k->first;
        cmd.more = more;
    }

    append(k, payload, payload_len);

    if (cmd.more) {
        if (!k->chunking) {
            k->chunking = true;
            k->first = cmd;
        }
        return;
    }

    k->chunking = false;

    if (k->too_big) {
        k->too_big = false;
        k->len = 0;
        reply(term, &cmd, "EFBIG:the payload is too large");
        return;
    }

    uint8_t *data = NULL;
    size_t data_len = 0;

    if (k->len > 0) {
        /* base64_decode() wants whole quads: pad what a client left unpadded */
        while (k->len % 4 != 0)
            k->payload[k->len++] = '=';
        k->payload[k->len] = '\0';

        data = (uint8_t *)base64_decode(k->payload, &data_len);
        k->len = 0;

        if (data == NULL) {
            reply(term, &cmd, "EINVAL:bad base64 data");
            return;
        }
    }

    /* a big payload's buffer is not kept around */
    if (k->size > (1u << 20)) {
        free(k->payload);
        k->payload = NULL;
        k->size = 0;
    }

    execute(term, k, &cmd, data, data_len);
    free(data);
}
