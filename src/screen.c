/*
 * screen.c - screen rendering and refresh.
 *
 * Maintains a shadow screen buffer (g->screen) — one string per row —
 * and diffs it against the newly formatted content on each refresh to
 * minimise terminal writes.
 *
 * Key entry points:
 *   refresh()          — full or partial redraw; repositions screenbegin if
 *                        the cursor has scrolled off, then redraws changed
 *                        lines and moves the hardware cursor
 *   screen_erase()     — blank the shadow buffer (forces full repaint)
 *   new_screen()       — (re)allocate the shadow buffer after a resize
 *
 * Line formatting (format_line) renders one buffer line into a string,
 * inserting line numbers, visual-mode highlighting, tab expansion, and
 * non-printable escapes.  skip_line_to_offset handles horizontal scrolling.
 * Both read the line from a copy taken out of the text (text_copy), and
 * compare positions as byte offsets into the text.
 *
 * With 'color-escape' active (:run color-escape) an SGR escape sequence in
 * the buffer occupies no display column and is passed through to the
 * terminal instead of being shown as "^[[...m", so the document's own
 * colours render.  See esc_sgr_store.
 *
 * All upward calls (cursor sync, option queries, visual range, terminal
 * writes) go through screen_hooks.
 */
#include "screen.h"
#include "color.h"
#include "regex.h"

#include "codepoint.h"
#include "line.h"
#include "status.h"
#include "term.h"
#include "text.h"
#include "visual.h"

#define ESC "\033"
#define ESC_CLEAR2EOS ESC "[J"
#define ESC_SET_CURSOR_TOPLEFT ESC "[H"
#define ESC_BOLD_TEXT ESC "[7m"
#define ESC_NORM_TEXT ESC "[m"

/*
 * SGR escape sequences for each (in_visual, attr) state combination.
 * Every entry is a complete self-contained SGR sequence: format_line emits
 * one entry per attribute change and nothing else, so each must fully
 * replace the previous attribute rather than add to it.  That is why the
 * syntax entries lead with the 0 (reset) parameter — SGR 1 (bold) does not
 * clear SGR 2 (dim) and vice versa, so a bare "\033[1m" after a comment
 * would render the next token dim AND bold.  The colour codes this row
 * replaced were self-replacing and did not need it.
 *
 * Monochromatic scheme (vim-monochrome style, black background):
 * NORMAL = reset, COMMENT = dim (dark grey), STRING = grey (256-color 245),
 * PREPROC = bold, KEYWORD = bold (white and bold on a black background),
 * NUMBER = normal, ITALIC = italic.
 *
 * Visual selection uses plain reverse video (\033[7m) for all syntax
 * attribute types.  Combining reverse with a syntax color (e.g. \033[7;35m)
 * can produce a highlight that is visually indistinguishable from the
 * un-selected syntax color on certain terminals and color schemes.  Pure
 * reverse video is terminal-agnostic and always produces a visible contrast.
 */
static const char *const sgr_table[2][ATTR_COUNT] = {
    /* not in visual selection — monochrome:
     * bold = keyword/preproc, dim = comment, grey = string,
     * italic = markdown emphasis */
    {"\033[m", "\033[0;2m", "\033[0;38;5;245m", "\033[0;1m", "\033[0;1m",
     "\033[m", "\033[0;3m"},
    /* inside visual selection — plain reverse video overrides syntax color */
    {"\033[7m", "\033[7m", "\033[7m", "\033[7m", "\033[7m", "\033[7m",
     "\033[7m"},
};

void
screen_erase(struct editor *g)
{
	/*
	 * == Clear the shadow screen buffer, forcing a full repaint next refresh ==
	 *
	 * Sets the first byte of every row in g->screen to '\0'.  On the next
	 * call to refresh(), every line will compare as changed and be redrawn.
	 */
	int off;

	/*
	 * Walk the rows the buffer was allocated with, not g->rows: the two
	 * agree only if new_screen was last called with g->rows.
	 */
	if (g->screen == NULL || g->screen_line_size <= 0)
		return;
	for (off = 0; off < g->screensize; off += g->screen_line_size)
		g->screen[off] = '\0';
}

void
new_screen(struct editor *g, int ro, int co)
{
	/*
	 * == Allocate or reallocate the shadow screen buffer ==
	 *
	 * Called at startup and on SIGWINCH.  Allocates ro rows * screen_line_size
	 * bytes (sized to hold co columns of expanded UTF-8 plus SCREEN_LINE_SLACK)
	 * and clears it.
	 */
	free(g->screen);
	g->screen_line_size = co * 4 + SCREEN_LINE_SLACK;
	g->screensize = ro * g->screen_line_size;
	g->screen = xmalloc(g->screensize);
	screen_erase(g);
}

unsigned
screen_line_number_width(struct editor *g)
{
	/*
	 * == Return the width in columns reserved for the line-number gutter ==
	 *
	 * Returns 0 when 'number' and 'relativenumber' are both off.  Otherwise
	 * computes the number of digits needed for the highest line number plus
	 * one column for the trailing space separator.
	 */
	int max_line;
	unsigned width;

	if (!(IS_NUMBER(g) || IS_RELATIVENUMBER(g)))
		return 0;

	max_line = total_line_count(g);
	for (width = 1; max_line >= 10; max_line /= 10)
		width++;

	return width + 1;
}

int
screen_text_columns_on_screen(struct editor *g)
{
	/*
	 * == Return the number of columns available for text content ==
	 *
	 * Subtracts the line-number gutter width from g->columns.  Returns at
	 * least 1 so there is always space for text.
	 */
	int text_cols = (int)g->columns - (int)screen_line_number_width(g);

	if (text_cols < 1)
		text_cols = 1;
	return text_cols;
}

/* ---- color-escape ------------------------------------------------------ */

static int
is_sgr_reset(const char *p, int n)
{
	/*
	 * == True if the n-byte SGR sequence at p resets all attributes ==
	 *
	 * SGR with no parameters ("\033[m") and SGR whose parameters are all
	 * zero ("\033[0m", "\033[00m", "\033[0;0m") both restore the default.
	 * Recognising them lets esc_sgr_store drop the carry instead of
	 * re-emitting a sequence that only undoes itself.
	 */
	int i;

	for (i = 2; i < n - 1; i++) {
		if (p[i] != '0' && p[i] != ';')
			return 0;
	}
	return 1;
}

static void
esc_sgr_store(struct editor *g, const char *p, int n)
{
	/*
	 * == Record the SGR sequence now in effect for 'color-escape' mode ==
	 *
	 * g->esc_sgr holds the colour that applies to the text following the
	 * last SGR sequence seen.  format_line re-emits it after a visual or
	 * search-highlight span ends, and refresh carries it from one line to
	 * the next so a colour opened on an earlier line keeps applying.
	 *
	 * An empty g->esc_sgr means the terminal default.  A reset sequence
	 * ("\033[m" or "\033[0m") therefore clears the buffer rather than
	 * filling it, and a sequence too long to hold does the same — the text
	 * renders correctly on its own line, and only the carry is lost.
	 */
	if (n <= 0 || n >= ESC_SGR_MAX || is_sgr_reset(p, n)) {
		g->esc_sgr[0] = '\0';
		return;
	}
	memcpy(g->esc_sgr, p, (size_t)n);
	g->esc_sgr[n] = '\0';
}

static int
skip_line_to_offset(struct editor *g, const char *lb, int line_start,
                    int lend, int src, int ofs, int *co)
{
	/*
	 * == Advance src past the first ofs display columns of the current line ==
	 *
	 * Used for horizontal scrolling (g->offset).  Updates *co with the
	 * actual column reached (may exceed ofs when a wide character straddles
	 * the boundary).  Tabs and multi-byte UTF-8 sequences are accounted for.
	 * Stops at the end of the buffer or at the line's newline.
	 *
	 * src and lend are text offsets; lb holds a copy of the line's bytes
	 * [line_start, lend), so the byte at offset q is lb[q - line_start].
	 */
	while (src < lend && lb[src - line_start] != '\n' && *co < ofs) {
		unsigned char c = (unsigned char)lb[src - line_start];

		if (g->color_escape && c == ASCII_ESC) {
			int is_sgr = 0;
			int n = csi_len(lb + (src - line_start), lb + (lend - line_start),
			                &is_sgr);

			if (n > 0) {
				/*
				 * The sequence is scrolled off the left edge, but
				 * the colour it sets still applies to the text that
				 * remains visible, so record it for the prologue.
				 */
				if (is_sgr)
					esc_sgr_store(g, lb + (src - line_start), n);
				src += n;
				continue;
			}
		}

		if (c >= ' ' && c < ASCII_DEL && c != '\t') {
			int run = src;
			int need = ofs - *co;

			while (run < lend && need > 0) {
				unsigned char rc = (unsigned char)lb[run - line_start];
				if (rc == '\n' || rc == '\t' || rc < ' ' || rc >= ASCII_DEL)
					break;
				run++;
				need--;
			}

			*co += run - src;
			src = run;
			continue;
		}

		if (c == '\t') {
			*co = next_tabstop(g, *co) + 1;
			src = cp_next(g, src);
			continue;
		}

		if (c < ' ' || c == ASCII_DEL) {
			*co += 2;
			src = cp_next(g, src);
			continue;
		}

		{
			int next = cp_next(g, src);
			int width = utf8_cell_width(lb + (src - line_start),
			                            lb + (next - line_start));
			if (width <= 0)
				width = 1;
			*co += width;
			src = next;
		}
	}

	return src;
}

static char *
render_lnum(struct editor *g, char *dest, int src,
            int line_no, int cur_line, unsigned lnum_width)
{
	/*
	 * == Write the line-number gutter into dest[0..lnum_width-1] ==
	 *
	 * Renders the absolute line number (or relative distance when
	 * 'relativenumber' is set), right-justified in a field of lnum_width-1
	 * followed by a space.  Past-end rows (src >= text_len(g)) are left blank.
	 * Returns dest + lnum_width.
	 */
	if (lnum_width == 0)
		return dest;
	memset(dest, ' ', lnum_width);
	if (src < text_len(g)) {
		int shown = line_no;

		if (IS_RELATIVENUMBER(g)) {
			int rel = cur_line - line_no;
			if (rel < 0)
				rel = -rel;
			if (!IS_NUMBER(g) || rel != 0)
				shown = rel;
		}
		snprintf(dest, (size_t)lnum_width + 1, "%*d ", (int)lnum_width - 1,
		         shown);
	}
	return dest + lnum_width;
}

static int
scan_line_colors(const struct colorizer *colorizer, const char *src,
                 const char *end,
                 char *attrs, int *color_state)
{
	/*
	 * == Colorize one source line and populate attrs[] ==
	 *
	 * Calls the colorizer's colorize() function on the slice [src, end) of
	 * a line copied out of the text.
	 * Each byte in attrs[] receives one of the ATTR_* constants.  Updates
	 * *color_state with the end-of-line colorizer state (needed because
	 * multi-line constructs such as block comments span line boundaries).
	 * Returns the number of bytes scanned (up to VI_MAX_LINE).
	 */
	int len = 0;
	const char *p = src;

	while (p < end && *p != '\n' && len < VI_MAX_LINE) {
		p++;
		len++;
	}
	*color_state = colorizer->colorize(*color_state, src, len, attrs);
	return len;
}

static void
scan_line_highlight_attrs(const regex_t *re, const char *src, int len,
                          char *attrs)
{
	/*
	 * == Mark bytes inside /hlsearch matches on this line ==
	 *
	 * Copies [src, src+len) to a local NUL-terminated buffer, then runs
	 * regexec in a forward loop, setting attrs[i]=1 for every byte that
	 * falls within a match.  Zero-length matches advance by one byte to
	 * avoid infinite loops.  Results overlay syntax-color attrs so
	 * highlights take priority in the SGR selection logic.
	 */
	char buf[VI_MAX_LINE + 1];
	regmatch_t m;
	int pos = 0;

	if (len > VI_MAX_LINE)
		len = VI_MAX_LINE;
	memcpy(buf, src, (size_t)len);
	buf[len] = '\0';
	memset(attrs, 0, (size_t)len);

	while (pos < len) {
		int flags = pos > 0 ? REG_NOTBOL : 0;
		if (regexec(re, buf + pos, 1, &m, flags) != 0)
			break;
		int start = pos + (int)m.rm_so;
		int end = pos + (int)m.rm_eo;
		if (end <= start) {
			pos = start + 1;
			continue;
		}
		if (end > len)
			end = len;
		memset(attrs + start, 1, (size_t)(end - start));
		pos = end;
	}
}

static char *
format_line(struct editor *g, int src, int line_no, int cur_line,
            unsigned lnum_width, int text_cols,
            const struct colorizer *colorizer,
            int *color_state, const regex_t *hl_re)
{
	/*
	 * == Format one buffer line into the screen output buffer ==
	 *
	 * Renders the line at src into g->scr_out_buf as a displayable string
	 * (NUL-terminated, at most text_cols display columns wide) with:
	 *   - line-number gutter via render_lnum
	 *   - horizontal scroll via skip_line_to_offset
	 *   - tab expansion (each tab fills to the next tabstop)
	 *   - control-character escaping (^X notation)
	 *   - visual-selection, search-highlight, and syntax-color SGR sequences
	 *   - the current line drawn as a linewise selection, if highlight_line
	 *     is set and no visual mode is active
	 *   - trailing space padding to text_cols
	 *
	 * Past-end rows render as a single '~' in the gutter column.
	 * Returns g->scr_out_buf.
	 *
	 * src is the text offset of the line start.  The line's bytes, with its
	 * newline, are copied once into lb; the byte at offset q is
	 * lb[q - line_start], and lend is the offset one past the copy.
	 * Positions (src, next, the visual bounds) stay text offsets.
	 */
	unsigned char c;
	int co;
	int shown_cols;
	int ofs = g->offset;
	int vstart = -1;
	int vstop = -1;
	int vbuftype;
	int cur_in_visual = 0;
	int cur_in_hl = 0;
	int cur_attr = ATTR_NORMAL;
	int have_visual = visual_get_range(g, &vstart, &vstop, &vbuftype);
	(void)vbuftype;
	/* A real selection takes precedence: the reversed line would hide it. */
	if (g->highlight_line && g->visual_mode == 0) {
		vstart = begin_line(g, g->dot);
		vstop = end_line(g, g->dot);
		have_visual = 1;
	}
	int bv_col_left = 0, bv_col_right = 0;
	int bv_row_top = -1, bv_row_bot_end = -1;
	int have_block_visual = (g->visual_mode == 3 && g->visual_anchor != -1);
	if (have_block_visual) {
		int bv_row_bot;
		block_visual_cols(g, &bv_col_left, &bv_col_right,
		                  &bv_row_top, &bv_row_bot);
		bv_row_bot_end = end_line(g, bv_row_bot);
	}
	char *dest = g->scr_out_buf;
	char *dest_end = dest + sizeof(g->scr_out_buf) - 1;
	int line_start = src;
	int lend;
	char *lb;
	char line_attrs[VI_MAX_LINE];
	char hl_attrs[VI_MAX_LINE];
	int line_len = 0;

	dest = render_lnum(g, dest, src, line_no, cur_line, lnum_width);

	if (src >= text_len(g)) {
		if (dest < dest_end)
			*dest++ = '~';
		*dest = '\0';
		return g->scr_out_buf;
	}

	lend = text_find(g, line_start, '\n');
	lend = lend < 0 ? text_len(g) : lend + 1;
	lb = text_copy(g, line_start, lend - line_start);

	if (colorizer) {
		line_len = scan_line_colors(colorizer, lb, lb + (lend - line_start),
		                            line_attrs, color_state);
		/* Emit a reset at the start of each colored line. */
		if (dest + 3 <= dest_end) {
			memcpy(dest, "\033[m", 3);
			dest += 3;
		}
	}
	if (hl_re) {
		if (line_len == 0) {
			const char *p = lb;
			while (p < lb + (lend - line_start) && *p != '\n' &&
			       line_len < VI_MAX_LINE) {
				p++;
				line_len++;
			}
		}
		if (line_len > 0)
			scan_line_highlight_attrs(hl_re, lb, line_len, hl_attrs);
	}

	co = 0;
	src = skip_line_to_offset(g, lb, line_start, lend, src, ofs, &co);

	if (g->color_escape) {
		/*
		 * Prologue: clear whatever attribute the previous row left
		 * active, then apply the colour in effect at the first visible
		 * column — which may have been set on an earlier line or in the
		 * part of this line scrolled off to the left.
		 */
		size_t n = strlen(g->esc_sgr);

		if (dest + 3 <= dest_end) {
			memcpy(dest, ESC_NORM_TEXT, 3);
			dest += 3;
		}
		if (n > 0 && dest + n <= dest_end) {
			memcpy(dest, g->esc_sgr, n);
			dest += n;
		}
	}

	shown_cols = 0;
	while (shown_cols < text_cols) {
		int next;
		int width;
		int new_visual;
		int new_hl;
		int new_attr;
		int byte_off;

		if (src >= lend)
			break;

		if (g->color_escape &&
		    (unsigned char)lb[src - line_start] == ASCII_ESC) {
			int is_sgr = 0;
			int n = csi_len(lb + (src - line_start), lb + (lend - line_start),
			                &is_sgr);

			if (n > 0) {
				/*
				 * Zero width: the sequence advances neither co nor
				 * shown_cols.  Only SGR is passed through — any other
				 * CSI sequence would move the cursor or erase part of
				 * the screen, so it is consumed and dropped.  Inside a
				 * visual or highlight span the colour is recorded but
				 * not emitted, so the span keeps its own attribute;
				 * the SGR-change block below restores it on exit.
				 */
				if (is_sgr) {
					esc_sgr_store(g, lb + (src - line_start), n);
					if (!cur_in_visual && !cur_in_hl &&
					    dest + n <= dest_end) {
						memcpy(dest, lb + (src - line_start), (size_t)n);
						dest += n;
					}
				}
				src += n;
				continue;
			}
		}

		next = cp_next(g, src);

		/* Skip bare continuation bytes (0x80–0xBF) and truncated multi-byte
		 * lead sequences.  These arise when multi-byte characters are being
		 * inserted one byte at a time and a redraw occurs mid-sequence.
		 * Sending partial UTF-8 to the terminal produces replacement glyphs;
		 * skipping here lets the render loop reach the '\n' cleanly. */
		{
			unsigned char fb = (unsigned char)lb[src - line_start];
			if (fb >= 0x80) {
				size_t have = (size_t)(next - src);
				size_t need = fb < 0xC0   ? 0
				              : fb < 0xE0 ? 2
				              : fb < 0xF0 ? 3
				                          : 4;
				if (need == 0 || have < need) {
					src = next;
					continue;
				}
			}
		}

		c = (unsigned char)lb[src - line_start];
		if (c == '\n')
			break;

		if (have_block_visual)
			new_visual = (src >= bv_row_top && src <= bv_row_bot_end &&
			              co >= bv_col_left && co <= bv_col_right)
			                 ? 1
			                 : 0;
		else
			new_visual = (have_visual && src >= vstart && src <= vstop) ? 1 : 0;
		byte_off = src - line_start;
		new_hl = (!new_visual && hl_re && byte_off < line_len &&
		          hl_attrs[byte_off])
		             ? 1
		             : 0;
		new_attr =
		    (colorizer && byte_off < line_len) ? line_attrs[byte_off] : ATTR_NORMAL;

		if (new_visual != cur_in_visual || new_hl != cur_in_hl ||
		    new_attr != cur_attr) {
			const char *sgr;
			if (new_visual)
				sgr = sgr_table[1][new_attr];
			else if (new_hl)
				sgr = "\033[43m";
			else
				sgr = sgr_table[0][new_attr];
			size_t n = strlen(sgr);
			if (dest + n <= dest_end) {
				memcpy(dest, sgr, n);
				dest += n;
			}
			if (g->color_escape && !new_visual && !new_hl &&
			    g->esc_sgr[0] != '\0') {
				n = strlen(g->esc_sgr);
				if (dest + n <= dest_end) {
					memcpy(dest, g->esc_sgr, n);
					dest += n;
				}
			}
			cur_in_visual = new_visual;
			cur_in_hl = new_hl;
			cur_attr = new_attr;
		}

		if (c == '\t') {
			int tabw = next_tabstop(g, co) - co + 1;
			int i;
			for (i = 0; i < tabw && shown_cols < text_cols; i++, co++) {
				if (co < ofs)
					continue;
				if (dest < dest_end)
					*dest++ = ' ';
				shown_cols++;
			}
			src = next;
			continue;
		}

		if (c < ' ' || c == ASCII_DEL) {
			char ctrl[2];
			int i;
			ctrl[0] = '^';
			ctrl[1] = (c == ASCII_DEL) ? '?' : (char)(c + '@');
			for (i = 0; i < 2 && shown_cols < text_cols; i++, co++) {
				if (co < ofs)
					continue;
				if (dest < dest_end)
					*dest++ = ctrl[i];
				shown_cols++;
			}
			src = next;
			continue;
		}

		width = utf8_cell_width(lb + (src - line_start),
		                        lb + (next - line_start));
		if (width <= 0) {
			if (co > ofs && shown_cols > 0) {
				size_t blen = (size_t)(next - src);
				if (dest + blen <= dest_end) {
					memcpy(dest, lb + (src - line_start), blen);
					dest += blen;
				}
			}
			src = next;
			continue;
		}

		if (co + width <= ofs) {
			co += width;
			src = next;
			continue;
		}
		if (co < ofs) {
			co += width;
			src = next;
			continue;
		}
		if (shown_cols + width > text_cols)
			break;

		if (dest + (next - src) <= dest_end) {
			memcpy(dest, lb + (src - line_start), (size_t)(next - src));
			dest += (next - src);
		}
		co += width;
		shown_cols += width;
		src = next;
	}

	/* Reset any active SGR before padding. */
	if (cur_in_visual || cur_in_hl || cur_attr != ATTR_NORMAL || colorizer ||
	    g->color_escape) {
		if (dest + 3 <= dest_end) {
			memcpy(dest, "\033[m", 3);
			dest += 3;
		}
	}

	if (shown_cols < text_cols) {
		int spaces = text_cols - shown_cols;
		while (spaces-- > 0 && dest < dest_end)
			*dest++ = ' ';
	}

	*dest = '\0';
	free(lb);
	return g->scr_out_buf;
}

static int
highlight_pattern_hash(const char *pat)
{
	/*
	 * == Cheap hash of the highlight pattern string ==
	 *
	 * Used to detect when the pattern changes so the screen is force-redrawn.
	 * djb2 variant; returns 0 for NULL.
	 */
	int h = 5381;
	if (!pat)
		return 0;
	for (; *pat; pat++)
		h = h * 31 + (unsigned char)*pat;
	return h;
}

void
refresh(struct editor *g, int full_screen)
{
	/*
	 * == Redraw the screen, writing only changed lines ==
	 *
	 * Queries terminal dimensions, syncs the cursor row/column, and formats
	 * each visible line via format_line.  Lines are compared to the shadow
	 * buffer (g->screen); only differing lines are emitted to stdout.
	 *
	 * - full_screen=TRUE forces all lines to be redrawn (used after :e,
	 *   window resize, or Ctrl-L).
	 * - Returns early (cursor move only) when nothing has changed and
	 *   visual/relative-number/highlight-line modes are off.
	 * - Compiles the highlight regex once per refresh for hlsearch.
	 * - Pre-scans lines above screenbegin to seed the colorizer state, and
	 *   the carried SGR sequence when 'color-escape' is active.
	 */
	int li;
	int text_cols;
	int line_no = 0;
	int cur_line = 0;
	unsigned lnum_width;
	int tp;
	char *sp;
	const struct colorizer *colorizer;
	int color_state;
	regex_t hl_re;
	regex_t *hl_rep = NULL;
	int hl_hash;

	if (!g->get_rowcol_error) {
		unsigned c = g->columns;
		unsigned r = g->rows;
		query_screen_dimensions(g);
		full_screen |= (c - g->columns) | (r - g->rows);
	}
	sync_cursor(g, g->dot, &g->crow, &g->ccol);
	lnum_width = screen_line_number_width(g);
	text_cols = screen_text_columns_on_screen(g);

	hl_hash = highlight_pattern_hash(g->highlight_pattern);
	if (hl_hash != g->refresh_last_highlight_hash)
		full_screen = TRUE;

	if (!full_screen && g->screenbegin == g->refresh_last_screenbegin &&
	    g->offset == g->scr_old_offset &&
	    g->modified_count == g->refresh_last_modified_count && g->undo_q == 0 &&
	    g->visual_mode == 0 && !g->highlight_line && !IS_RELATIVENUMBER(g)) {
		place_cursor(g, g->crow, g->ccol + (int)lnum_width);
		if (!g->keep_index)
			g->cindex = g->ccol + g->offset;
		return;
	}

	/* Compile highlight pattern if one is active. */
	if (g->highlight_pattern && g->highlight_pattern[0] != '\0') {
		int cflags = REG_NEWLINE;
		if (IS_IGNORECASE(g))
			cflags |= REG_ICASE;
		if (regcomp(&hl_re, g->highlight_pattern, cflags) == 0)
			hl_rep = &hl_re;
	}

	if (lnum_width != 0) {
		line_no = count_lines(g, 0, g->screenbegin);
		cur_line = count_lines(g, 0, g->dot);
	}
	tp = g->screenbegin;

	/*
	 * color-escape: pre-scan the lines above the viewport for the SGR
	 * sequence still in effect at the first visible line, so a colour
	 * opened earlier in the document keeps applying after a scroll.
	 */
	if (g->color_escape) {
		int p = 0;

		g->esc_sgr[0] = '\0';
		while (p < g->screenbegin) {
			/*
			 * Jump to the next ESC, then copy its line from there on
			 * and scan every escape in the copy that starts before
			 * screenbegin.  A sequence never spans lines, so the copy
			 * holds all the bytes csi_len can look at.
			 */
			int eol, lim, clen, i;
			char *s;

			p = text_find(g, p, ASCII_ESC);
			if (p < 0 || p >= g->screenbegin)
				break;
			eol = text_find(g, p, '\n');
			if (eol < 0)
				eol = text_len(g);
			lim = eol < g->screenbegin ? eol : g->screenbegin;
			clen = eol - p;
			s = text_copy(g, p, clen);
			i = 0;
			while (p + i < lim) {
				int is_sgr = 0;
				int n;
				const char *e;

				e = memchr(s + i, ASCII_ESC, (size_t)(lim - p - i));
				if (e == NULL) {
					i = lim - p;
					break;
				}
				i = (int)(e - s);
				n = csi_len(s + i, s + clen, &is_sgr);
				if (n <= 0) {
					i++;
					continue;
				}
				if (is_sgr)
					esc_sgr_store(g, s + i, n);
				i += n;
			}
			free(s);
			p += i;
		}
	}

	/* Set up syntax colorizer; pre-scan to get state at the first visible line.
	 * Call colorize per line with NULL attrs — we only need the returned state.
	 * Each line is copied out of the text with one byte past llen, which is
	 * the byte the old in-place call left after the slice.
	 */
	colorizer = (IS_SYNTAX(g) && !g->color_escape)
	                ? colorizer_find(g->current_filename)
	                : NULL;
	color_state = 0;
	if (colorizer) {
		int p = 0;
		while (p < g->screenbegin && p < text_len(g)) {
			int eol = text_find(g, p, '\n');
			int llen;
			char *line;
			if (eol == -1 || eol >= g->screenbegin)
				eol = g->screenbegin;
			llen = eol - p;
			if (llen > VI_MAX_LINE)
				llen = VI_MAX_LINE;
			line = text_copy(g, p, llen + 1);
			color_state = colorizer->colorize(color_state, line, llen, NULL);
			free(line);
			p = eol + 1;
		}
	}

	for (li = 0; li < (int)g->rows - 1; li++) {
		char *out_buf;

		out_buf = format_line(g, tp, line_no, cur_line, lnum_width, text_cols,
		                      colorizer, &color_state, hl_rep);

		if (tp < text_len(g)) {
			int t = text_find(g, tp, '\n');
			if (t == -1)
				t = text_len(g) - 1;
			tp = t + 1;
			line_no++;
		}

		sp = &g->screen[li * g->screen_line_size];
		if (full_screen || g->offset != g->scr_old_offset || strcmp(sp, out_buf) != 0) {
			strncpy(sp, out_buf, g->screen_line_size - 1);
			sp[g->screen_line_size - 1] = '\0';
			place_cursor(g, li, 0);
			fputs(sp, stdout);
			clear_to_eol();
		}
	}

	if (hl_rep)
		regfree(&hl_re);

	place_cursor(g, g->crow, g->ccol + (int)lnum_width);

	if (!g->keep_index)
		g->cindex = g->ccol + g->offset;

	g->refresh_last_screenbegin = g->screenbegin;
	g->refresh_last_modified_count = g->modified_count;
	g->refresh_last_highlight_hash = hl_hash;
	g->scr_old_offset = g->offset;
}

void
redraw(struct editor *g, int full_screen)
{
	/*
	 * == Clear the terminal and redraw everything ==
	 *
	 * Moves to the top-left, clears to end-of-screen, invalidates the
	 * shadow buffer, and calls refresh + show_status_line.  Called for
	 * Ctrl-L (hard refresh) and after shell commands.
	 */
	fputs(ESC_SET_CURSOR_TOPLEFT ESC_CLEAR2EOS, stdout);
	screen_erase(g);
	g->last_status_cksum = 0;
	refresh(g, full_screen);
	show_status_line(g);
}