/*
 * ex.c - colon-command parser and executor.
 *
 * colon() parses a ':'-prefixed command line, resolves one or two
 * ex addresses (line numbers, ., $, /, ?, marks, offsets), then
 * dispatches to one of the colon_do_* handler functions below.
 *
 * Address parsing: get_one_address / get_address.
 * Substitution:    colon_do_substitute / regex_search.
 * Global:          global() — :g and :v share one implementation.
 * Option mutation: excore.c (setops, expand_args, …).
 */
#include "ex.h"

#include "buffer.h"
#include "codepoint.h"
#include "excore.h"
#include "line.h"
#include "motion.h"
#include "operator.h"
#include "regex.h"
#include "run.h"
#include "screen.h"
#include "search.h"
#include "session.h"
#include "status.h"
#include "term.h"
#include "text.h"
#include "undo.h"

#include <limits.h>
#include <sys/wait.h>

#define Isprint(c) ((unsigned char)(c) >= ' ' && (unsigned char)(c) < ASCII_DEL)
#define ESC "\033"
#define ESC_BOLD_TEXT ESC "[7m"
#define ESC_NORM_TEXT ESC "[m"

enum {
	FORWARD = 1,
	BACK = -1,
	FULL = 1,
	YANKDEL = 1,
};

static char *
get_one_address(struct editor *g, char *p, int *result,
                int *valid)
{
	/*
	 * == Parse one ex address from the command string ==
	 *
	 * An address can be:
	 *   .        — current line
	 *   $        — last line
	 *   'x       — mark x (a-z, <, >)
	 *   /pat/    — forward search
	 *   ?pat?    — backward search
	 *   N        — absolute line number
	 *   +N / -N  — offset from the previous address
	 *
	 * Sets *result to the resolved 1-based line number and *valid to TRUE
	 * if an address was actually found.  Returns the updated position in p.
	 */
	int num;
	int sign;
	int addr;
	int got_addr;
	char *q;
	int tp;
	char c;
	int dir;

	got_addr = FALSE;
	addr = count_lines(g, 0, g->dot);
	sign = 0;
	for (;;) {
		if (isblank((unsigned char)*p)) {
			if (got_addr) {
				addr += sign;
				sign = 0;
			}
			p++;
		} else if (!got_addr && *p == '.') {
			p++;
			got_addr = TRUE;
		} else if (!got_addr && *p == '$') {
			p++;
			addr = count_lines(g, 0, text_len(g) - 1);
			got_addr = TRUE;
		} else if (!got_addr && *p == '\'') {
			p++;
			tp = -1;
			if (*p == '<') {
				p++;
				tp = g->mark[MARK_LT];
			} else if (*p == '>') {
				p++;
				tp = g->mark[MARK_GT];
			} else {
				c = (char)tolower((unsigned char)*p);
				p++;
				if (c >= 'a' && c <= 'z') {
					c = (char)(c - 'a');
					tp = g->mark[(unsigned char)c];
				}
			}
			if (tp < 0) {
				status_line_bold(g, "Mark not set");
				return NULL;
			}
			addr = count_lines(g, 0, tp);
			got_addr = TRUE;
		} else if (!got_addr && (*p == '/' || *p == '?')) {
			c = *p;
			q = strchrnul(p + 1, c);
			if (p + 1 != q) {
				free(g->last_search_pattern);
				g->last_search_pattern = xstrndup(p, (size_t)(q - p));
			}
			p = q;
			if (*p == c)
				p++;
			if (c == '/') {
				tp = next_line(g, g->dot);
				dir = (FORWARD << 1) | FULL;
			} else {
				tp = begin_line(g, g->dot);
				dir = ((unsigned)BACK << 1) | FULL;
			}
			tp = char_search(g, tp, g->last_search_pattern + 1, dir);
			if (tp < 0) {
				tp = char_search(g, dir > 0 ? 0 : text_len(g) - 1,
				                 g->last_search_pattern + 1, dir);
				if (tp < 0) {
					status_line_bold(g, "Pattern not found");
					return NULL;
				}
			}
			addr = count_lines(g, 0, tp);
			got_addr = TRUE;
		} else if (isdigit((unsigned char)*p)) {
			num = 0;
			while (isdigit((unsigned char)*p))
				num = num * 10 + *p++ - '0';
			if (!got_addr) {
				addr = num;
				got_addr = TRUE;
			} else {
				addr += sign >= 0 ? num : -num;
			}
			sign = 0;
		} else if (*p == '-' || *p == '+') {
			if (!got_addr) {
				got_addr = TRUE;
			} else {
				addr += sign;
			}
			sign = *p++ == '-' ? -1 : 1;
		} else {
			addr += sign;
			break;
		}
	}
	*result = addr;
	*valid = got_addr;

	return p;
}

#define GET_ADDRESS 0
#define GET_SEPARATOR 1

static char *
get_address(struct editor *g, char *p, int *b, int *e,
            unsigned *got)
{
	/*
	 * == Parse a full ex address specification (up to two addresses) ==
	 *
	 * Handles %, N, N,M, and N;M forms by calling get_one_address
	 * repeatedly.  On ';' the current dot is temporarily moved to the
	 * first address so the second is evaluated relative to it.
	 * Encodes the result in *got (bit 0 = one address, bit 1 = range),
	 * *b = start line, *e = end line.  Restores g->dot before returning.
	 */
	int state = GET_ADDRESS;
	int valid;
	int addr;
	int save_dot = g->dot;

	for (;;) {
		if (isblank((unsigned char)*p)) {
			p++;
		} else if (state == GET_ADDRESS && *p == '%') {
			p++;
			*b = 1;
			*e = count_lines(g, 0, text_len(g) - 1);
			*got = 3;
			state = GET_SEPARATOR;
		} else if (state == GET_ADDRESS) {
			valid = FALSE;
			p = get_one_address(g, p, &addr, &valid);
			if (p == NULL || !(valid || *p == ',' || *p == ';' || *got & 1))
				break;
			*b = *e;
			*e = addr;
			*got = (*got << 1) | 1;
			state = GET_SEPARATOR;
		} else if (state == GET_SEPARATOR && (*p == ',' || *p == ';')) {
			if (*p == ';')
				g->dot = find_line(g, *e);
			p++;
			state = GET_ADDRESS;
		} else {
			break;
		}
	}
	g->dot = save_dot;

	return p;
}

#define MAX_SUBPATTERN 10

static char *
strchr_backslash(const char *s, int c)
{
	/*
	 * == Like strchr, but skips backslash-escaped characters ==
	 *
	 * Used to find the unescaped delimiter in :s/pat/rep/ and similar
	 * expressions.  Returns a pointer to the first unescaped c, or NULL.
	 */
	while (*s) {
		if (*s == c)
			return (char *)s;
		if (*s == '\\')
			if (*++s == '\0')
				break;
		s++;
	}
	return NULL;
}

static int
regex_search(struct editor *g, int q, regex_t *preg,
             const char *Rorig, size_t *len_F, size_t *len_R,
             char **R, int eflags)
{
	/*
	 * == Find the next match on line q and build the replacement string ==
	 *
	 * Runs regexec on the line containing q.  On a match:
	 *   *len_F — byte length of the matched text (the "find" part)
	 *   *len_R — byte length of the computed replacement
	 *   *R     — heap-allocated replacement string (caller must free)
	 *
	 * Replacement metacharacters in Rorig:
	 *   \0 … \9  — captured group 0–9
	 *
	 * Two-pass: first pass computes *len_R with *R=NULL; second pass fills
	 * the allocated buffer.  The match runs on a copy of the text from q to
	 * end of line.  Returns the offset of the match start, or -1.
	 */
	regmatch_t regmatch[MAX_SUBPATTERN];
	regmatch_t *cur_match;
	int found = -1;
	const char *t;
	char *r;
	char *qs;

	{
		int eol = end_line(g, q);
		int rc;

		qs = text_copy(g, q, eol - q);
		rc = regexec(preg, qs, MAX_SUBPATTERN, regmatch, eflags);
		if (rc != 0) {
			free(qs);
			return found;
		}
	}

	found = q + regmatch[0].rm_so;
	*len_F = (size_t)(regmatch[0].rm_eo - regmatch[0].rm_so);
	*R = NULL;

fill_result:
	*len_R = 0;
	for (t = Rorig, r = *R; *t; t++) {
		size_t len = 1;
		const char *from = t;
		if (*t == '\\') {
			from = ++t;
			if (*t >= '0' && *t < '0' + MAX_SUBPATTERN) {
				cur_match = regmatch + (*t - '0');
				if (cur_match->rm_so >= 0) {
					len = (size_t)(cur_match->rm_eo - cur_match->rm_so);
					from = qs + cur_match->rm_so;
				}
			}
		}
		*len_R += len;
		if (*R) {
			memcpy(r, from, len);
			r += len;
		}
	}
	if (*R == NULL) {
		*R = xzalloc(*len_R + 1);
		goto fill_result;
	}
	free(qs);

	return found;
}

/*
 * global - implement :g/pattern/cmd and :v/pattern/cmd.
 *
 * p     — points to the delimiter char (the '/' in /pattern/cmd)
 * invert — 0 for :g (run on matching lines), 1 for :v (run on non-matching)
 * b, e  — pre-parsed line range from colon (1-based); got encodes whether
 *          a range was given
 *
 * Algorithm:
 *   Pass 1: walk the range once, record the byte offset of each matching
 *           line start into a heap array.  O(range) with no allocations
 *           inside the loop.
 *   Pass 2: for each saved offset, set g->dot, call colon(g, cmd).
 *           After each command, adjust remaining offsets by the change in
 *           buffer size so that deletions/insertions don't corrupt positions.
 */
static void
global(struct editor *g, char *p, int invert, int b, int e,
       unsigned got)
{
	char delim;
	char *pat;
	char *gcmd;
	char *end_pat;
	int gstart, gend;
	regex_t preg;
	int cflags;
	int *offsets;
	int cap, nmatches;
	int gi, gj;
	int line;

	if (!*p) {
		status_line_bold(g, ":g requires /pattern/cmd");
		return;
	}

	delim = *p++;

	/* Locate end of pattern and copy it so we can null-terminate. */
	end_pat = strchr_backslash(p, delim);
	if (!end_pat) {
		status_line_bold(g, ":g pattern missing closing delimiter");
		return;
	}
	pat = xstrndup(p, (size_t)(end_pat - p));
	gcmd =
	    xstrdup(end_pat + 1); /* own copy — inner colon mutates the string */

	/* Resolve range.  Default: whole file. */
	gstart = 1;
	gend = count_lines(g, 0, text_len(g) - 1);
	if (got & 1) {                /* GOT_ADDRESS */
		if ((got & 3) == 3) { /* GOT_RANGE */
			gstart = b;
			gend = e;
		} else {
			gstart = gend = e;
		}
	}
	if (gstart < 1)
		gstart = 1;
	if (gend > total_line_count(g))
		gend = total_line_count(g);

	/* Compile pattern. */
	cflags = IS_IGNORECASE(g) ? REG_ICASE : 0;
	if (regcomp(&preg, pat, cflags) != 0) {
		status_line_bold(g, ":g bad pattern");
		free(pat);
		free(gcmd);
		return;
	}
	free(pat);

	/* Pass 1: collect byte offsets of matching line starts.
	 * Walk line-by-line with next_line to avoid O(n^2) find_line calls. */
	cap = 64;
	nmatches = 0;
	offsets = xmalloc((size_t)cap * sizeof(int));

	line = find_line(g, gstart);
	for (gi = gstart; gi <= gend && line < text_len(g); gi++) {
		int eol;
		char *ltext;
		regmatch_t m;
		int matched;

		eol = end_line(g, line);
		ltext = text_copy(g, line, eol - line);
		matched = (regexec(&preg, ltext, 1, &m, 0) == 0);
		free(ltext);

		if (matched != invert) {
			if (nmatches == cap) {
				cap = (int)grow_cap((size_t)cap,
				                    (size_t)nmatches + 1, 64);
				offsets = xrealloc(offsets, (size_t)cap * sizeof(int));
			}
			offsets[nmatches++] = line;
		}
		line = next_line(g, line);
	}
	regfree(&preg);

	/* Pass 2: execute command on each recorded line. */
	for (gi = 0; gi < nmatches; gi++) {
		int old_size, size_delta;

		if (offsets[gi] < 0 || offsets[gi] >= text_len(g))
			continue; /* line was swallowed by a previous deletion */

		g->dot = offsets[gi];
		old_size = text_len(g);

		if (gcmd[0]) {
			char *gcopy = xstrdup(gcmd);
			colon(g, gcopy);
			free(gcopy);
		}

		/* Adjust remaining offsets for any buffer size change. */
		size_delta = text_len(g) - old_size;
		if (size_delta != 0) {
			for (gj = gi + 1; gj < nmatches; gj++)
				if (offsets[gj] > offsets[gi])
					offsets[gj] += size_delta;
		}
	}

	free(offsets);

	if (nmatches > 0 && gcmd[0])
		dot_skip_over_ws(g);
	else if (nmatches == 0)
		status_line_bold(g, "No match");
	free(gcmd);
}

/* ---- per-command handlers -------------------------------------------- */

/*
 * colon_state — all parsed state for one ex command, passed to every handler.
 * Avoids per-handler parameter lists and makes the dispatch table uniform.
 */
struct colon_state {
	char *buf;    /* full command token (buf after get_address), mutable */
	char *cmd;    /* alpha-only command name (points into cs_cmd) */
	char *args;   /* arguments after command name + force flag */
	int q, r;     /* range start/end offsets into text */
	int b, e;     /* address line numbers (-1 if not given) */
	unsigned got; /* address bitmask */
	int useforce; /* trailing ! flag */
};

typedef void (*colon_fn)(struct editor *, const struct colon_state *);

static void
colon_do_addr_jump(struct editor *g, int e)
{
	/*
	 * == Move dot to line e when an address was given but no command ==
	 *
	 * A bare line number in ex (e.g. ":42" or ":$") jumps to that line
	 * and skips over leading whitespace.
	 */
	if (e >= 0) {
		g->dot = find_line(g, e);
		dot_skip_over_ws(g);
	}
}

static void
colon_do_linenum(struct editor *g, int e, unsigned got)
{
	/*
	 * == Print the line number on the status line (:=) ==
	 *
	 * Shows the addressed line number, or the current line if no address
	 * was given.
	 */
	if (!(got & 1))
		e = count_lines(g, 0, g->dot);
	status_line(g, "%d", e);
}

static void
colon_do_delete(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :delete [range] — yank and delete the addressed lines ==
	 */
	int q = cs->q, r = cs->r;

	if (!(cs->got & 1)) {
		q = begin_line(g, g->dot);
		r = end_line(g, g->dot);
	}
	g->dot = yank_delete_current(g, q, r, WHOLE, YANKDEL, ALLOW_UNDO);
	dot_skip_over_ws(g);
}

static void
colon_do_edit(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :edit [file] — discard buffer and load a new file ==
	 *
	 * Refuses if the buffer has unsaved changes and ! is not given.
	 * With no argument, reloads the current file.  Clears the yank
	 * register after the load.
	 */
	int size;
	char *fn;

	if (g->modified_count && !cs->useforce) {
		status_line_bold(g, "No write since last change (:%s! overrides)", cs->cmd);
		return;
	}
	fn = g->current_filename;
	if (cs->args[0]) {
		fn = expand_args(g, cs->args);
		if (fn == NULL)
			return;
	} else if (g->current_filename == NULL) {
		status_line_bold(g, "No current filename");
		return;
	}

	size = init_text_buffer(g, fn);
	apply_filetype_options(g, fn);

	if (ureg >= 0 && ureg < 28) {
		free(g->reg[ureg]);
		g->reg[ureg] = NULL;
	}
	free(g->reg[g->ydreg]);
	g->reg[g->ydreg] = NULL;
	status_line(g, "'%s'%s%s %uL, %uC", fn,
	            (size < 0 ? " [New file]" : ""),
	            (g->readonly_mode ? " [Readonly]" : ""),
	            count_lines(g, 0, text_len(g) - 1),
	            text_len(g));
}

static void
colon_do_reload(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :reload — read the current file again from disk ==
	 *
	 * Discards the buffer and fills it again from the current file, so
	 * every change since the last write is lost.  It refuses if the buffer
	 * has unsaved changes and ! is not given, and it refuses if no file is
	 * behind the buffer.  Undo history and marks go away, exactly as they
	 * do for :edit.
	 *
	 * The difference from :edit with no argument is the cursor.  :edit puts
	 * it on the first byte, while :reload keeps the line and the column it
	 * was on, each clamped into the text that arrived: a cursor past the
	 * new last line lands on the last line, and a column past the end of
	 * its new line lands on the last column of that line.  The line the
	 * screen starts at is kept the same way, so the view holds still when
	 * the file still reaches that far.
	 *
	 * The position is held as a line and a column, not as a byte offset,
	 * because the offset of a line moves whenever a line above it changes
	 * length.  (The autoread re-read does keep byte offsets, which suits
	 * the file that only grows at its end.)
	 */
	int line;
	int col;
	int top;
	int size;

	if (cs->e >= 0) {
		status_line_bold(g, "No address allowed on this command");
		return;
	}
	if (g->modified_count && !cs->useforce) {
		status_line_bold(g, "No write since last change (:%s! overrides)", cs->cmd);
		return;
	}
	if (g->current_filename == NULL) {
		status_line_bold(g, "No current filename");
		return;
	}

	line = count_lines(g, 0, g->dot);
	col = get_column(g, g->dot);
	top = count_lines(g, 0, g->screenbegin);

	size = init_text_buffer(g, g->current_filename);

	/* find_line clamps a line number past the end to the last line, and
	 * move_to_col clamps a column past the end of its line to the newline
	 * that closes it.  Normal mode keeps the cursor off that newline
	 * unless the line is empty, which is the step after it. */
	g->screenbegin = find_line(g, top);
	g->dot = move_to_col(g, find_line(g, line), col);
	if (text_char(g, g->dot) == '\n' && g->dot > begin_line(g, g->dot))
		g->dot = cp_prev(g, g->dot);

	status_line(g, "'%s'%s%s %uL, %uC", g->current_filename,
	            (size < 0 ? " [New file]" : ""),
	            (g->readonly_mode ? " [Readonly]" : ""),
	            count_lines(g, 0, text_len(g) - 1),
	            text_len(g));
}

static void
colon_do_features(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :features — print the built-in help and wait for Enter ==
	 */
	(void)cs;
	go_bottom_and_clear_to_eol(g);
	cookmode(g);
	show_help();
	rawmode(g);
	hit_return(g);
}

static void
colon_do_file(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :file [name] — display or change the current filename ==
	 *
	 * With no argument, redisplays the status line (which shows the
	 * filename).  With an argument, changes g->current_filename to the
	 * expanded name without reloading the buffer.
	 */
	char *exp;

	if (cs->e >= 0) {
		status_line_bold(g, "No address allowed on this command");
		return;
	}
	if (cs->args[0]) {
		exp = expand_args(g, cs->args);
		if (exp == NULL)
			return;
		update_filename(g, exp);
		free(exp);
	} else {
		g->last_status_cksum = 0;
	}
}

static void
colon_do_mark(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :mark x — set mark x to the addressed line (or current line) ==
	 */
	int idx;

	idx = ((unsigned char)cs->args[0] | 0x20) - 'a';
	if ((unsigned)idx > 25 || cs->args[1] != '\0') {
		status_line_bold(g, "Invalid mark name");
		return;
	}
	g->mark[idx] = (cs->got & 1) ? cs->q : g->dot;
}

static void
colon_do_highlight(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :highlight — toggle the highlight of the current line ==
	 *
	 * While it is on, the line of the cursor is drawn like a linewise
	 * visual selection, and the highlight follows the cursor.  Only the
	 * display changes: no selection exists, so operators are unaffected.
	 *
	 * Dropping `refresh_last_screenbegin` makes the next refresh redraw
	 * the rows, since neither the text nor the cursor changed.
	 */
	(void)cs;
	g->highlight_line = !g->highlight_line;
	g->refresh_last_screenbegin = -1;
}

static void
colon_do_list(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :list [range] — display addressed line(s) showing non-printable chars ==
	 *
	 * Non-printable bytes are shown as ^X; multi-byte non-printables as '.'.
	 * The line ends with a visible '$' to indicate the newline.
	 */
#define MAXPRINT (sizeof(ESC_BOLD_TEXT "^?" ESC_NORM_TEXT) + 1)
	int q = cs->q, r = cs->r;
	char *dst;

	if (!(cs->got & 1)) {
		q = begin_line(g, g->dot);
		r = end_line(g, g->dot);
	}
	g->have_status_msg = 1;
	dst = g->status_buffer;
	while (q <= r && dst < g->status_buffer + STATUS_BUFFER_LEN - MAXPRINT) {
		char c;
		int c_is_no_print;

		c = (char)text_char(g, q++);
		if (c == '\n') {
			*dst++ = '$';
			break;
		}
		c_is_no_print = (c & UTF8_MULTIBYTE_MIN) && !Isprint(c);
		if (c_is_no_print) {
			dst = stpcpy(dst, ESC_BOLD_TEXT);
			*dst++ = '.';
			dst = stpcpy(dst, ESC_NORM_TEXT);
			continue;
		}
		if (c < ' ' || c == 127) {
			*dst++ = '^';
			if (c == 127)
				c = '?';
			else
				c += '@';
		}
		*dst++ = c;
	}
	*dst = '\0';
#undef MAXPRINT
}

static void
colon_do_global(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :global/pat/cmd — run cmd on every line matching pat ==
	 */
	global(g, cs->args, 0, cs->b, cs->e, cs->got);
}

static void
colon_do_vglobal(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :vglobal/pat/cmd — run cmd on every line NOT matching pat ==
	 */
	global(g, cs->args, 1, cs->b, cs->e, cs->got);
}

static void
colon_do_quit(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :quit / :next / :prev — navigate or exit the file loop ==
	 *
	 * :q  — exit editing the current file (errors if unsaved or more files)
	 * :q! — force-quit, discarding changes
	 * :n  — move to the next file in the argument list
	 * :p  — move to the previous file in the argument list
	 * All three set g->editing=0 to signal the file loop to advance.
	 */
	int n;

	if (cs->useforce) {
		if (*cs->cmd == 'q')
			optind = g->cmdline_filecnt;
		g->editing = 0;
		return;
	}
	if (g->modified_count) {
		status_line_bold(g, "No write since last change (:%s! overrides)", cs->cmd);
		return;
	}
	n = g->cmdline_filecnt - optind - 1;
	if (*cs->cmd == 'q' && n > 0) {
		status_line_bold(g, "%u more file(s) to edit", n);
		return;
	}
	if (*cs->cmd == 'n' && n <= 0) {
		status_line_bold(g, "No more files to edit");
		return;
	}
	if (*cs->cmd == 'p') {
		if (optind < 1) {
			status_line_bold(g, "No previous files to edit");
			return;
		}
		optind -= 2;
	}
	g->editing = 0;
}

/*
 * Run cmd via /bin/sh, capture stdout+stderr, insert output into the
 * buffer after the addressed line (or current line if no address).
 * Used by :r!cmd.
 */
static void
colon_do_read_cmd(struct editor *g, int e, unsigned got, const char *cmd)
{
	/*
	 * == :r!cmd — run cmd via /bin/sh and insert its output into the buffer ==
	 *
	 * Forks a child, redirects stdout+stderr to a pipe, reads all output,
	 * and inserts it after the addressed line (or current line if none).
	 * The number of lines inserted is shown on the status line.
	 */
	int pipefd[2];
	pid_t pid;
	char *buf;
	size_t len;
	int ins_pt;
	int num;

	if (pipe(pipefd) < 0) {
		status_line_bold(g, "pipe: %s", strerror(errno));
		return;
	}
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		status_line_bold(g, "fork: %s", strerror(errno));
		return;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(pipefd[1]);

	buf = drain_fd(pipefd[0], &len);
	close(pipefd[0]);
	waitpid(pid, NULL, 0);

	if (buf == NULL) {
		status_line_bold(g, "read: %s", strerror(errno));
		return;
	}
	if (len == 0) {
		free(buf);
		status_line_bold(g, "No output from command");
		return;
	}
	if (buf[len - 1] != '\n')
		buf[len++] = '\n';
	buf[len] = '\0';

	if (e == 0) {
		ins_pt = 0;
	} else {
		ins_pt = next_line(g, (got & 1) ? find_line(g, e) : g->dot);
		if (ins_pt == text_len(g) - 1)
			++ins_pt;
	}
	num = count_lines(g, 0, ins_pt);
	if (ins_pt == text_len(g))
		num++;
	text_insert_bytes(g, ins_pt, buf, (int)len);
	undo_push_insert(g, ins_pt, (int)len, ALLOW_UNDO);
	g->modified_count++;
	g->dot = find_line(g, num);
	status_line(g, "%d lines read",
	            count_lines(g, ins_pt, ins_pt + (int)len - 1));
	free(buf);
}

static void
colon_do_read(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :read [file | !cmd] — insert file contents or command output ==
	 *
	 * With no arg: re-reads the current file.  With a filename: inserts the
	 * file after the addressed line.  With !cmd: delegates to
	 * colon_do_read_cmd.
	 */
	int size;
	int num;
	char *fn = g->current_filename;
	char *exp = NULL; /* expanded argument, owned here */
	int q;

	if (cs->args[0] == '!' || cs->useforce) {
		const char *shell_cmd = cs->args[0] == '!'
		                            ? skip_whitespace(cs->args + 1)
		                            : cs->args;
		colon_do_read_cmd(g, cs->e, cs->got, shell_cmd);
		return;
	}

	if (cs->args[0]) {
		exp = expand_args(g, cs->args);
		if (exp == NULL)
			return;
		fn = exp;
		init_filename(g, fn);
	} else if (g->current_filename == NULL) {
		status_line_bold(g, "No current filename");
		return;
	}
	if (cs->e == 0) {
		q = 0;
	} else {
		q = next_line(g, (cs->got & 1) ? find_line(g, cs->e) : g->dot);
		if (q == text_len(g) - 1)
			++q;
	}
	num = count_lines(g, 0, q);
	if (q == text_len(g))
		num++;
	size = file_insert(g, fn, q, 0);
	if (size >= 0) {
		status_line(g, "'%s'%s %uL, %uC", fn,
		            (g->readonly_mode ? " [Readonly]" : ""),
		            count_lines(g, q, q + size - 1), size);
		g->dot = find_line(g, num);
	}
	free(exp);
}

static void
colon_do_rewind(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :rewind — restart the file loop from the first file ==
	 *
	 * Sets optind to -1 so the next iteration of the file loop reloads
	 * file 0.  Refuses if there are unsaved changes unless ! is given.
	 */
	if (g->modified_count && !cs->useforce) {
		status_line_bold(g, "No write since last change (:%s! overrides)", cs->cmd);
	} else {
		optind = -1;
		g->editing = 0;
	}
}

static void
colon_do_set(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :set [option ...] — display or change editor options ==
	 *
	 * With no args or "all": prints a summary of all current settings.
	 * Otherwise splits the argument string on whitespace and calls setops()
	 * for each token, stripping a leading "no" prefix to handle "noignorecase"
	 * style.
	 */
	char *args = cs->args;
	char *argp;
	char *argn;
	char oldch;

	if (!args[0] || strcmp(args, "all") == 0) {
		status_line_bold(g,
		                 "%sautoindent "
		                 "%sexpandtab "
		                 "%sflash "
		                 "%signorecase "
		                 "%sshowmatch "
		                 "%snumber "
		                 "%srelativenumber "
		                 "%ssyntax "
		                 "%sautoread "
		                 "tabstop=%u "
		                 "autoreadinterval=%u "
		                 "cshp=%d cshpi=%d cshpe=%d",
		                 IS_AUTOINDENT(g) ? "" : "no",
		                 IS_EXPANDTAB(g) ? "" : "no",
		                 IS_ERR_METHOD(g) ? "" : "no",
		                 IS_IGNORECASE(g) ? "" : "no",
		                 IS_SHOWMATCH(g) ? "" : "no",
		                 IS_NUMBER(g) ? "" : "no",
		                 IS_RELATIVENUMBER(g) ? "" : "no",
		                 IS_SYNTAX(g) ? "" : "no",
		                 IS_AUTOREAD(g) ? "" : "no",
		                 g->tabstop, g->autoread_interval,
		                 term_cursor_shape_get_configured(),
		                 term_cursor_shape_get_insert(),
		                 term_cursor_shape_get_ex());
		return;
	}
	argp = args;
	while (*argp) {
		int i = 0;
		if (argp[0] == 'n' && argp[1] == 'o')
			i = 2;
		argn = skip_non_whitespace(argp);
		oldch = *argn;
		*argn = '\0';
		setops(g, argp, i);
		*argn = oldch;
		argp = skip_whitespace(argn);
	}
}

static void
colon_do_substitute(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :s/pat/rep/[g] — regex substitution over the addressed range ==
	 *
	 * Compiles the pattern and iterates over each line in [b, e].  On each
	 * line calls regex_search to find the match and build the replacement.
	 * The 'g' flag replaces all occurrences on the line (not just the first).
	 * All replacements on the same command are chained into one undo unit.
	 * An empty pattern reuses the last search pattern.
	 */
	char *buf = cs->args; /* already past 's' and whitespace */
	int q = cs->q;
	int b = cs->b, e = cs->e;
	unsigned got = cs->got;
	char c;
	char *F;
	char *R = NULL;
	char *flags;
	size_t len_F;
	size_t len_R;
	int i;
	int gflag = 0;
	int subs = 0;
	int last_line = 0;
	int lines = 0;
	regex_t preg;
	int cflags;
	char *Rorig;
	int undo = 0;

	/* With no arguments buf is "", and buf + 1 is past its NUL. */
	c = buf[0];
	R = NULL;
	if (c != '\0') {
		F = buf + 1;
		R = strchr_backslash(F, c);
	}
	if (!R) {
		status_line(g, ":s expression missing delimiters");
		return;
	}
	len_F = (size_t)(R - F);
	*R++ = '\0';
	flags = strchr_backslash(R, c);
	if (flags) {
		*flags++ = '\0';
		gflag = *flags;
	}

	if (len_F) {
		free(g->last_search_pattern);
		g->last_search_pattern = xstrdup(F - 1);
		g->last_search_pattern[0] = '/';
	} else if (g->last_search_pattern[1] == '\0') {
		status_line_bold(g, "No previous search");
		return;
	} else {
		F = g->last_search_pattern + 1;
		len_F = strlen(F);
	}

	if (!(got & 1)) {
		q = begin_line(g, g->dot);
		b = e = count_lines(g, 0, q);
	} else if (!((got & 3) == 3)) {
		b = e;
	}

	Rorig = R;
	cflags = IS_IGNORECASE(g) ? REG_ICASE : 0;
	preg = NULL; /* so regfree() is a no-op if regcomp() below fails */
	if (regcomp(&preg, F, cflags) != 0) {
		status_line(g, ":s bad search pattern");
		regfree(&preg);
		return;
	}
	for (i = b; i <= e; i++) {
		int ls = q;
		int found;
		int eflags = 0;
	vc4:
		found = regex_search(g, q, &preg, Rorig, &len_F, &len_R, &R,
		                     eflags);
		if (found >= 0) {
			int bias;
			if (len_F)
				text_hole_delete(g, found, found + (int)len_F - 1,
				                 undo++ ? ALLOW_UNDO_CHAIN : ALLOW_UNDO);
			if (len_R != 0) {
				bias = string_insert(g, found, R,
				                     undo++ ? ALLOW_UNDO_CHAIN : ALLOW_UNDO);
				found += bias;
				ls += bias;
			}
			free(R);
			R = NULL;
			if (len_F || len_R != 0) {
				g->dot = ls;
				subs++;
				if (last_line != i) {
					last_line = i;
					++lines;
				}
			}
			if (gflag == 'g') {
				int next = found + (int)len_R;
				/* Zero-width match: step past it so the retry
				 * can't re-match the same empty position. */
				if (len_F == 0 && next < end_line(g, ls))
					next++;
				if (next < end_line(g, ls)) {
					q = next;
					eflags = REG_NOTBOL;
					goto vc4;
				}
			}
		}
		q = next_line(g, ls);
	}
	regfree(&preg);

	if (subs == 0) {
		status_line_bold(g, "No match");
	} else {
		dot_skip_over_ws(g);
		if (subs > 1)
			status_line(g, "%d substitutions on %d lines", subs, lines);
	}
}

static void
colon_do_version(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :version — print the version string on the status line ==
	 */
	(void)cs;
	status_line(g, "standalone vi");
}

static void
colon_do_metadata(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :metadata — print buffer/allocation diagnostics on the status line ==
	 *
	 * Shows the number of pieces in the piece tree, the size of its add
	 * buffer, and the name of the file being edited.
	 */
	(void)cs;
	status_line(g, "pieces=%zu add=%zu file=%s", ptpieces(g->pt),
	            g->pt->alen,
	            g->current_filename ? g->current_filename : "No file");
}

static void
colon_do_write(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :write / :wq / :wn / :x — write buffer to file ==
	 *
	 * Writes the addressed range (or entire buffer for :w with no range).
	 * Refuses to overwrite a different file unless ! is given.  After a
	 * successful full-buffer write, clears the modified flag.
	 *   :wq / :x — also exits (g->editing = 0)
	 *   :wn      — also advances to the next file
	 *   :x       — write only if modified, then exit
	 */
	int q = cs->q, r = cs->r;
	int should_write;
	int to_current; /* target is the file being edited */
	int size;
	int l;
	char *fn = g->current_filename;
	char *exp = NULL;

	should_write = (g->modified_count != 0 || cs->cmd[0] != 'x');
	if (should_write) {
		to_current = (fn != NULL);
		if (cs->args[0]) {
			struct stat statbuf;

			exp = expand_args(g, cs->args);
			if (exp == NULL)
				return;
			if (!cs->useforce && (fn == NULL || strcmp(fn, exp) != 0) &&
			    stat(exp, &statbuf) == 0) {
				status_line_bold(g, "File exists (:w! overrides)");
				free(exp);
				return;
			}
			to_current = (fn != NULL && strcmp(fn, exp) == 0);
			fn = exp;
			init_filename(g, fn);
		} else if (g->readonly_mode && !cs->useforce && fn) {
			status_line_bold(g, "'%s' is read only", fn);
			return;
		}
		if (!cs->useforce && to_current &&
		    (q != 0 || r != text_len(g) - 1)) {
			status_line_bold(g, "Use ! to write partial buffer");
			free(exp);
			return;
		}
		size = l = 0;
		size = r - q + 1;
		l = file_write(g, fn, q, r);
	} else {
		size = l = 0;
	}
	if (should_write && l < 0) {
		if (l == -1)
			status_line_bold_errno(g, fn);
	} else if (should_write) {
		int nlines = (l > 0) ? count_lines(g, q, q + l - 1) : 0;
		status_line(g, "'%s' %uL, %uC", fn, nlines, l);
	}
	if (!should_write || l == size) {
		if (should_write && q == 0 && q + l == text_len(g)) {
			g->modified_count = 0;
			g->last_modified_count = -1;
		}
		if (cs->cmd[1] == 'n') {
			g->editing = 0;
		} else if (cs->cmd[0] == 'x' || cs->cmd[1] == 'q') {
			int n = g->cmdline_filecnt - optind - 1;
			if (n > 0) {
				if (!cs->useforce) {
					status_line_bold(g, "%u more file(s) to edit", n);
					free(exp);
					return;
				}
				optind = g->cmdline_filecnt;
			}
			g->editing = 0;
		}
	}
	free(exp);
}

static void
colon_do_yank(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :yank [range] — copy addressed line(s) into the register ==
	 *
	 * Defaults to the current line if no address is given.  Shows the
	 * line/char count on the status line.
	 */
	int q = cs->q, r = cs->r;
	int lines;

	if (!(cs->got & 1)) {
		q = begin_line(g, g->dot);
		r = end_line(g, g->dot);
	}
	text_yank(g, q, r, g->ydreg, WHOLE);
	lines = count_lines(g, q, r);
	status_line(g, "Yank %d lines (%d chars) into [%c]", lines,
	            strlen(g->reg[g->ydreg]), what_reg(g));
}

/* ---- :run dispatcher -------------------------------------------------- */

/*
 * Tokenise buf into argv[].  Tokens are whitespace-separated; single- and
 * double-quoted tokens may contain spaces.  Modifies buf in-place.
 * Returns argc, or -1 when buf holds more tokens than max_argc.
 */
#define RUN_MAX_ARGS 32
static int
run_tokenize(char *buf, char *argv[], int max_argc)
{
	/*
	 * == Tokenise a :run argument string into argv[] ==
	 *
	 * Splits buf on whitespace.  Single- and double-quoted tokens may
	 * contain embedded spaces (the quote characters are stripped).
	 * Modifies buf in-place by NUL-terminating each token.
	 *
	 * - Returns argc, or -1 when buf holds more than max_argc tokens.
	 *
	 * Overflow is an error rather than a silent truncation because the
	 * tail that would be dropped changes what the command does: ':run
	 * pipe' rebuilds a shell command line out of argv and would otherwise
	 * filter the text through a command the user did not write.
	 */
	int argc = 0;
	char *p = buf;

	while (*p && argc < max_argc) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		if (*p == '"' || *p == '\'') {
			char q = *p++;
			argv[argc++] = p;
			while (*p && *p != q)
				p++;
			if (*p)
				*p++ = '\0';
		} else {
			argv[argc++] = p;
			while (*p && *p != ' ' && *p != '\t')
				p++;
			if (*p)
				*p++ = '\0';
		}
	}
	if (argc == max_argc) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p != '\0')
			return -1;
	}
	return argc;
}

static void
colon_do_run(struct editor *g, const struct colon_state *cs)
{
	/*
	 * == :run cmd [args] — invoke a built-in editing command by name ==
	 *
	 * Tokenises the argument string and dispatches to run_dispatch().
	 * The addressed range (or the full buffer) is passed as the region
	 * the command operates on.
	 */
	char *argv[RUN_MAX_ARGS];
	int argc;
	int range_start, range_end;

	if (cs->got & 1) {
		range_start = cs->q;
		range_end = cs->r;
	} else {
		range_start = 0;
		range_end = text_len(g) - 1;
	}

	argc = run_tokenize(cs->args, argv, RUN_MAX_ARGS);
	if (argc < 0) {
		status_line(g, ":run: too many arguments (max %d)",
		            RUN_MAX_ARGS - 1);
		return;
	}
	if (argc == 0) {
		status_line(g, ":run: no command given");
		return;
	}
	run_dispatch(g, argc, argv, range_start, range_end);
}

/* ---- shell execution ------------------------------------------------- */

/*
 * Run a shell command, show its output on screen, wait for Enter.
 * Used by :!cmd.  An empty cmd launches $SHELL interactively.
 */
static void
colon_do_shell(struct editor *g, const char *cmd)
{
	/*
	 * == :!cmd — run a shell command and wait for Enter ==
	 *
	 * Temporarily restores cooked mode, runs cmd via system(), then prompts
	 * "Press ENTER to continue" before returning to raw mode and redrawing.
	 * An empty cmd launches $SHELL interactively.
	 */
	const char *sh;

	if (!cmd || !*cmd) {
		sh = getenv("SHELL");
		if (!sh || !*sh)
			sh = "/bin/sh";
	} else {
		sh = cmd;
	}

	go_bottom_and_clear_to_eol(g);
	fflush(NULL);
	cookmode(g);
	system(sh);
	fputs("\n[Press ENTER to continue]", stdout);
	fflush(NULL);
	{
		char buf[1];
		while (read(STDIN_FILENO, buf, 1) == 1) {
			if (buf[0] == '\r' || buf[0] == '\n' ||
			    buf[0] == ASCII_ESC)
				break;
		}
	}
	rawmode(g);
	redraw(g, TRUE);
}

/*
 * Run cmd via /bin/sh with [q,r] as its stdin, capture stdout+stderr, and
 * on a zero exit status replace [q,r] with the captured output.  Used by
 * :{range}!cmd.
 */
void
colon_do_filter(struct editor *g, int q, int r, const char *cmd)
{
	/*
	 * == :{range}!cmd — filter the addressed lines through cmd ==
	 *
	 * Writes [q,r] to a temp file so cmd can read it as stdin without the
	 * write-side/read-side pipe deadlock a single bidirectional pipe would
	 * risk, runs cmd via /bin/sh with a pipe capturing stdout, then on
	 * exit 0 replaces [q,r] with the captured output.  A non-zero exit
	 * leaves the buffer untouched and shows the command's stderr on the
	 * status line.
	 *
	 * stderr goes to a second temp file rather than into the stdout pipe:
	 * a filter that exits 0 while warning on stderr (python -W,
	 * clang-format, many linters) would otherwise have its warning text
	 * inserted into the user's buffer.  It is read back only on failure,
	 * to build the message.
	 */
	char tmpname[] = "/tmp/vic-filter-XXXXXX";
	char errname[] = "/tmp/vic-filter-err-XXXXXX";
	int tmpfd;
	int errfd;
	int pipefd[2];
	pid_t pid;
	int status = 0;
	char *buf;
	char *range_text;
	size_t len = 0;
	ssize_t wrc;

	if (!cmd || !*cmd) {
		status_line(g, "!: no command given");
		return;
	}

	tmpfd = mkstemp(tmpname);
	if (tmpfd < 0) {
		status_line_bold(g, "mkstemp: %s", strerror(errno));
		return;
	}
	unlink(tmpname);
	range_text = text_copy(g, q, r - q + 1);
	wrc = full_write(tmpfd, range_text, (size_t)(r - q + 1));
	free(range_text);
	if (wrc < 0) {
		status_line_bold(g, "write: %s", strerror(errno));
		close(tmpfd);
		return;
	}
	lseek(tmpfd, 0, SEEK_SET);

	errfd = mkstemp(errname);
	if (errfd < 0) {
		status_line_bold(g, "mkstemp: %s", strerror(errno));
		close(tmpfd);
		return;
	}
	unlink(errname);

	if (pipe(pipefd) < 0) {
		status_line_bold(g, "pipe: %s", strerror(errno));
		close(tmpfd);
		close(errfd);
		return;
	}
	pid = fork();
	if (pid < 0) {
		status_line_bold(g, "fork: %s", strerror(errno));
		close(tmpfd);
		close(errfd);
		close(pipefd[0]);
		close(pipefd[1]);
		return;
	}
	if (pid == 0) {
		dup2(tmpfd, STDIN_FILENO);
		close(tmpfd);
		dup2(errfd, STDERR_FILENO);
		close(errfd);
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(tmpfd);
	close(pipefd[1]);

	buf = drain_fd(pipefd[0], &len);
	close(pipefd[0]);

	if (waitpid(pid, &status, 0) < 0)
		status = -1;

	/* A read error means the capture is incomplete.  Since the capture is
	 * about to REPLACE the addressed lines, a partial one is data loss;
	 * report it and leave the buffer alone. */
	if (buf == NULL) {
		close(errfd);
		status_line_bold(g, "!%s: read: %s", cmd, strerror(errno));
		return;
	}
	/* new_len is an int; refuse rather than wrap it negative, which would
	 * delete the range and insert nothing. */
	if (len > (size_t)INT_MAX) {
		free(buf);
		close(errfd);
		status_line_bold(g, "!%s: output too large", cmd);
		return;
	}

	if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		char safe[PRINT_LITERAL_LEN];
		char *emsg;
		size_t elen = 0;

		free(buf);
		lseek(errfd, 0, SEEK_SET);
		emsg = drain_fd(errfd, &elen);
		close(errfd);
		while (elen > 0 &&
		       (emsg[elen - 1] == '\n' || emsg[elen - 1] == '\r'))
			emsg[--elen] = '\0';
		/* The message is whatever the command wrote to stderr, so it
		 * goes through print_literal before it reaches the terminal:
		 * raw escape sequences in it would otherwise repaint or
		 * reposition the screen from inside the status line. */
		if (elen > 0) {
			print_literal(safe, emsg);
			status_line_bold(g, "!%s: %s", cmd, safe);
		} else
			status_line_bold(g, "!%s: exit %d", cmd,
			                 (status >= 0 && WIFEXITED(status))
			                     ? WEXITSTATUS(status)
			                     : -1);
		free(emsg);
		return;
	}
	close(errfd);

	if (len > 0 && buf[len - 1] != '\n')
		buf[len++] = '\n';
	/* buffer_replace_range returns a bias that is always 0 now that q is
	 * an offset; the call site keeps the old adjust-by-bias form. */
	q += buffer_replace_range(g, q, r, buf, (int)len);
	g->dot = q;
	status_line(g, "%d lines filtered",
	            len > 0 ? count_lines(g, q, q + (int)len - 1) : 0);
	free(buf);
}

void
filter_prompt_and_run(struct editor *g, int q, int r, const char *prompt)
{
	/*
	 * == Prompt for a shell command and filter [q, r] through it ==
	 *
	 * Shared by the ! operator (operator.c) and visual-mode ! (visual.c).
	 * The range is handed over as offsets rather than re-derived from an
	 * address string, so the '< '> marks are left untouched and colon()'s
	 * address parser is not re-entered.  prompt is cosmetic only; the
	 * caller has already resolved the range.
	 *
	 * get_input_line returns the prompt itself when the user presses ESC,
	 * and returns a short string when the user backspaces past the prompt;
	 * both leave no command text, so both are a no-op here.
	 */
	char *line;
	size_t plen = strlen(prompt);

	term_cursor_shape_set(term_cursor_shape_get_ex());
	line = get_input_line(g, prompt);
	if (strlen(line) <= plen)
		return;
	line = skip_whitespace(line + plen);
	if (*line)
		colon_do_filter(g, q, r, line);
}

/* ---- dispatcher ------------------------------------------------------ */

/*
 * Dispatch table for colon commands.  The engine does a linear scan and
 * calls the first entry whose name starts with cmd (prefix match) and
 * whose minimum abbreviation length is satisfied.
 *
 * Ordering rules that matter:
 *   features before file     — 'f' → features; 'fi' mismatches "fe..." → file
 *   set before substitute    — 'se' → set (min=2); 's' skips set → substitute
 *   read before reload/rewind — 'r','re' → read; 'rel' and 'rew' mismatch
 *                              "rea", so they reach reload and rewind
 *   vglobal before version   — 'v' → vglobal; 've' mismatches "vg" → version
 *   mark / metadata          — both min=2 and diverge at 'a'/'e', so 'm'
 *                              alone matches neither; order doesn't matter
 *   write before wq/wn/x     — order within write aliases is irrelevant
 */
struct colon_entry {
	const char *name;
	int min; /* 0 = any prefix; >0 = require at least this many chars */
	colon_fn fn;
};

static const struct colon_entry colon_cmds[] = {
    {"delete", 1, colon_do_delete},
    {"edit", 1, colon_do_edit},
    {"features", 1, colon_do_features},
    {"file", 2, colon_do_file}, /* 'fi' to avoid clash with 'f'=features */
    {"global", 1, colon_do_global},
    {"highlight", 2, colon_do_highlight},
    {"list", 1, colon_do_list},
    {"mark", 2, colon_do_mark},         /* 'ma' to avoid single-letter ambiguity */
    {"metadata", 2, colon_do_metadata}, /* 'me' to avoid clash with 'ma'=mark */
    {"next", 1, colon_do_quit},
    {"prev", 1, colon_do_quit},
    {"quit", 1, colon_do_quit},
    {"read", 1, colon_do_read},
    {"reload", 3, colon_do_reload}, /* 'rel' to avoid clash with 'r'/'re'=read */
    {"rewind", 3, colon_do_rewind}, /* 'rew' to avoid clash with 'r'/'re'=read */
    {"run", 2, colon_do_run},       /* 'ru' to avoid clash with 'r'=read */
    {"set", 2, colon_do_set},       /* 'se' to avoid clash with 's'=substitute */
    {"substitute", 1, colon_do_substitute},
    {"version", 2, colon_do_version}, /* 've' to avoid clash with 'v'=vglobal */
    {"vglobal", 1, colon_do_vglobal},
    {"wn", 2, colon_do_write},
    {"wq", 2, colon_do_write},
    {"write", 1, colon_do_write},
    {"x", 1, colon_do_write},
    {"yank", 1, colon_do_yank},
};

void
colon(struct editor *g, char *buf)
{
	/*
	 * == Parse and execute one ex (colon) command ==
	 *
	 * Entry point for all ':'-prefixed commands.  Strips leading colons and
	 * whitespace, calls get_address to resolve any range, then:
	 *
	 *   '!'  — delegates to colon_do_shell (no range) or colon_do_filter
	 *          (range given, e.g. ':%!sort')
	 *   '='  — delegates to colon_do_linenum
	 *   bare address — delegates to colon_do_addr_jump
	 *   alpha command — looks up colon_cmds[] (prefix match, min length
	 *                   respected) and calls the matching handler
	 *
	 * After the handler returns, g->dot is clamped within the buffer via
	 * bound_dot().
	 */
	char cs_cmd[16]; /* longest command name: "substitute" (10 chars) */
	struct colon_state cs;
	size_t i;

	while (*buf == ':')
		buf++;
	buf = skip_whitespace(buf);
	if (!*buf || *buf == '"')
		goto done;

	cs.b = cs.e = -1;
	cs.got = 0;
	buf = get_address(g, buf, &cs.b, &cs.e, &cs.got);
	if (buf == NULL)
		goto done;
	cs.buf = buf;

	cs.q = 0;
	cs.r = text_len(g) - 1;
	if (cs.got & 1) { /* GOT_ADDRESS */
		int lines;
		/* total_line_count caches against modified_count; this block
		 * now runs for every addressed command, so the uncached
		 * count_lines full-buffer scan it used to do is not free. */
		if (cs.e < 0 || cs.e > (lines = total_line_count(g))) {
			status_line_bold(g, "Invalid range");
			goto done;
		}
		cs.q = cs.r = find_line(g, cs.e);
		if ((cs.got & 3) != 3) { /* !GOT_RANGE */
			cs.r = end_line(g, cs.q);
		} else {
			if (cs.b < 0 || cs.b > lines || cs.b > cs.e) {
				status_line_bold(g, "Invalid range");
				goto done;
			}
			cs.q = find_line(g, cs.b);
			cs.r = end_line(g, cs.r);
		}
	}

	if (*buf == '!') {
		if (cs.got & 1)
			colon_do_filter(g, cs.q, cs.r,
			                skip_whitespace(buf + 1));
		else
			colon_do_shell(g, skip_whitespace(buf + 1));
		goto done;
	}
	if (*buf == '=') {
		colon_do_linenum(g, cs.e, cs.got);
		goto done;
	}

	/* extract alpha-only command name; detect trailing ! as force flag */
	{
		const char *src = buf;
		int n = 0;
		while (*src && isalpha((unsigned char)*src) &&
		       n < (int)sizeof(cs_cmd) - 1)
			cs_cmd[n++] = *src++;
		cs_cmd[n] = '\0';
		cs.useforce = (*src == '!' &&
		               (!src[1] || isspace((unsigned char)src[1])));
		src += cs.useforce ? 1 : 0;
		cs.args = skip_whitespace((char *)src);
	}
	cs.cmd = cs_cmd;

	if (cs_cmd[0] == '\0') {
		colon_do_addr_jump(g, cs.e);
		goto done;
	}

	{
		int cmdlen = (int)strlen(cs_cmd);
		for (i = 0; i < ARRAY_SIZE(colon_cmds); i++) {
			const struct colon_entry *e = &colon_cmds[i];
			if (strncmp(cs_cmd, e->name, (size_t)cmdlen) == 0 &&
			    cmdlen >= e->min) {
				e->fn(g, &cs);
				goto done;
			}
		}
		not_implemented(g, cs_cmd);
	}

done:
	g->dot = bound_dot(g, g->dot);
}
