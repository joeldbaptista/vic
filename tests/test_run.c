/*
 * test_run.c - unit tests for run.c
 *
 * run.c is the `:run <command>` dispatch table and its built-in
 * commands.  Each command is handed a byte range and either
 * rewrites it or reports something on the status line, so the tests drive
 * run_dispatch and then check the buffer text or the captured message.
 *
 * buffer.c and undo.c are linked for real, so a transformation is also
 * checked by undoing it.  Nine symbols are stubbed: status_line (the
 * reporting commands have no other output), status_line_bold,
 * status_line_bold_errno, screen_erase, refresh, get_one_char,
 * reset_ydreg, showmatching and colon_do_filter.  The last records what
 * `:run pipe` hands it: the filtering itself lives in ex.c and is tested
 * there, so here only the command line and range it builds are checked.
 *
 * The fixture sets every mark to -1, as the editor does on load: trimsel
 * reads MARK_LT and MARK_GT and falls back to the ex range only when they
 * are unset, so a zeroed mark array would silently change its behaviour.
 */
#include "testutil.h"
#include "run.h"
#include "ex.h"
#include "buffer.h"
#include "pt.h"
#include "text.h"
#include "undo.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static struct editor g;
static char status_last[512];
static int status_calls;
static char filter_cmd[512];
static int filter_rs, filter_re;
static int filter_calls;

void
status_line(struct editor *x, const char *format, ...)
{
    va_list ap;

    (void)x;
    status_calls++;
    va_start(ap, format);
    vsnprintf(status_last, sizeof(status_last), format, ap);
    va_end(ap);
}

void
status_line_bold(struct editor *x, const char *format, ...)
{
    va_list ap;

    (void)x;
    status_calls++;
    va_start(ap, format);
    vsnprintf(status_last, sizeof(status_last), format, ap);
    va_end(ap);
}

void
status_line_bold_errno(struct editor *x, const char *fn)
{
    (void)x;
    status_calls++;
    snprintf(status_last, sizeof(status_last), "%s", fn);
}

void
screen_erase(struct editor *x)
{
    (void)x;
}

void
refresh(struct editor *x, int full_screen)
{
    (void)x;
    (void)full_screen;
}

int
get_one_char(struct editor *x)
{
    (void)x;
    return 0;
}

void
reset_ydreg(struct editor *x)
{
    (void)x;
}

void
showmatching(struct editor *x, int p)
{
    (void)x;
    (void)p;
}

void
colon_do_filter(struct editor *x, int q, int r, const char *cmd)
{
    (void)x;
    filter_calls++;
    filter_rs = q;
    filter_re = r;
    snprintf(filter_cmd, sizeof(filter_cmd), "%s", cmd);
}

/* ---- fixture ------------------------------------------------------------- */

static void
init(const char *content)
{
    size_t n = strlen(content);
    char *copy = NULL;
    int i;

    if (n) {
        copy = malloc(n + 1);
        if (!copy)
            abort();
        memcpy(copy, content, n + 1);
    }
    flush_undo_data(&g);
    ptfree(g.pt);
    free(g.highlight_pattern);
    memset(&g, 0, sizeof(g));
    g.pt               = ptnew(copy, n);
    g.tabstop          = 8;
    g.columns          = 80;
    g.undo_queue_state = UNDO_EMPTY;
    for (i = 0; i < (int)(sizeof(g.mark) / sizeof(g.mark[0])); i++)
        g.mark[i] = -1;
    status_calls   = 0;
    status_last[0] = '\0';
    filter_calls   = 0;
    filter_rs      = -1;
    filter_re      = -1;
    filter_cmd[0]  = '\0';
}

static const char *
dump(void)
{
    static char buf[1024];
    int n = text_len(&g);

    if (n > (int)sizeof(buf) - 1)
        n = (int)sizeof(buf) - 1;
    text_read(&g, 0, n, buf);
    buf[n] = '\0';
    return buf;
}

/* Run a :run command over the whole buffer. */
static void
run(const char *content, const char *a0, const char *a1, const char *a2)
{
    char *argv[3];
    int argc = 1;

    init(content);
    argv[0] = (char *)a0;
    if (a1) {
        argv[1] = (char *)a1;
        argc    = 2;
    }
    if (a2) {
        argv[2] = (char *)a2;
        argc    = 3;
    }
    run_dispatch(&g, argc, argv, 0, text_len(&g) - 1);
}

/* ---- dispatch ------------------------------------------------------------ */

static void
test_unknown_command(void)
{
    run("abc\n", "nosuchthing", NULL, NULL);
    CHECK(strcmp(dump(), "abc\n") == 0);
    CHECK(strstr(status_last, "unknown command") != NULL);
    CHECK(strstr(status_last, "nosuchthing") != NULL);
}

static void
test_no_arguments_is_a_no_op(void)
{
    char *argv[1];

    init("abc\n");
    argv[0] = (char *)"echo";
    /* argc 0 means nothing was typed after :run. */
    run_dispatch(&g, 0, argv, 0, text_len(&g) - 1);
    CHECK(strcmp(dump(), "abc\n") == 0);
    CHECK(status_calls == 0);
}

/* ---- trimsel ------------------------------------------------------------- */

static void
test_trimsel_both_ends(void)
{
    /* With no visual marks set, trimsel falls back to the ex range. */
    run("  ab  \n", "trimsel", NULL, NULL);
    CHECK(strcmp(dump(), "ab") == 0);

    run("  ab  \n", "trimsel", "0", NULL);
    CHECK(strcmp(dump(), "ab") == 0);
}

static void
test_trimsel_one_end(void)
{
    /* 1 strips the start only. */
    run("  ab  \n", "trimsel", "1", NULL);
    CHECK(strcmp(dump(), "ab  \n") == 0);

    /* 2 strips the end only. */
    run("  ab  \n", "trimsel", "2", NULL);
    CHECK(strcmp(dump(), "  ab") == 0);
}

static void
test_trimsel_uses_the_visual_marks(void)
{
    char *argv[1];

    /* x0 ' '1 ' '2 a3 b4 ' '5 y6 \n7 — the selection is [1,5]. */
    init("x  ab y\n");
    g.mark[MARK_LT] = 1;
    g.mark[MARK_GT] = 5;
    argv[0]         = (char *)"trimsel";
    run_dispatch(&g, 1, argv, 0, text_len(&g) - 1);
    /* Only the selected bytes are considered, so the x and y survive. */
    CHECK(strcmp(dump(), "xaby\n") == 0);
}

static void
test_trimsel_all_blanks(void)
{
    char *argv[1];

    init("x    y\n");
    g.mark[MARK_LT] = 1;
    g.mark[MARK_GT] = 4;
    argv[0]         = (char *)"trimsel";
    run_dispatch(&g, 1, argv, 0, text_len(&g) - 1);
    /* A selection of nothing but blanks is deleted outright. */
    CHECK(strcmp(dump(), "xy\n") == 0);
}

/* ---- align --------------------------------------------------------------- */

static void
test_align(void)
{
    /* Each line is padded so its first '=' lines up. */
    run("a=1\nbb=2\n", "align", "=", NULL);
    CHECK(strcmp(dump(), "a =1\nbb=2\n") == 0);
}

static void
test_align_missing_character(void)
{
    /* A line without the character is left as it is. */
    run("a=1\nplain\n", "align", "=", NULL);
    CHECK(strstr(dump(), "plain") != NULL);
}

/* ---- reporting commands -------------------------------------------------- */

static void
test_echo(void)
{
    run("x\n", "echo", "hello", "world");
    /* Arguments are joined with single spaces. */
    CHECK(strcmp(status_last, "hello world") == 0);
    /* The buffer is not touched. */
    CHECK(strcmp(dump(), "x\n") == 0);
}

/* ---- pipe ---------------------------------------------------------------- */

static void
test_pipe_no_command(void)
{
    run("x\n", "pipe", NULL, NULL);
    CHECK(filter_calls == 0);
    CHECK(strcmp(status_last, "pipe: no command given") == 0);
}

static void
test_pipe_empty_range(void)
{
    char *argv[] = {"pipe", "cat"};

    init("");
    run_dispatch(&g, 2, argv, 0, -1);
    CHECK(filter_calls == 0);
    CHECK(strcmp(status_last, "pipe: empty range") == 0);
}

static void
test_pipe_passes_range_and_command(void)
{
    /* Bare words reach the shell as written, so a bare '|' stays a
     * pipeline. */
    char *argv[] = {"pipe", "grep", "foo", "|", "sort"};

    init("a\nfoo\nb\n");
    run_dispatch(&g, 5, argv, 2, 5);
    CHECK(filter_calls == 1);
    CHECK(filter_rs == 2 && filter_re == 5);
    CHECK(strcmp(filter_cmd, "grep foo | sort") == 0);
}

static void
test_pipe_requotes_tokens(void)
{
    /* A token holding whitespace arrived quoted and is quoted again; a
     * single quote inside it is written as '\''.  An empty token is
     * quoted so it is not lost. */
    char *argv[] = {"pipe", "jq", ".a | .b", "it's x", ""};

    init("{}\n");
    run_dispatch(&g, 5, argv, 0, text_len(&g) - 1);
    CHECK(filter_calls == 1);
    CHECK(strcmp(filter_cmd, "jq '.a | .b' 'it'\\''s x' ''") == 0);
}

static void
test_echo_no_arguments(void)
{
    run("x\n", "echo", NULL, NULL);
    CHECK(strcmp(status_last, "") == 0);
}

static void
test_wc(void)
{
    /* o0..o6 "one two\n", t8.. "three\n" — 2 newlines, 3 words, 14 bytes. */
    run("one two\nthree\n", "wc", NULL, NULL);
    CHECK(strstr(status_last, "2 lines") != NULL);
    CHECK(strstr(status_last, "3 words") != NULL);
    CHECK(strstr(status_last, "14 bytes") != NULL);
}

static void
test_wc_tabs_separate_words(void)
{
    run("a\tb c\n", "wc", NULL, NULL);
    CHECK(strstr(status_last, "3 words") != NULL);
}

static void
test_col(void)
{
    run("ab\nabcd\n", "col", NULL, NULL);
    CHECK(strstr(status_last, "4") != NULL);
    CHECK(strcmp(dump(), "ab\nabcd\n") == 0);
}

static void
test_freq(void)
{
    run("aa bb aa cc aa bb\n", "freq", NULL, NULL);
    /* The three distinct words, most frequent first. */
    CHECK(strstr(status_last, "3 unique") != NULL);
    CHECK(strstr(status_last, "aa") != NULL);
    CHECK(strstr(status_last, "bb") != NULL);
    CHECK(strcmp(dump(), "aa bb aa cc aa bb\n") == 0);
}

static void
test_hash(void)
{
    run("abc\n", "hash", NULL, NULL);
    CHECK(strstr(status_last, "hash:") != NULL);
    /* The length reported is the range length, newline included. */
    CHECK(strstr(status_last, "len=4") != NULL);
    CHECK(strcmp(dump(), "abc\n") == 0);
}

static void
test_hash_is_stable(void)
{
    char first[512];

    run("abc\n", "hash", NULL, NULL);
    snprintf(first, sizeof(first), "%s", status_last);
    run("abc\n", "hash", NULL, NULL);
    /* The same bytes must hash to the same value, or :run hash replace
     * would not be reproducible. */
    CHECK(strcmp(first, status_last) == 0);
}

static void
test_hash_mod(void)
{
    run("foo bar\n", "hash", "mod", "4");
    CHECK(strstr(status_last, "2 identifiers") != NULL);
    CHECK(strcmp(dump(), "foo bar\n") == 0);
}

static void
test_hash_replace(void)
{
    run("foo bar\n", "hash", "replace", NULL);
    /* Each identifier is replaced by its hash literal, so no letters are
     * left. */
    CHECK(strstr(dump(), "foo") == NULL);
    CHECK(strstr(dump(), "bar") == NULL);
    CHECK(strlen(dump()) > 0);
}

/* ---- convert ------------------------------------------------------------- */

static void
test_convert_snake_to_camel(void)
{
    run("my_var\n", "convert", "s2c", NULL);
    CHECK(strcmp(dump(), "myVar\n") == 0);
    CHECK(strstr(status_last, "1 identifier changed") != NULL);
}

static void
test_convert_snake_to_upper_camel(void)
{
    run("my_var\n", "convert", "s2uc", NULL);
    CHECK(strcmp(dump(), "MyVar\n") == 0);
}

static void
test_convert_camel_to_snake(void)
{
    run("myVar\n", "convert", "c2s", NULL);
    CHECK(strcmp(dump(), "my_var\n") == 0);
}

static void
test_convert_nothing_to_do(void)
{
    run("x\n", "convert", "c2s", NULL);
    CHECK(strcmp(dump(), "x\n") == 0);
    CHECK(strstr(status_last, "nothing to change") != NULL);
}

static void
test_convert_round_trip(void)
{
    run("my_long_name\n", "convert", "s2c", NULL);
    CHECK(strcmp(dump(), "myLongName\n") == 0);
    {
        char *argv[2];

        argv[0] = (char *)"convert";
        argv[1] = (char *)"c2s";
        run_dispatch(&g, 2, argv, 0, text_len(&g) - 1);
    }
    CHECK(strcmp(dump(), "my_long_name\n") == 0);
}

static void
test_convert_is_undoable(void)
{
    run("my_var\n", "convert", "s2c", NULL);
    CHECK(strcmp(dump(), "myVar\n") == 0);
    undo_pop(&g);
    CHECK(strcmp(dump(), "my_var\n") == 0);
}

static void
test_convert_over_a_sub_range(void)
{
    char *argv[2];

    /* a0 _1 b2 \n3 c4 _5 d6 \n7 — only the second line. */
    init("a_b\nc_d\n");
    argv[0] = (char *)"convert";
    argv[1] = (char *)"s2c";
    run_dispatch(&g, 2, argv, 4, 7);
    CHECK(strcmp(dump(), "a_b\ncD\n") == 0);
}

/* ---- highlight and color-escape ------------------------------------------ */

static void
test_highlight_set_and_clear(void)
{
    run("x\n", "highlight", "pat", NULL);
    CHECK(g.highlight_pattern != NULL);
    CHECK(strcmp(g.highlight_pattern, "pat") == 0);

    {
        char *argv[1];

        argv[0] = (char *)"highlight";
        run_dispatch(&g, 1, argv, 0, text_len(&g) - 1);
    }
    /* No argument clears it. */
    CHECK(g.highlight_pattern == NULL);
}

static void
test_color_escape(void)
{
    run("x\n", "color-escape", "on", NULL);
    CHECK(strstr(status_last, "on") != NULL);

    {
        char *argv[2];

        argv[0] = (char *)"color-escape";
        argv[1] = (char *)"off";
        run_dispatch(&g, 2, argv, 0, text_len(&g) - 1);
    }
    CHECK(strstr(status_last, "off") != NULL);
}

/* ---- empty and degenerate ranges ---------------------------------------- */

static void
test_commands_survive_an_empty_buffer(void)
{
    static const char *cmds[] = {"trimsel", "align", "convert", "wc",
                                 "col", "freq", "hash"};
    size_t i;

    /* An empty buffer gives the range [0, -1].  No command may crash or
     * corrupt the buffer on it. */
    for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        char *argv[1];

        init("");
        argv[0] = (char *)cmds[i];
        run_dispatch(&g, 1, argv, 0, -1);
        CHECK(text_len(&g) >= 0);
        CHECK(ptcheck(g.pt) == 1);
    }
}

static void
test_commands_survive_a_one_byte_buffer(void)
{
    static const char *cmds[] = {"trimsel", "align", "convert", "wc",
                                 "col", "freq", "hash"};
    size_t i;

    for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        char *argv[1];

        init("\n");
        argv[0] = (char *)cmds[i];
        run_dispatch(&g, 1, argv, 0, 0);
        CHECK(ptcheck(g.pt) == 1);
    }
}

int
main(void)
{
    test_unknown_command();
    test_no_arguments_is_a_no_op();

    test_trimsel_both_ends();
    test_trimsel_one_end();
    test_trimsel_uses_the_visual_marks();
    test_trimsel_all_blanks();

    test_align();
    test_align_missing_character();

    test_echo();
    test_echo_no_arguments();
    test_pipe_no_command();
    test_pipe_empty_range();
    test_pipe_passes_range_and_command();
    test_pipe_requotes_tokens();
    test_wc();
    test_wc_tabs_separate_words();
    test_col();
    test_freq();
    test_hash();
    test_hash_is_stable();
    test_hash_mod();
    test_hash_replace();

    test_convert_snake_to_camel();
    test_convert_snake_to_upper_camel();
    test_convert_camel_to_snake();
    test_convert_nothing_to_do();
    test_convert_round_trip();
    test_convert_is_undoable();
    test_convert_over_a_sub_range();

    test_highlight_set_and_clear();
    test_color_escape();

    test_commands_survive_an_empty_buffer();
    test_commands_survive_a_one_byte_buffer();

    SUMMARY();
}
