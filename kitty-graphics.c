#include "kitty-graphics.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

#include <png.h>
#include <zlib.h>
#include <pixman.h>
#include <tllist.h>

#define LOG_MODULE "kitty-graphics"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "base64.h"
#include "composed.h"
#include "debug.h"
#include "fdm.h"
#include "kitty-diacritics.h"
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

/* A chunked transfer with no chunk for this long is dropped */
#define TRANSFER_TIMEOUT_S 10

/*
 * The longest side of a picture, and of a placement, in pixels. A
 * constant: the sixel limits (term->sixel.max_*) are not used, as any
 * program may raise them with XTSMGRAPHICS. 10000 x 10000 x 4 bytes
 * fits a 32-bit size_t, and every size is checked for overflow anyway.
 */
#define MAX_SIDE 10000u

#define ERR_NOMEM "ENOMEM:out of memory"
#define ERR_TOO_LARGE "EINVAL:the picture is too large"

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

    bool has_quiet;           /* q was given */
    bool other_keys;          /* a key other than m and q was given */
};

struct picture {
    unsigned id;
    uint64_t seq;             /* when it was stored: the oldest go first */
    int width;
    int height;
    uint32_t *argb;           /* premultiplied a8r8g8b8 */
    bool opaque;

    /* A virtual placement (U=1): the cells its unicode placeholders cover */
    bool virtual_placement;
    unsigned vcols, vrows;

    /* The picture fitted into vcols x vrows cells of the cell size it was
     * made for; made when a placeholder is first drawn. Only the pixels
     * are shared: each render worker wraps them in a pixman image of its
     * own, as pixman images are not safe to use from several threads.
     * scaled_failed: it could not be made for that cell size */
    uint32_t *scaled_data;
    int scaled_cell_width, scaled_cell_height;
    bool scaled_failed;

    /* Bytes the scaled copy takes at the cell size of the placement; it
     * counts in the stored budget with the picture's own pixels */
    size_t reserved;
};

struct kitty_graphics {
    struct terminal *term;

    bool chunking;
    struct command first;     /* the first chunk's keys */
    char *payload;
    size_t len;
    size_t size;
    bool too_big;

    /* an abandoned chunked transfer is dropped after TRANSFER_TIMEOUT_S */
    int timer_fd;
    time_t last_chunk;        /* CLOCK_MONOTONIC seconds */

    tll(struct picture) pictures;  /* the oldest first */
};

/*
 * The pictures kept for a=p (and for placeholders) of all the terminals
 * of the process (foot --server's windows) share one budget,
 * tweak.kitty-graphics-max-stored-mb: past it the oldest picture goes,
 * whichever terminal it belongs to. Only the main thread changes them.
 */
static tll(struct kitty_graphics *) stores;
static size_t total_stored;
static uint64_t next_seq;

static struct kitty_graphics *
state(struct terminal *term)
{
    if (term->kitty_graphics == NULL) {
        struct kitty_graphics *k = xcalloc(1, sizeof(*k));
        k->term = term;
        k->timer_fd = -1;
        tll_push_back(stores, k);
        term->kitty_graphics = k;
    }
    return term->kitty_graphics;
}

/* The bytes of the picture's own pixels (argb) */
static size_t
pixel_bytes(const struct picture *pic)
{
    /* no overflow, even in 32 bits: both sides are at most MAX_SIDE */
    return (size_t)pic->width * pic->height * sizeof(uint32_t);
}

/* What the picture counts for in the stored budget: its pixels, and its
 * placeholders' scaled copy. At most 400 MB each, so no overflow */
static size_t
picture_bytes(const struct picture *pic)
{
    return pixel_bytes(pic) + pic->reserved;
}

static void
picture_free(struct picture *pic)
{
    free(pic->scaled_data);
    free(pic->argb);
}

/* Placeholders draw from the picture: they are drawn again when it changes */
static void
redraw_placeholders(struct terminal *term)
{
    term_damage_view(term);
    render_refresh(term);
}

/* Forget a picture (id 0: all); true if one had placeholders to redraw */
static bool
forget(struct kitty_graphics *k, unsigned id)
{
    bool redraw = false;

    tll_foreach(k->pictures, it) {
        if (id == 0 || it->item.id == id) {
            redraw |= it->item.virtual_placement;
            total_stored -= picture_bytes(&it->item);
            picture_free(&it->item);
            tll_remove(k->pictures, it);
        }
    }

    return redraw;
}

/* Forget the oldest picture of all the terminals */
static void
evict_oldest(void)
{
    struct kitty_graphics *oldest = NULL;

    tll_foreach(stores, it) {
        struct kitty_graphics *k = it->item;
        if (tll_length(k->pictures) > 0 &&
            (oldest == NULL ||
             tll_front(k->pictures).seq < tll_front(oldest->pictures).seq))
        {
            oldest = k;
        }
    }

    if (oldest == NULL)
        return;

    struct picture pic = tll_pop_front(oldest->pictures);
    total_stored -= picture_bytes(&pic);
    if (pic.virtual_placement)
        redraw_placeholders(oldest->term);
    picture_free(&pic);
}

void
kitty_graphics_fini(struct terminal *term)
{
    struct kitty_graphics *k = term->kitty_graphics;
    if (k == NULL)
        return;

    forget(k, 0);
    free(k->payload);

    if (k->timer_fd >= 0)
        fdm_del(term->fdm, k->timer_fd);

    tll_foreach(stores, it) {
        if (it->item == k)
            tll_remove(stores, it);
    }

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

        if (key == 'q')
            cmd->has_quiet = true;
        else if (key != 'm')
            cmd->other_keys = true;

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

/* a * b * c into *res; false if it does not fit in a size_t */
static bool
size_mul(size_t *res, size_t a, size_t b, size_t c)
{
    return !__builtin_mul_overflow(a, b, res) &&
           !__builtin_mul_overflow(*res, c, res);
}

/* Past MAX_SIDE, or the pixel budget (tweak.kitty-graphics-max-pixels) */
static bool
too_large(const struct terminal *term, uint64_t width, uint64_t height)
{
    return width == 0 || height == 0 || width > MAX_SIDE || height > MAX_SIDE ||
        width * height > term->conf->tweak.kitty_graphics_max_pixels;
}

/* RGB or RGBA (sRGB) to premultiplied a8r8g8b8, in linear light when
 * the terminal blends in linear light (as the sixel colours are); NULL
 * when out of memory */
static uint32_t *
to_argb(const struct terminal *term, const uint8_t *src, int width, int height,
        int channels, bool *opaque)
{
    const bool linear = wayl_do_linear_blending(term->wl, term->conf);
    size_t count, bytes;
    if (!size_mul(&count, width, height, 1) ||
        !size_mul(&bytes, count, sizeof(uint32_t), 1))
    {
        return NULL;
    }

    uint32_t *out = malloc(bytes);
    if (out == NULL)
        return NULL;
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

    /* the format first: the sizes below depend on it */
    if (cmd->format != 24 && cmd->format != 32 && cmd->format != 100)
        return "EINVAL:unsupported format";
    if (cmd->compression != '\0' && cmd->compression != 'z')
        return "EINVAL:unknown compression";

    if (cmd->compression == 'z') {
        if (cmd->format == 100)
            return "EINVAL:zlib-compressed PNG is not supported";
        if (cmd->width == 0 || cmd->height == 0)
            return "EINVAL:s and v are needed for raw pixels";
        if (too_large(term, cmd->width, cmd->height))
            return ERR_TOO_LARGE;

        size_t want;
        if (!size_mul(&want, cmd->width, cmd->height, cmd->format / 8) ||
            want > (uLongf)-1)
        {
            return ERR_TOO_LARGE;
        }

        uLongf got = want;
        inflated = malloc(want);
        if (inflated == NULL)
            return ERR_NOMEM;

        if (uncompress(inflated, &got, data, len) != Z_OK || got != want) {
            free(inflated);
            return "EINVAL:bad zlib data";
        }

        data = inflated;
        len = want;
    }

    switch (cmd->format) {
    case 24:
    case 32: {
        const int channels = cmd->format / 8;
        size_t want;

        if (cmd->width == 0 || cmd->height == 0)
            err = "EINVAL:s and v are needed for raw pixels";
        else if (too_large(term, cmd->width, cmd->height) ||
                 !size_mul(&want, cmd->width, cmd->height, channels))
        {
            err = ERR_TOO_LARGE;
        } else if (len != want)
            err = "EINVAL:the data does not match s and v";
        else {
            pic->width = cmd->width;
            pic->height = cmd->height;
            pic->argb = to_argb(term, data, pic->width, pic->height,
                                channels, &pic->opaque);
            if (pic->argb == NULL)
                err = ERR_NOMEM;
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

        size_t size;
        if (too_large(term, png.width, png.height) ||
            !size_mul(&size, png.width, png.height, 4))
        {
            png_image_free(&png);
            err = ERR_TOO_LARGE;
            break;
        }

        png.format = PNG_FORMAT_RGBA;
        uint8_t *rgba = malloc(size);
        if (rgba == NULL) {
            png_image_free(&png);
            err = ERR_NOMEM;
            break;
        }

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
        if (pic->argb == NULL)
            err = ERR_NOMEM;
        break;
    }
    }

    free(inflated);
    return err;
}

/*
 * The picture scaled into box_w x box_h pixels, keeping its aspect
 * ratio: centred, transparent around it. Sets *opaque when it fills the
 * box and has no transparency. The box is at most MAX_SIDE square; NULL
 * when out of memory.
 */
static uint32_t *
scale_into(const struct picture *pic, int box_w, int box_h, bool *opaque)
{
    xassert(box_w > 0 && box_h > 0);
    xassert(box_w <= (int)MAX_SIDE && box_h <= (int)MAX_SIDE);

    const double pw = pic->width, ph = pic->height;
    const double scale = min(box_w / pw, box_h / ph);
    const int w = min(box_w, max(1, (int)min(pw * scale + 0.5, (double)box_w)));
    const int h = min(box_h, max(1, (int)min(ph * scale + 0.5, (double)box_h)));
    const size_t stride = (size_t)pic->width * sizeof(uint32_t);

    uint32_t *out = calloc((size_t)box_w * box_h, sizeof(uint32_t));
    if (out == NULL)
        return NULL;

    pixman_image_t *src = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, pic->width, pic->height, pic->argb, stride);
    pixman_image_t *dst = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, box_w, box_h, out, box_w * sizeof(uint32_t));

    if (src == NULL || dst == NULL) {
        if (src != NULL)
            pixman_image_unref(src);
        if (dst != NULL)
            pixman_image_unref(dst);
        free(out);
        return NULL;
    }

    const double sx = pw / w, sy = ph / h;
    pixman_transform_t transform;
    pixman_transform_init_scale(
        &transform, pixman_double_to_fixed(sx), pixman_double_to_fixed(sy));
    pixman_image_set_transform(src, &transform);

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

    *opaque = pic->opaque && w == box_w && h == box_h;
    return out;
}

/*
 * The pixels to place: the picture as it is, or scaled into c x r
 * cells. With one of c and r the other follows the aspect ratio; with
 * both the picture is letterboxed. An error, or NULL with the pixels in
 * *pixels; with 'take', the picture's own pixels when they fit as they are.
 */
static const char *
fitted(const struct terminal *term, const struct command *cmd,
       struct picture *pic, bool take, uint32_t **pixels, int *width,
       int *height, bool *opaque)
{
    *pixels = NULL;

    if (cmd->cols == 0 && cmd->rows == 0) {
        if (take) {
            *pixels = pic->argb;
            pic->argb = NULL;
        } else {
            const size_t bytes = pixel_bytes(pic);
            uint32_t *copy = malloc(bytes);
            if (copy == NULL)
                return ERR_NOMEM;
            memcpy(copy, pic->argb, bytes);
            *pixels = copy;
        }
        *width = pic->width;
        *height = pic->height;
        *opaque = pic->opaque;
        return NULL;
    }

    /* in 64 bits and in doubles, each side checked before it becomes an int */
    const double pw = pic->width, ph = pic->height;
    const uint64_t cw = term->cell_width, ch = term->cell_height;
    double box_w, box_h;

    if (cmd->rows == 0) {
        box_w = (double)(cmd->cols * cw);
        box_h = ph * box_w / pw + 0.5;
    } else if (cmd->cols == 0) {
        box_h = (double)(cmd->rows * ch);
        box_w = pw * box_h / ph + 0.5;
    } else {
        box_w = (double)(cmd->cols * cw);
        box_h = (double)(cmd->rows * ch);
    }

    /* the upscale has the pictures' budget too */
    if (!(box_w >= 0. && box_w <= MAX_SIDE && box_h >= 0. && box_h <= MAX_SIDE) ||
        too_large(term, max(1, (int)box_w), max(1, (int)box_h)))
    {
        return "EINVAL:the placement is too large";
    }

    *width = max(1, (int)box_w);
    *height = max(1, (int)box_h);
    *pixels = scale_into(pic, *width, *height, opaque);
    return *pixels != NULL ? NULL : ERR_NOMEM;
}

/*
 * Draw the picture at the cursor. It goes in as a sixel image would
 * (sixel_unhook() takes the pixels from term->sixel.image), so it
 * scrolls with the text and is kept in the scrollback. The cursor ends
 * to the right of the picture on its last row, unless C=1.
 */
static const char *
place(struct terminal *term, const struct command *cmd, struct picture *pic,
      bool take)
{
    if (term->sixel.image.data != NULL)
        return "EBUSY:a sixel picture is being received";

    uint32_t *pixels;
    int width, height;
    bool opaque;
    const char *err = fitted(term, cmd, pic, take, &pixels, &width, &height, &opaque);
    if (err != NULL)
        return err;

    const struct coord cursor = term->grid->cursor.point;

    if (cmd->no_cursor) {
        /* C=1 does not scroll (as in kitty): what would be below the
         * bottom of the scrolling region (or of the screen) is cut */
        const int bottom = cursor.row < term->scroll_region.end
            ? term->scroll_region.end : term->rows;
        const int avail = max(1, bottom - cursor.row) * term->cell_height;
        height = min(height, avail);
    }

    if ((height + term->cell_height - 1) / term->cell_height > term->grid->num_rows) {
        /* sixel_unhook() would drop it */
        free(pixels);
        return "EINVAL:the picture is taller than the scrollback";
    }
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

/* Store the picture (it replaces one with its id), making room under the
 * shared budget; false (and the picture freed) if it alone is larger */
static bool
keep(struct terminal *term, struct kitty_graphics *k, struct picture pic)
{
    const size_t budget = term->conf->tweak.kitty_graphics_max_stored;
    const size_t bytes = picture_bytes(&pic);

    forget(k, pic.id);

    if (bytes > budget) {
        picture_free(&pic);
        return false;
    }

    while (total_stored > budget - bytes)
        evict_oldest();

    pic.seq = next_seq++;
    tll_push_back(k->pictures, pic);
    total_stored += bytes;
    return true;
}

static struct picture *
find(struct kitty_graphics *k, unsigned id)
{
    tll_foreach(k->pictures, it) {
        if (it->item.id == id)
            return &it->item;
    }
    return NULL;
}

/* Take a stored picture out of the store, without freeing it */
static struct picture
take_out(struct kitty_graphics *k, unsigned id)
{
    struct picture pic = {0};

    tll_foreach(k->pictures, it) {
        if (it->item.id == id) {
            pic = it->item;
            total_stored -= picture_bytes(&pic);
            tll_remove(k->pictures, it);
            break;
        }
    }

    return pic;
}

/*
 * A virtual placement (U=1): no drawing at the cursor; unicode
 * placeholders (U+10EEEE) in the text show the picture, fitted into
 * c x r cells (by default the cells the picture covers at its size).
 *
 * The cells, and the bytes of the scaled copy the placeholders draw from
 * (at the current cell size); an error if that copy would be past
 * MAX_SIDE or the pixel budget. c and r are the sender's: computed in
 * doubles, checked before they become integers.
 */
static const char *
virtual_size(const struct terminal *term, const struct picture *pic,
             unsigned cols, unsigned rows,
             unsigned *vcols, unsigned *vrows, size_t *reserved)
{
    const double cw = term->cell_width, ch = term->cell_height;
    const double pw = pic->width, ph = pic->height;
    double c = cols, r = rows;

    if (cols == 0 && rows == 0) {
        c = (double)((pic->width + term->cell_width - 1) / term->cell_width);
        r = (double)((pic->height + term->cell_height - 1) / term->cell_height);
    } else if (cols == 0)
        c = pw * r * ch / (ph * cw) + 0.5;
    else if (rows == 0)
        r = ph * c * cw / (pw * ch) + 0.5;

    if (!(c * cw <= MAX_SIDE && r * ch <= MAX_SIDE))
        return "EINVAL:the placement is too large";

    *vcols = max(1u, (unsigned)c);
    *vrows = max(1u, (unsigned)r);

    const uint64_t box_w = (uint64_t)*vcols * term->cell_width;
    const uint64_t box_h = (uint64_t)*vrows * term->cell_height;

    if (too_large(term, box_w, box_h))
        return "EINVAL:the placement is too large";

    *reserved = box_w * box_h * sizeof(uint32_t);
    return NULL;
}

static void
set_virtual(struct picture *pic, unsigned vcols, unsigned vrows, size_t reserved)
{
    pic->virtual_placement = true;
    pic->vcols = vcols;
    pic->vrows = vrows;
    pic->reserved = reserved;

    /* the scaled copy is made again for the new box */
    free(pic->scaled_data);
    pic->scaled_data = NULL;
    pic->scaled_failed = false;
}

static void
execute(struct terminal *term, struct kitty_graphics *k,
        const struct command *cmd, const uint8_t *data, size_t len)
{
    switch (cmd->action) {
    case 'd': {
        /* delete the stored pictures (what is on screen stays: phase 3) */
        bool redraw = false;
        if (cmd->delete_what == '\0' || cmd->delete_what == 'a' || cmd->delete_what == 'A')
            redraw = forget(k, 0);
        else if ((cmd->delete_what == 'i' || cmd->delete_what == 'I') && cmd->id != 0)
            redraw = forget(k, cmd->id);
        if (redraw)
            redraw_placeholders(term);
        return;
    }

    case 'p': {
        struct picture *pic = cmd->id != 0 ? find(k, cmd->id) : NULL;
        if (pic == NULL) {
            reply(term, cmd, "ENOENT:no such picture");
            return;
        }
        if (cmd->unicode) {
            unsigned vcols, vrows;
            size_t reserved;
            const char *err = virtual_size(
                term, pic, cmd->cols, cmd->rows, &vcols, &vrows, &reserved);

            if (err == NULL) {
                /* its size in the budget changes: it is stored again */
                struct picture moved = take_out(k, cmd->id);
                set_virtual(&moved, vcols, vrows, reserved);
                if (!keep(term, k, moved))
                    err = "ENOSPC:the picture is larger than the storage quota";
                redraw_placeholders(term);
            }

            reply(term, cmd, err != NULL ? err : "OK");
            return;
        }
        const char *err = place(term, cmd, pic, false);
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
        if (cmd->unicode && cmd->action == 'T' && cmd->id == 0) {
            reply(term, cmd, "EINVAL:a virtual placement (U=1) needs an id (i)");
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

        const bool virtual = cmd->action == 'T' && cmd->unicode;

        if (virtual) {
            unsigned vcols, vrows;
            size_t reserved;
            err = virtual_size(term, &pic, cmd->cols, cmd->rows, &vcols, &vrows, &reserved);
            if (err != NULL) {
                picture_free(&pic);
                reply(term, cmd, err);
                return;
            }
            set_virtual(&pic, vcols, vrows, reserved);
        } else if (cmd->action == 'T') {
            /* a picture that is not kept gives its pixels away */
            err = place(term, cmd, &pic, cmd->id == 0);
        }

        /* a picture sent again under the same id keeps its virtual
         * placement (if it still fits the budget), and its placeholders
         * are drawn again */
        bool redraw = virtual;
        if (cmd->id != 0) {
            const struct picture *old = find(k, cmd->id);
            if (old != NULL && old->virtual_placement) {
                redraw = true;
                unsigned vcols, vrows;
                size_t reserved;
                if (!virtual &&
                    virtual_size(term, &pic, old->vcols, old->vrows,
                                 &vcols, &vrows, &reserved) == NULL)
                {
                    set_virtual(&pic, vcols, vrows, reserved);
                }
            }
            if (!keep(term, k, pic) && err == NULL && (virtual || cmd->action == 't'))
                err = "ENOSPC:the picture is larger than the storage quota";
        } else
            picture_free(&pic);

        if (redraw)
            redraw_placeholders(term);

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
        size = min(size, MAX_PAYLOAD + 4);
        char *payload = realloc(k->payload, size);
        if (payload == NULL) {
            k->too_big = true;
            return;
        }
        k->payload = payload;
        k->size = size;
    }

    memcpy(&k->payload[k->len], data, len);
    k->len += len;
}

/* Forget the transfer in progress; a big payload's buffer is not kept */
static void
drop_transfer(struct kitty_graphics *k)
{
    k->chunking = false;
    k->len = 0;
    k->too_big = false;

    if (k->size > (1u << 20)) {
        free(k->payload);
        k->payload = NULL;
        k->size = 0;
    }
}

static time_t
now_s(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static void
arm_timer(struct kitty_graphics *k, time_t seconds)
{
    const struct itimerspec t = {.it_value = {.tv_sec = seconds}};
    if (timerfd_settime(k->timer_fd, 0, &t, NULL) < 0)
        LOG_ERRNO("failed to arm the kitty graphics transfer timer");
}

static bool
fdm_transfer_timeout(struct fdm *fdm, int fd, int events, void *data)
{
    struct kitty_graphics *k = data;

    uint64_t expirations;
    if (read(fd, &expirations, sizeof(expirations)) < 0 &&
        errno != EAGAIN && errno != EWOULDBLOCK)
    {
        LOG_ERRNO("failed to read the kitty graphics transfer timer");
    }

    if (!k->chunking)
        return true;

    const time_t idle = now_s() - k->last_chunk;
    if (idle >= TRANSFER_TIMEOUT_S) {
        LOG_DBG("dropping an abandoned chunked transfer");
        drop_transfer(k);
    } else
        arm_timer(k, TRANSFER_TIMEOUT_S - idle);

    return true;
}

/* A chunked transfer starts: its timeout runs */
static void
start_timer(struct terminal *term, struct kitty_graphics *k)
{
    k->last_chunk = now_s();

    if (k->timer_fd < 0) {
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (fd < 0) {
            LOG_ERRNO("failed to create the kitty graphics transfer timer");
            return;
        }
        if (!fdm_add(term->fdm, fd, EPOLLIN, &fdm_transfer_timeout, k)) {
            close(fd);
            return;
        }
        k->timer_fd = fd;
    }

    arm_timer(k, TRANSFER_TIMEOUT_S);
}

void
kitty_graphics_apc_too_long(struct terminal *term, const char *s, size_t len)
{
    struct kitty_graphics *k = state(term);
    struct command cmd = {.action = 't', .medium = 'd', .format = 32};
    const char *payload;
    size_t payload_len;

    /* the keys are at the start: they say whom to answer */
    parse(s, len, &cmd, &payload, &payload_len);
    if (k->chunking && cmd.id == 0 && cmd.number == 0) {
        const unsigned quiet = cmd.quiet;
        cmd = k->first;
        cmd.quiet = max(cmd.quiet, quiet);
    }

    drop_transfer(k);
    reply(term, &cmd, "EFBIG:the escape code is too long");
}

void
kitty_graphics_apc(struct terminal *term, const char *s, size_t len)
{
    struct kitty_graphics *k = state(term);
    struct command cmd = {.action = 't', .medium = 'd', .format = 32};
    const char *payload;
    size_t payload_len;

    if (!parse(s, len, &cmd, &payload, &payload_len)) {
        drop_transfer(k);
        reply(term, &cmd, "EINVAL:bad control data");
        return;
    }

    if (k->chunking) {
        if (cmd.other_keys) {
            /* not a chunk: a new command; the unfinished transfer is
             * dropped, so that it cannot answer for this one */
            LOG_DBG("dropping an unfinished chunked transfer");
            drop_transfer(k);
        } else {
            /* a later chunk: only its m and q count */
            const struct command chunk = cmd;
            cmd = k->first;
            cmd.more = chunk.more;
            if (chunk.has_quiet)
                cmd.quiet = chunk.quiet;
            k->last_chunk = now_s();
        }
    }

    append(k, payload, payload_len);

    if (cmd.more) {
        if (!k->chunking) {
            k->chunking = true;
            k->first = cmd;
            start_timer(term, k);
        }
        return;
    }

    if (k->too_big) {
        drop_transfer(k);
        reply(term, &cmd, "EFBIG:the payload is too large");
        return;
    }

    uint8_t *data = NULL;
    size_t data_len = 0;
    const bool have_payload = k->len > 0;

    if (have_payload) {
        /* base64_decode() wants whole quads: pad what a client left unpadded */
        while (k->len % 4 != 0)
            k->payload[k->len++] = '=';
        k->payload[k->len] = '\0';

        data = (uint8_t *)base64_decode(k->payload, &data_len);
    }

    drop_transfer(k);

    if (have_payload && data == NULL) {
        reply(term, &cmd, "EINVAL:bad base64 data");
        return;
    }

    execute(term, k, &cmd, data, data_len);
    free(data);
}

/*
 * Unicode placeholders. A cell whose character is U+10EEEE shows a
 * piece of a picture with a virtual placement: its foreground colour is
 * the picture's id (24-bit colour, or a 256-colour index), its first
 * diacritic the row, the second the column, the third the id's most
 * significant byte. A missing value follows the placeholder on the left
 * with the same id: the same row, the next column, the same top byte.
 */
#define PLACEHOLDER 0x10EEEEu

static int
diacritic_value(char32_t c)
{
    size_t lo = 0, hi = ALEN(kitty_diacritics);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (kitty_diacritics[mid] < c)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < ALEN(kitty_diacritics) && kitty_diacritics[lo] == c ? (int)lo : -1;
}

/* A placeholder cell's own values; -1 where its diacritic is missing */
struct mark {
    uint32_t id;
    int row, col, msb;
};

static bool
read_cell(const struct terminal *term, const struct cell *cell, struct mark *m)
{
    const char32_t *marks = NULL;
    size_t count = 0;

    if (cell->wc >= CELL_COMB_CHARS_LO && cell->wc <= CELL_COMB_CHARS_HI) {
        const struct composed *c = composed_lookup(
            term->composed, cell->wc - CELL_COMB_CHARS_LO);
        if (c == NULL || c->count == 0 || c->chars[0] != PLACEHOLDER)
            return false;
        marks = &c->chars[1];
        count = c->count - 1;
    } else if (cell->wc != PLACEHOLDER)
        return false;

    m->id = cell->attrs.fg_src == COLOR_DEFAULT ? 0 : cell->attrs.fg;
    m->row = count > 0 ? diacritic_value(marks[0]) : -1;
    m->col = count > 1 ? diacritic_value(marks[1]) : -1;
    m->msb = count > 2 ? diacritic_value(marks[2]) : -1;
    return true;
}

bool
kitty_graphics_is_placeholder(const struct terminal *term, const struct cell *cell)
{
    struct mark m;
    return read_cell(term, cell, &m);
}

/* The picture, row and column of the placeholder at 'col', the missing
 * values taken from the run of placeholders on its left */
static void
resolve(const struct terminal *term, const struct row *row, int col,
        uint32_t *id, int *prow, int *pcol)
{
    struct mark m, left;
    int start = col;

    /*
     * Back to where the run starts mattering: a placeholder with all
     * three values, or one whose left neighbour is not a placeholder of
     * the same picture, owes nothing to the cells on its left. So a row
     * of placeholders that all carry their row and column is not read
     * again from its start for each cell (that was quadratic per row).
     */
    read_cell(term, &row->cells[col], &m);
    while (start > 0 && col - start < 4096 &&
           !(m.row >= 0 && m.col >= 0 && m.msb >= 0) &&
           read_cell(term, &row->cells[start - 1], &left) && left.id == m.id)
    {
        start--;
        m = left;
    }

    uint32_t prev_id = 0;
    int prev_row = 0, prev_col = -1, prev_msb = 0;
    bool have_prev = false;

    for (int c = start; c <= col; c++) {
        read_cell(term, &row->cells[c], &m);

        const bool chained = have_prev && m.id == prev_id;
        const int r = m.row >= 0 ? m.row : chained ? prev_row : 0;
        const int cc = m.col >= 0 ? m.col : chained && r == prev_row ? prev_col + 1 : 0;
        const int msb = m.msb >= 0 ? m.msb : chained ? prev_msb : 0;

        prev_id = m.id;
        prev_row = r;
        prev_col = cc;
        prev_msb = msb;
        have_prev = true;
    }

    /* the third diacritic is a byte: past 255 it names no picture */
    *id = prev_msb <= 0xff ? prev_id | (uint32_t)prev_msb << 24 : 0;
    *prow = prev_row;
    *pcol = prev_col;
}

void
kitty_graphics_draw_placeholder(struct terminal *term, pixman_image_t *pix,
                                const struct row *row, int col, int x, int y)
{
    struct kitty_graphics *k = term->kitty_graphics;
    if (k == NULL)
        return;

    uint32_t id;
    int prow, pcol;
    resolve(term, row, col, &id, &prow, &pcol);

    struct picture *pic = id != 0 ? find(k, id) : NULL;
    if (pic == NULL || !pic->virtual_placement ||
        (unsigned)prow >= pic->vrows || (unsigned)pcol >= pic->vcols)
    {
        return;
    }

    const int cw = term->cell_width, ch = term->cell_height;

    /* the cell size may have grown since the placement was made (its
     * budget was checked then): past the budget, nothing is drawn */
    const uint64_t box_w64 = (uint64_t)pic->vcols * cw;
    const uint64_t box_h64 = (uint64_t)pic->vrows * ch;
    if (too_large(term, box_w64, box_h64))
        return;

    const int box_w = box_w64, box_h = box_h64;

    /* render workers draw cells in parallel: the first one makes the
     * scaled pixels, under the lock the box drawing glyphs use. If they
     * cannot be made, no worker tries again until the cell size changes */
    mtx_lock(&term->render.workers.lock);
    if (pic->scaled_cell_width != cw || pic->scaled_cell_height != ch ||
        (pic->scaled_data == NULL && !pic->scaled_failed))
    {
        free(pic->scaled_data);
        bool opaque;
        pic->scaled_data = scale_into(pic, box_w, box_h, &opaque);
        pic->scaled_failed = pic->scaled_data == NULL;
        pic->scaled_cell_width = cw;
        pic->scaled_cell_height = ch;
    }
    uint32_t *data = pic->scaled_data;
    mtx_unlock(&term->render.workers.lock);

    if (data == NULL)
        return;

    pixman_image_t *src = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, box_w, box_h, data, box_w * sizeof(uint32_t));
    pixman_image_composite32(
        PIXMAN_OP_OVER, src, NULL, pix, pcol * cw, prow * ch, 0, 0,
        x, y, cw, ch);
    pixman_image_unref(src);
}
