/*
 * config.def.h - compile-time defaults for vic.
 *
 * Copy to config.h (gitignored) and edit to taste, then `make`:
 *   cp src/config.def.h src/config.h
 *
 * Every value here is also reachable at runtime, via :set (see OPTS_STR in
 * vic.h) or via :run — this file only picks what a freshly started vic
 * begins with.
 */
#ifndef SRC_CONFIG_H
#define SRC_CONFIG_H

#include "term.h"

/* Boolean :set options, at startup: 1 = on, 0 = off. */
#define CFG_AUTOINDENT 0     /* ai   — indent a new line like the one above */
#define CFG_EXPANDTAB 0      /* et   — insert spaces instead of tabs */
#define CFG_FLASH 0          /* fl   — flash the screen instead of beeping */
#define CFG_IGNORECASE 0     /* ic   — case-insensitive search */
#define CFG_SHOWMATCH 0      /* sm   — briefly jump to a matching bracket */
#define CFG_NUMBER 1         /* nu   — show line numbers */
#define CFG_RELATIVENUMBER 1 /* rnu  — show relative line numbers */
#define CFG_UNDOFILE 0       /* uf   — persist undo history to disk */
#define CFG_SYNTAX 1         /* syn  — syntax highlighting */

/* :highlight — highlight the current line, at startup: 1 = on, 0 = off. */
#define CFG_HIGHLIGHT 0

/* :run color-escape — render SGR escape sequences in the document as colour
 * instead of as literal text; suppresses the syntax colorizer while on.
 *
 * BUG: if CFG_COLORESCAPE == 1, syntax colouring for C et al does not work.
 */
#define CFG_COLORESCAPE 0

/* ts — width of a tab stop, in columns (1-32). */
#define CFG_TABSTOP 8

/*
 * ar — in read-only mode, re-read the file whenever it changes on disk and
 * refresh the display.  The editor checks while it is idle, so a file being
 * appended to (a log, for example) can be watched as it grows.  The option
 * has no effect unless the buffer is read-only, which is the case under -R,
 * under -p, or when the file itself is not writable.
 */
#define CFG_AUTOREAD 0

/* ari — interval between those checks, in tenths of a second (1-600). */
#define CFG_AUTOREADINTERVAL 10

/*
 * cshp/cshpi/cshpe — cursor shape in Normal/Insert/Ex-command-line mode,
 * one of the CURSOR_STYLE_* constants (term.h): DEFAULT, BLINK_BLOCK,
 * BLOCK, BLINK_UNDERLINE, UNDERLINE, BLINK_PIPE, PIPE.
 */
#define CFG_CURSORSHAPE CURSOR_STYLE_BLINK_BLOCK
#define CFG_CURSORSHAPE_INSERT CURSOR_STYLE_BLINK_PIPE
#define CFG_CURSORSHAPE_EX CURSOR_STYLE_PIPE

#endif
