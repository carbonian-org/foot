#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <pixman.h>

struct cell;
struct row;
struct terminal;

/*
 * The kitty graphics protocol (APC G ... ST): a=t (transmit), a=T
 * (transmit and place), a=p (place a transmitted picture), a=q (query),
 * a=d (delete stored pictures); f=100 (PNG), f=24/f=32 (raw RGB/RGBA,
 * o=z compressed); t=d (direct, chunked with m=1); c=/r= (cells to fit
 * in); C=1; and virtual placements (U=1) shown by unicode placeholders.
 *
 * A placed picture becomes one of the terminal's sixel images, so it
 * scrolls, is overwritten, reflows and lives in the scrollback exactly
 * as a sixel does.
 *
 * 'cmd' is the APC string after its 'G', 'len' bytes, not terminated.
 */
#if defined(FOOT_KITTY_GRAPHICS)

void kitty_graphics_apc(struct terminal *term, const char *cmd, size_t len);

/* An APC G string longer than the parser keeps: 'cmd' is its start. The
 * transfer in progress is dropped, and the sender answered with EFBIG */
void kitty_graphics_apc_too_long(struct terminal *term, const char *cmd, size_t len);

void kitty_graphics_fini(struct terminal *term);

/* Unicode placeholders (U+10EEEE): render_cell() draws the picture's
 * piece instead of a glyph */
bool kitty_graphics_is_placeholder(const struct terminal *term, const struct cell *cell);
void kitty_graphics_draw_placeholder(struct terminal *term, pixman_image_t *pix,
                                     const struct row *row, int col, int x, int y);

#else /* built without the kitty graphics protocol (meson -Dkitty-graphics) */

static inline void
kitty_graphics_apc(struct terminal *term, const char *cmd, size_t len) {}
static inline void
kitty_graphics_apc_too_long(struct terminal *term, const char *cmd, size_t len) {}
static inline void kitty_graphics_fini(struct terminal *term) {}
static inline bool
kitty_graphics_is_placeholder(const struct terminal *term, const struct cell *cell)
{
    return false;
}
static inline void
kitty_graphics_draw_placeholder(struct terminal *term, pixman_image_t *pix,
                                const struct row *row, int col, int x, int y) {}

#endif
