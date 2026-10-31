/*
 * Regression tests for kitty-graphics.c (the kitty graphics protocol):
 * the proofs of concept of the review of phase 1 (C1, H1, H2, H3, M1,
 * M3, L1, L4, L6) and of phase 2 (unicode placeholders), driven through
 * the real kitty-graphics.c with the terminal stubbed out.
 *
 * Each case runs in a child process: one that crashes or aborts (as the
 * old code did) fails, as does one that gets the wrong reply. The child
 * exits 0 only when every check of the case holds.
 *
 * KG_OLD_API: built against a kitty-graphics.c without
 * kitty_graphics_apc_too_long() (the old code, to show the failures).
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <unistd.h>
#include <sys/wait.h>

#include <pixman.h>
#include <zlib.h>

#include "../composed.h"
#include "../config.h"
#include "../fdm.h"
#include "../kitty-diacritics.h"
#include "../kitty-graphics.h"
#include "../render.h"
#include "../sixel.h"
#include "../terminal.h"
#include "../wayland.h"

/* --- stubs for what kitty-graphics.c uses of the terminal --- */

static char replies[65536];
static size_t replies_len;
static int placed, placed_width, placed_height;
static int fdm_adds, fdm_dels;

bool
wayl_do_linear_blending(const struct wayland *wayl, const struct config *conf)
{
    return false;
}

bool
term_to_slave(struct terminal *term, const void *data, size_t len)
{
    const unsigned char *d = data;

    /* a reply is ESC _ G ... ESC \, printable in between */
    if (len < 5 || d[0] != 0x1b || d[1] != '_' || d[2] != 'G' ||
        d[len - 2] != 0x1b || d[len - 1] != '\\')
        abort();
    for (size_t i = 3; i < len - 2; i++) {
        if (d[i] < 0x20 || d[i] >= 0x7f)
            abort();
    }

    if (replies_len + len - 4 + 1 < sizeof(replies)) {
        /* kept without the ESC _ and ESC \, one per line */
        memcpy(&replies[replies_len], d + 2, len - 4);
        replies_len += len - 4;
        replies[replies_len++] = '\n';
        replies[replies_len] = '\0';
    }
    return true;
}

void
term_cursor_to(struct terminal *term, int row, int col)
{
    if (row < 0 || col < 0 || row >= term->rows || col >= term->cols)
        abort();
    term->grid->cursor.point.row = row;
    term->grid->cursor.point.col = col;
}

void
sixel_unhook(struct terminal *term)
{
    /* touch both ends of the buffer: ASan checks its size */
    const int w = term->sixel.image.width, h = term->sixel.image.height;
    if (w <= 0 || h <= 0)
        abort();

    volatile uint32_t sum = 0;
    const uint32_t *p = term->sixel.image.data;
    sum += p[0];
    sum += p[(size_t)w * h - 1];
    (void)sum;

    free(term->sixel.image.data);
    term->sixel.image.data = NULL;
    placed++;
    placed_width = w;
    placed_height = h;
}

void term_damage_view(struct terminal *term) {}
void render_refresh(struct terminal *term) {}

bool
fdm_add(struct fdm *fdm, int fd, int events, fdm_fd_handler_t handler, void *data)
{
    fdm_adds++;
    return true;
}

bool
fdm_del(struct fdm *fdm, int fd)
{
    fdm_dels++;
    close(fd);
    return true;
}

/* --- a terminal: 80x24 cells of 10x20 pixels, 32 rows of grid --- */

static struct config conf;

static struct terminal *
new_term(void)
{
    struct terminal *term = calloc(1, sizeof(*term));
    struct grid *grid = calloc(1, sizeof(*grid));

    conf.tweak.kitty_graphics = true;
    conf.tweak.kitty_graphics_max_pixels = 4096 * 4096;
    conf.tweak.kitty_graphics_max_stored = 64 << 20;

    term->conf = &conf;
    term->grid = grid;
    grid->num_rows = 32;
    term->rows = 24;
    term->cols = 80;
    term->cell_width = 10;
    term->cell_height = 20;
    term->scroll_region.start = 0;
    term->scroll_region.end = 24;
    term->sixel.max_width = SIXEL_MAX_WIDTH;
    term->sixel.max_height = SIXEL_MAX_HEIGHT;
    mtx_init(&term->render.workers.lock, mtx_plain);
    return term;
}

static void
free_term(struct terminal *term)
{
    kitty_graphics_fini(term);
    mtx_destroy(&term->render.workers.lock);
    free(term->grid);
    free(term);
}

/* --- helpers --- */

static int failures;

static void
check(bool ok, const char *fmt, ...)
{
    if (ok)
        return;

    va_list va;
    va_start(va, fmt);
    fprintf(stderr, "    FAILED: ");
    vfprintf(stderr, fmt, va);
    fprintf(stderr, "\n");
    va_end(va);
    failures++;
}

static void
apc(struct terminal *term, const char *s)
{
    kitty_graphics_apc(term, s, strlen(s));
}

/* base64, padded (base64_encode() wants whole triplets) */
static char *
b64_encode(const uint8_t *data, size_t len)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc((len + 2) / 3 * 4 + 1);
    size_t o = 0;

    for (size_t i = 0; i < len; i += 3) {
        const uint32_t v = (uint32_t)data[i] << 16 |
            (i + 1 < len ? (uint32_t)data[i + 1] << 8 : 0) |
            (i + 2 < len ? data[i + 2] : 0);
        out[o++] = alphabet[v >> 18 & 63];
        out[o++] = alphabet[v >> 12 & 63];
        out[o++] = i + 1 < len ? alphabet[v >> 6 & 63] : '=';
        out[o++] = i + 2 < len ? alphabet[v & 63] : '=';
    }
    out[o] = '\0';
    return out;
}

/* An APC with a binary payload, base64-encoded */
static void
apc_data(struct terminal *term, const char *keys, const uint8_t *data, size_t len)
{
    char *b64 = b64_encode(data, len);
    size_t n = strlen(keys) + 1 + strlen(b64) + 1;
    char *s = malloc(n);
    snprintf(s, n, "%s;%s", keys, b64);
    apc(term, s);
    free(s);
    free(b64);
}

static void
clear_replies(void)
{
    replies_len = 0;
    replies[0] = '\0';
}

static void
expect_replies(const char *expected)
{
    check(strcmp(replies, expected) == 0,
          "replies were \"%s\", expected \"%s\"", replies, expected);
}

/* zlib of 'len' zero bytes, made in pieces */
static uint8_t *
zlib_zeros(size_t len, size_t *out_len)
{
    z_stream z = {0};
    deflateInit(&z, 9);

    static uint8_t zeros[1 << 16];
    size_t cap = len / 500 + 1024;
    uint8_t *out = malloc(cap);
    z.next_out = out;
    z.avail_out = cap;

    while (len > 0) {
        const size_t n = len < sizeof(zeros) ? len : sizeof(zeros);
        z.next_in = zeros;
        z.avail_in = n;
        len -= n;
        while (z.avail_in > 0)
            deflate(&z, Z_NO_FLUSH);
    }
    while (deflate(&z, Z_FINISH) != Z_STREAM_END)
        ;

    *out_len = z.total_out;
    deflateEnd(&z);
    return out;
}

/* --- phase 1 --- */

/* C1: XTSMGRAPHICS raised the sixel geometry; on 32 bits w*h*4 wrapped
 * to 131072 and to_argb() wrote 4 GB past a 128 KiB buffer */
static void
poc_c1_32bit_wrap(void)
{
    struct terminal *term = new_term();
    term->sixel.max_width = term->sixel.max_height = 40000;

    const size_t len = 131072;
    uint8_t *data = calloc(1, len);
    apc_data(term, "a=T,i=1,f=32,s=32768,v=32769", data, len);
    free(data);

    expect_replies("Gi=1;EINVAL:the picture is too large\n");
    check(placed == 0, "a picture was placed");
    free_term(term);
}

/* H1: f was not checked before the zlib buffer, w*h*(f/8), was made:
 * xmalloc() of ~5 TB aborted the process */
static void
poc_h1_huge_f(void)
{
    struct terminal *term = new_term();
    apc(term, "a=t,f=4000000000,o=z,s=100,v=100,i=1;eJwDAAAAAAE=");
    expect_replies("Gi=1;EINVAL:unsupported format\n");
    free_term(term);
}

/* H2: c * cell_width wrapped into a negative int: xcalloc() aborted */
static void
poc_h2_c_wrap(void)
{
    struct terminal *term = new_term();
    apc(term, "a=T,i=1,f=24,s=1,v=1,c=4294967295;AAAA");
    apc(term, "a=T,i=2,f=24,s=1,v=1,r=4294967295;AAAA");
    apc(term, "a=T,i=3,f=24,s=1,v=1,c=4294967295,r=4294967295;AAAA");
    expect_replies("Gi=1;EINVAL:the placement is too large\n"
                   "Gi=2;EINVAL:the placement is too large\n"
                   "Gi=3;EINVAL:the placement is too large\n");
    check(placed == 0, "a picture was placed");
    free_term(term);
}

/* H3: with the sixel geometry raised, multi-GB allocations on 64 bits */
static void
poc_h3_raised_geometry(void)
{
    struct terminal *term = new_term();
    term->sixel.max_width = term->sixel.max_height = 100000;

    size_t zlen;
    uint8_t *z = zlib_zeros(0, &zlen);
    apc_data(term, "a=t,i=1,f=32,o=z,s=60000,v=60000", z, zlen);
    free(z);

    apc(term, "a=t,i=2,f=24,s=1,v=1;AAAA");
    apc(term, "a=p,i=2,c=100000,r=100000");

    expect_replies("Gi=1;EINVAL:the picture is too large\n"
                   "Gi=2;OK\n"
                   "Gi=2;EINVAL:the placement is too large\n");
    check(placed == 0, "a picture was placed");
    free_term(term);
}

/* M1: a zlib bomb: 100 MB of pixels from ~100 KB, past the pixel budget */
static void
poc_m1_zlib_bomb(void)
{
    struct terminal *term = new_term();
    size_t zlen;
    uint8_t *z = zlib_zeros((size_t)5000 * 5000 * 4, &zlen);
    apc_data(term, "a=T,i=1,f=32,o=z,s=5000,v=5000", z, zlen);
    free(z);

    expect_replies("Gi=1;EINVAL:the picture is too large\n");
    check(placed == 0, "a picture was placed");
    free_term(term);
}

/* M1: a 21-byte a=p scaled a 1x1 picture to 10000x10000 (400 MB) */
static void
poc_m1_upscale(void)
{
    struct terminal *term = new_term();
    apc(term, "a=t,i=1,f=24,s=1,v=1;AAAA");
    apc(term, "a=p,i=1,c=1000,r=500");
    expect_replies("Gi=1;OK\n"
                   "Gi=1;EINVAL:the placement is too large\n");
    check(placed == 0, "a picture was placed");

    /* within the budget, it still works */
    clear_replies();
    apc(term, "a=p,i=1,c=10,r=5");
    expect_replies("Gi=1;OK\n");
    check(placed == 1 && placed_width == 100 && placed_height == 100,
          "placed %d pictures, %dx%d, expected one, 100x100",
          placed, placed_width, placed_height);
    free_term(term);
}

/* M3: an abandoned chunked transfer answered the next command */
static void
poc_m3_abandoned_transfer(void)
{
    struct terminal *term = new_term();
    apc(term, "a=T,i=7,f=24,s=1,v=1,m=1;AA");
    apc(term, "a=q,i=31,s=1,v=1,f=24;AAAA");
    expect_replies("Gi=31;OK\n");
    check(fdm_adds == 1, "the transfer timer was not set up");

    /* a real chunked transfer still works, its q from a later chunk */
    clear_replies();
    apc(term, "a=T,i=8,f=24,s=2,v=1,m=1;AAAA");
    apc(term, "m=1;AAAA");
    apc(term, "m=0");
    expect_replies("Gi=8;OK\n");
    check(placed == 1, "the chunked picture was not placed");

    free_term(term);
    check(fdm_dels == 1, "the transfer timer was not removed");
}

/* L1: C=1 at the bottom scrolled; it now cuts the picture instead */
static void
poc_l1_no_cursor_does_not_scroll(void)
{
    struct terminal *term = new_term();
    term->grid->cursor.point.row = 23;
    apc(term, "a=T,i=1,f=24,s=1,v=1,C=1,c=3,r=3;AAAA");
    expect_replies("Gi=1;OK\n");
    check(placed == 1 && placed_height == 20,
          "placed %d pictures, %d pixels tall; expected one, 20 (one row)",
          placed, placed_height);
    check(term->grid->cursor.point.row == 23, "the cursor moved");
    free_term(term);
}

/* L6: a picture taller than the grid was dropped but answered OK */
static void
poc_l6_taller_than_grid(void)
{
    struct terminal *term = new_term();
    apc(term, "a=T,i=1,f=24,s=1,v=1,r=50;AAAA");
    expect_replies("Gi=1;EINVAL:the picture is taller than the scrollback\n");
    check(placed == 0, "a picture was placed");
    free_term(term);
}

/* L4/M1: the stored budget is shared by the terminals of a process */
static void
poc_l4_shared_budget(void)
{
    struct terminal *a = new_term();
    struct terminal *b = new_term();
    conf.tweak.kitty_graphics_max_stored = 1 << 20;

    /* 400x400x4 = 640 KB each: the second evicts the first */
    const size_t len = 400 * 400 * 3;
    uint8_t *data = calloc(1, len);
    apc_data(a, "a=t,i=1,f=24,s=400,v=400", data, len);
    apc_data(b, "a=t,i=2,f=24,s=400,v=400", data, len);

    /* larger than the whole budget: not kept */
    const size_t big = 600 * 600 * 3;
    uint8_t *bigdata = calloc(1, big);
    apc_data(b, "a=t,i=3,f=24,s=600,v=600", bigdata, big);
    free(bigdata);
    free(data);

    apc(a, "a=p,i=1");
    apc(b, "a=p,i=2");
    expect_replies("Gi=1;OK\n"
                   "Gi=2;OK\n"
                   "Gi=3;ENOSPC:the picture is larger than the storage quota\n"
                   "Gi=1;ENOENT:no such picture\n"
                   "Gi=2;OK\n");
    free_term(a);
    free_term(b);
}

/* An APC string longer than the parser keeps is answered, the transfer
 * in progress dropped */
static void
too_long_apc(void)
{
#if !defined(KG_OLD_API)
    struct terminal *term = new_term();
    apc(term, "a=T,i=9,f=24,s=1,v=1,m=1;AA");
    const char *s = "m=1;AAAAAAAA";
    kitty_graphics_apc_too_long(term, s, strlen(s));
    apc(term, "a=q,i=31,s=1,v=1,f=24;AAAA");
    expect_replies("Gi=9;EFBIG:the escape code is too long\n"
                   "Gi=31;OK\n");
    free_term(term);
#endif
}

/* Basic cases: replies, as in kitty */
static void
basics(void)
{
    struct terminal *term = new_term();
    apc(term, "a=q,i=31,s=1,v=1,f=24;AAAA");
    apc(term, "a=q,i=32,q=1,s=1,v=1,f=24;AAAA");
    apc(term, "a=T,i=2,f=100,t=f;L2V0Yy9wYXNzd2Q=");
    apc(term, "a=f,i=3");
    apc(term, "a=p,i=99");
    apc(term, "a=T,i=4,s=x;");
    apc(term, "a=T,i=4,f=24,s=1,v=1;A*AA");
    apc(term, "a=T,i=5,f=24,s=2,v=2;AAAA");
    apc(term, "a=T,f=24,s=1,v=1;AAAA");
    expect_replies("Gi=31;OK\n"
                   "Gi=2;EINVAL:only direct transmission (t=d) is supported\n"
                   "Gi=3;EINVAL:unknown action\n"
                   "Gi=99;ENOENT:no such picture\n"
                   "Gi=4;EINVAL:bad control data\n"
                   "Gi=4;EINVAL:bad base64 data\n"
                   "Gi=5;EINVAL:the data does not match s and v\n");
    check(placed == 1, "placed %d pictures, expected 1", placed);
    free_term(term);
}

/* --- phase 2: unicode placeholders --- */

static uint32_t next_key = 1;

/* A placeholder cell: U+10EEEE, its id as a 24-bit colour, and n of
 * row, column, id byte as diacritics */
static struct cell
placeholder(struct terminal *term, uint32_t id, int n, const int values[])
{
    struct cell cell = {.wc = 0x10EEEE};
    cell.attrs.fg_src = COLOR_RGB;
    cell.attrs.fg = id;

    if (n > 0) {
        struct composed *c = calloc(1, sizeof(*c));
        c->chars = calloc(n + 1, sizeof(char32_t));
        c->chars[0] = 0x10EEEE;
        for (int i = 0; i < n; i++)
            c->chars[i + 1] = kitty_diacritics[values[i]];
        c->count = n + 1;
        c->width = 1;
        c->key = next_key++;
        composed_insert(&term->composed, c);
        cell.wc = CELL_COMB_CHARS_LO + c->key;
    }
    return cell;
}

/* The colour a placeholder cell is drawn with (its top left pixel) */
static uint32_t
draw(struct terminal *term, struct row *row, int col)
{
    uint32_t px[10 * 20] = {0};
    pixman_image_t *pix = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, 10, 20, px, 10 * sizeof(uint32_t));
    kitty_graphics_draw_placeholder(term, pix, row, col, 0, 0);
    pixman_image_unref(pix);
    return px[0];
}

/* A 20x20 picture, left half red, right half blue: two cells */
static void
send_two_cell_picture(struct terminal *term, unsigned id, const char *extra)
{
    uint8_t rgb[20 * 20 * 3];
    for (int y = 0; y < 20; y++) {
        for (int x = 0; x < 20; x++) {
            uint8_t *p = &rgb[(y * 20 + x) * 3];
            p[0] = x < 10 ? 0xff : 0;
            p[1] = 0;
            p[2] = x < 10 ? 0 : 0xff;
        }
    }
    char keys[128];
    snprintf(keys, sizeof(keys), "a=T,U=1,i=%u,f=24,s=20,v=20%s", id, extra);
    apc_data(term, keys, rgb, sizeof(rgb));
}

static void
placeholders_draw(void)
{
    struct terminal *term = new_term();
    send_two_cell_picture(term, 0x123456, ",c=2,r=1");
    expect_replies("Gi=1193046;OK\n");
    check(placed == 0, "a virtual placement drew at the cursor");

    struct cell cells[7];
    cells[0] = placeholder(term, 0x123456, 2, (int[]){0, 0});  /* row 0 col 0 */
    cells[1] = placeholder(term, 0x123456, 1, (int[]){0});     /* col inferred: 1 */
    cells[2] = placeholder(term, 0x123456, 2, (int[]){0, 1});  /* explicit col 1 */
    cells[3] = placeholder(term, 0x654321, 2, (int[]){0, 0});  /* no such picture */
    cells[4] = placeholder(term, 0x123456, 0, NULL);           /* chain broken: col 0 */
    cells[5] = placeholder(term, 0x123456, 3, (int[]){0, 1, 5}); /* id byte 5: another id */
    cells[6] = placeholder(term, 0x123456, 3, (int[]){0, 1, 260}); /* id byte past 255 */
    struct row row = {.cells = cells};

    check(kitty_graphics_is_placeholder(term, &cells[0]), "not a placeholder");
    check(draw(term, &row, 0) == 0xffff0000, "col 0: 0x%08x, not red", draw(term, &row, 0));
    check(draw(term, &row, 1) == 0xff0000ff, "col 1 (inferred): 0x%08x, not blue", draw(term, &row, 1));
    check(draw(term, &row, 2) == 0xff0000ff, "col 1 (explicit): 0x%08x, not blue", draw(term, &row, 2));
    check(draw(term, &row, 3) == 0, "unknown id: 0x%08x, drawn", draw(term, &row, 3));
    check(draw(term, &row, 4) == 0xffff0000, "after another id: 0x%08x, not red", draw(term, &row, 4));
    check(draw(term, &row, 5) == 0, "id byte 5: 0x%08x, drawn", draw(term, &row, 5));
    check(draw(term, &row, 6) == 0, "id byte 260: 0x%08x, drawn", draw(term, &row, 6));

    /* deleted: nothing is drawn */
    apc(term, "a=d,d=i,i=1193046");
    check(draw(term, &row, 0) == 0, "deleted picture drawn");

    free_term(term);
}

/* P2-1: c/r of a virtual placement were not bounded: the scaled copy was
 * allocated in a render worker with xcalloc() (int overflow: abort) */
static void
poc_p1_virtual_c_wrap(void)
{
    struct terminal *term = new_term();
    apc(term, "a=T,U=1,i=5,f=24,s=1,v=1,c=4294967295,r=1;AAAA");
    apc(term, "a=T,U=1,i=6,f=24,s=1,v=1,r=4294967295;AAAA");
    apc(term, "a=t,i=7,f=24,s=1,v=1;AAAA");
    apc(term, "a=p,U=1,i=7,c=1000,r=500");
    expect_replies("Gi=5;EINVAL:the placement is too large\n"
                   "Gi=6;EINVAL:the placement is too large\n"
                   "Gi=7;OK\n"
                   "Gi=7;EINVAL:the placement is too large\n");

    struct cell cells[1];
    cells[0] = placeholder(term, 5, 2, (int[]){0, 0});
    struct row row = {.cells = cells};
    check(draw(term, &row, 0) == 0, "drawn");
    cells[0] = placeholder(term, 7, 2, (int[]){0, 0});
    check(draw(term, &row, 0) == 0, "drawn");

    free_term(term);
}

/* P2-2: the scaled copies did not count in the stored budget: each 1x1
 * picture with a large c x r cost up to 400 MB when drawn */
static void
poc_p2_scaled_copies_budget(void)
{
    struct terminal *term = new_term();

    /* 400x199 cells of 10x20 = 4000x3980 pixels, just under 64 MiB:
     * one at a time */
    for (unsigned id = 1; id <= 4; id++) {
        char s[128];
        snprintf(s, sizeof(s), "a=T,U=1,i=%u,f=24,s=1,v=1,c=400,r=199,q=1;AAAA", id);
        apc(term, s);
    }
    apc(term, "a=p,U=1,i=1,c=1,r=1");
    apc(term, "a=p,U=1,i=4,c=2,r=1");

    /* placed at the cursor too: only its own pixels are copied, not its
     * reserved bytes (found by the fuzzer: a heap overflow) */
    apc(term, "a=p,i=4");
    expect_replies("Gi=1;ENOENT:no such picture\n"
                   "Gi=4;OK\n"
                   "Gi=4;OK\n");
    check(placed == 1 && placed_width == 1 && placed_height == 1,
          "placed %d pictures, %dx%d, expected one, 1x1",
          placed, placed_width, placed_height);
    free_term(term);
}

/* Re-sending a picture keeps its placement; a=p,U=1 resizes it */
static void
placeholders_resend(void)
{
    struct terminal *term = new_term();
    send_two_cell_picture(term, 9, ",c=2,r=1");
    send_two_cell_picture(term, 9, "");  /* a=T,U=1 again: default size */
    apc(term, "a=p,U=1,i=9,c=2,r=1");

    struct cell cells[2];
    cells[0] = placeholder(term, 9, 2, (int[]){0, 0});
    cells[1] = placeholder(term, 9, 2, (int[]){0, 1});
    struct row row = {.cells = cells};
    check(draw(term, &row, 0) == 0xffff0000, "col 0 not red");
    check(draw(term, &row, 1) == 0xff0000ff, "col 1 not blue");
    expect_replies("Gi=9;OK\nGi=9;OK\nGi=9;OK\n");
    free_term(term);
}

/* --- the runner --- */

static const struct {
    const char *name;
    void (*fn)(void);
} cases[] = {
    {"basics", &basics},
    {"C1: 32-bit size wrap after XTSMGRAPHICS", &poc_c1_32bit_wrap},
    {"H1: f=4000000000 with o=z", &poc_h1_huge_f},
    {"H2: c/r=4294967295", &poc_h2_c_wrap},
    {"H3: raised sixel geometry", &poc_h3_raised_geometry},
    {"M1: zlib bomb", &poc_m1_zlib_bomb},
    {"M1: a=p upscale", &poc_m1_upscale},
    {"M3: abandoned chunked transfer", &poc_m3_abandoned_transfer},
    {"L1: C=1 at the bottom", &poc_l1_no_cursor_does_not_scroll},
    {"L6: taller than the grid", &poc_l6_taller_than_grid},
    {"L4: shared stored budget", &poc_l4_shared_budget},
    {"too long APC", &too_long_apc},
    {"placeholders: drawing", &placeholders_draw},
    {"P2-1: virtual placement c/r wrap", &poc_p1_virtual_c_wrap},
    {"P2-2: scaled copies in the budget", &poc_p2_scaled_copies_budget},
    {"placeholders: re-sent picture", &placeholders_resend},
};

int
main(int argc, char **argv)
{
    int failed = 0;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc > 1 && strstr(cases[i].name, argv[1]) == NULL)
            continue;

        fflush(stdout);
        fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }

        if (pid == 0) {
            cases[i].fn();
            fflush(stderr);
            _exit(failures > 0 ? 1 : 0);
        }

        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;

        if (WIFSIGNALED(status)) {
            printf("FAIL %s: crashed (signal %d)\n", cases[i].name, WTERMSIG(status));
            failed++;
        } else if (WEXITSTATUS(status) != 0) {
            printf("FAIL %s (exit %d)\n", cases[i].name, WEXITSTATUS(status));
            failed++;
        } else
            printf("ok   %s\n", cases[i].name);
    }

    return failed > 0 ? 1 : 0;
}
