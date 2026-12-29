// SPDX-License-Identifier: MIT
/* Tests for the keyboard backlight's settings file (kbd-config.c). Run by `make check`. */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <unistd.h>

#include "kbd-config.h"

static int failures;
static char dir[] = "/tmp/kbd-light-test.XXXXXX";
static char conf[256];

#define CHECK(cond)                                                        \
	do {                                                               \
		if (!(cond)) {                                             \
			fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                        \
		}                                                          \
	} while (0)

static void put(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f || fputs(text, f) < 0 || fclose(f)) {
		perror(path);
		exit(1);
	}
}

static char *slurp(const char *path)
{
	static char buf[4096];
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return NULL;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	return buf;
}

static int parse_ok(const char *s, double want)
{
	double d = -1;

	return kbd_parse_idle(s, &d) == 0 && d == want;
}

static int parse_bad(const char *s)
{
	double d = 42;

	return kbd_parse_idle(s, &d) == -EINVAL && d == 42;
}

static void test_parse(void)
{
	CHECK(parse_ok("30", 30));
	CHECK(parse_ok("0", 0));
	CHECK(parse_ok("5", 5));
	CHECK(parse_ok("300", 300));
	CHECK(parse_ok("3600", 3600));
	CHECK(parse_ok("2.5", 2.5));
	CHECK(parse_ok(" 10 \n", 10));
	CHECK(parse_ok("never", 0));
	CHECK(parse_ok("Never", 0));
	CHECK(parse_bad("3600.5"));
	CHECK(parse_bad("3601"));
	CHECK(parse_bad("1e9"));
	CHECK(parse_bad("-1"));
	CHECK(parse_bad("+5"));
	CHECK(parse_bad("nan"));
	CHECK(parse_bad("NaN"));
	CHECK(parse_bad("inf"));
	CHECK(parse_bad("infinity"));
	CHECK(parse_bad("0x10"));
	CHECK(parse_bad(""));
	CHECK(parse_bad("   "));
	CHECK(parse_bad("30s"));
	CHECK(parse_bad("30 40"));
	CHECK(parse_bad("abc"));
	CHECK(parse_bad(NULL));
	CHECK(parse_bad("1000000000000000000000000000000000000000000000000000000000000000000000"));
}

static void test_read(void)
{
	double d = 7;

	CHECK(kbd_conf_read_idle(conf, &d) == -ENOENT && d == 7);

	put(conf, "# nothing set\n\n[General]\nOther=1\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -ENODATA && d == 7);

	put(conf, "# a comment\n; another\n[General]\n  IdleSeconds = 10  \n");
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 10);

	put(conf, "IdleSeconds=never\n");
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0);

	put(conf, "IdleSeconds=300 # five minutes\r\n");
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 300);

	/* the last line wins */
	put(conf, "IdleSeconds=5\nIdleSeconds=60\n");
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 60);

	/* comments and similar keys don't count */
	d = 7;
	put(conf, "#IdleSeconds=5\nIdleSecondsX=5\nXIdleSeconds=5\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -ENODATA && d == 7);

	/* invalid values leave the caller's value alone */
	put(conf, "IdleSeconds=nan\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -EINVAL && d == 7);
	put(conf, "IdleSeconds=inf\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -EINVAL && d == 7);
	put(conf, "IdleSeconds=-5\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -EINVAL && d == 7);
	put(conf, "IdleSeconds=4000\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -EINVAL && d == 7);
	put(conf, "IdleSeconds=\n");
	CHECK(kbd_conf_read_idle(conf, &d) == -EINVAL && d == 7);

	/* a long line does not confuse it */
	{
		char big[10000];

		memset(big, 'x', sizeof(big));
		memcpy(big, "# ", 2);
		strcpy(big + sizeof(big) - 20, "\nIdleSeconds=10\n");
		put(conf, big);
		CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 10);
	}
	unlink(conf);
}

static int only_conf_in_dir(void)
{
	DIR *dp = opendir(dir);
	struct dirent *de;
	int n = 0;

	while ((de = readdir(dp)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			n++;
	closedir(dp);
	return n == 1;	/* no temporary file left behind */
}

static int format_ok(double v, const char *want)
{
	char buf[KBD_IDLE_BUF];
	double parsed = -1;

	if (kbd_format_idle(v, buf, sizeof(buf)) != 0)
		return 0;
	if (strcmp(buf, want) != 0)
		return 0;
	if (strspn(buf, "0123456789.") != strlen(buf))
		return 0;
	return kbd_parse_idle(buf, &parsed) == 0 && parsed == v;
}

static void test_format(void)
{
	char buf[KBD_IDLE_BUF];
	char tiny_want[KBD_IDLE_BUF];
	double parsed = -1;

	CHECK(format_ok(0, "0"));
	CHECK(format_ok(-0.0, "0"));
	CHECK(format_ok(0.5, "0.5"));
	CHECK(format_ok(2.5, "2.5"));
	CHECK(format_ok(30, "30"));
	CHECK(format_ok(3600, "3600"));
	CHECK(format_ok(3599.9, "3599.9"));
	CHECK(format_ok(0.0001, "0.0001"));
	CHECK(format_ok(0.00005, "0.00005"));
	CHECK(format_ok(0.0000005, "0.0000005"));
	CHECK(format_ok(0.000000123456, "0.000000123456"));
	CHECK(format_ok(1e-12, "0.000000000001"));

	/* smallest positive decimal that fits in kbd_parse_idle's 63-char buffer */
	tiny_want[0] = '0';
	tiny_want[1] = '.';
	memset(tiny_want + 2, '0', 60);
	tiny_want[62] = '1';
	tiny_want[63] = '\0';
	CHECK(format_ok(1e-61, tiny_want));

	/* tiny value whose full 15-digit expansion exceeds KBD_IDLE_BUF still round-trips */
	CHECK(kbd_format_idle(1e-55 / 3.0, buf, sizeof(buf)) == 0);
	CHECK(strspn(buf, "0123456789.") == strlen(buf));
	CHECK(kbd_parse_idle(buf, &parsed) == 0 && parsed > 0);

	/* sub-representable tiny value clamps cleanly to 0 instead of scientific notation */
	CHECK(kbd_format_idle(1e-100, buf, sizeof(buf)) == 0 && !strcmp(buf, "0"));
	CHECK(kbd_parse_idle(buf, &parsed) == 0 && parsed == 0);

	/* invalid values and undersized buffers */
	CHECK(kbd_format_idle(NAN, buf, sizeof(buf)) == -EINVAL);
	CHECK(kbd_format_idle(INFINITY, buf, sizeof(buf)) == -EINVAL);
	CHECK(kbd_format_idle(-1, buf, sizeof(buf)) == -EINVAL);
	CHECK(kbd_format_idle(3601, buf, sizeof(buf)) == -EINVAL);
	CHECK(kbd_format_idle(30, NULL, sizeof(buf)) == -EINVAL);
	CHECK(kbd_format_idle(30, buf, 0) == -ENOSPC);
	CHECK(kbd_format_idle(30, buf, 2) == -ENOSPC);
}

static void test_write(void)
{
	struct stat st;
	double d = -1;
	char *text;

	/* a new file */
	CHECK(kbd_conf_write_idle(conf, 10) == 0);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 10);
	CHECK(stat(conf, &st) == 0 && (st.st_mode & 0777) == 0644);
	CHECK(only_conf_in_dir());

	/* replaced, never duplicated */
	CHECK(kbd_conf_write_idle(conf, 300) == 0);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 300);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=300\n") && !strstr(text, "IdleSeconds=10\n"));

	/* never is 0 */
	CHECK(kbd_conf_write_idle(conf, 0) == 0);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0);
	CHECK(kbd_conf_write_idle(conf, -0.0) == 0);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=0\n") && !strstr(text, "IdleSeconds=-0"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0);

	/* small decimals format without scientific notation and round-trip cleanly */
	CHECK(kbd_conf_write_idle(conf, 0.00005) == 0);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=0.00005\n") && !strstr(text, "e-"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0.00005);

	CHECK(kbd_conf_write_idle(conf, 0.0000005) == 0);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=0.0000005\n") && !strstr(text, "e-"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0.0000005);

	CHECK(kbd_conf_write_idle(conf, 0.5) == 0);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=0.5\n"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0.5);

	CHECK(kbd_conf_write_idle(conf, 3600) == 0);
	text = slurp(conf);
	CHECK(text && strstr(text, "IdleSeconds=3600\n"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 3600);

	CHECK(kbd_conf_write_idle(conf, 1e-61) == 0);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 1e-61);

	CHECK(kbd_conf_write_idle(conf, 1e-100) == 0);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 0);
	CHECK(only_conf_in_dir());

	/* other lines are kept; every IdleSeconds line, even an invalid one, is replaced */
	put(conf, "# mine\nOther=1\n IdleSeconds = 5\nIdleSeconds=bogus\n#IdleSeconds=9\n");
	CHECK(kbd_conf_write_idle(conf, 60) == 0);
	text = slurp(conf);
	CHECK(text && !strcmp(text, "# mine\nOther=1\n#IdleSeconds=9\nIdleSeconds=60\n"));
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 60);
	CHECK(only_conf_in_dir());

	/* a last line without a newline doesn't swallow the new value */
	put(conf, "# my settings");
	CHECK(kbd_conf_write_idle(conf, 5) == 0);
	text = slurp(conf);
	CHECK(text && !strcmp(text, "# my settings\nIdleSeconds=5\n"));
	put(conf, "IdleSeconds=10\n# note");
	CHECK(kbd_conf_write_idle(conf, 60) == 0);
	text = slurp(conf);
	CHECK(text && !strcmp(text, "# note\nIdleSeconds=60\n"));
	put(conf, "Other=1\nIdleSeconds=10");
	CHECK(kbd_conf_write_idle(conf, 60) == 0);
	text = slurp(conf);
	CHECK(text && !strcmp(text, "Other=1\nIdleSeconds=60\n"));

	/* invalid values are refused and the file stays as it was */
	CHECK(kbd_conf_write_idle(conf, NAN) == -EINVAL);
	CHECK(kbd_conf_write_idle(conf, INFINITY) == -EINVAL);
	CHECK(kbd_conf_write_idle(conf, -1) == -EINVAL);
	CHECK(kbd_conf_write_idle(conf, 3601) == -EINVAL);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 60);
	CHECK(only_conf_in_dir());

	/* an unwritable place fails cleanly */
	CHECK(kbd_conf_write_idle("/nonexistent-dir/aurora-kbd-light.conf", 30) == -ENOENT);
	unlink(conf);
}

static int run_write_with_fsize_limit(rlim_t limit, double val)
{
	pid_t pid = fork();
	int status = 0;

	if (pid < 0)
		return -errno;
	if (pid == 0) {
		struct rlimit rl = { .rlim_cur = limit, .rlim_max = limit };
		sigset_t cur;
		int ret;

		signal(SIGXFSZ, SIG_IGN);
		if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
			_exit(2);
		ret = kbd_conf_write_idle(conf, val);
		if (ret != -EFBIG)
			_exit(3);
		if (sigprocmask(SIG_SETMASK, NULL, &cur) != 0)
			_exit(4);
		if (sigismember(&cur, SIGINT) || sigismember(&cur, SIGQUIT) ||
		    sigismember(&cur, SIGHUP) || sigismember(&cur, SIGTERM))
			_exit(5);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -errno;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_write_error(void)
{
	struct stat before, after;
	double d = -1;
	FILE *f;

	/*
	 * Mid-copy write failure (larger than stdio buffer): fputs fails before
	 * fflush/rename, original config is untouched and no temp file remains.
	 */
	f = fopen(conf, "w");
	CHECK(f != NULL);
	if (f) {
		for (int i = 0; i < 400; i++)
			fputs("# preserving existing comments across a write failure\n", f);
		fputs("IdleSeconds=30\n", f);
		CHECK(fclose(f) == 0);
	}
	CHECK(stat(conf, &before) == 0 && before.st_size > 16384);
	CHECK(run_write_with_fsize_limit(4096, 60) == 0);
	CHECK(stat(conf, &after) == 0 && after.st_size == before.st_size &&
	      after.st_ino == before.st_ino);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 30);
	CHECK(only_conf_in_dir());

	/* Small config write failure (hits fflush/fclose): existing config preserved. */
	put(conf, "# keep me\nIdleSeconds=45\n");
	CHECK(stat(conf, &before) == 0);
	CHECK(run_write_with_fsize_limit(8, 120) == 0);
	CHECK(stat(conf, &after) == 0 && after.st_size == before.st_size &&
	      after.st_ino == before.st_ino);
	CHECK(kbd_conf_read_idle(conf, &d) == 0 && d == 45);
	CHECK(only_conf_in_dir());
	unlink(conf);
}

static void test_signal_mask(void)
{
	sigset_t orig, set, cur;

	CHECK(sigprocmask(SIG_SETMASK, NULL, &orig) == 0);

	/* Unblocked signals stay unblocked on both success and failure. */
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGQUIT);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGTERM);
	CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);

	CHECK(kbd_conf_write_idle(conf, 30) == 0);
	CHECK(sigprocmask(SIG_SETMASK, NULL, &cur) == 0);
	CHECK(!sigismember(&cur, SIGINT));
	CHECK(!sigismember(&cur, SIGQUIT));
	CHECK(!sigismember(&cur, SIGHUP));
	CHECK(!sigismember(&cur, SIGTERM));

	CHECK(kbd_conf_write_idle("/nonexistent-dir/aurora-kbd-light.conf", 30) == -ENOENT);
	CHECK(sigprocmask(SIG_SETMASK, NULL, &cur) == 0);
	CHECK(!sigismember(&cur, SIGINT));
	CHECK(!sigismember(&cur, SIGQUIT));
	CHECK(!sigismember(&cur, SIGHUP));
	CHECK(!sigismember(&cur, SIGTERM));

	/* Caller's pre-blocked signals are preserved rather than blindly unblocked. */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGUSR1);
	CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);

	CHECK(kbd_conf_write_idle(conf, 45) == 0);
	CHECK(sigprocmask(SIG_SETMASK, NULL, &cur) == 0);
	CHECK(!sigismember(&cur, SIGINT));
	CHECK(!sigismember(&cur, SIGQUIT));
	CHECK(!sigismember(&cur, SIGHUP));
	CHECK(sigismember(&cur, SIGTERM));
	CHECK(sigismember(&cur, SIGUSR1));

	CHECK(sigprocmask(SIG_SETMASK, &orig, NULL) == 0);
	unlink(conf);
}

static void test_env(void)
{
	char env[300];

	snprintf(env, sizeof(env), "%s/env", dir);
	CHECK(kbd_env_overrides_idle(env) == 0);
	put(env, "AURORA_KBD_LIGHT_MAX_PERCENT=40\n#AURORA_KBD_LIGHT_IDLE_SECONDS=5\n");
	CHECK(kbd_env_overrides_idle(env) == 0);
	put(env, "AURORA_KBD_LIGHT_IDLE_SECONDS=5\n");
	CHECK(kbd_env_overrides_idle(env) == 1);
	put(env, "export AURORA_KBD_LIGHT_IDLE_SECONDS=\"5\"\n");
	CHECK(kbd_env_overrides_idle(env) == 1);
	put(env, "AURORA_KBD_LIGHT_IDLE_SECONDS=\n");
	CHECK(kbd_env_overrides_idle(env) == 0);
	put(env, "AURORA_KBD_LIGHT_IDLE_SECONDS=\"\"\n");
	CHECK(kbd_env_overrides_idle(env) == 0);
	put(env, "AURORA_KBD_LIGHT_IDLE_SECONDS=5\nAURORA_KBD_LIGHT_IDLE_SECONDS=\n");
	CHECK(kbd_env_overrides_idle(env) == 0);
	unlink(env);
}

int main(void)
{
	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(conf, sizeof(conf), "%s/aurora-kbd-light.conf", dir);
	test_parse();
	test_format();
	test_read();
	test_write();
	test_write_error();
	test_signal_mask();
	test_env();
	rmdir(dir);
	if (failures) {
		fprintf(stderr, "%d failed\n", failures);
		return 1;
	}
	printf("kbd-light: all passed\n");
	return 0;
}
