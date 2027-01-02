/* SPDX-License-Identifier: MIT */
/*
 * The keyboard backlight's settings file, /etc/aurora-kbd-light.conf:
 * reading and validating it (the service, the settings page) and changing it
 * (aurora-kbd-light --set-idle, run as root through polkit).
 *
 *	# comments start with # or ;
 *	IdleSeconds=30		# 0 to 3600; 0 or "never": never turns off
 */
#ifndef KBD_CONFIG_H
#define KBD_CONFIG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef KBD_CONF_PATH
#define KBD_CONF_PATH "/etc/aurora-kbd-light.conf"
#endif
/* The service's environment file: a variable set there overrides the settings file. */
#ifndef KBD_ENV_PATH
#define KBD_ENV_PATH "/etc/default/aurora-kbd-light"
#endif

#define KBD_IDLE_KEY "IdleSeconds"
#define KBD_IDLE_ENV "AURORA_KBD_LIGHT_IDLE_SECONDS"
#define KBD_IDLE_DEFAULT 30.0
#define KBD_IDLE_MAX 3600.0
/* Buffer size large enough for any value accepted by kbd_parse_idle(). */
#define KBD_IDLE_BUF 64

/*
 * Parse an idle timeout: a number of seconds from 0 to KBD_IDLE_MAX, or
 * "never" (0). Surrounding blanks are allowed. Returns 0, or -EINVAL for
 * anything else (including NaN and infinities), leaving *idle_s alone.
 */
int kbd_parse_idle(const char *s, double *idle_s);

/*
 * Format an idle timeout in [0, KBD_IDLE_MAX] as a plain decimal string using
 * only [0-9.] (no scientific notation, no trailing fractional zeros or
 * trailing decimal point), guaranteed to fit in KBD_IDLE_BUF and round-trip
 * through kbd_parse_idle(). Returns 0, -EINVAL for an invalid value or NULL
 * buffer, or -ENOSPC if size is too small.
 */
int kbd_format_idle(double idle_s, char *buf, size_t size);

/*
 * Read IdleSeconds from a settings file. Returns 0 with *idle_s set, -ENOENT
 * when the file does not exist, -ENODATA when it does not set IdleSeconds,
 * -EINVAL when the value is not valid, or another -errno if it can't be read.
 * *idle_s is changed only on success. The last IdleSeconds line wins.
 */
int kbd_conf_read_idle(const char *path, double *idle_s);

/*
 * Set IdleSeconds in a settings file, keeping its other lines (comments,
 * other keys). The new file replaces the old one atomically (a temporary file
 * in the same directory renamed over it), mode 0644. Returns 0 or -errno;
 * -EINVAL for a value kbd_parse_idle would reject.
 */
int kbd_conf_write_idle(const char *path, double idle_s);

/*
 * Whether an environment file (KBD_ENV_PATH) sets KBD_IDLE_ENV to a value, so
 * that it overrides the settings file. Returns 1, 0, or -errno.
 */
int kbd_env_overrides_idle(const char *path);

#ifdef __cplusplus
}
#endif

#endif
