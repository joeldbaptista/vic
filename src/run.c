/*
 * run.c - `:run` command dispatch table and built-in commands.
 *
 * run_dispatch() tokenises the argument string and calls the matching
 * run_fn from run_table[].  Add new commands by appending entries there.
 *
 * Every command receives its range as text offsets [rs, re] (inclusive).
 * Commands that read the range copy it out of the text with text_copy and
 * work on the copy; positions written back stay offsets.
 *
 * Built-in commands
 * -----------------
 *   echo [args…]             — print args to the status bar
 *   wc                       — count lines, words, bytes in range
 *   convert c2s|s2c|s2uc     — identifier case conversion
 *   trimsel [0|1|2]          — strip whitespace from selection: 0=both(default),1=begin,2=end
 *   align CHAR               — align lines to first occurrence of CHAR
 *   freq                     — top-5 word frequencies in range
 *   col                      — report max line width in range
 *   hash                     — FNV-1a hash of entire range
 *   hash mod N               — per-identifier hash%N; report collisions
 *   hash replace [mod N]     — replace identifiers with hash literals
 *   pipe <shell command>     — filter range through a shell command
 *   highlight [pattern]      — set or clear the viewport highlight pattern
 *   color-escape [on|off]    — render SGR escapes in the buffer as colour
 *
 * Transformations a standard tool already does (sort, uniq, tr, fmt, nl,
 * base64, ...) are not built in: use `:{range}!cmd` or `:run pipe cmd`.
 */
#include "run.h"
#include "buffer.h"
#include "ex.h"
#include "screen.h"
#include "status.h"
#include "text.h"
#include "undo.h"
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- shared helpers ---------------------------------------------------- */

static int
is_ident_start(unsigned char c)
{
	/*
	 * == True if c can start a C-style identifier ==
	 */
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int
is_ident(unsigned char c)
{
	/*
	 * == True if c can continue a C-style identifier ==
	 */
	return is_ident_start(c) || (c >= '0' && c <= '9');
}

/* ---- trimsel ----------------------------------------------------------- */

static void
run_trimsel(struct editor *g, int argc, char *argv[],
            int rs, int re)
{
	/*
	 * == :run trimsel [0|1|2] — strip whitespace from the visual selection ==
	 *
	 * The ex range [rs,re] is always line-aligned, so we read MARK_LT and
	 * MARK_GT directly to get the exact visual byte boundaries.  Falls back
	 * to [rs,re] when no visual marks are set.
	 *
	 * The optional parameter controls which end(s) to strip:
	 *   0 (default) — strip both leading and trailing whitespace
	 *   1           — strip leading whitespace only
	 *   2           — strip trailing whitespace only
	 */
	int mode = 0;
	int start, end;

	if (argc >= 2)
		mode = (int)strtol(argv[1], NULL, 10);

	/* Use exact visual marks when available. */
	start = g->mark[MARK_LT] >= 0 ? g->mark[MARK_LT] : rs;
	end   = g->mark[MARK_GT] >= 0 ? g->mark[MARK_GT] : re;
	if (start > end) {
		int tmp = start;
		start = end;
		end   = tmp;
	}

	if (mode == 0 || mode == 1) {
		while (start <= end && (text_char(g, start) == ' ' ||
		                        text_char(g, start) == '\t' ||
		                        text_char(g, start) == '\n' ||
		                        text_char(g, start) == '\r'))
			start++;
	}
	if (mode == 0 || mode == 2) {
		while (end >= start && (text_char(g, end) == ' ' ||
		                        text_char(g, end) == '\t' ||
		                        text_char(g, end) == '\n' ||
		                        text_char(g, end) == '\r'))
			end--;
	}

	if (start > end) {
		/*
		 * The selection is all blanks: delete it.  Fall back to the
		 * range like the code above does; passing an unset mark here
		 * made undo_push() copy from NULL in the pointer version.
		 */
		buffer_replace_range(g,
		                     g->mark[MARK_LT] >= 0 ? g->mark[MARK_LT] : rs,
		                     g->mark[MARK_GT] >= 0 ? g->mark[MARK_GT] : re,
		                     "", 0);
		return;
	}

	{
		int sel_start = g->mark[MARK_LT] >= 0 ? g->mark[MARK_LT] : rs;
		int sel_end   = g->mark[MARK_GT] >= 0 ? g->mark[MARK_GT] : re;
		if (sel_start > sel_end) {
			int tmp = sel_start; sel_start = sel_end; sel_end = tmp;
		}
		if (start > sel_start || end < sel_end) {
			int new_len = (int)(end - start + 1);
			char *tmp = malloc((size_t)new_len);
			if (!tmp)
				return;
			text_read(g, start, new_len, tmp);
			buffer_replace_range(g, sel_start, sel_end, tmp,
			                     new_len);
			free(tmp);
		}
	}
}

/* ---- align ------------------------------------------------------------- */

static void
run_align(struct editor *g, int argc, char *argv[],
          int rs, int re)
{
	/*
	 * == :run align CHAR — align each line so CHAR appears in the same column ==
	 *
	 * Pads each line with spaces before the first occurrence of CHAR so all
	 * occurrences land in the same column (the rightmost across all lines).
	 */
	char target;
	int range_len = (int)(re - rs + 1);
	char *new_buf;
	char *p, *out;
	char *rb, *rbe;
	int max_col, new_len;

	if (argc < 2 || argv[1][0] == '\0') {
		status_line(g, "align: usage: align CHAR");
		return;
	}
	target = argv[1][0];

	/* first pass: find the maximum column of target on any line */
	rb = text_copy(g, rs, range_len);
	rbe = rb + (re - rs);
	max_col = -1;
	p = rb;
	while (p <= rbe) {
		int col = 0;
		int found = 0;

		while (p <= rbe && *p != '\n') {
			if (*p == target && !found) {
				found = 1;
				if (col > max_col)
					max_col = col;
			}
			col++;
			p++;
		}
		if (p <= rbe)
			p++;
	}
	if (max_col < 0) {
		status_line(g, "align: character '%c' not found in range", target);
		free(rb);
		return;
	}

	/* second pass: rebuild lines, padding to max_col before target */
	new_buf = malloc((size_t)range_len + (size_t)max_col * range_len + 1);
	if (!new_buf) {
		free(rb);
		return;
	}

	out = new_buf;
	p = rb;
	while (p <= rbe) {
		char *line = p;
		int len = 0;
		int target_col = -1, col = 0;

		while (p <= rbe && *p != '\n') {
			if (*p == target && target_col < 0)
				target_col = col;
			col++;
			p++;
			len++;
		}
		if (p <= rbe)
			p++;

		if (target_col >= 0) {
			int pad = max_col - target_col;
			memcpy(out, line, (size_t)target_col);
			out += target_col;
			memset(out, ' ', (size_t)pad);
			out += pad;
			memcpy(out, line + target_col, (size_t)(len - target_col));
			out += len - target_col;
		} else {
			memcpy(out, line, (size_t)len);
			out += len;
		}
		*out++ = '\n';
	}
	/* strip trailing newline if range didn't end with one */
	if (out > new_buf && *(out - 1) == '\n' && text_char(g, re) != '\n')
		out--;
	free(rb);
	new_len = (int)(out - new_buf);
	buffer_replace_range(g, rs, re, new_buf, new_len);
	free(new_buf);
}

/* ---- freq -------------------------------------------------------------- */

#define FREQ_MAX_WORDS 256
#define FREQ_WORD_LEN 32

struct word_freq {
	char word[FREQ_WORD_LEN];
	int count;
};

static void
run_freq(struct editor *g, int argc, char *argv[],
         int rs, int re)
{
	/*
	 * == :run freq — count word frequencies and display the top 5 ==
	 *
	 * Scans the range for identifier-like tokens (is_ident_start / is_ident),
	 * accumulates counts in a fixed-size table (up to FREQ_MAX_WORDS unique
	 * words, each up to FREQ_WORD_LEN-1 characters), then partial-sorts to
	 * find the five most frequent and displays them on the status bar.
	 * Words longer than FREQ_WORD_LEN are silently skipped.
	 */
	struct word_freq wf[FREQ_MAX_WORDS];
	int n = 0;
	char *rb = text_copy(g, rs, re - rs + 1);
	char *rbe = rb + (re - rs);
	char *p = rb;
	char status[STATUS_BUFFER_LEN];
	int i, j, top, out_len;

	(void)argc;
	(void)argv;
	memset(wf, 0, sizeof(wf));

	while (p <= rbe) {
		if (is_ident_start((unsigned char)*p)) {
			char *start = p;
			int len = 0;

			while (p <= rbe && is_ident((unsigned char)*p)) {
				p++;
				len++;
			}
			if (len >= FREQ_WORD_LEN)
				continue;
			/* find or insert */
			for (i = 0; i < n; i++) {
				if ((int)strlen(wf[i].word) == len &&
				    memcmp(wf[i].word, start, (size_t)len) == 0) {
					wf[i].count++;
					goto next_word;
				}
			}
			if (n < FREQ_MAX_WORDS) {
				memcpy(wf[n].word, start, (size_t)len);
				wf[n].word[len] = '\0';
				wf[n].count = 1;
				n++;
			}
		next_word:;
		} else {
			p++;
		}
	}

	free(rb);

	/* partial bubble sort: extract top 5 */
	top = n < 5 ? n : 5;
	for (i = 0; i < top; i++) {
		for (j = i + 1; j < n; j++) {
			if (wf[j].count > wf[i].count) {
				struct word_freq tmp = wf[i];
				wf[i] = wf[j];
				wf[j] = tmp;
			}
		}
	}

	out_len = snprintf(status, sizeof(status), "freq (%d unique):", n);
	for (i = 0; i < top && out_len < (int)sizeof(status) - 2; i++) {
		out_len += snprintf(status + out_len,
		                    sizeof(status) - (size_t)out_len,
		                    "  %s×%d", wf[i].word, wf[i].count);
	}
	status_line(g, "%s", status);
}

/* ---- col --------------------------------------------------------------- */

static void
run_col(struct editor *g, int argc, char *argv[],
        int rs, int re)
{
	/*
	 * == :run col — report the maximum column width across all lines in range ==
	 *
	 * Counts bytes per line (newline-delimited) and displays the widest line
	 * length on the status bar.  Useful for checking whether text exceeds a
	 * column limit before wrapping or aligning.
	 */
	int max_col = 0;
	char *rb = text_copy(g, rs, re - rs + 1);
	char *rbe = rb + (re - rs);
	char *p = rb;

	(void)argc;
	(void)argv;
	while (p <= rbe) {
		int col = 0;

		while (p <= rbe && *p != '\n') {
			col++;
			p++;
		}
		if (col > max_col)
			max_col = col;
		if (p <= rbe)
			p++;
	}
	free(rb);
	status_line(g, "max column width: %d", max_col);
}

/* ---- hash (FNV-1a) ---------------------------------------------------- */

#define FNV_OFFSET 14695981039346656037UL
#define FNV_PRIME 1099511628211UL

static uint64_t
fnv1a(const char *s, int len)
{
	/*
	 * == FNV-1a 64-bit hash of a byte string ==
	 *
	 * Standard Fowler-Noll-Vo hash: XOR each byte into the accumulator then
	 * multiply by FNV_PRIME.  Used by run_hash for both collision analysis
	 * and identifier replacement.
	 */
	uint64_t h = FNV_OFFSET;
	int i;

	for (i = 0; i < len; i++) {
		h ^= (uint64_t)(unsigned char)s[i];
		h *= FNV_PRIME;
	}
	return h;
}

static void
run_hash(struct editor *g, int argc, char *argv[],
         int rs, int re)
{
	/*
	 * == :run hash — FNV-1a hash analysis and replacement for the range ==
	 *
	 * Three sub-commands selected by argv[1]:
	 *   (default)      — hash the entire range, display as decimal + hex
	 *   mod N          — hash each identifier and report bucket
	 *                    collisions when spread across N slots (1..65536)
	 *   replace [mod N] — replace each identifier with its raw hash value
	 *                     (or hash mod N); changes are chained into one undo
	 */
	/* hash mod N — per-identifier: report bucket distribution/collisions */
	if (argc >= 3 && strcmp(argv[1], "mod") == 0) {
		uint64_t N = (uint64_t)atoi(argv[2]);
		/* bucket array: 1 bit per slot up to 65536 */
		int max_slots = 65536;
		char *seen;
		int collisions = 0, total = 0;
		char *rb, *rbe;
		char *p;
		char status[STATUS_BUFFER_LEN];

		if (N < 1 || N > (uint64_t)max_slots) {
			status_line(g, "hash mod: N must be 1..%d", max_slots);
			return;
		}
		seen = calloc((size_t)N, 1);
		if (!seen)
			return;

		rb = text_copy(g, rs, re - rs + 1);
		rbe = rb + (re - rs);
		p = rb;
		while (p <= rbe) {
			if (is_ident_start((unsigned char)*p)) {
				char *start = p;
				int len = 0;

				while (p <= rbe && is_ident((unsigned char)*p)) {
					p++;
					len++;
				}
				uint64_t bucket = fnv1a(start, len) % N;
				total++;
				if (seen[bucket])
					collisions++;
				else
					seen[bucket] = 1;
			} else {
				p++;
			}
		}
		free(seen);
		free(rb);
		snprintf(status, sizeof(status),
		         "hash mod %llu: %d identifiers, %d collision%s",
		         (unsigned long long)N, total,
		         collisions, collisions == 1 ? "" : "s");
		status_line(g, "%s", status);

		/* hash replace [mod N] — replace each identifier with its hash value */
	} else if (argc >= 2 && strcmp(argv[1], "replace") == 0) {
		uint64_t N = 0; /* 0 = no modulo, use raw hash */
		int p = rs;
		int re_cur = re;
		int undo = 0;

		if (argc >= 4 && strcmp(argv[2], "mod") == 0)
			N = (uint64_t)atoi(argv[3]);

		while (p <= re_cur) {
			if (is_ident_start((unsigned char)text_char(g, p))) {
				int id = p;
				int id_len = 0;

				while (p <= re_cur &&
				       is_ident((unsigned char)text_char(g, p))) {
					p++;
					id_len++;
				}
				char *id_s = text_copy(g, id, id_len);
				uint64_t h = fnv1a(id_s, id_len);
				free(id_s);
				if (N > 0)
					h %= N;

				char num[24];
				int num_len = snprintf(num, sizeof(num),
				                       "%llu",
				                       (unsigned long long)h);
				int bias;

				text_hole_delete(g, id, id + id_len - 1,
				                 undo++ ? ALLOW_UNDO_CHAIN
				                        : ALLOW_UNDO);
				p -= id_len;
				re_cur -= id_len;
				bias = string_insert(g, id, num,
				                     undo++ ? ALLOW_UNDO_CHAIN
				                            : ALLOW_UNDO);
				p += bias + num_len;
				re_cur += bias + num_len;
			} else {
				p++;
			}
		}

		/* hash — FNV-1a of entire range, displayed on status bar */
	} else {
		int len = (int)(re - rs + 1);
		char *rb = text_copy(g, rs, len);
		uint64_t h = fnv1a(rb, len);
		free(rb);
		status_line(g, "hash: %llu  (0x%016llx)  len=%d",
		            (unsigned long long)h, (unsigned long long)h, len);
	}
}

/* ---- convert: camelCase <-> snake_case --------------------------------- */

static int
c2s(const char *src, int len, char *dst)
{
	/*
	 * == Convert a camelCase identifier to snake_case ==
	 *
	 * Inserts an underscore before each uppercase letter that follows a
	 * lowercase letter, or before an uppercase letter that precedes a
	 * lowercase one (handles sequences like "XMLParser" → "xml_parser").
	 * All letters are lowercased in the output.  Returns the output length.
	 */
	int i, n = 0;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];
		if (isupper(c) && i > 0) {
			unsigned char prev = (unsigned char)src[i - 1];
			unsigned char next = (i + 1 < len) ? (unsigned char)src[i + 1] : 0;
			if (islower(prev) || (isupper(prev) && islower(next)))
				dst[n++] = '_';
		}
		dst[n++] = (char)tolower(c);
	}
	return n;
}

static int
s2c(const char *src, int len, char *dst)
{
	/*
	 * == Convert a snake_case identifier to camelCase ==
	 *
	 * Removes each underscore and capitalises the following letter.
	 * Leading underscores are preserved as-is.  Returns the output length.
	 */
	int i, n = 0, cap_next = 0, leading = 1;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '_' && leading) {
			dst[n++] = '_';
		} else if (c == '_') {
			cap_next = 1;
		} else {
			leading = 0;
			dst[n++] = (char)(cap_next ? toupper(c) : c);
			cap_next = 0;
		}
	}
	return n;
}

static int
s2uc(const char *src, int len, char *dst)
{
	/*
	 * == Convert a snake_case identifier to UpperCamelCase (PascalCase) ==
	 *
	 * Like s2c but the very first letter is also capitalised.  Leading
	 * underscores are preserved.  Returns the output length.
	 */
	int i, n = 0, cap_next = 1, leading = 1;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '_' && leading) {
			dst[n++] = '_';
		} else if (c == '_') {
			cap_next = 1;
		} else {
			leading = 0;
			dst[n++] = (char)(cap_next ? toupper(c) : c);
			cap_next = 0;
		}
	}
	return n;
}

static void
run_convert(struct editor *g, int argc, char *argv[],
            int rs, int re)
{
	/*
	 * == :run convert — rename identifiers across a range ==
	 *
	 * Applies one of three transforms (selected by argv[1]) to every
	 * identifier-like token in the range:
	 *   c2s  — camelCase → snake_case
	 *   s2c  — snake_case → camelCase
	 *   s2uc — snake_case → UpperCamelCase
	 * Tokens that don't change are left untouched.  All substitutions are
	 * chained into a single undo entry.  Reports the count on the status bar.
	 */
	int (*transform)(const char *, int, char *);
	int p = rs;
	int re_cur = re;
	int subs = 0, undo = 0;

	if (argc < 2) {
		status_line(g, "convert: expected c2s, s2c, or s2uc");
		return;
	}
	if (strcmp(argv[1], "c2s") == 0)
		transform = c2s;
	else if (strcmp(argv[1], "s2c") == 0)
		transform = s2c;
	else if (strcmp(argv[1], "s2uc") == 0)
		transform = s2uc;
	else {
		status_line(g, "convert: unknown mode '%s' (use c2s, s2c, s2uc)",
		            argv[1]);
		return;
	}

	while (p <= re_cur) {
		if (is_ident_start((unsigned char)text_char(g, p))) {
			int id = p;
			int id_len = 0;

			while (p <= re_cur && is_ident((unsigned char)text_char(g, p))) {
				p++;
				id_len++;
			}
			char *dst = malloc((size_t)(id_len * 2 + 1));
			if (!dst)
				continue;

			char *id_s = text_copy(g, id, id_len);
			int new_len = transform(id_s, id_len, dst);
			dst[new_len] = '\0';

			if (new_len != id_len ||
			    memcmp(id_s, dst, (size_t)id_len) != 0) {
				int bias;

				text_hole_delete(g, id, id + id_len - 1,
				                 undo++ ? ALLOW_UNDO_CHAIN
				                        : ALLOW_UNDO);
				p -= id_len;
				re_cur -= id_len;
				bias = string_insert(g, id, dst,
				                     undo++ ? ALLOW_UNDO_CHAIN
				                            : ALLOW_UNDO);
				p += bias + new_len;
				re_cur += bias + new_len;
				subs++;
			}
			free(id_s);
			free(dst);
		} else {
			p++;
		}
	}

	if (subs)
		status_line(g, "convert: %d identifier%s changed",
		            subs, subs == 1 ? "" : "s");
	else
		status_line(g, "convert: nothing to change");
}

/* ---- echo -------------------------------------------------------------- */

static void
run_echo(struct editor *g, int argc, char *argv[],
         int rs, int re)
{
	/*
	 * == :run echo — display arguments on the status bar ==
	 *
	 * Joins argv[1..argc-1] with single spaces and writes the result to
	 * the status line.  Does not modify the buffer; rs/re are ignored.
	 * Useful for debugging :run pipelines or displaying computed values.
	 */
	char buf[STATUS_BUFFER_LEN];
	int n = 0, i;

	(void)rs;
	(void)re;
	for (i = 1; i < argc; i++) {
		int len = (int)strlen(argv[i]);
		if (i > 1 && n < (int)sizeof(buf) - 1)
			buf[n++] = ' ';
		if (n + len >= (int)sizeof(buf))
			len = (int)sizeof(buf) - 1 - n;
		if (len > 0) {
			memcpy(buf + n, argv[i], (size_t)len);
			n += len;
		}
	}
	buf[n] = '\0';
	status_line(g, "%s", buf);
}

/* ---- wc ---------------------------------------------------------------- */

static void
run_wc(struct editor *g, int argc, char *argv[],
       int rs, int re)
{
	/*
	 * == :run wc — count lines, words, and bytes in the range ==
	 *
	 * Scans the range byte-by-byte, counting newlines (lines), whitespace-
	 * delimited runs (words), and total bytes.  Displays "N lines  N words
	 * N bytes" on the status bar.  Does not modify the buffer.
	 */
	int lines = 0, words = 0, bytes = 0, in_word = 0;
	char *rb = text_copy(g, rs, re - rs + 1);
	char *rbe = rb + (re - rs);
	char *p;

	(void)argc;
	(void)argv;
	for (p = rb; p <= rbe; p++) {
		unsigned char c = (unsigned char)*p;
		bytes++;
		if (c == '\n') {
			lines++;
			in_word = 0;
		} else if (c == ' ' || c == '\t') {
			in_word = 0;
		} else if (!in_word) {
			in_word = 1;
			words++;
		}
	}
	free(rb);
	status_line(g, "%d lines  %d words  %d bytes", lines, words, bytes);
}

/* ---- highlight --------------------------------------------------------- */

static void
run_highlight(struct editor *g, int argc, char *argv[],
              int rs, int re)
{
	/*
	 * == :run highlight — set or clear the persistent highlight pattern ==
	 *
	 * If argv[1] is non-empty, copies it into g->highlight_pattern (freeing
	 * any previous value) so that the screen renderer can mark matching text.
	 * Passing no argument or an empty string clears the highlight.
	 * Does not modify the buffer; rs/re are ignored.
	 */
	(void)rs;
	(void)re;
	free(g->highlight_pattern);
	g->highlight_pattern = NULL;
	if (argc >= 2 && argv[1][0] != '\0')
		g->highlight_pattern = xstrdup(argv[1]);
}

static void
run_color_escape(struct editor *g, int argc, char *argv[],
                 int rs, int re)
{
	/*
	 * == :run color-escape [on|off] — interpret SGR escapes as colour ==
	 *
	 * A document produced by a colourising tool carries SGR escape
	 * sequences, which vic normally displays as the literal text
	 * "^[[31m".  With this mode on such a sequence occupies no display
	 * column and is passed through to the terminal instead, so the text
	 * after it appears in the colour the document asks for.
	 *
	 * The buffer is not modified, so the mode is reversible.  With no
	 * argument it toggles; "on" and "off" set it explicitly.  The syntax
	 * colorizer is suppressed while the mode is on, because the two would
	 * emit competing SGR sequences.  rs/re are ignored.
	 *
	 * Clearing the shadow screen and dropping refresh_last_screenbegin
	 * forces the next refresh to redraw every row, since neither the text
	 * nor the cursor position changed.
	 */
	(void)rs;
	(void)re;

	if (argc >= 2) {
		if (strcmp(argv[1], "on") == 0) {
			g->color_escape = 1;
		} else if (strcmp(argv[1], "off") == 0) {
			g->color_escape = 0;
		} else {
			status_line(g, "color-escape: expected 'on' or 'off'");
			return;
		}
	} else {
		g->color_escape = !g->color_escape;
	}

	g->esc_sgr[0] = '\0';
	screen_erase(g);
	g->refresh_last_screenbegin = -1;

	if (g->color_escape && g->pager_mode)
		status_line(g, "color-escape on (-p already stripped the escapes)");
	else
		status_line(g, "color-escape %s", g->color_escape ? "on" : "off");
}

/* ---- pipe -------------------------------------------------------------- */

static int
pipe_needs_quotes(const char *s)
{
	/*
	 * == True if s must be quoted again before /bin/sh re-reads it ==
	 *
	 * run_tokenize() in ex.c splits unquoted words on whitespace and
	 * strips the quotes off the ones that were quoted, so a token that
	 * still holds a space or a tab can only have arrived quoted.  Quoting
	 * exactly those tokens again keeps both uses working: in
	 * ":run pipe jq '.a | .b'" the '|' stays inside one argument, while in
	 * ":run pipe grep foo | sort" the bare '|' stays the shell pipeline
	 * the user wrote.  An empty token is quoted too, since it would
	 * otherwise vanish.
	 *
	 * The case this misses is a quoted token with no whitespace in it,
	 * such as the '*' in ":run pipe grep '*'": it reaches the shell bare
	 * and the shell expands it.
	 */
	if (*s == '\0')
		return 1;
	for (; *s; s++) {
		if (*s == ' ' || *s == '\t')
			return 1;
	}
	return 0;
}

static char *
pipe_build_cmd(int argc, char *argv[])
{
	/*
	 * == Rebuild one shell command line out of argv[1..argc-1] ==
	 *
	 * Returns a malloc'd string the caller frees, or NULL when the
	 * allocation fails.  A single quote inside a quoted token is written
	 * as the four bytes '\'' — close, escape, reopen — which is what the
	 * size estimate of four bytes per input byte allows for.
	 */
	size_t need = 1;
	char *cmd;
	char *out;
	const char *s;
	int i;

	for (i = 1; i < argc; i++)
		need += 4 * strlen(argv[i]) + 3;
	cmd = malloc(need);
	if (cmd == NULL)
		return NULL;

	out = cmd;
	for (i = 1; i < argc; i++) {
		if (i > 1)
			*out++ = ' ';
		if (!pipe_needs_quotes(argv[i])) {
			for (s = argv[i]; *s; s++)
				*out++ = *s;
			continue;
		}
		*out++ = '\'';
		for (s = argv[i]; *s; s++) {
			if (*s == '\'') {
				memcpy(out, "'\\''", 4);
				out += 4;
			} else
				*out++ = *s;
		}
		*out++ = '\'';
	}
	*out = '\0';
	return cmd;
}

static void
run_pipe(struct editor *g, int argc, char *argv[],
         int rs, int re)
{
	/*
	 * == :run pipe <shell command> — filter the range through a command ==
	 *
	 * ":run pipe jq" sends the whole buffer to jq and replaces it with
	 * what jq prints; ":'<,'>run pipe jq" does the same for the selected
	 * lines.  The work is colon_do_filter() in ex.c, the same code behind
	 * ":{range}!cmd": the range becomes the command's stdin and, on exit
	 * status 0, is replaced by the command's stdout.  A non-zero exit
	 * leaves the text untouched and puts the command's stderr on the
	 * status line, so a parse error from jq costs nothing.
	 *
	 * The range is whole lines, as it is for ':!': an address resolves to
	 * line boundaries before run_dispatch sees it, and no address at all
	 * means the whole buffer.
	 */
	char *cmd;

	if (argc < 2) {
		status_line(g, "pipe: no command given");
		return;
	}
	if (re < rs) {
		status_line(g, "pipe: empty range");
		return;
	}
	cmd = pipe_build_cmd(argc, argv);
	if (cmd == NULL)
		return;
	colon_do_filter(g, rs, re, cmd);
	free(cmd);
}

/* ---- dispatch table ---------------------------------------------------- */

static const struct run_entry run_table[] = {
    {"echo", run_echo},
    {"wc", run_wc},
    {"convert", run_convert},
    {"trimsel", run_trimsel},
    {"align", run_align},
    {"freq", run_freq},
    {"col", run_col},
    {"hash", run_hash},
    {"pipe", run_pipe},
    {"highlight", run_highlight},
    {"color-escape", run_color_escape},
    {NULL, NULL},
};

/* ---- public API -------------------------------------------------------- */

void
run_dispatch(struct editor *g, int argc, char *argv[],
             int rs, int re)
{
	/*
	 * == Public entry point: dispatch a :run sub-command by name ==
	 *
	 * Searches run_table[] for an entry whose name matches argv[0] and calls
	 * its handler.  Reports an error on the status bar if the name is not
	 * found.  All built-in :run commands are registered in run_table[].
	 */
	int i;

	if (argc < 1)
		return;
	for (i = 0; run_table[i].name != NULL; i++) {
		if (strcmp(run_table[i].name, argv[0]) == 0) {
			run_table[i].fn(g, argc, argv, rs, re);
			return;
		}
	}
	status_line(g, "run: unknown command '%s'", argv[0]);
}
