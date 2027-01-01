/*
 * test_color_md.c - unit tests for the Markdown syntax colorizer.
 *
 * Cross-line states (mirrors color_md.c):
 *   0  MD_NORMAL
 *   1  MD_CODE_BLOCK  (inside a fenced code block)
 *   2  MD_HTML_CMT    (inside an HTML comment)
 *   3  MD_BOLD_STAR   (inside **...** spanning lines)
 *   4  MD_BOLD_UNDER  (inside __...__ spanning lines)
 *   5  MD_CODE_SPAN   (inside `...` spanning lines; 6 for ``...``, etc.)
 *
 * ATTR mapping used by the colorizer (see color_md.c header):
 *   ATTR_KEYWORD  — headings, bold, horizontal rules
 *   ATTR_COMMENT  — blockquotes, HTML comments
 *   ATTR_STRING   — inline code, fenced code block content
 *   ATTR_ITALIC   — italic
 *   ATTR_PREPROC  — link label [...]
 *   ATTR_NUMBER   — link URL (...)
 */
#include "color_testutil.h"

extern const struct colorizer colorizer_md;
#define MD colorizer_md.colorize

/* ---- headings ----------------------------------------------------------- */

static void
test_headings(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "# Title", "KKKKKKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "## Section", "KKKKKKKKKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "### Sub", "KKKKKKK");
	CHECK(st == 0);
	/* # not followed by space: not a heading */
	st = CHECK_COLOR(MD, 0, "#nospace", "........");
	CHECK(st == 0);
}

/* ---- blockquote --------------------------------------------------------- */

static void
test_blockquote(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "> quoted", "CCCCCCCC");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, ">", "C");
	CHECK(st == 0);
}

/* ---- horizontal rule ---------------------------------------------------- */

static void
test_horiz_rule(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "---", "KKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "***", "KKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "___", "KKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "- - -", "KKKKK");
	CHECK(st == 0);
	/* fewer than 3 chars: not a rule */
	st = CHECK_COLOR(MD, 0, "--", "..");
	CHECK(st == 0);
}

/* ---- fenced code block -------------------------------------------------- */

static void
test_fenced_code(void)
{
	int st;

	/* opening fence: colored as ATTR_STRING, state → MD_CODE_BLOCK = 1 */
	st = CHECK_COLOR(MD, 0, "```", "SSS");
	CHECK(st == 1);
	st = CHECK_COLOR(MD, 0, "```c", "SSSS");
	CHECK(st == 1);
	/* content line: all ATTR_STRING */
	st = CHECK_COLOR(MD, 1, "int x = 0;", "SSSSSSSSSS");
	CHECK(st == 1);
	/* closing fence: ATTR_STRING, state → MD_NORMAL = 0 */
	st = CHECK_COLOR(MD, 1, "```", "SSS");
	CHECK(st == 0);

	/* tilde fence variant */
	st = CHECK_COLOR(MD, 0, "~~~", "SSS");
	CHECK(st == 1);
	st = CHECK_COLOR(MD, 1, "content", "SSSSSSS");
	CHECK(st == 1);
	st = CHECK_COLOR(MD, 1, "~~~", "SSS");
	CHECK(st == 0);
}

/* ---- inline code -------------------------------------------------------- */

static void
test_inline_code(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "`code`", "SSSSSS");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "x `y` z", "..SSS..");
	CHECK(st == 0);
}

static void
test_inline_code_multiline(void)
{
	int st;

	/* open: rest of line is code, state → MD_CODE_SPAN = 7 */
	st = CHECK_COLOR(MD, 0, "a `co", "..SSS");
	CHECK(st == 7);
	/* middle line: all code, even bold markers */
	st = CHECK_COLOR(MD, 7, "# **m", "SSSSS");
	CHECK(st == 7);
	/* close, then normal scanning resumes */
	st = CHECK_COLOR(MD, 7, "de` **b**", "SSS.KKKKK");
	CHECK(st == 0);
	/* blank line ends an unclosed span */
	st = CHECK_COLOR(MD, 7, "", "");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 7, "  ", "..");
	CHECK(st == 0);
	/* a fence ends an unclosed span and opens a code block */
	st = CHECK_COLOR(MD, 7, "```c", "SSSS");
	CHECK(st == 1);
}

static void
test_inline_code_runs(void)
{
	int st;

	/* a span closes only on a run of the same length */
	st = CHECK_COLOR(MD, 0, "``a`b`` c", "SSSSSSS..");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "`a``b` c", "SSSSSS..");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "``a`", "SSSS");
	CHECK(st == 8);
	st = CHECK_COLOR(MD, 8, "b` c`` d", "SSSSSS..");
	CHECK(st == 0);
}

/* ---- bold and italic ---------------------------------------------------- */

static void
test_bold(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "**bold**", "KKKKKKKK");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "__bold__", "KKKKKKKK");
	CHECK(st == 0);
}

static void
test_bold_multiline(void)
{
	int st;

	/* open: rest of line bold, state → MD_BOLD_STAR = 3 */
	st = CHECK_COLOR(MD, 0, "a **bo", "..KKKK");
	CHECK(st == 3);
	/* middle line: all bold, even a heading-like line */
	st = CHECK_COLOR(MD, 3, "# mid", "KKKKK");
	CHECK(st == 3);
	/* close, then normal scanning resumes */
	st = CHECK_COLOR(MD, 3, "ld** `c`", "KKKK.SSS");
	CHECK(st == 0);
	/* blank line ends an unclosed span */
	st = CHECK_COLOR(MD, 3, "", "");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 3, "  ", "..");
	CHECK(st == 0);
	/* a fence ends an unclosed span and opens a code block */
	st = CHECK_COLOR(MD, 3, "```c", "SSSS");
	CHECK(st == 1);
	st = CHECK_COLOR(MD, 4, "~~~", "SSS");
	CHECK(st == 1);
	/* underscore variant does not close on ** */
	st = CHECK_COLOR(MD, 0, "__x", "KKK");
	CHECK(st == 4);
	st = CHECK_COLOR(MD, 4, "y**z__", "KKKKKK");
	CHECK(st == 0);
}

static void
test_italic(void)
{
	int st;

	st = CHECK_COLOR(MD, 0, "*italic*", "IIIIIIII");
	CHECK(st == 0);
	st = CHECK_COLOR(MD, 0, "a _it_ b", "..IIII..");
	CHECK(st == 0);
}

static void
test_italic_multiline(void)
{
	int st;

	/* open: rest of line italic, state → MD_EM_STAR = 5 */
	st = CHECK_COLOR(MD, 0, "*hello", "IIIIII");
	CHECK(st == 5);
	/* close on the next line, then normal scanning resumes */
	st = CHECK_COLOR(MD, 5, "there* x", "IIIIII..");
	CHECK(st == 0);
	/* middle line: all italic, even a heading-like line */
	st = CHECK_COLOR(MD, 0, "*a", "II");
	CHECK(st == 5);
	st = CHECK_COLOR(MD, 5, "# mid", "IIIII");
	CHECK(st == 5);
	/* blank line ends an unclosed span */
	st = CHECK_COLOR(MD, 5, "", "");
	CHECK(st == 0);
	/* a fence ends an unclosed span and opens a code block */
	st = CHECK_COLOR(MD, 5, "```c", "SSSS");
	CHECK(st == 1);
	/* underscore variant, MD_EM_UNDER = 6 */
	st = CHECK_COLOR(MD, 0, "a _it", "..III");
	CHECK(st == 6);
	st = CHECK_COLOR(MD, 6, "al_ b", "III..");
	CHECK(st == 0);
}

/* ---- links -------------------------------------------------------------- */

static void
test_links(void)
{
	int st;

	/* [label](url): label → ATTR_PREPROC, url → ATTR_NUMBER */
	st = CHECK_COLOR(MD, 0, "[hi](url)", "PPPPNNNNN");
	CHECK(st == 0);
	/* label only, no url part */
	st = CHECK_COLOR(MD, 0, "[ref]", "PPPPP");
	CHECK(st == 0);
}

/* ---- HTML comment ------------------------------------------------------- */

static void
test_html_comment(void)
{
	int st;

	/* single-line comment */
	st = CHECK_COLOR(MD, 0, "<!-- hi -->", "CCCCCCCCCCC");
	CHECK(st == 0);
	/* open comment: state → MD_HTML_CMT = 2 */
	st = CHECK_COLOR(MD, 0, "<!-- open", "CCCCCCCCC");
	CHECK(st == 2);
	/* continuation */
	st = CHECK_COLOR(MD, 2, "middle", "CCCCCC");
	CHECK(st == 2);
	/* close */
	st = CHECK_COLOR(MD, 2, "end -->", "CCCCCCC");
	CHECK(st == 0);
}

/* ---- main --------------------------------------------------------------- */

int
main(void)
{
	test_headings();
	test_blockquote();
	test_horiz_rule();
	test_fenced_code();
	test_inline_code();
	test_inline_code_multiline();
	test_inline_code_runs();
	test_bold();
	test_bold_multiline();
	test_italic();
	test_italic_multiline();
	test_links();
	test_html_comment();
	SUMMARY();
}
