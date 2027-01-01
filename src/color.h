/*
 * color.h - syntax highlighting interface.
 *
 * A colorizer is a state machine called once per character.  The integer
 * state persists across characters and across lines so that multi-line
 * constructs (block comments, continued preprocessor lines) are handled
 * correctly.
 *
 * Adding a new colorizer:
 *   1. Implement a colorize_fn and a struct colorizer.
 *   2. Add its pointer to the table in color.c.
 *
 * The state machine must treat '\n' as a character so that it can reset
 * line-sensitive state (line comments, BOL detection for preprocessor).
 */
#ifndef COLOR_H
#define COLOR_H

/* Text attribute codes — one per byte in the attrs[] array. */
#define ATTR_NORMAL 0
#define ATTR_COMMENT 1
#define ATTR_STRING 2
#define ATTR_PREPROC 3
#define ATTR_KEYWORD 4
#define ATTR_NUMBER 5
#define ATTR_ITALIC 6
#define ATTR_COUNT 7

/*
 * colorize_fn - scan one line and fill a per-byte attribute array.
 *
 * state  incoming state (0 = start-of-file)
 * line   pointer to first byte of the line (not null-terminated)
 * len    number of bytes in the line (excluding the newline)
 * attrs  OUTPUT: attrs[i] = ATTR_* for line[i].  May be NULL when the
 *        caller only needs the returned state (pre-scan of invisible lines).
 *
 * Returns the new state to be passed for the next line.
 */
typedef int (*colorize_fn)(int state, const char *line, int len,
                           char *attrs);

struct colorizer {
	const char *name;
	const char *const
	    *extensions; /* NULL-terminated list, e.g. {".c",".h",NULL} */
	const char *const
	    *basenames; /* NULL-terminated list, e.g. {"Dockerfile",NULL}; may be NULL */
	colorize_fn colorize;
	int tabstop; /* 0 = use global default */
};

/*
 * colorizer_find - return the colorizer for filename, or NULL.
 * Matches the final '.' extension against extensions[], and the whole base
 * name against basenames[] (also accepting a dotted suffix after the entry,
 * so "Dockerfile.dev" matches "Dockerfile").  Both tests ignore case.
 */
const struct colorizer *colorizer_find(const char *filename);

#endif /* COLOR_H */
