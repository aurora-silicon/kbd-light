// SPDX-License-Identifier: MIT
#include "plasma.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * KWin keeps one entry per screen it has seen under "outputs", each an object
 * with "connectorName" ("eDP-1" for a built-in panel) and, once set,
 * "automaticBrightness". A small reader that walks the whole document and
 * checks each object's own keys is enough; nothing else in it is needed.
 *
 * A panel that reports an EDID never matches an entry without "edidHash", so
 * those are left over from a kernel that had none for it.
 */

#define MAX_DEPTH 32
#define MAX_SIZE (4 << 20)

struct reader {
	const char *p;
	bool edid; /* a built-in panel's entry has an EDID */
	bool found;
};

static void skip_space(struct reader *r)
{
	while (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r')
		r->p++;
}

/* A string, copied (escapes kept as the escaped character, truncated to len). */
static bool read_string(struct reader *r, char *out, size_t len)
{
	size_t n = 0;

	if (*r->p != '"')
		return false;
	r->p++;
	while (*r->p && *r->p != '"') {
		if (*r->p == '\\' && r->p[1])
			r->p++;
		if (n + 1 < len)
			out[n++] = *r->p;
		r->p++;
	}
	if (*r->p != '"')
		return false;
	r->p++;
	if (len)
		out[n] = '\0';
	return true;
}

static bool read_value(struct reader *r, int depth, char *str, size_t len, bool *is_true);

static bool read_object(struct reader *r, int depth)
{
	bool internal = false, automatic = false, edid = false;

	r->p++; /* '{' */
	skip_space(r);
	if (*r->p == '}') {
		r->p++;
		return true;
	}
	for (;;) {
		char key[64], str[64] = "";
		bool is_true = false;

		skip_space(r);
		if (!read_string(r, key, sizeof(key)))
			return false;
		skip_space(r);
		if (*r->p++ != ':')
			return false;
		skip_space(r);
		if (!read_value(r, depth + 1, str, sizeof(str), &is_true))
			return false;
		if (!strcmp(key, "connectorName"))
			internal = !strncmp(str, "eDP", 3);
		else if (!strcmp(key, "automaticBrightness"))
			automatic = is_true;
		else if (!strcmp(key, "edidHash"))
			edid = *str;
		skip_space(r);
		if (*r->p == ',') {
			r->p++;
			continue;
		}
		if (*r->p != '}')
			return false;
		r->p++;
		break;
	}
	if (internal && edid && !r->edid) {
		r->edid = true;
		r->found = false;
	}
	if (internal && automatic && edid == r->edid)
		r->found = true;
	return true;
}

static bool read_array(struct reader *r, int depth)
{
	r->p++; /* '[' */
	skip_space(r);
	if (*r->p == ']') {
		r->p++;
		return true;
	}
	for (;;) {
		char str[1];
		bool is_true;

		skip_space(r);
		if (!read_value(r, depth + 1, str, sizeof(str), &is_true))
			return false;
		skip_space(r);
		if (*r->p == ',') {
			r->p++;
			continue;
		}
		if (*r->p != ']')
			return false;
		r->p++;
		return true;
	}
}

static bool read_value(struct reader *r, int depth, char *str, size_t len, bool *is_true)
{
	*is_true = false;
	if (depth > MAX_DEPTH)
		return false;
	switch (*r->p) {
	case '{':
		return read_object(r, depth);
	case '[':
		return read_array(r, depth);
	case '"':
		return read_string(r, str, len);
	default:
		/* a number, true, false or null */
		if (!*r->p || !strchr("-0123456789tfn", *r->p))
			return false;
		if (!strncmp(r->p, "true", 4) &&
		    (!r->p[4] || strchr(",}] \t\r\n", r->p[4])))
			*is_true = true;
		while (*r->p && !strchr(",}] \t\r\n", *r->p))
			r->p++;
		return true;
	}
}

void dl_plasma_set_sensor(struct dl_plasma *k, double t, enum dl_sensor sensor)
{
	if (sensor == DL_SENSOR_ABSENT && !k->gone)
		k->gone_t = t;
	if (sensor != DL_SENSOR_UNKNOWN)
		k->gone = sensor == DL_SENSOR_ABSENT;
	k->sensor = sensor;
}

double dl_plasma_time_left(const struct dl_plasma *k, double t)
{
	if (!k->automatic)
		return 0;
	if (k->sensor != DL_SENSOR_ABSENT)
		return INFINITY;
	return fmax(k->gone_t + DL_PLASMA_SENSOR_GONE_S - t, 0);
}

bool dl_plasma_follows_light(const struct dl_plasma *k, double t)
{
	return dl_plasma_time_left(k, t) > 0;
}

bool dl_plasma_auto_brightness_in(const char *json)
{
	struct reader r = { .p = json };
	char str[1];
	bool is_true;

	skip_space(&r);
	/* a broken file counts for what was read of it */
	read_value(&r, 0, str, sizeof(str), &is_true);
	return r.found;
}

bool dl_plasma_auto_brightness(const char *path)
{
	FILE *f = fopen(path, "re");
	char *buf;
	size_t n;
	bool on;

	if (!f)
		return false;
	buf = malloc(MAX_SIZE + 1);
	if (!buf) {
		fclose(f);
		return false;
	}
	n = fread(buf, 1, MAX_SIZE, f);
	fclose(f);
	buf[n] = '\0';
	on = dl_plasma_auto_brightness_in(buf);
	free(buf);
	return on;
}

int dl_plasma_outputs_path(char *buf, size_t len)
{
	const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	int n;

	if (config && *config == '/')
		n = snprintf(buf, len, "%s/" DL_KWIN_OUTPUTS_NAME, config);
	else if (home && *home == '/')
		n = snprintf(buf, len, "%s/.config/" DL_KWIN_OUTPUTS_NAME, home);
	else
		return -1;
	return n < 0 || (size_t)n >= len ? -1 : 0;
}

double dl_plasma_from_share(double share, bool perceived)
{
	if (!perceived)
		return share;
	share = fmin(fmax(share, 0), 1);
	return share > 216.0 / 24389 ? (116 * cbrt(share) - 16) / 100 : share * 24389 / 2700;
}

double dl_plasma_to_share(double value, bool perceived)
{
	double l = fmin(fmax(value, 0), 1) * 100;

	if (!perceived)
		return value;
	return l > 8 ? pow((l + 16) / 116, 3) : l * 27 / 24389;
}
