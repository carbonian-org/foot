#pragma once

#include <stddef.h>

struct terminal;

/*
 * The kitty graphics protocol (APC G ... ST), the part that draws a
 * picture at the cursor: a=t (transmit), a=T (transmit and place),
 * a=p (place a transmitted picture), a=q (query), a=d (delete stored
 * pictures); f=100 (PNG), f=24/f=32 (raw RGB/RGBA, o=z compressed);
 * t=d (direct, chunked with m=1); c=/r= (cells to fit in); C=1.
 *
 * A placed picture becomes one of the terminal's sixel images, so it
 * scrolls, is overwritten, reflows and lives in the scrollback exactly
 * as a sixel does.
 *
 * 'cmd' is the APC string after its 'G', 'len' bytes, not terminated.
 */
void kitty_graphics_apc(struct terminal *term, const char *cmd, size_t len);
void kitty_graphics_fini(struct terminal *term);
