// SPDX-License-Identifier: MIT
/* The keyboard backlight's settings file; see kbd-config.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* mkostemp */
#endif
#include "kbd-config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static char *trim(char *s)
{
	char *end;

	while (isspace((unsigned char)*s))
		s++;
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

int kbd_parse_idle(const char *s, double *idle_s)
{
	char buf[KBD_IDLE_BUF], *v, *end;
	double d;

	if (!s || strlen(s) >= sizeof(buf))
		return -EINVAL;
	strcpy(buf, s);
	v = trim(buf);
	if (!strcasecmp(v, "never")) {
		*idle_s = 0;
		return 0;
	}
	/* Plain decimal seconds only: no hex, no "inf"/"nan", no sign. */
	if (!*v || strspn(v, "0123456789.") != strlen(v))
		return -EINVAL;
	errno = 0;
	d = strtod(v, &end);
	if (end == v || *end || errno || !isfinite(d) || d < 0 || d > KBD_IDLE_MAX)
		return -EINVAL;
	*idle_s = d;
	return 0;
}

int kbd_format_idle(double idle_s, char *buf, size_t size)
{
	char tmp[KBD_IDLE_BUF];
	size_t len;

	if (!isfinite(idle_s) || idle_s < 0 || idle_s > KBD_IDLE_MAX || !buf)
		return -EINVAL;
	if (size == 0)
		return -ENOSPC;
	if (idle_s == 0) {
		strcpy(tmp, "0");
	} else {
		char sci[32], *e;

		snprintf(sci, sizeof(sci), "%.15g", idle_s);
		e = strpbrk(sci, "eE");
		if (!e) {
			snprintf(tmp, sizeof(tmp), "%s", sci);
		} else {
			char digits[32];
			size_t nd = 0;
			long exp = -strtol(e + 1, NULL, 10);

			for (const char *p = sci; p < e && nd < sizeof(digits); p++)
				if (*p != '.')
					digits[nd++] = *p;
			if (exp > 0 && (size_t)exp < sizeof(tmp) &&
			    (size_t)exp + nd + 1 < sizeof(tmp)) {
				size_t zeros = (size_t)(exp - 1);

				tmp[0] = '0';
				tmp[1] = '.';
				memset(tmp + 2, '0', zeros);
				memcpy(tmp + 2 + zeros, digits, nd);
				tmp[2 + zeros + nd] = '\0';
			} else {
				/*
				 * Smaller than what fits in KBD_IDLE_BUF at full precision:
				 * format to the remaining fractional width and trim.
				 */
				snprintf(tmp, sizeof(tmp), "%.*f",
					 (int)(sizeof(tmp) - 3), idle_s);
				if (strchr(tmp, '.')) {
					char *end = tmp + strlen(tmp);

					while (end > tmp && end[-1] == '0')
						*--end = '\0';
					if (end > tmp && end[-1] == '.')
						*--end = '\0';
				}
			}
		}
	}
	len = strlen(tmp);
	if (len >= size)
		return -ENOSPC;
	memcpy(buf, tmp, len + 1);
	return 0;
}

/*
 * If line is "key = value" (blanks allowed, comment lines and section headers
 * skipped, a trailing "# ..." or "; ..." dropped), return value, trimmed, in
 * place; otherwise NULL.
 */
static char *line_value(char *line, const char *key)
{
	char *s = trim(line), *eq, *k, *c;

	if (!*s || *s == '#' || *s == ';' || *s == '[')
		return NULL;
	eq = strchr(s, '=');
	if (!eq)
		return NULL;
	*eq = '\0';
	k = trim(s);
	if (strcmp(k, key))
		return NULL;
	c = strpbrk(eq + 1, "#;");
	if (c)
		*c = '\0';
	return trim(eq + 1);
}

int kbd_conf_read_idle(const char *path, double *idle_s)
{
	FILE *f = fopen(path, "re");
	char *line = NULL;
	size_t cap = 0;
	int ret = -ENODATA;
	double d = 0;

	if (!f)
		return -errno;
	while (getline(&line, &cap, f) >= 0) {
		char *v = line_value(line, KBD_IDLE_KEY);

		if (v)
			ret = kbd_parse_idle(v, &d);
	}
	if (ferror(f))
		ret = -EIO;
	free(line);
	fclose(f);
	if (!ret)
		*idle_s = d;
	return ret;
}

static bool is_key_line(const char *line, const char *key)
{
	char buf[256];

	if (strlen(line) >= sizeof(buf))
		return false;	/* longer than any line naming the key with a valid value */
	strcpy(buf, line);
	return line_value(buf, key) != NULL;
}

int kbd_conf_write_idle(const char *path, double idle_s)
{
	char tmp[4096], dirbuf[4096], val[KBD_IDLE_BUF];
	char *line = NULL;
	size_t cap = 0;
	FILE *in, *out;
	sigset_t mask, oldmask;
	bool blocked;
	int fd, dfd, ret = 0;

	if (kbd_format_idle(idle_s, val, sizeof(val)))
		return -EINVAL;
	if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;

	/*
	 * Block terminal/termination signals while the temporary file exists so
	 * an interrupted pkexec helper cannot leave an orphaned root-owned file.
	 */
	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGQUIT);
	sigaddset(&mask, SIGHUP);
	sigaddset(&mask, SIGTERM);
	blocked = sigprocmask(SIG_BLOCK, &mask, &oldmask) == 0;

	fd = mkostemp(tmp, O_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		goto restore;
	}
	if (fchmod(fd, 0644) || !(out = fdopen(fd, "w"))) {
		ret = -errno;
		close(fd);
		unlink(tmp);
		goto restore;
	}

	in = fopen(path, "re");
	if (in) {
		while (!ret && getline(&line, &cap, in) >= 0) {
			if (is_key_line(line, KBD_IDLE_KEY))
				continue;
			if (fputs(line, out) == EOF ||
			    /* The last line may lack its newline: the key needs its own line. */
			    (!strchr(line, '\n') && fputc('\n', out) == EOF))
				ret = errno ? -errno : -EIO;
		}
		if (!ret && ferror(in))
			ret = -EIO;
		fclose(in);
		free(line);
	} else if (errno == ENOENT) {
		if (fputs("# aurora-kbd-light settings; see aurora-kbd-light --help.\n"
			  "# Turn the keyboard backlight off after this many seconds without input\n"
			  "# (0 to 3600; 0 or never: never).\n", out) == EOF)
			ret = errno ? -errno : -EIO;
	} else {
		ret = -errno;
	}
	if (!ret && fprintf(out, "%s=%s\n", KBD_IDLE_KEY, val) < 0)
		ret = errno ? -errno : -EIO;
	if (!ret && ferror(out))
		ret = -EIO;
	if (!ret && (fflush(out) || fsync(fileno(out))))
		ret = errno ? -errno : -EIO;
	if (fclose(out) && !ret)
		ret = errno ? -errno : -EIO;
	if (!ret && rename(tmp, path))
		ret = -errno;
	if (ret)
		unlink(tmp);

restore:
	if (blocked)
		sigprocmask(SIG_SETMASK, &oldmask, NULL);
	if (ret)
		return ret;

	/* Make the rename durable too. */
	snprintf(dirbuf, sizeof(dirbuf), "%s", path);
	dfd = open(dirname(dirbuf), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		fsync(dfd);
		close(dfd);
	}
	return 0;
}

int kbd_env_overrides_idle(const char *path)
{
	FILE *f = fopen(path, "re");
	char *line = NULL;
	size_t cap = 0;
	int ret = 0;

	if (!f)
		return errno == ENOENT ? 0 : -errno;
	while (getline(&line, &cap, f) >= 0) {
		char *s = trim(line), *v;

		if (!strncmp(s, "export", 6) && isspace((unsigned char)s[6]))
			s = trim(s + 6);
		v = line_value(s, KBD_IDLE_ENV);
		if (v) {
			/* systemd's EnvironmentFile: the last assignment wins, quotes are dropped */
			size_t n = strlen(v);

			if (n >= 2 && (v[0] == '"' || v[0] == '\'') && v[n - 1] == v[0])
				n -= 2;
			ret = n > 0;
		}
	}
	free(line);
	fclose(f);
	return ret;
}
