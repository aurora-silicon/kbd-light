// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "panel.h"
#include "plasma.h"

#define KDE_SERVICE "org.kde.ScreenBrightness"
#define KDE_PATH "/org/kde/ScreenBrightness"
#define KDE_IFACE "org.kde.ScreenBrightness"
#define KDE_DISPLAY_IFACE "org.kde.ScreenBrightness.Display"
/* Passed with every change, and handed back in the BrightnessChanged signal. */
#define KDE_CONTEXT "aurora-display-light"
#define KDE_SUPPRESS_INDICATOR 0x1
/*
 * PowerDevil tags its own changes with the client "(internal)" and a context:
 * "brightness_key" for the brightness keys (a person); the others are its own
 * ("profile_brightness" for a power profile's level, "dimming" on older
 * versions). A slider or another program arrives as its bus name. A change
 * without a client was observed after the fact (a display reconfigured, the
 * compositor's level changed underneath) or came through the older interface:
 * nothing says who made it.
 */
#define KDE_INTERNAL_CLIENT "(internal)"
#define KDE_KEY_CONTEXT "brightness_key"
#define KDE_RETRY_S 2.0

#define LOGIN_SERVICE "org.freedesktop.login1"

#define SENSOR_SERVICE "net.hadess.SensorProxy"
#define SENSOR_PATH "/net/hadess/SensorProxy"
#define SENSOR_ASK_S 2.0	/* until the next question, when an answer was no use or may change unannounced */
#define SENSOR_WAIT_S 0.5	/* for the answer when a level is about to be set */
#define SYSTEM_RETRY_S 1.0	/* between attempts to reopen the system bus, doubling up to the longest */
#define SYSTEM_RETRY_MAX_S 10.0

static double monotonic_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int read_text(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';
	return (int)n;
}

static long read_long(const char *dir, const char *file)
{
	char path[512], buf[32], *end;
	long v;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (read_text(path, buf, sizeof(buf)) <= 0)
		return -1;
	v = strtol(buf, &end, 10);
	return end == buf ? -1 : v;
}

/*
 * Whether a backlight's parent is an Apple DCP: a device tree compatible of
 * "apple,dcp" or "apple,<soc>-dcp". The latter is all some SoCs list.
 */
static bool apple_dcp_panel(const char *dir)
{
	char path[512], buf[256];
	int n;

	snprintf(path, sizeof(path), "%s/device/of_node/compatible", dir);
	n = read_text(path, buf, sizeof(buf));
	for (int i = 0; i < n; i += strlen(buf + i) + 1)
		if (!strcmp(buf + i, "apple,dcp") || !fnmatch("apple,*-dcp", buf + i, 0))
			return true;
	return false;
}

static int find_backlight(struct panel *p, const char *name)
{
	glob_t g;
	int ret = -ENODEV;

	if (name && *name) {
		int n;

		if (!strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/'))
			return -ENODEV;
		n = snprintf(p->sysfs, sizeof(p->sysfs), "/sys/class/backlight/%s", name);
		if (n < 0 || (size_t)n >= sizeof(p->sysfs))
			return -ENODEV;
		ret = access(p->sysfs, R_OK) ? -ENODEV : 0;
	} else if (glob("/sys/class/backlight/*", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && ret; i++) {
			char type[32];
			char path[512];

			snprintf(path, sizeof(path), "%s/type", g.gl_pathv[i]);
			if (read_text(path, type, sizeof(type)) > 0 && !strncmp(type, "platform", 8) &&
			    apple_dcp_panel(g.gl_pathv[i])) {
				snprintf(p->sysfs, sizeof(p->sysfs), "%s", g.gl_pathv[i]);
				ret = 0;
			}
		}
		globfree(&g);
	}
	if (ret)
		return ret;
	p->name = strrchr(p->sysfs, '/') + 1;
	p->max_nits = read_long(p->sysfs, "max_brightness");
	p->min_nits = 1;
	return p->max_nits > p->min_nits ? 0 : -ENODEV;
}

/* Plasma: levels on the bus run from 0 (the lowest still visible) to kde_max. */
static double kde_to_nits(const struct panel *p, int v)
{
	return p->min_nits + (p->max_nits - p->min_nits) *
				     dl_plasma_to_share((double)v / p->kde_max, p->kde_perceived);
}

static int nits_to_kde(const struct panel *p, double nits)
{
	return (int)lround(dl_plasma_from_share((nits - p->min_nits) / (p->max_nits - p->min_nits),
						p->kde_perceived) * p->kde_max);
}

#define ECHO_S 2.0

/*
 * PowerDevil reports a level it reads back from the compositor as a change
 * without a source. While a transition runs, that can be a level this program
 * sent a moment ago.
 */
static bool kde_echo(const struct panel *p, int value)
{
	int slack = p->kde_max / 1000 + 1;

	for (size_t i = 0; i < sizeof(p->kde_sent) / sizeof(p->kde_sent[0]); i++)
		if (p->kde_sent[i].t > 0 && p->now - p->kde_sent[i].t <= ECHO_S &&
		    abs(p->kde_sent[i].value - value) <= slack)
			return true;
	return false;
}

static bool by_person(const char *client, const char *context)
{
	if (!*client)
		return false;
	if (!strcmp(client, KDE_INTERNAL_CLIENT))
		return !strcmp(context, KDE_KEY_CONTEXT);
	return true;
}

static int on_brightness_changed(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	struct panel *p = userdata;
	const char *display, *client, *context;
	int value;

	(void)err;
	if (sd_bus_message_read(m, "siss", &display, &value, &client, &context) < 0 ||
	    strcmp(display, p->kde_display))
		return 0;
	p->kde_value = value;
	if (strcmp(context, KDE_CONTEXT) && !(!*client && kde_echo(p, value))) {
		/* a burst of changes is a person's only if every one of them was */
		bool person = by_person(client, context);

		p->foreign_person = p->foreign ? p->foreign_person && person : person;
		snprintf(p->foreign_by, sizeof(p->foreign_by), "%s%s%s", *client ? client : "(no source)",
			 *context ? ", " : "", context);
		p->foreign = true;
		p->foreign_nits = kde_to_nits(p, value);
		/* the caller stamps the time: signals carry none */
		p->foreign_t = -1;
	}
	return 0;
}

static int on_displays_changed(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	struct panel *p = userdata;

	(void)m;
	(void)err;
	p->kde_display[0] = '\0';	/* look again */
	p->kde_retry_t = 0;
	return 0;
}

/*
 * Whether the running KWin takes a built-in panel's brightness as lightness.
 * It says so itself; one without the property takes a share of the nits.
 * Returns < 0 when it gave no answer.
 */
static int kde_perceived(struct panel *p)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int perceived = 0, ret;

	ret = sd_bus_get_property_trivial(p->user, "org.kde.KWin", "/KWin", "org.kde.KWin",
					  "perceivedBrightness", &err, 'b', &perceived);
	if (ret < 0 && (sd_bus_error_has_name(&err, SD_BUS_ERROR_NO_REPLY) ||
			sd_bus_error_has_name(&err, SD_BUS_ERROR_TIMEOUT) ||
			!sd_bus_error_is_set(&err)))
		perceived = ret;
	sd_bus_error_free(&err);
	return perceived;
}

static bool kde_find_display(struct panel *p)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	char **names = NULL;
	bool found = false;
	int perceived = kde_perceived(p);

	if (perceived < 0)
		return false;
	if (sd_bus_get_property_strv(p->user, KDE_SERVICE, KDE_PATH, KDE_IFACE, "DisplaysDBusNames",
				     &err, &names) < 0) {
		sd_bus_error_free(&err);
		return false;
	}
	for (char **n = names; n && *n; n++) {
		char path[256];
		int internal = 0, max = 0, value = 0;

		snprintf(path, sizeof(path), KDE_PATH "/%s", *n);
		if (!found &&
		    sd_bus_get_property_trivial(p->user, KDE_SERVICE, path, KDE_DISPLAY_IFACE,
						"IsInternal", &err, 'b', &internal) >= 0 &&
		    internal &&
		    sd_bus_get_property_trivial(p->user, KDE_SERVICE, path, KDE_DISPLAY_IFACE,
						"MaxBrightness", &err, 'i', &max) >= 0 &&
		    max > 0 &&
		    sd_bus_get_property_trivial(p->user, KDE_SERVICE, path, KDE_DISPLAY_IFACE,
						"Brightness", &err, 'i', &value) >= 0) {
			snprintf(p->kde_display, sizeof(p->kde_display), "%s", *n);
			p->kde_max = max;
			p->kde_value = value;
			p->kde_perceived = perceived;
			found = true;
		}
		sd_bus_error_free(&err);
		free(*n);
	}
	free(names);
	return found;
}

static int kde_open(struct panel *p)
{
	int ret = sd_bus_open_user(&p->user);

	if (ret < 0)
		return ret;
	ret = sd_bus_match_signal(p->user, &p->kde_slot, KDE_SERVICE, KDE_PATH, KDE_IFACE,
				  "BrightnessChanged", on_brightness_changed, p);
	if (ret >= 0)
		ret = sd_bus_match_signal(p->user, NULL, KDE_SERVICE, KDE_PATH, KDE_IFACE,
					  "DisplayAdded", on_displays_changed, p);
	if (ret >= 0)
		ret = sd_bus_match_signal(p->user, NULL, KDE_SERVICE, KDE_PATH, KDE_IFACE,
					  "DisplayRemoved", on_displays_changed, p);
	/* PowerDevil restarting */
	if (ret >= 0)
		ret = sd_bus_add_match(p->user, NULL,
				       "type='signal',sender='org.freedesktop.DBus',"
				       "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
				       "arg0='" KDE_SERVICE "'",
				       on_displays_changed, p);
	return ret < 0 ? ret : 0;
}

/*
 * An answer to "HasAmbientLight?". There is no sensor when iio-sensor-proxy
 * isn't running or says so. Any other error (a service that hangs, a bus over
 * its limits, a lost connection) says nothing about it.
 */
static int on_sensor_answer(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	const sd_bus_error *e = sd_bus_message_get_error(m);
	struct panel *p = userdata;
	int has = 0;

	(void)err;
	p->sensor_call = sd_bus_slot_unref(p->sensor_call);
	p->sensor_ask_t = INFINITY;
	if (!e && sd_bus_message_read(m, "v", "b", &has) >= 0) {
		p->sensor = has ? DL_SENSOR_PRESENT : DL_SENSOR_ABSENT;
		p->sensor_running = true;
		/* it tells only those who claimed the sensor when one is added */
		if (!has)
			p->sensor_ask_t = p->now + SENSOR_ASK_S;
	} else if (sd_bus_error_has_name(e, SD_BUS_ERROR_SERVICE_UNKNOWN) ||
		   sd_bus_error_has_name(e, SD_BUS_ERROR_NAME_HAS_NO_OWNER)) {
		p->sensor = DL_SENSOR_ABSENT;
		p->sensor_running = false;
	} else {
		p->sensor = DL_SENSOR_UNKNOWN;
		p->sensor_ask_t = p->now + SENSOR_ASK_S;
		return 0;
	}
	p->system_retry_s = 0;	/* the connection works */
	return 0;
}

static void sensor_ask_again(struct panel *p)
{
	p->sensor_call = sd_bus_slot_unref(p->sensor_call);
	p->sensor_ask_t = 0;
}

/*
 * iio-sensor-proxy came or went. When it comes, KWin hears of it at the same
 * time, and has a reading to learn levels with after a few more questions to
 * it: count the sensor as there right away, before asking.
 */
static int on_sensor_owner(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	const char *name, *before, *owner;
	struct panel *p = userdata;

	(void)err;
	if (sd_bus_message_read(m, "sss", &name, &before, &owner) >= 0 && *owner)
		p->sensor = DL_SENSOR_PRESENT;
	sensor_ask_again(p);
	return 0;
}

static int on_sensor_changed(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)m;
	(void)err;
	sensor_ask_again(userdata);
	return 0;
}

static void sensor_ask(struct panel *p)
{
	sd_bus_message *m = NULL;
	int ret;

	p->sensor_ask_t = INFINITY;
	ret = sd_bus_message_new_method_call(p->system, &m, SENSOR_SERVICE, SENSOR_PATH,
					     "org.freedesktop.DBus.Properties", "Get");
	if (ret >= 0)
		ret = sd_bus_message_set_auto_start(m, 0);
	if (ret >= 0)
		ret = sd_bus_message_append(m, "ss", SENSOR_SERVICE, "HasAmbientLight");
	/*
	 * Without a time limit: the bus answers for a service that quits, and
	 * keeps every question a hanging one hasn't answered. Giving up and
	 * asking again would add up to its limit, and then all calls fail.
	 */
	if (ret >= 0)
		ret = sd_bus_call_async(p->system, &p->sensor_call, m, on_sensor_answer, p, UINT64_MAX);
	if (ret < 0) {
		p->sensor = DL_SENSOR_UNKNOWN;
		p->sensor_ask_t = p->now + SENSOR_ASK_S;
	}
	sd_bus_message_unref(m);
}

static void system_close(struct panel *p)
{
	p->sensor_call = sd_bus_slot_unref(p->sensor_call);
	p->system = sd_bus_close_unref(p->system);
	p->system_lost = true;
	p->sensor = DL_SENSOR_UNKNOWN;
}

/* Connect to the system bus and watch iio-sensor-proxy there. Waits for nothing. */
static void system_open(struct panel *p, double t)
{
	int ret;

	p->system_retry_s = fmin(fmax(2 * p->system_retry_s, SYSTEM_RETRY_S), SYSTEM_RETRY_MAX_S);
	p->system_retry_t = t + p->system_retry_s;
	ret = sd_bus_open_system(&p->system);
	/* a match the bus refuses ends the connection */
	if (ret >= 0)
		ret = sd_bus_add_match_async(p->system, NULL,
					     "type='signal',sender='org.freedesktop.DBus',"
					     "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
					     "arg0='" SENSOR_SERVICE "'",
					     on_sensor_owner, NULL, p);
	if (ret >= 0)
		ret = sd_bus_add_match_async(p->system, NULL,
					     "type='signal',sender='" SENSOR_SERVICE "',"
					     "path='" SENSOR_PATH "',"
					     "interface='org.freedesktop.DBus.Properties',"
					     "member='PropertiesChanged',arg0='" SENSOR_SERVICE "'",
					     on_sensor_changed, NULL, p);
	if (ret < 0)
		system_close(p);
	else
		p->sensor_ask_t = 0;	/* after the matches, so no change falls in between */
}

static void system_process(struct panel *p, double t)
{
	int ret = 0;

	while (p->system && (ret = sd_bus_process(p->system, NULL)) > 0)
		;
	if (ret < 0)
		system_close(p);
	if (!p->system && t >= p->system_retry_t)
		system_open(p, t);
	if (p->system && !p->sensor_call && t >= p->sensor_ask_t)
		sensor_ask(p);
}

enum dl_sensor panel_sensor(struct panel *p, double t, bool set)
{
	double until;

	p->now = t;
	system_process(p, t);
	if (!set || p->sensor != DL_SENSOR_ABSENT || !p->sensor_running)
		return p->sensor;
	/*
	 * iio-sensor-proxy runs, for another sensor. A light sensor added now is
	 * announced to KWin, not here.
	 */
	sensor_ask_again(p);
	system_process(p, t);
	until = monotonic_s() + SENSOR_WAIT_S;
	while (p->sensor == DL_SENSOR_ABSENT && p->sensor_call) {
		double left = until - monotonic_s();

		if (left <= 0) {
			p->sensor = DL_SENSOR_UNKNOWN;	/* until it answers */
			break;
		}
		sd_bus_wait(p->system, (uint64_t)(left * 1e6));
		system_process(p, t);
	}
	return p->sensor;
}

static void logind_find_session(struct panel *p)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	const char *id, *path;

	if (sd_bus_get_property(p->system, LOGIN_SERVICE, "/org/freedesktop/login1/user/self",
				"org.freedesktop.login1.User", "Display", &err, &reply, "(so)") >= 0 &&
	    sd_bus_message_read(reply, "(so)", &id, &path) >= 0 && strcmp(path, "/"))
		snprintf(p->session, sizeof(p->session), "%s", path);
	sd_bus_message_unref(reply);
	sd_bus_error_free(&err);
}

bool panel_kde_running(void)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	sd_bus *bus = NULL;
	int has = 0;

	if (sd_bus_open_user(&bus) >= 0 &&
	    sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			       "org.freedesktop.DBus", "NameHasOwner", &err, &reply, "s", KDE_SERVICE) >= 0)
		sd_bus_message_read(reply, "b", &has);
	sd_bus_message_unref(reply);
	sd_bus_error_free(&err);
	sd_bus_flush_close_unref(bus);
	return has;
}

int panel_open(struct panel *p, const char *name, bool kde)
{
	int ret;

	memset(p, 0, sizeof(*p));
	p->written = -1;
	ret = find_backlight(p, name);
	if (ret)
		return ret;
	p->backend = kde ? PANEL_KDE : PANEL_LOGIND;
	if (kde) {
		/* the lid, and KWin's light sensor */
		system_open(p, 0);
		return kde_open(p);
	}
	/* the lid, and the level */
	if (sd_bus_open_system(&p->system) < 0)
		p->system = NULL;
	if (p->system)
		logind_find_session(p);
	return 0;
}

void panel_close(struct panel *p)
{
	sd_bus_slot_unref(p->kde_slot);
	sd_bus_slot_unref(p->sensor_call);
	sd_bus_flush_close_unref(p->user);
	sd_bus_flush_close_unref(p->system);
	p->user = p->system = NULL;
	p->kde_slot = p->sensor_call = NULL;
}

bool panel_ready(struct panel *p, double t)
{
	if (p->backend != PANEL_KDE)
		return true;
	if (p->kde_display[0])
		return true;
	if (t - p->kde_retry_t < KDE_RETRY_S)
		return false;
	p->kde_retry_t = t;
	return kde_find_display(p);
}

static int bus_fd(sd_bus *bus, struct pollfd *fd, double *wait)
{
	int n = bus ? sd_bus_get_fd(bus) : -1, e;
	uint64_t due;

	if (n < 0)
		return 0;
	e = sd_bus_get_events(bus);
	*fd = (struct pollfd){ .fd = n, .events = e > 0 ? (short)e : POLLIN };
	/* due at once: signals that came in while an answer was waited for, no longer in the socket */
	if (sd_bus_get_timeout(bus, &due) > 0)
		*wait = fmin(*wait, fmax(due / 1e6 - monotonic_s(), 0));
	return 1;
}

int panel_fds(struct panel *p, struct pollfd *fds, double *wait)
{
	int n;

	if (p->backend != PANEL_KDE)
		return 0;
	n = bus_fd(p->user, fds, wait);
	return n + bus_fd(p->system, fds + n, wait);
}

void panel_process(struct panel *p, double t)
{
	p->now = t;
	if (p->backend == PANEL_KDE) {
		while (p->user && sd_bus_process(p->user, NULL) > 0)
			;
	} else {
		long cur = read_long(p->sysfs, "brightness");

		if (p->written >= 0 && cur >= 0 && cur != p->written) {
			p->foreign_person = false;
			snprintf(p->foreign_by, sizeof(p->foreign_by), "a write to the backlight");
			p->foreign = true;
			p->foreign_nits = cur;
			p->foreign_t = -1;
			p->written = cur;
		}
	}
	if (p->foreign && p->foreign_t < 0)
		p->foreign_t = t;
}

double panel_level(struct panel *p)
{
	if (p->backend == PANEL_KDE)
		return p->kde_display[0] ? kde_to_nits(p, p->kde_value) : -1;
	return read_long(p->sysfs, "brightness");
}

double panel_sysfs_level(struct panel *p)
{
	long v = read_long(p->sysfs, "actual_brightness");

	return v >= 0 ? v : read_long(p->sysfs, "brightness");
}

static int kde_set(struct panel *p, double nits)
{
	sd_bus_message *m = NULL;
	char path[256];
	int v = nits_to_kde(p, nits), ret;

	if (v == p->kde_value)
		return 0;
	snprintf(path, sizeof(path), KDE_PATH "/%s", p->kde_display);
	ret = sd_bus_message_new_method_call(p->user, &m, KDE_SERVICE, path, KDE_DISPLAY_IFACE,
					     "SetBrightnessWithContext");
	if (ret >= 0)
		ret = sd_bus_message_append(m, "ius", v, (uint32_t)KDE_SUPPRESS_INDICATOR, KDE_CONTEXT);
	/* fire and forget: transitions do not block waiting for PowerDevil */
	if (ret >= 0)
		ret = sd_bus_message_set_expect_reply(m, 0);
	if (ret >= 0)
		ret = sd_bus_send(p->user, m, NULL);
	sd_bus_message_unref(m);
	if (ret >= 0) {
		p->kde_value = v;
		p->kde_sent[p->kde_sent_next].value = v;
		p->kde_sent[p->kde_sent_next].t = p->now;
		p->kde_sent_next = (p->kde_sent_next + 1) % (int)(sizeof(p->kde_sent) / sizeof(p->kde_sent[0]));
	}
	return ret < 0 ? ret : 0;
}

static int sysfs_write(struct panel *p, long v)
{
	char path[512], buf[32];
	int fd, len, ret = 0;

	snprintf(path, sizeof(path), "%s/brightness", p->sysfs);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	len = snprintf(buf, sizeof(buf), "%ld\n", v);
	if (write(fd, buf, len) != len)
		ret = -errno;
	close(fd);
	return ret;
}

static int logind_set(struct panel *p, double nits)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	long v = lround(fmin(fmax(nits, p->min_nits), p->max_nits));
	int ret = -ENOTCONN;

	if (v == p->written)
		return 0;
	if (p->system && p->session[0]) {
		ret = sd_bus_call_method(p->system, LOGIN_SERVICE, p->session,
					 "org.freedesktop.login1.Session", "SetBrightness", &err, NULL,
					 "ssu", "backlight", p->name, (uint32_t)v);
		sd_bus_error_free(&err);
	}
	if (ret < 0)
		ret = sysfs_write(p, v);
	if (ret >= 0)
		p->written = v;
	return ret < 0 ? ret : 0;
}

int panel_set(struct panel *p, double nits)
{
	if (p->backend == PANEL_KDE)
		return p->kde_display[0] ? kde_set(p, nits) : -EAGAIN;
	return logind_set(p, nits);
}

/* Every connected display powered off, as when the desktop blanks the screens. */
static bool displays_off(void)
{
	int connected = 0, on = 0;
	glob_t g;

	if (glob("/sys/class/drm/card*-*/status", 0, NULL, &g) != 0)
		return false;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char buf[32], dpms[512];
		size_t len = strlen(g.gl_pathv[i]) - strlen("status");

		if (read_text(g.gl_pathv[i], buf, sizeof(buf)) <= 0 || strncmp(buf, "connected", 9))
			continue;
		connected++;
		snprintf(dpms, sizeof(dpms), "%.*sdpms", (int)len, g.gl_pathv[i]);
		if (read_text(dpms, buf, sizeof(buf)) <= 0 || !strncmp(buf, "On", 2))
			on++;
	}
	globfree(&g);
	return connected && !on;
}

bool panel_dark(struct panel *p)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int closed = 0;

	/* while it is being reopened, the system bus is not waited for */
	if (p->system && (!p->system_lost || sd_bus_is_ready(p->system) > 0) &&
	    sd_bus_get_property_trivial(p->system, LOGIN_SERVICE, "/org/freedesktop/login1",
					"org.freedesktop.login1.Manager", "LidClosed", &err, 'b',
					&closed) < 0)
		closed = 0;
	sd_bus_error_free(&err);
	return closed || displays_off();
}
