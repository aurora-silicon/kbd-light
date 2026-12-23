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
	char buf[64], *v, *end;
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
	char tmp[4096], dirbuf[4096];
	char *line = NULL;
	size_t cap = 0;
	FILE *in, *out;
	int fd, dfd, ret = 0;

	if (!isfinite(idle_s) || idle_s < 0 || idle_s > KBD_IDLE_MAX)
		return -EINVAL;
	if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;
	fd = mkostemp(tmp, O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fchmod(fd, 0644) || !(out = fdopen(fd, "w"))) {
		ret = -errno;
		close(fd);
		unlink(tmp);
		return ret;
	}

	in = fopen(path, "re");
	if (in) {
		while (getline(&line, &cap, in) >= 0) {
			if (is_key_line(line, KBD_IDLE_KEY))
				continue;
			fputs(line, out);
			/* The last line may lack its newline: the key needs its own line. */
			if (!strchr(line, '\n'))
				fputc('\n', out);
		}
		if (ferror(in))
			ret = -EIO;
		fclose(in);
		free(line);
	} else if (errno == ENOENT) {
		fputs("# aurora-kbd-light settings; see aurora-kbd-light --help.\n"
		      "# Turn the keyboard backlight off after this many seconds without input\n"
		      "# (0 to 3600; 0 or never: never).\n", out);
	} else {
		ret = -errno;
	}
	if (!ret)
		fprintf(out, "%s=%g\n", KBD_IDLE_KEY, idle_s);
	if (!ret && (fflush(out) || fsync(fileno(out))))
		ret = -errno;
	if (fclose(out) && !ret)
		ret = -errno;
	if (!ret && rename(tmp, path))
		ret = -errno;
	if (ret) {
		unlink(tmp);
		return ret;
	}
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
