/*
 * check-pty.c — PTY-driven regression test runner for vic.
 *
 * Spawns vic in a pseudo-terminal, sends key sequences, writes changes to
 * disk with :write, then asserts final file content.  Some tests inspect
 * raw or ANSI-stripped terminal output instead of file content.
 *
 * Usage:
 *   check-pty [--vi <path>] [--tmp-dir <dir>] [--filter <n1,n2,...>]
 *
 * --filter limits the run to test names that contain any of the listed
 * substrings (comma-separated).  With no filter all tests run.
 *
 * Compile:
 *   cc -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -O2 \
 *      -o tools/check-pty tools/check-pty.c
 *
 * Exit 0 = all pass, 1 = at least one failure, 2 = usage error.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* time                                                                 */
/* ------------------------------------------------------------------ */

static double
now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ------------------------------------------------------------------ */
/* dynamic byte buffer                                                  */
/* ------------------------------------------------------------------ */

struct buf {
	char *data;
	size_t len;
	size_t cap;
};

static void
buf_init(struct buf *b)
{
	b->data = malloc(4096);
	b->len = 0;
	b->cap = 4096;
	b->data[0] = '\0';
}

static void
buf_append(struct buf *b, const char *src, size_t n)
{
	if (b->len + n + 1 > b->cap) {
		b->cap = (b->len + n + 1) * 2;
		b->data = realloc(b->data, b->cap);
	}
	memcpy(b->data + b->len, src, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void
buf_free(struct buf *b)
{
	free(b->data);
}

/* ------------------------------------------------------------------ */
/* xmemmem — memmem is not in POSIX                                    */
/* ------------------------------------------------------------------ */

static void *
xmemmem(const void *hay, size_t hlen, const void *ndl, size_t nlen)
{
	const char *h = hay;
	const char *n = ndl;
	size_t i;

	if (nlen == 0)
		return (void *)hay;
	for (i = 0; i + nlen <= hlen; i++)
		if (memcmp(h + i, n, nlen) == 0)
			return (void *)(h + i);
	return NULL;
}

/* ------------------------------------------------------------------ */
/* PTY                                                                  */
/* ------------------------------------------------------------------ */

/*
 * open_master_pty — open and configure a PTY master.
 *
 * Returns: master fd on success, -1 on error.
 */
static int
open_master_pty(void)
{
	int master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0) {
		perror("posix_openpt");
		return -1;
	}
	if (grantpt(master) < 0 || unlockpt(master) < 0) {
		perror("grantpt/unlockpt");
		close(master);
		return -1;
	}
	/* Non-blocking so the drain loop after child exit does not hang. */
	fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
	return master;
}

/*
 * spawn_vic — fork and exec vic with its stdio wired to the PTY slave.
 *
 * Parameters:
 *   master    - PTY master fd (open in parent)
 *   vi_path   - path to vic binary
 *   file_path - file argument passed to vic
 * Returns: child pid on success, -1 on error.
 */
static pid_t
spawn_vic(int master, const char *vi_path, const char *file_path)
{
	char slave_name[64];
	const char *sn;
	pid_t pid;
	int slave;

	sn = ptsname(master);
	if (!sn) {
		perror("ptsname");
		return -1;
	}
	strncpy(slave_name, sn, sizeof(slave_name) - 1);
	slave_name[sizeof(slave_name) - 1] = '\0';

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return -1;
	}
	if (pid == 0) {
		if (setsid() < 0)
			_exit(1);
		slave = open(slave_name, O_RDWR);
		if (slave < 0)
			_exit(1);
		if (ioctl(slave, TIOCSCTTY, 0) < 0)
			_exit(1);
		dup2(slave, STDIN_FILENO);
		dup2(slave, STDOUT_FILENO);
		dup2(slave, STDERR_FILENO);
		if (slave > STDERR_FILENO)
			close(slave);
		close(master);
		execlp(vi_path, vi_path, file_path, (char *)NULL);
		_exit(127);
	}
	return pid;
}

/*
 * pump_output — read from the PTY master for at most `secs` seconds,
 * appending output to `b`.
 *
 * Returns: child exit code if the process has exited, -1 if still running.
 */
static int
pump_output(int master, pid_t pid, struct buf *b, double secs)
{
	double deadline = now_sec() + secs;
	char tmp[4096];
	ssize_t n;
	int wstatus;

	for (;;) {
		double remaining = deadline - now_sec();
		struct timeval tv;
		fd_set rfds;

		if (remaining <= 0)
			break;

		tv.tv_sec = 0;
		tv.tv_usec = (long)(remaining > 0.03 ? 30000 : remaining * 1e6);

		FD_ZERO(&rfds);
		FD_SET(master, &rfds);

		if (select(master + 1, &rfds, NULL, NULL, &tv) > 0) {
			n = read(master, tmp, sizeof(tmp));
			if (n > 0)
				buf_append(b, tmp, (size_t)n);
			else if (n < 0 && errno != EINTR && errno != EAGAIN)
				break; /* EIO: slave closed */
		}

		if (waitpid(pid, &wstatus, WNOHANG) == pid) {
			/* Drain any remaining output. */
			while ((n = read(master, tmp, sizeof(tmp))) > 0)
				buf_append(b, tmp, (size_t)n);
			if (WIFEXITED(wstatus))
				return WEXITSTATUS(wstatus);
			if (WIFSIGNALED(wstatus))
				return 128 + WTERMSIG(wstatus);
			return 1;
		}
	}

	if (waitpid(pid, &wstatus, WNOHANG) == pid) {
		if (WIFEXITED(wstatus))
			return WEXITSTATUS(wstatus);
		if (WIFSIGNALED(wstatus))
			return 128 + WTERMSIG(wstatus);
	}
	return -1;
}

/*
 * wait_startup — pump output until `needle` appears in `b` or `timeout`
 * elapses.
 */
static void
wait_startup(int master, pid_t pid, struct buf *b,
             const char *needle, double timeout)
{
	double deadline = now_sec() + timeout;
	size_t nlen = strlen(needle);

	while (now_sec() < deadline) {
		pump_output(master, pid, b, 0.05);
		if (b->len >= nlen && xmemmem(b->data, b->len, needle, nlen))
			break;
	}
}

/*
 * finish — terminate the process if still running and return its exit code.
 *
 * Parameters:
 *   rc       - return value from pump_output (-1 if still running)
 *   pid      - child pid
 *   timed_out - set to 1 if process had to be killed
 * Returns: decoded exit code.
 */
static int
finish(int rc, pid_t pid, int *timed_out)
{
	int wstatus;

	*timed_out = (rc < 0);
	if (*timed_out) {
		kill(pid, SIGTERM);
		waitpid(pid, &wstatus, 0);
		return 143;
	}
	return rc;
}

/* ------------------------------------------------------------------ */
/* write_all — write entire buffer, retrying on EINTR                  */
/* ------------------------------------------------------------------ */

static void
write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	ssize_t n;

	while (len > 0) {
		n = write(fd, p, len);
		if (n <= 0)
			break;
		p += n;
		len -= (size_t)n;
	}
}

/* ------------------------------------------------------------------ */
/* file utilities                                                       */
/* ------------------------------------------------------------------ */

static int
write_file(const char *path, const char *content)
{
	FILE *f = fopen(path, "w");
	if (!f)
		return -1;
	fputs(content, f);
	fclose(f);
	return 0;
}

/*
 * read_file — read entire file into a heap string.
 *
 * Returns: heap-allocated null-terminated string, or NULL on error.
 *          Caller frees.
 */
static char *
read_file(const char *path)
{
	FILE *f;
	long sz;
	char *buf;

	f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0) {
		fclose(f);
		return NULL;
	}
	buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	fread(buf, 1, (size_t)sz, f);
	buf[sz] = '\0';
	fclose(f);
	return buf;
}

/* ------------------------------------------------------------------ */
/* ANSI escape stripping                                               */
/* ------------------------------------------------------------------ */

/*
 * strip_ansi — remove ANSI/VT escape sequences; replace \r with \n.
 *
 * Returns: heap-allocated null-terminated string.  Caller frees.
 */
static char *
strip_ansi(const char *src, size_t srclen)
{
	char *dst = malloc(srclen + 1);
	size_t di = 0;
	size_t i = 0;

	while (i < srclen) {
		unsigned char c = (unsigned char)src[i];
		if (c == 0x1b && i + 1 < srclen) {
			unsigned char nx = (unsigned char)src[i + 1];
			if (nx == '[') {
				/* CSI sequence: skip to final byte (0x40-0x7e). */
				i += 2;
				while (i < srclen) {
					unsigned char b = (unsigned char)src[i++];
					if (b >= 0x40 && b <= 0x7e)
						break;
				}
			} else if ((nx >= 0x40 && nx <= 0x5a) ||
			           (nx >= 0x5c && nx <= 0x5f)) {
				i += 2; /* two-byte ESC sequence */
			} else {
				dst[di++] = (char)c;
				i++;
			}
		} else if (c == '\r') {
			dst[di++] = '\n';
			i++;
		} else {
			dst[di++] = (char)c;
			i++;
		}
	}
	dst[di] = '\0';
	return dst;
}

/* ------------------------------------------------------------------ */
/* helpers                                                              */
/* ------------------------------------------------------------------ */

static const char *
basename_of(const char *path)
{
	const char *p = strrchr(path, '/');
	return p ? p + 1 : path;
}

#define STARTUP_TIMEOUT 2.50 /* wait up to 2.5s for filename in output */
#define STARTUP_SETTLE 0.60  /* additional settle after filename appears */
#define FINISH_TIMEOUT 5.00  /* wait up to 5s for process to exit */

/* ------------------------------------------------------------------ */
/* file-content test runner                                             */
/* ------------------------------------------------------------------ */

/*
 * run_file_case — spawn vic, send keys, assert file content matches expected.
 *
 * Parameters:
 *   name     - test name (used for temp file and output labels)
 *   vi_path  - path to vic binary
 *   tmp_dir  - directory for temp files
 *   keys     - key bytes to send after startup
 *   keys_len - number of bytes in keys
 *   sample   - initial file content
 *   expected - expected file content after vic exits
 * Returns: 1 on pass, 0 on fail.
 */
static int
run_file_case(const char *name, const char *vi_path, const char *tmp_dir,
              const unsigned char *keys, size_t keys_len,
              const char *sample, const char *expected)
{
	char path[512];
	int master, rc, timed_out, ok;
	pid_t pid;
	struct buf out;
	char *got;
	char *stripped;
	size_t tail;

	snprintf(path, sizeof(path), "%s/vic_%s.txt", tmp_dir, name);

	if (write_file(path, sample) < 0) {
		fprintf(stderr, "[%s] failed to write temp file\n", name);
		return 0;
	}

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	write_all(master, keys, keys_len);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);

	got = read_file(path);
	ok = got && strcmp(got, expected) == 0;

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (ok) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		printf("[%s] expected:\n%s", name, expected);
		printf("[%s] got:\n%s", name, got ? got : "(null)");
		stripped = strip_ansi(out.data, out.len);
		tail = strlen(stripped);
		tail = tail > 1200 ? tail - 1200 : 0;
		if (stripped[0])
			printf("[%s] output tail:\n%s\n", name, stripped + tail);
		free(stripped);
	}
	printf("[%s] file: %s\n", name, path);

	buf_free(&out);
	free(got);
	return ok;
}

/* ------------------------------------------------------------------ */
/* output-inspection test cases                                         */
/* ------------------------------------------------------------------ */

static int
run_insert_live_redraw(const char *vi_path, const char *tmp_dir)
{
	const char *name = "insert-live-redraw";
	char path[512];
	int master, rc, timed_out, ok;
	pid_t pid;
	struct buf out;
	size_t before;
	char *mid;

	snprintf(path, sizeof(path), "%s/vic_insert_live_redraw.txt", tmp_dir);
	write_file(path, "zzzz\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);

	before = out.len;
	write_all(master, (const unsigned char *)"iXYZ", 4);
	pump_output(master, pid, &out, 0.40);

	mid = strip_ansi(out.data + before, out.len - before);
	ok = strstr(mid, "XYZ") != NULL;
	free(mid);

	write_all(master, (const unsigned char *)"\x1b:q!\r", 5);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (ok)
		printf("[%s] PASS\n", name);
	else {
		printf("[%s] FAIL\n", name);
		printf("[%s] expected to see typed text before Esc\n", name);
	}
	printf("[%s] file: %s\n", name, path);

	buf_free(&out);
	return ok;
}

static int
run_number_toggle(const char *vi_path, const char *tmp_dir)
{
	const char *name = "set-nu-rnu-screen";
	char path[512];
	int master, rc, timed_out, ok;
	pid_t pid;
	struct buf out;
	char *rendered;
	regex_t re_nu, re_tilde;
	int has_nu_effect, no_numbered_tilde;
	const char *keys = ":set nu\r:set nonu rnu\r:q!\r";
	size_t tail;

	snprintf(path, sizeof(path), "%s/vic_set_nu_rnu.txt", tmp_dir);
	write_file(path, "alpha\nbeta\ngamma\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	write_all(master, (const unsigned char *)keys, strlen(keys));
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);

	rendered = strip_ansi(out.data, out.len);

	regcomp(&re_nu, "(^|[^0-9])1 +alpha", REG_EXTENDED | REG_NEWLINE);
	regcomp(&re_tilde, "[0-9]+[[:space:]]+~", REG_EXTENDED | REG_NEWLINE);
	has_nu_effect = (regexec(&re_nu, rendered, 0, NULL, 0) == 0);
	no_numbered_tilde = (regexec(&re_tilde, rendered, 0, NULL, 0) != 0);
	regfree(&re_nu);
	regfree(&re_tilde);

	ok = has_nu_effect && no_numbered_tilde;

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (ok) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		printf("[%s] has_nu_effect=%d no_numbered_tilde=%d\n",
		       name, has_nu_effect, no_numbered_tilde);
		tail = strlen(rendered);
		tail = tail > 800 ? tail - 800 : 0;
		printf("[%s] rendered tail:\n%s\n", name, rendered + tail);
	}
	printf("[%s] file: %s\n", name, path);

	free(rendered);
	buf_free(&out);
	return ok;
}

static int
run_visual_highlight(const char *vi_path, const char *tmp_dir)
{
	const char *name = "visual-highlight-render";
	const char *inv_on = "\x1b[7m";
	const char *inv_off = "\x1b[m";
	size_t on_len = 4;  /* \x1b [ 7 m */
	size_t off_len = 3; /* \x1b [ m   */
	char path[512];
	int master, rc, timed_out, ok;
	int has_inverse = 0, no_trailing_space = 0;
	pid_t pid;
	struct buf out;
	const char *p;
	size_t remaining;

	snprintf(path, sizeof(path), "%s/vic_visual_highlight.txt", tmp_dir);
	write_file(path, "abcde\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	write_all(master, (const unsigned char *)"v$", 2);
	pump_output(master, pid, &out, 0.35);

	/* Find an inverse-video segment containing "abcde". */
	p = out.data;
	remaining = out.len;
	while (remaining > on_len) {
		char *seg_start = xmemmem(p, remaining, inv_on, on_len);
		char *seg_end;
		size_t seg_len;
		char *seg;

		if (!seg_start)
			break;
		seg_start += on_len;
		remaining -= (size_t)(seg_start - p);
		seg_end = xmemmem(seg_start, remaining, inv_off, off_len);
		if (!seg_end)
			break;
		seg_len = (size_t)(seg_end - seg_start);
		seg = malloc(seg_len + 1);
		memcpy(seg, seg_start, seg_len);
		seg[seg_len] = '\0';
		if (strstr(seg, "abcde")) {
			has_inverse = 1;
			no_trailing_space = (strchr(seg, ' ') == NULL);
		}
		free(seg);
		remaining -= seg_len + off_len;
		p = seg_end + off_len;
	}

	write_all(master, (const unsigned char *)"\x1b:q!\r", 5);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);

	ok = has_inverse && no_trailing_space;

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (ok) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		printf("[%s] has_inverse=%d no_trailing_space=%d\n",
		       name, has_inverse, no_trailing_space);
	}
	printf("[%s] file: %s\n", name, path);

	buf_free(&out);
	return ok;
}

static int
run_visual_esc_clear(const char *vi_path, const char *tmp_dir)
{
	const char *name = "visual-esc-clears-highlight";
	const char *inv_on = "\x1b[7m";
	size_t on_len = 4;
	char path[512];
	int master, rc, timed_out, ok;
	pid_t pid;
	struct buf out;
	size_t before_esc;

	snprintf(path, sizeof(path), "%s/vic_visual_esc_clear.txt", tmp_dir);
	write_file(path, "abcde\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	write_all(master, (const unsigned char *)"v$", 2);
	pump_output(master, pid, &out, 0.30);

	before_esc = out.len;
	write_all(master, (const unsigned char *)"\x1b", 1);
	pump_output(master, pid, &out, 0.40);

	/* No inverse-video sequence should appear after the ESC. */
	ok = (xmemmem(out.data + before_esc, out.len - before_esc,
	              inv_on, on_len) == NULL);

	write_all(master, (const unsigned char *)":q!\r", 4);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (ok)
		printf("[%s] PASS\n", name);
	else {
		printf("[%s] FAIL\n", name);
		printf("[%s] expected no inverse-video after Esc\n", name);
	}
	printf("[%s] file: %s\n", name, path);

	buf_free(&out);
	return ok;
}

/* ------------------------------------------------------------------ */
/* block visual highlight test on a .c file                            */
/* ------------------------------------------------------------------ */

/*
 * run_block_visual_highlight_c — verify visual+color SGR emitted for block
 * visual on syntax-highlighted characters in a .c file.
 *
 * Creates a .c file so the C colorizer activates.  Opens vic, enters block
 * visual (Ctrl-V) and extends one line down.  Scans terminal output for the
 * reverse+magenta escape ("\x1b[7;35m") that should appear on the '#' chars
 * highlighted as ATTR_PREPROC inside the visual block.
 *
 * A second pass checks reverse+cyan ("\x1b[7;36m") for a comment-star block.
 */
static int
run_block_visual_highlight_c(const char *vi_path, const char *tmp_dir)
{
	const char *name = "visual-block-highlight-c";
	/*
	 * Visual selection uses plain reverse video (\033[7m) for all syntax
	 * attribute types — both PREPROC ('#') and COMMENT ('*') lines must
	 * emit this sequence when their column falls inside the block.
	 */
	const char *vis_sgr = "\x1b[7m";
	char path[512];
	int master, rc, timed_out;
	int has_preproc = 0, has_comment = 0;
	pid_t pid;
	struct buf out;

	/* --- test 1: '#' in #define lines --- */
	snprintf(path, sizeof(path), "%s/vic_bvhl.c", tmp_dir);
	write_file(path, "#define FOO 1\n#define BAR 2\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	/* Ctrl-V then j: block visual spanning '#' on both lines */
	write_all(master, (const unsigned char *)"\x16j", 2);
	pump_output(master, pid, &out, 0.35);

	has_preproc = (xmemmem(out.data, out.len,
	                       vis_sgr, strlen(vis_sgr)) != NULL);

	write_all(master, (const unsigned char *)"\x1b:q!\r", 5);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);
	buf_free(&out);

	/* --- test 2: '*' in C block comment lines --- */
	write_file(path, "/*\n * foo\n * bar\n");

	master = open_master_pty();
	if (master < 0)
		return has_preproc; /* partial result */
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return has_preproc;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);
	/* go to col 1 (the '*'), Ctrl-V, then 2j: block on '*' of all 3 lines */
	write_all(master, (const unsigned char *)"0l\x16"
	                                         "2j",
	          5);
	pump_output(master, pid, &out, 0.35);

	has_comment = (xmemmem(out.data, out.len,
	                       vis_sgr, strlen(vis_sgr)) != NULL);

	write_all(master, (const unsigned char *)"\x1b:q!\r", 5);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid, &timed_out);
	close(master);
	buf_free(&out);

	printf("[%s] rc=%d timed_out=%s\n", name, rc, timed_out ? "True" : "False");
	if (has_preproc && has_comment) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		if (!has_preproc)
			printf("[%s] missing reverse-video SGR for PREPROC block visual\n",
			       name);
		if (!has_comment)
			printf("[%s] missing reverse-video SGR for COMMENT block visual\n",
			       name);
	}
	printf("[%s] file: %s\n", name, path);
	return has_preproc && has_comment;
}

/* ------------------------------------------------------------------ */
/* stdin ("-") and pager-mode cases                                     */
/* ------------------------------------------------------------------ */

/*
 * spawn_vic_stdin — fork and exec vic with the document arriving on a pipe.
 *
 * stdout/stderr go to the PTY slave and the slave is the controlling
 * terminal, but STDIN_FILENO is the read end of a pipe.  That is exactly
 * how man(1) invokes a pager, and it is the case vic has to survive: it
 * must drain the pipe first and then reopen /dev/tty for its keystrokes.
 */
static pid_t
spawn_vic_stdin(int master, const char *vi_path, const char *flag,
                const char *data)
{
	char slave_name[64];
	const char *sn;
	pid_t pid;
	int slave;
	int pfd[2];

	sn = ptsname(master);
	if (!sn) {
		perror("ptsname");
		return -1;
	}
	strncpy(slave_name, sn, sizeof(slave_name) - 1);
	slave_name[sizeof(slave_name) - 1] = '\0';

	if (pipe(pfd) < 0) {
		perror("pipe");
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		perror("fork");
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		if (setsid() < 0)
			_exit(1);
		slave = open(slave_name, O_RDWR);
		if (slave < 0)
			_exit(1);
		if (ioctl(slave, TIOCSCTTY, 0) < 0)
			_exit(1);
		close(pfd[1]);
		dup2(pfd[0], STDIN_FILENO);
		dup2(slave, STDOUT_FILENO);
		dup2(slave, STDERR_FILENO);
		if (pfd[0] > STDERR_FILENO)
			close(pfd[0]);
		if (slave > STDERR_FILENO)
			close(slave);
		close(master);
		if (flag)
			execlp(vi_path, vi_path, flag, "-", (char *)NULL);
		else
			execlp(vi_path, vi_path, "-", (char *)NULL);
		_exit(127);
	}
	close(pfd[0]);
	write_all(pfd[1], data, strlen(data));
	close(pfd[1]);
	return pid;
}

/*
 * run_stdin_case — pipe `sample` into vic and inspect the rendered screen.
 *
 * `want` must appear in the rendered text and `unwanted` must not; either
 * may be NULL to skip that half.  The screen is inspected rather than a
 * written file because the "-" buffer is deliberately unnamed, so there is
 * no path for :write to save to.
 */
static int
run_stdin_case(const char *name, const char *vi_path, const char *flag,
               const char *sample, const char *want, const char *unwanted)
{
	int master, rc, timed_out, ok;
	int has_want, has_unwanted;
	pid_t pid;
	struct buf out;
	char *stripped;

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic_stdin(master, vi_path, flag, sample);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, "No file", STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);

	stripped = strip_ansi(out.data, out.len);
	has_want = want ? (strstr(stripped, want) != NULL) : 1;
	has_unwanted = unwanted ? (strstr(stripped, unwanted) != NULL) : 0;

	write_all(master, ":q!\r", 4);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid,
	            &timed_out);
	close(master);

	ok = has_want && !has_unwanted;

	printf("[%s] rc=%d timed_out=%s\n", name, rc,
	       timed_out ? "True" : "False");
	if (ok) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		printf("[%s] has_want=%d has_unwanted=%d\n", name, has_want,
		       has_unwanted);
		printf("[%s] rendered:\n%s\n", name, stripped);
	}
	free(stripped);
	buf_free(&out);
	return ok;
}

/* ------------------------------------------------------------------ */
/* test case table                                                      */
/* ------------------------------------------------------------------ */

struct tc {
	const char *name;
	const unsigned char *keys;
	size_t keys_len;
	const char *sample;
	const char *expected;
};

/* TC: build a struct tc from a string literal for keys. */
#define TC(n, k, s, e) \
	{n, (const unsigned char *)(k), sizeof(k) - 1, s, e}

static const struct tc cases[] = {
    /* * # g* g# word search */
    TC("star", "*x:write\r", "foo one\nfoo two\nfoo three\n", "foo one\noo two\nfoo three\n"),
    TC("hash", "jj#x:write\r", "foo one\nfoo two\nfoo three\n", "foo one\noo two\nfoo three\n"),
    TC("gstar", "g*x:write\r", "foo\nzfooz\nfoo\n", "foo\nzooz\nfoo\n"),
    TC("ghash", "G0g#x:write\r", "foo\nzfooz\nfoo\n", "foo\nzooz\nfoo\n"),
    /* j/k and arrow keys preserve column; CR/- go to first non-blank */
    TC("j-keep-col", "jiX\x1b:write\r", "top\n    mid\nbottom\n", "top\nX    mid\nbottom\n"),
    TC("k-keep-col", "GkiX\x1b:write\r", "top\n    mid\nbottom\n", "top\nX    mid\nbottom\n"),
    TC("down-keep-col", "\x1b[BiX\x1b:write\r", "top\n    mid\nbottom\n", "top\nX    mid\nbottom\n"),
    TC("up-keep-col", "G\x1b[AiX\x1b:write\r", "top\n    mid\nbottom\n", "top\nX    mid\nbottom\n"),
    /* sticky column survives j through a short line — cursor was at col 3,
     * the middle row "kl" only reaches col 1, but the second j must still
     * land at col 3 on the third row, not at col 1 */
    TC("j-sticky-col-through-short", "0llljjiX\x1b:write\r",
       "abcde\nkl\npqrst\n", "abcde\nkl\npqrXst\n"),
    TC("k-sticky-col-through-short", "GlllkkiX\x1b:write\r",
       "pqrst\nkl\nabcde\n", "pqrXst\nkl\nabcde\n"),
    /* visual mode */
    TC("visual-char-delete", "vld:write\r", "abcde\n", "cde\n"),
    TC("visual-line-delete", "Vjd:write\r", "one\ntwo\nthree\n", "three\n"),
    TC("visual-put-replace", "ywj0vllp:write\r", "foo\nbar\n", "foo\nfoo\n"),
    TC("visual-textobj-vi-paren", "f(lvi(d:write\r", "x (abc) y\n", "x () y\n"),
    TC("visual-textobj-va-paren", "f(lva(d:write\r", "x (abc) y\n", "x  y\n"),
    TC("visual-textobj-viw", "wviwd:write\r", "one two three\n", "one  three\n"),
    TC("visual-textobj-vi-quote", "f\"lvi\"d:write\r", "x \"abc\" y\n", "x \"\" y\n"),
    TC("visual-textobj-vit", "f>lvitd:write\r", "<p>hello</p>\n", "<p></p>\n"),
    /* count-prefixed motion */
    TC("count-motion-3j", "3jx:write\r", "one\ntwo\nthree\nfour\nfive\n", "one\ntwo\nthree\nour\nfive\n"),
    /* operator + motion */
    TC("operator-dw", "dw:write\r", "foo bar\n", "bar\n"),
    TC("operator-d2w", "d2w:write\r", "foo bar baz\n", "baz\n"),
    TC("operator-dd", "dd:write\r", "one\ntwo\nthree\n", "two\nthree\n"),
    TC("operator-yyp", "yyp:write\r", "foo\nbar\n", "foo\nfoo\nbar\n"),
    TC("operator-cc", "ccnew\x1b:write\r", "foo\nbar\n", "new\nbar\n"),
    /* named registers */
    TC("register-yank-put", "\"ayyj\"ap:write\r", "foo\nbar\n", "foo\nbar\nfoo\n"),
    /* shift */
    TC("shift-right", ">>:write\r", "foo\n", "\tfoo\n"),
    TC("shift-left", "<<:write\r", "\tfoo\n", "foo\n"),
    TC("shift-right-motion", ">3j:write\r", "a\nb\nc\nd\ne\n", "\ta\n\tb\n\tc\n\td\ne\n"),
    TC("shift-left-motion", "<2j:write\r", "\ta\n\tb\n\tc\nd\n", "a\nb\nc\nd\n"),
    TC("shift-right-visual", "Vjj>:write\r", "a\nb\nc\nd\n", "\ta\n\tb\n\tc\nd\n"),
    TC("shift-left-visual", "Vjj<:write\r", "\ta\n\tb\n\tc\nd\n", "a\nb\nc\nd\n"),
    /* ZZ write-and-quit */
    TC("zz-write-quit", "xZZ", "hello\n", "ello\n"),
    /* dot repeat */
    TC("dot-repeat-dw", "dw.:write\r", "foo bar baz\n", "baz\n"),
    TC("dot-repeat-dd", "dd.:write\r", "one\ntwo\nthree\n", "three\n"),
    TC("dot-repeat-shift", ">>.:write\r", "foo\n", "\t\tfoo\n"),
    TC("dot-repeat-replace-char", "r,l.:write\r", "abcde\n", ",,cde\n"),
    TC("dot-repeat-cc", "ccnew\x1bj.:write\r", "old\ntext\n", "new\nnew\n"),
    TC("dot-repeat-ciw", "wciwnew\x1b"
                         "0.:write\r",
       "foo bar\n", "new new\n"),
    /* undo / redo */
    TC("undo-x", "xu:write\r", "hello\n", "hello\n"),
    TC("undo-dd", "ddu:write\r", "one\ntwo\n", "one\ntwo\n"),
    TC("redo-x", "xu\x12:write\r", "hello\n", "ello\n"),
    /* search — ERE quantifier: ? matches zero or one */
    TC("search-ere-optional", "/ab?c\rx:write\r", "ab\nabc\n", "ab\nbc\n"),
    /* search — ERE quantifier: + matches one or more */
    TC("search-ere-plus", "/go+\rx:write\r", "g\ngo\ngoo\n", "g\no\ngoo\n"),
    TC("search-forward", "/bar\rx:write\r", "foo\nbar\nbaz\n", "foo\nar\nbaz\n"),
    TC("search-backward", "G?foo\rx:write\r", "foo\nbar\nfoo\n", "oo\nbar\nfoo\n"),
    TC("search-n-repeat", "/bar\rnx:write\r", "foo\nbar\nbaz\nbar\n", "foo\nbar\nbaz\nar\n"),
    /* marks */
    TC("mark-set-jump", "mamajj'ax:write\r", "one\ntwo\nthree\n", "ne\ntwo\nthree\n"),
    TC("colon-mark", ":mark a\rjj'ax:write\r", "one\ntwo\nthree\n", "ne\ntwo\nthree\n"),
    TC("colon-mark-addr", ":2mark b\r'bx:write\r", "one\ntwo\nthree\n", "one\nwo\nthree\n"),
    /* replace mode */
    TC("replace-mode", "RXY\x1b:write\r", "abcde\n", "XYcde\n"),
    /* clipboard register */
    TC("visual-shared-yank-put", "viw+yj$+p:write\r", "abc\ndef\n", "abc\ndefabc\n"),
    /* block visual — column-preserving j/k (the \x16 is Ctrl-V) */
    /* anchor=col3, 4 right moves → cols 3-7 deleted on each row */
    TC("visual-block-delete", "0lll\x16jlllld:write\r", "abcdefghij\nklmnopqrst\n", "abcij\nklmst\n"),
    TC("visual-block-delete-comment", "0lll\x16jlllld:write\r",
       "/* comment1 */\n/* comment2 */\n", "/* nt1 */\n/* nt2 */\n"),
    /* block visual on col0 '#' and col1 '*' — the characters rendered by
     * the C colorizer as PREPROC/COMMENT must be selectable and deletable */
    TC("visual-block-delete-hash", "0\x16"
                                   "2jd:write\r",
       "#define FOO\n#define BAR\n#define BAZ\n",
       "define FOO\ndefine BAR\ndefine BAZ\n"),
    /* five consecutive '#include' lines as in vi-example.c lines 7-11 */
    TC("visual-block-delete-5includes", "0\x16"
                                        "4jd:write\r",
       "#include \"vi.h\"\n#include <locale.h>\n#include <regex.h>\n#include <wchar.h>\n#include <wctype.h>\n",
       "include \"vi.h\"\ninclude <locale.h>\ninclude <regex.h>\ninclude <wchar.h>\ninclude <wctype.h>\n"),
    TC("visual-block-delete-star", "0l\x16"
                                   "2jd:write\r",
       "/*\n * foo\n * bar\n",
       "/\n  foo\n  bar\n"),
    /* six-line block comment as in vi-example.c lines 1-6; select '*' col 1 */
    TC("visual-block-delete-comment-star-6lines", "0l\x16"
                                                  "5jd:write\r",
       "/*\n * line1\n * line2\n *\n * line4\n */\n",
       "/\n  line1\n  line2\n \n  line4\n /\n"),
    /* dMj / dMk where M exceeds available lines — clamp to buffer boundary */
    TC("d-j-clamp-at-eof", "0d100j:write\r", "aaa\nbbb\nccc\n", "\n"),
    TC("d-j-clamp-partial", "jd100j:write\r", "aaa\nbbb\nccc\n", "aaa\n"),
    TC("d-k-clamp-at-bof", "Gd100k:write\r", "aaa\nbbb\nccc\n", "\n"),
    TC("d-k-clamp-partial", "Gkd100k:write\r", "aaa\nbbb\nccc\n", "ccc\n"),
    TC("visual-block-yank", "0lll\x16jlllly:write\r", "abcdefghij\nklmnopqrst\n", "abcdefghij\nklmnopqrst\n"),
    /* block visual I — insert at col_left on every row in the block */
    TC("visual-block-insert", "0lll\x16jIXX\x1b:write\r",
       "abcdefghij\nklmnopqrst\n", "abcXXdefghij\nklmXXnopqrst\n"),
    /* block visual I — row shorter than col_left is skipped */
    TC("visual-block-insert-short", "0lll\x16"
                                    "2jIXX\x1b:write\r",
       "abcdefg\nkl\npqrstuv\n", "abcXXdefg\nkl\npqrXXstuv\n"),
    /* visual cut (C) — cut to default register, paste elsewhere */
    TC("visual-cut-char", "vllCj$p:write\r", "abcde\nXXX\n", "de\nXXXabc\n"),
    TC("visual-cut-line", "VCp:write\r", "one\ntwo\nthree\n", "two\none\nthree\n"),
    /* visual +C — cut to shared register, paste elsewhere */
    TC("visual-cut-shared", "viw+Cj$+p:write\r", "abc\ndef\n", "\ndefabc\n"),
    /* :r! */
    TC("read-shell", ":r!echo hello\r:write\r", "first\nlast\n", "first\nhello\nlast\n"),
    TC("read-shell-addr", ":1r!echo inserted\r:write\r", "aaa\nbbb\n", "aaa\ninserted\nbbb\n"),
    /* :{range}!cmd, !{motion}, !!, visual ! */
    TC("filter-range-sort", ":%!sort\r:write\r", "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    TC("filter-range-partial", ":2,3!sort\r:write\r", "z\nbanana\napple\ny\n", "z\napple\nbanana\ny\n"),
    TC("filter-bang-bang", "!!tr a-z A-Z\r:write\r", "hello\nworld\n", "HELLO\nworld\n"),
    TC("filter-bang-motion", "!Gsort\r:write\r", "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    TC("filter-visual", "Vj!sort\r:write\r", "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    TC("filter-fail-noop", ":%!false\r:write\r", "banana\napple\ncherry\n", "banana\napple\ncherry\n"),
    TC("filter-undo", ":%!sort\ru:write\r", "banana\napple\ncherry\n", "banana\napple\ncherry\n"),
    /* Output larger than the buffer's capacity forces text_hole_make to
     * realloc; colon_do_filter must follow the realloc bias or its range
     * pointer dangles (it used to SEGV here). */
    TC("filter-grow-realloc", ":%!sed 's/^/xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx/'\r:write\r",
       "a\nb\n",
       "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxa\nxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxb\n"),
    /* Redo must re-apply BOTH halves of the delete+insert replace. */
    TC("filter-undo-redo", ":%!sort\ru\x12:write\r", "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    TC("run-convert-undo-redo", ":%run convert s2c\ru\x12:write\r", "my_var\nab_cd\n", "myVar\nabCd\n"),
    /* A filter that exits 0 while writing to stderr must not have that
     * text inserted into the buffer. */
    TC("filter-stderr-out", ":%!sh -c 'echo WARN >&2; sort'\r:write\r",
       "banana\napple\n", "apple\nbanana\n"),
    /* The sentinel shortcut only applies when the last byte really is a
     * newline; trimsel over the whole buffer leaves a non-newline tail. */
    TC("filter-no-final-nl", ":%run trimsel 2\r!!cat\r:write\r", "abc\n", "abc\n"),
    /* '!' in visual BLOCK mode filters the covered lines linewise. */
    TC("filter-visual-block", "\x16j!sort\r:write\r", "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    /* Cancelling the ! prompt with ESC must leave the buffer and the
     * cursor alone (the cursor used to be stranded at the motion end). */
    TC("filter-esc-cancel", "!G\033"
                            "D:write\r",
       "aaa\nbbb\nccc\n", "\nbbb\nccc\n"),
    /* !{motion} must not clobber the '< '> marks. */
    TC("filter-keeps-marks", "Vj\x1bG!!cat\r:'<,'>d\r:write\r",
       "a1\nb2\nc3\n", "c3\n"),
    /* When the range is exactly the sentinel newline the delete half is
     * skipped, so the insert must not be recorded as a chained undo entry
     * — an unanchored chain makes one 'u' swallow the previous command. */
    TC("filter-sentinel-undo", "x:$!sed 's/^/X/'\ru:write\r", "abc\n\n", "bc\n\n"),
    TC("run-sentinel-undo", "x:$run pipe sed 's/^/X/'\ru:write\r", "abc\n\n", "bc\n\n"),

    /* :run pipe — the same filter, reached through the :run table.  With no
     * address the range is the whole buffer. */
    TC("run-pipe-whole-buffer", ":run pipe sort\r:write\r",
       "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    TC("run-pipe-range", ":2,3run pipe sort\r:write\r",
       "z\nbanana\napple\ny\n", "z\napple\nbanana\ny\n"),
    /* The visual-mode ':' prefills ":'<,'>", so the selection is the range. */
    TC("run-pipe-visual", "Vj:run pipe sort\r:write\r",
       "banana\napple\ncherry\n", "apple\nbanana\ncherry\n"),
    /* A quoted argument holding whitespace is quoted again before /bin/sh
     * sees it, so the ';' inside it stays one sed script rather than two
     * shell commands. */
    TC("run-pipe-quoted-arg", ":run pipe sed -e 's/a/X/; s/b/Y/'\r:write\r",
       "ab\n", "XY\n"),
    /* An unquoted '|' stays a shell pipeline. */
    TC("run-pipe-pipeline", ":run pipe sort | head -2\r:write\r",
       "c\na\nb\n", "a\nb\n"),
    /* A non-zero exit leaves the text untouched. */
    TC("run-pipe-fail-noop", ":run pipe false\r:write\r",
       "banana\napple\n", "banana\napple\n"),
    TC("run-pipe-undo", ":run pipe sort\ru:write\r",
       "banana\napple\ncherry\n", "banana\napple\ncherry\n"),
};

/* ------------------------------------------------------------------ */
/* filter                                                               */
/* ------------------------------------------------------------------ */

/*
 * matches_filter — return 1 if `name` contains any comma-separated token
 * in `filter`, or if filter is NULL/empty.
 */
static int
matches_filter(const char *name, const char *filter)
{
	char tmp[256];
	char *tok;

	if (!filter || !*filter)
		return 1;
	strncpy(tmp, filter, sizeof(tmp) - 1);
	tmp[sizeof(tmp) - 1] = '\0';
	tok = strtok(tmp, ",");
	while (tok) {
		if (strstr(name, tok))
			return 1;
		tok = strtok(NULL, ",");
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* :run color-escape — SGR sequences render as colour                   */
/* ------------------------------------------------------------------ */

/*
 * run_color_escape_render — check that :run color-escape interprets the
 * SGR escapes in the document instead of showing them as literal text.
 *
 * The sample holds one SGR sequence and one non-SGR CSI sequence.  Three
 * states are inspected:
 *
 *   1. before the command — the screen shows "^[[31m" as text;
 *   2. after it           — "^[[" is gone, the text reads "RED plain",
 *                           the raw output carries "\033[31m" through to
 *                           the terminal, and the non-SGR "\033[2J" is
 *                           dropped rather than passed through (it would
 *                           otherwise clear the screen);
 *   3. after toggling     — the literal text is back, so the mode is
 *                           reversible and the buffer was never modified.
 */
static int
run_color_escape_render(const char *vi_path, const char *tmp_dir)
{
	const char *name = "run-color-escape";
	const char *cmd = ":run color-escape\r";
	char path[512];
	int master, rc, timed_out, ok;
	int lit_before, lit_after, lit_again;
	int text_after, sgr_through, no_clear;
	pid_t pid;
	struct buf out;
	size_t before_cmd, after_cmd;
	char *s1, *s2, *s3;

	snprintf(path, sizeof(path), "%s/vic_color_escape.txt", tmp_dir);
	write_file(path, "\033[31mRED\033[m plain\na\033[2Jb\n");

	master = open_master_pty();
	if (master < 0)
		return 0;
	pid = spawn_vic(master, vi_path, path);
	if (pid < 0) {
		close(master);
		return 0;
	}

	buf_init(&out);
	wait_startup(master, pid, &out, basename_of(path), STARTUP_TIMEOUT);
	pump_output(master, pid, &out, STARTUP_SETTLE);

	/* 1. Default: the escape shows as text. */
	s1 = strip_ansi(out.data, out.len);
	lit_before = (strstr(s1, "^[[31m") != NULL);

	/* 2. Mode on. */
	before_cmd = out.len;
	write_all(master, cmd, strlen(cmd));
	pump_output(master, pid, &out, 0.60);

	s2 = strip_ansi(out.data + before_cmd, out.len - before_cmd);
	lit_after = (strstr(s2, "^[[") != NULL);
	text_after = (strstr(s2, "RED plain") != NULL);
	sgr_through = (xmemmem(out.data + before_cmd, out.len - before_cmd,
	                       "\033[31m", 5) != NULL);
	no_clear = (xmemmem(out.data + before_cmd, out.len - before_cmd,
	                    "\033[2J", 4) == NULL);

	/* 3. Mode off again. */
	after_cmd = out.len;
	write_all(master, cmd, strlen(cmd));
	pump_output(master, pid, &out, 0.60);

	s3 = strip_ansi(out.data + after_cmd, out.len - after_cmd);
	lit_again = (strstr(s3, "^[[31m") != NULL);

	write_all(master, ":q!\r", 4);
	rc = finish(pump_output(master, pid, &out, FINISH_TIMEOUT), pid,
	            &timed_out);
	close(master);

	ok = lit_before && !lit_after && text_after && sgr_through &&
	     no_clear && lit_again;

	printf("[%s] rc=%d timed_out=%s\n", name, rc,
	       timed_out ? "True" : "False");
	if (ok) {
		printf("[%s] PASS\n", name);
	} else {
		printf("[%s] FAIL\n", name);
		printf("[%s] lit_before=%d lit_after=%d text_after=%d "
		       "sgr_through=%d no_clear=%d lit_again=%d\n",
		       name, lit_before, lit_after, text_after, sgr_through,
		       no_clear, lit_again);
		printf("[%s] rendered with the mode on:\n%s\n", name, s2);
	}
	printf("[%s] file: %s\n", name, path);

	free(s1);
	free(s2);
	free(s3);
	buf_free(&out);
	return ok;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	const char *vi_path = "./vic";
	const char *tmp_dir = "/tmp";
	const char *filter = NULL;
	size_t i, n;
	int all_ok = 1;

	for (i = 1; i < (size_t)argc; i++) {
		if (strcmp(argv[i], "--vi") == 0 && i + 1 < (size_t)argc)
			vi_path = argv[++i];
		else if (strcmp(argv[i], "--tmp-dir") == 0 && i + 1 < (size_t)argc)
			tmp_dir = argv[++i];
		else if (strcmp(argv[i], "--filter") == 0 && i + 1 < (size_t)argc)
			filter = argv[++i];
	}

	if (access(vi_path, X_OK) != 0) {
		fprintf(stderr, "error: vi binary not found: %s\n", vi_path);
		return 2;
	}

	n = sizeof(cases) / sizeof(cases[0]);
	for (i = 0; i < n; i++) {
		if (!matches_filter(cases[i].name, filter))
			continue;
		all_ok = run_file_case(
		             cases[i].name, vi_path, tmp_dir,
		             cases[i].keys, cases[i].keys_len,
		             cases[i].sample, cases[i].expected) &&
		         all_ok;
	}

	if (matches_filter("insert-live-redraw", filter))
		all_ok = run_insert_live_redraw(vi_path, tmp_dir) && all_ok;
	if (matches_filter("set-nu-rnu-screen", filter))
		all_ok = run_number_toggle(vi_path, tmp_dir) && all_ok;
	if (matches_filter("visual-highlight-render", filter))
		all_ok = run_visual_highlight(vi_path, tmp_dir) && all_ok;
	if (matches_filter("visual-esc-clears-highlight", filter))
		all_ok = run_visual_esc_clear(vi_path, tmp_dir) && all_ok;
	if (matches_filter("visual-block-highlight-c", filter))
		all_ok = run_block_visual_highlight_c(vi_path, tmp_dir) && all_ok;
	if (matches_filter("run-color-escape", filter))
		all_ok = run_color_escape_render(vi_path, tmp_dir) && all_ok;

	/* "-" reads the document from a pipe; -p additionally strips the
	 * terminal markup a formatter such as man(1) emits. */
	if (matches_filter("stdin-pipe", filter))
		all_ok = run_stdin_case("stdin-pipe", vi_path, NULL,
		                        "alpha\nbeta\n", "alpha", NULL) &&
		         all_ok;
	if (matches_filter("stdin-keeps-escapes", filter))
		all_ok = run_stdin_case("stdin-keeps-escapes", vi_path, NULL,
		                        "\033[1mBOLD\033[0m plain\n",
		                        "^[[1m", NULL) &&
		         all_ok;
	if (matches_filter("stdin-pager-sgr", filter))
		all_ok = run_stdin_case("stdin-pager-sgr", vi_path, "-p",
		                        "\033[1mBOLD\033[0m plain\n",
		                        "BOLD plain", "^[[") &&
		         all_ok;
	if (matches_filter("stdin-pager-overstrike", filter))
		all_ok = run_stdin_case("stdin-pager-overstrike", vi_path, "-p",
		                        "B\bBO\bOL\bLD\bD\n", "BOLD", "^H") &&
		         all_ok;

	return all_ok ? 0 : 1;
}
