/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* KWin's output settings, in the user's config directory. */
#define DL_KWIN_OUTPUTS_NAME "kwinoutputconfig.json"

/*
 * Plasma has an automatic brightness of its own (Display Configuration,
 * "Automatic brightness"), kept per screen in KWin's output settings. KWin
 * reads the light through iio-sensor-proxy, so the setting does something only
 * while that runs and has a light sensor. With both, KWin follows the light
 * itself and the service leaves the panel to it: two of them would fight, and
 * KWin would learn the service's levels as the user's. With the setting on and
 * no sensor for KWin, nobody would follow the light, so the service does.
 */

/*
 * How long KWin must have been without a sensor before the service takes the
 * panel, from when that is first seen: iio-sensor-proxy may still be starting,
 * or restarting for an update.
 */
#define DL_PLASMA_SENSOR_GONE_S 10.0

/* What is known of the light sensor KWin reads. */
enum dl_sensor {
	DL_SENSOR_UNKNOWN,	/* no answer: KWin may have one */
	DL_SENSOR_ABSENT,
	DL_SENSOR_PRESENT,
};

struct dl_plasma {
	bool automatic;		/* the setting is on for the built-in panel */
	enum dl_sensor sensor;
	bool gone;		/* last known to be absent, since gone_t (s) */
	double gone_t;
};

/*
 * The sensor as known at time t. Not knowing leaves the panel to KWin, but
 * doesn't make the sensor come or go: when it is absent again after that, the
 * time counts from when it was first seen absent.
 */
void dl_plasma_set_sensor(struct dl_plasma *k, double t, enum dl_sensor sensor);

/* How much longer KWin has the panel (s): 0 when it hasn't, INFINITY while it may have a sensor. */
double dl_plasma_time_left(const struct dl_plasma *k, double t);

/* Whether KWin has the panel at time t. */
bool dl_plasma_follows_light(const struct dl_plasma *k, double t);

/* Whether KWin's output settings (the file's text) turn it on for a built-in panel. */
bool dl_plasma_auto_brightness_in(const char *json);

/* The same for the file at path; false when it can't be read. */
bool dl_plasma_auto_brightness(const char *path);

/* Path of KWin's output settings; returns 0, or -1 when there is no config directory. */
int dl_plasma_outputs_path(char *buf, size_t len);

/*
 * The share of a built-in panel's range (0 to 1, in nits) as Plasma's
 * brightness value (0 to 1), and back. KWin takes the value as the share
 * itself, or, with Aurora's patch, as CIE 1931 lightness (perceived).
 */
double dl_plasma_from_share(double share, bool perceived);
double dl_plasma_to_share(double value, bool perceived);
