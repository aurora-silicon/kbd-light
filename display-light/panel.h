/* SPDX-License-Identifier: MIT */
/*
 * The built-in panel's brightness, set the way the desktop expects.
 *
 * - Plasma: through PowerDevil's org.kde.ScreenBrightness on the session bus.
 *   The compositor keeps owning the backlight: its idle dimming and its own
 *   adjustments apply on top of the level set here, and changes made with the
 *   brightness keys or the desktop's slider arrive as BrightnessChanged
 *   signals that can be told apart from this program's own.
 * - Elsewhere: through logind's SetBrightness for the user's session, or the
 *   sysfs file if logind refuses and the file is writable.
 *
 * Levels are in nits: the Apple DCP driver registers the built-in panel's
 * backlight with its brightness in nits, from 1 (the lowest level above off)
 * to max_brightness.
 */
#ifndef DISPLAY_LIGHT_PANEL_H
#define DISPLAY_LIGHT_PANEL_H

#include <poll.h>
#include <stdbool.h>
#include <systemd/sd-bus.h>

#include "plasma.h"

enum panel_backend {
	PANEL_KDE,
	PANEL_LOGIND,
};

struct panel {
	enum panel_backend backend;
	sd_bus *user, *system;
	char sysfs[256];	/* /sys/class/backlight/<name> */
	const char *name;	/* points into sysfs */
	double min_nits, max_nits;

	/* Plasma */
	char kde_display[128];	/* D-Bus name of the internal display, empty until found */
	int kde_max;
	int kde_value;
	bool kde_perceived;	/* the value is lightness, not a share of the nits */
	sd_bus_slot *kde_slot;
	double kde_retry_t;
	/* levels sent recently: a change without a source that matches one is an echo of ours */
	struct { int value; double t; } kde_sent[64];
	int kde_sent_next;
	double now;

	/* Plasma: the light sensor KWin reads, iio-sensor-proxy's on the system bus */
	enum dl_sensor sensor;
	bool sensor_running;	/* iio-sensor-proxy is there, with a light sensor or without */
	sd_bus_slot *sensor_call;	/* the question on its way */
	double sensor_ask_t;	/* when to ask next, INFINITY when there is nothing to ask */
	bool system_lost;	/* the system bus was lost, or not there at first */
	double system_retry_t, system_retry_s;

	/* logind */
	char session[256];	/* object path of the user's graphical session */
	long written;		/* level last written, -1 if none */

	/* a change made by someone else, not yet taken */
	bool foreign;
	bool foreign_person;	/* known to be a person's: the keys, a slider or a program */
	char foreign_by[96];	/* who, for the log: the client and its context */
	double foreign_t;
	double foreign_nits;
};

/*
 * Find the built-in panel's backlight (name, or the first one whose parent is
 * an Apple DCP) and connect to the desktop. Returns 0, or -ENODEV when there
 * is no such panel.
 */
int panel_open(struct panel *p, const char *name, bool kde);

/* Whether PowerDevil's brightness interface is on the session bus. */
bool panel_kde_running(void);
void panel_close(struct panel *p);

/* Whether the backend can set the level now (Plasma: PowerDevil is up and the display found). */
bool panel_ready(struct panel *p, double t);

/*
 * The fds to poll for bus traffic (at most PANEL_FDS); returns how many. Cuts
 * wait (s) short when there is something to do before that.
 */
#define PANEL_FDS 2
int panel_fds(struct panel *p, struct pollfd *fds, double *wait);
void panel_process(struct panel *p, double t);

/* The level the desktop has set, in nits; < 0 if unknown. */
double panel_level(struct panel *p);

/* What the backlight is at right now, read from sysfs (for traces). */
double panel_sysfs_level(struct panel *p);

int panel_set(struct panel *p, double nits);

/*
 * Plasma: whether KWin has a light sensor, by everything the system bus has
 * sent so far. Reopens the system bus when it was lost. With set, a level is
 * about to be set: what may have changed without a signal is asked again
 * first, and the answer waited for.
 */
enum dl_sensor panel_sensor(struct panel *p, double t, bool set);

/* The lid is closed, or every connected display is off. */
bool panel_dark(struct panel *p);

#endif
