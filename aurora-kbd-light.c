// SPDX-License-Identifier: MIT
/*
 * aurora-kbd-light: drive the keyboard backlight from the ambient light
 * sensor, as macOS does.
 *
 * The level follows the room: brightest in the dark, fading out as the room
 * gets brighter, off in daylight. A change made by anyone else (the desktop's
 * slider, idle dimming) is respected: setting it to zero keeps it off until it
 * is turned on again, and any other level holds until the room's light
 * changes a lot. With the lid closed or the displays asleep the backlight
 * is off, and the light sensor in the lid is not read, so the level comes
 * back as it was. It dims after a time without a key press and
 * comes back at the next one. The idle timeout is a setting
 * (/etc/aurora-kbd-light.conf, re-read when it changes) that a desktop's
 * settings page or `aurora-kbd-light --set-idle` changes through polkit.
 *
 * Only sysfs, evdev and inotify are used, so this needs nothing beyond libc.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "kbd-config.h"

#ifndef KBD_LIGHT_BIN
#define KBD_LIGHT_BIN "/usr/bin/aurora-kbd-light"
#endif

#define TICK_MS 250		/* fast poll while settling or waiting for display sleep */
#define POLL_DEFAULT_S 12.0	/* steady-state sensor poll (> 5 s AOP ALS idle timeout) */
#define POLL_MIN_S (TICK_MS / 1000.0)
#define POLL_MAX_S 3600.0
#define IDLE_TICK_MS 2000	/* poll while backlight is steady and off */
#define FADE_TICK_MS 40		/* LED steps while fading */
#define FADE_MS 600		/* duration of a full-range fade */
#define SMOOTH_S 2.0		/* time constant of the lux average */
#define DEADBAND 3		/* ignore smaller level changes */
#define HOLD_RATIO 4.0		/* light change that ends a manual hold */
#define DISPLAYS_OFF_S 1.0	/* displays dark this long: backlight off */
#define SETTLE_RISE 1.25	/* a rise this large: the lid is still opening */
#define SETTLE_STEADY_MS (4 * TICK_MS)	/* no such rise this long: reading the room */
#define RESCAN_S 30		/* look for new input devices this often */
#define MAX_KEYBOARDS 16
#define LONG_BITS (8 * sizeof(long))

struct config {
	double full_lux;	/* at or below: the brightest automatic level */
	double on_lux;		/* below: the backlight comes on */
	double off_lux;		/* above: it goes off again */
	int min_pct;		/* level just after it comes on */
	int max_pct;		/* level in the dark */
	double idle_s;		/* no input activity this long: dim (0: never) */
	int idle_pct;		/* level while dimmed */
	double poll_s;		/* steady-state ambient light poll interval */
	bool verbose;
};

static volatile sig_atomic_t stop;
/* The settings file changed, or SIGHUP: read it again. */
static volatile sig_atomic_t reload;
/* inotify on the settings file's directory (it is replaced by a rename), or -1 */
static int conf_fd = -1;
static const char *conf_name;

/*
 * Event devices that count as activity: anything with letter keys (the
 * built-in keyboard and external ones) and pointing devices (the trackpad,
 * mice), so using the trackpad also wakes a dimmed backlight.
 */
static int kbd_fd[MAX_KEYBOARDS];
static int kbd_count;

static void on_signal(int sig)
{
	if (sig == SIGHUP)
		reload = 1;
	else
		stop = 1;
}

/* Watch the settings file's directory; the file itself may not exist yet. */
static void watch_conf(void)
{
	static char dir[4096];
	char *slash;

	snprintf(dir, sizeof(dir), "%s", KBD_CONF_PATH);
	slash = strrchr(dir, '/');
	if (!slash)
		return;
	*slash = '\0';
	conf_name = slash + 1;
	conf_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (conf_fd < 0)
		return;
	if (inotify_add_watch(conf_fd, *dir ? dir : "/",
			      IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE) < 0) {
		fprintf(stderr, "cannot watch %s: %s; reload with SIGHUP\n", KBD_CONF_PATH,
			strerror(errno));
		close(conf_fd);
		conf_fd = -1;
	}
}

/* Drain the inotify queue; true if the settings file was among the changes. */
static bool conf_changed(void)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool changed = false;
	ssize_t len;

	while ((len = read(conf_fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + len;) {
			const struct inotify_event *ev = (const struct inotify_event *)p;

			if ((ev->mask & IN_Q_OVERFLOW) ||
			    (ev->len && !strcmp(ev->name, conf_name)))
				changed = true;
			p += sizeof(*ev) + ev->len;
		}
	}
	return changed;
}

/*
 * The idle timeout: AURORA_KBD_LIGHT_IDLE_SECONDS if set (as before there was
 * a settings file), else IdleSeconds from the settings file, else 30 s.
 */
static double read_idle(const char **from)
{
	const char *env = getenv(KBD_IDLE_ENV);
	double d = KBD_IDLE_DEFAULT;
	int ret;

	if (env && *env) {
		char *end;

		d = strtod(env, &end);
		if (!*end && isfinite(d) && d >= 0) {
			*from = KBD_IDLE_ENV;
			return d;
		}
		fprintf(stderr, "ignoring invalid %s=%s\n", KBD_IDLE_ENV, env);
		d = KBD_IDLE_DEFAULT;
	}
	ret = kbd_conf_read_idle(KBD_CONF_PATH, &d);
	if (!ret) {
		*from = KBD_CONF_PATH;
		return d;
	}
	if (ret != -ENOENT && ret != -ENODATA)
		fprintf(stderr, "ignoring %s: %s\n", KBD_CONF_PATH,
			ret == -EINVAL ? "invalid " KBD_IDLE_KEY : strerror(-ret));
	*from = "default";
	return KBD_IDLE_DEFAULT;
}

static double env_double(const char *name, double def)
{
	const char *v = getenv(name);
	char *end;
	double d;

	if (!v || !*v)
		return def;
	d = strtod(v, &end);
	return (*end || !isfinite(d) || d < 0) ? def : d;
}

static int env_percent(const char *name, int def)
{
	double d = env_double(name, def);

	if (d > 100.0)
		d = 100.0;
	return (int)d;
}

static int read_file(const char *path, char *buf, size_t len)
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
	return 0;
}

static int read_int(const char *path, long *out)
{
	char buf[64], *end;
	int ret = read_file(path, buf, sizeof(buf));

	if (ret)
		return ret;
	*out = strtol(buf, &end, 10);
	return end == buf ? -EINVAL : 0;
}

static int write_int(const char *path, long value)
{
	char buf[32];
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int len, ret = 0;

	if (fd < 0)
		return -errno;
	len = snprintf(buf, sizeof(buf), "%ld\n", value);
	if (write(fd, buf, len) != len)
		ret = -errno;
	close(fd);
	return ret;
}

/* The first LED class device named like a keyboard backlight. */
static char *find_led(void)
{
	glob_t g;
	char *path = NULL;

	if (glob("/sys/class/leds/*kbd_backlight", 0, NULL, &g) == 0 && g.gl_pathc)
		path = strdup(g.gl_pathv[0]);
	globfree(&g);
	return path;
}

/* The first IIO device with a processed illuminance channel. */
static char *find_als(void)
{
	glob_t g;
	char *path = NULL;

	if (glob("/sys/bus/iio/devices/iio:device*/in_illuminance_input", 0, NULL, &g) == 0 &&
	    g.gl_pathc)
		path = strdup(g.gl_pathv[0]);
	globfree(&g);
	return path;
}

static int read_lux(const char *path, double *lux)
{
	char buf[64], *end;
	int ret = read_file(path, buf, sizeof(buf));

	if (ret)
		return ret;
	*lux = strtod(buf, &end);
	return (end == buf || !isfinite(*lux) || *lux < 0) ? -EINVAL : 0;
}

/*
 * A touch screen, by its properties in sysfs (hexadecimal words, lowest last).
 * Just opening one can keep it powered, or power it up, so it is never opened.
 */
static bool is_touch_screen(const char *event)
{
	char path[300], buf[64], *word;

	snprintf(path, sizeof(path), "/sys/class/input/%s/device/properties", event);
	if (read_file(path, buf, sizeof(buf)))
		return false;
	buf[strcspn(buf, "\n")] = '\0';
	word = strrchr(buf, ' ');
	return strtoul(word ? word + 1 : buf, NULL, 16) & (1UL << INPUT_PROP_DIRECT);
}

/* An event device reporting the lid switch, or -1. */
static int open_lid(void)
{
	unsigned long bits[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))];
	struct dirent *de;
	DIR *dir = opendir("/dev/input");
	int fd = -1;

	if (!dir)
		return -1;
	while ((de = readdir(dir)) && fd < 0) {
		char path[300];
		int cand;

		if (strncmp(de->d_name, "event", 5) || is_touch_screen(de->d_name))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		cand = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (cand < 0)
			continue;
		memset(bits, 0, sizeof(bits));
		if (ioctl(cand, EVIOCGBIT(EV_SW, sizeof(bits)), bits) >= 0 &&
		    (bits[SW_LID / (8 * sizeof(long))] >> (SW_LID % (8 * sizeof(long)))) & 1)
			fd = cand;
		else
			close(cand);
	}
	closedir(dir);
	return fd;
}

static bool lid_closed(int fd)
{
	unsigned long bits[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };

	if (fd < 0 || ioctl(fd, EVIOCGSW(sizeof(bits)), bits) < 0)
		return false;
	return (bits[SW_LID / (8 * sizeof(long))] >> (SW_LID % (8 * sizeof(long)))) & 1;
}

static bool test_bit(const unsigned long *bits, int bit)
{
	return (bits[bit / LONG_BITS] >> (bit % LONG_BITS)) & 1;
}

static void close_keyboards(void)
{
	for (int i = 0; i < kbd_count; i++)
		if (kbd_fd[i] >= 0)
			close(kbd_fd[i]);
	kbd_count = 0;
}

/* Open keyboard and pointing-device event devices, respecting the filter. Not touch screens. */
static void open_keyboards(bool builtin_only)
{
	unsigned long bits[(KEY_MAX + LONG_BITS) / LONG_BITS];
	struct dirent *de;
	DIR *dir;

	close_keyboards();
	dir = opendir("/dev/input");
	if (!dir)
		return;
	while ((de = readdir(dir)) && kbd_count < MAX_KEYBOARDS) {
		char path[300];
		struct input_id id;
		int fd;

		if (strncmp(de->d_name, "event", 5) || is_touch_screen(de->d_name))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(bits, 0, sizeof(bits));
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0 &&
		    (builtin_only ?
		     (test_bit(bits, KEY_A) && ioctl(fd, EVIOCGID, &id) >= 0 &&
		      (id.bustype == BUS_SPI || id.bustype == BUS_HOST)) :
		     (test_bit(bits, KEY_A) || test_bit(bits, BTN_TOUCH) ||
		      test_bit(bits, BTN_TOOL_FINGER) || test_bit(bits, BTN_LEFT))))
			kbd_fd[kbd_count++] = fd;
		else
			close(fd);
	}
	closedir(dir);
}

/*
 * True when every connected display is powered off, as when the desktop
 * blanks the screens. Atomic drivers keep the connector's dpms attribute in
 * step with its CRTC.
 */
static bool displays_off(void)
{
	int connected = 0, on = 0;
	glob_t g;

	if (glob("/sys/class/drm/card*-*/status", 0, NULL, &g) != 0)
		return false;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char buf[32], dpms[512];
		size_t len = strlen(g.gl_pathv[i]) - strlen("status");

		if (read_file(g.gl_pathv[i], buf, sizeof(buf)) || strncmp(buf, "connected", 9))
			continue;
		connected++;
		snprintf(dpms, sizeof(dpms), "%.*sdpms", (int)len, g.gl_pathv[i]);
		if (read_file(dpms, buf, sizeof(buf)) || !strncmp(buf, "On", 2))
			on++;
	}
	globfree(&g);
	return connected && !on;
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

/* How far CLOCK_BOOTTIME is ahead of CLOCK_MONOTONIC: grows across a suspend. */
static double suspended_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9 - now_s();
}

/*
 * Wait ms, noting the time of the last key press or pointer use (trackpad
 * touch or movement, mouse movement or click) in *last_key. Only the timing
 * of input events is used, never their content. Always returns on a lid switch
 * event; with wake set, also returns at the first activity event.
 */
static void wait_ms(int ms, int *lid_fd, double *last_key, bool builtin_only,
		    bool wake)
{
	double end = now_s() + ms / 1000.0;
	struct pollfd p[MAX_KEYBOARDS + 2];

	if (!kbd_count && *lid_fd < 0 && conf_fd < 0) {
		sleep_ms(ms);
		return;
	}
	while (!stop && !reload) {
		int left = (int)ceil((end - now_s()) * 1000);
		int nfds = 0, lid_idx = -1, conf_idx = -1;
		bool key = false, lid_ev = false;

		if (left <= 0)
			return;
		for (int i = 0; i < kbd_count; i++)
			p[nfds++] = (struct pollfd){ .fd = kbd_fd[i], .events = POLLIN };
		if (*lid_fd >= 0) {
			lid_idx = nfds++;
			p[lid_idx] = (struct pollfd){ .fd = *lid_fd, .events = POLLIN };
		}
		if (conf_fd >= 0) {
			conf_idx = nfds++;
			p[conf_idx] = (struct pollfd){ .fd = conf_fd, .events = POLLIN };
		}
		if (!nfds) {
			sleep_ms(left);
			return;
		}
		if (poll(p, nfds, left) <= 0)
			return;	/* also on a signal: SIGHUP's reload */
		if (conf_idx >= 0 && (p[conf_idx].revents & POLLIN) && conf_changed())
			reload = 1;
		if (lid_idx >= 0) {
			if (p[lid_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				close(*lid_fd);
				*lid_fd = -1;
			} else if (p[lid_idx].revents & POLLIN) {
				struct input_event ev[16];
				ssize_t len;

				while ((len = read(*lid_fd, ev, sizeof(ev))) > 0)
					for (size_t j = 0; j < (size_t)len / sizeof(ev[0]); j++)
						if (ev[j].type == EV_SW && ev[j].code == SW_LID)
							lid_ev = true;
			}
		}
		for (int i = kbd_count - 1; i >= 0; i--) {
			struct input_event ev[64];
			ssize_t len;

			if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				close(kbd_fd[i]);	/* unplugged */
				kbd_fd[i] = kbd_fd[--kbd_count];
				continue;
			}
			if (!(p[i].revents & POLLIN))
				continue;
			while ((len = read(kbd_fd[i], ev, sizeof(ev))) > 0)
				for (size_t j = 0; j < (size_t)len / sizeof(ev[0]); j++)
					if ((ev[j].type == EV_KEY && ev[j].value) ||
					    (!builtin_only &&
					     (ev[j].type == EV_REL || ev[j].type == EV_ABS)))
						key = true;
		}
		if (key) {
			*last_key = now_s();
			if (wake)
				return;
		}
		if (lid_ev)
			return;
	}
}

/* Automatic level for a smoothed log10(lux), with on/off hysteresis. */
static long auto_level(const struct config *c, double log_lux, bool lit, long max)
{
	double lo = log10(c->full_lux), hi = log10(c->on_lux), frac, pct;

	if (log_lux >= log10(lit ? c->off_lux : c->on_lux))
		return 0;
	frac = (hi - log_lux) / (hi - lo);
	if (frac < 0)
		frac = 0;
	if (frac > 1)
		frac = 1;
	pct = c->min_pct + (c->max_pct - c->min_pct) * frac;
	return lround(max * pct / 100.0);
}

struct settle {
	bool active;		/* readings watched, not used yet */
	double max_log_lux;	/* highest log10(lux) seen since waking */
	double since;		/* monotonic time of the last rise */
	double started;		/* monotonic time the lid opened or display woke */
};

static void settle_reset(struct settle *s, double t)
{
	s->active = true;
	s->max_log_lux = NAN;
	s->since = t;
	s->started = t;
}

/*
 * Watch the sensor until it stops rising. Only upward steps reset the
 * window, so settling ends even if room light flickers.
 */
static bool settle_update(struct settle *s, double log_lux, double t)
{
	if (!s->active)
		return true;
	if (isnan(s->max_log_lux) || log_lux > s->max_log_lux + log10(SETTLE_RISE)) {
		s->max_log_lux = log_lux;
		s->since = t;
		return false;
	}
	if (t - s->since < SETTLE_STEADY_MS / 1000.0)
		return false;
	s->active = false;
	return true;
}

/* Target produced by cached state when leaving an ALS-paused zero level. */
static long cached_wake_target(const struct config *c, bool hold, long hold_level,
			       double log_lux, bool lit, bool idle,
			       long idle_level, long max)
{
	long target = 0;

	if (hold)
		target = hold_level;
	else if (!isnan(log_lux))
		target = auto_level(c, log_lux, lit, max);
	if (idle && target > idle_level)
		target = idle_level;
	return target;
}

static void usage(FILE *f)
{
	fprintf(f,
		"usage: aurora-kbd-light [-v]          run the service\n"
		"       aurora-kbd-light --set-idle <seconds|never>\n"
		"                                      turn the backlight off after this long without\n"
		"                                      input (0 to %g s; 0 or never: never); asks\n"
		"                                      polkit when not run as root\n"
		"       aurora-kbd-light --get-idle    print the setting\n",
		KBD_IDLE_MAX);
}

static void warn_env_override(void)
{
	if (kbd_env_overrides_idle(KBD_ENV_PATH) > 0)
		fprintf(stderr, "note: %s sets %s, which overrides this setting\n",
			KBD_ENV_PATH, KBD_IDLE_ENV);
}

/* aurora-kbd-light --set-idle: as root, write the setting; otherwise ask polkit to. */
static int set_idle(const char *arg)
{
	char val[KBD_IDLE_BUF];
	double d;
	int ret;

	/* Checked before asking for anything, and again as root. */
	if (kbd_parse_idle(arg, &d) || kbd_format_idle(d, val, sizeof(val))) {
		fprintf(stderr, "invalid idle timeout '%s': seconds from 0 to %g, or never\n",
			arg, KBD_IDLE_MAX);
		return 2;
	}
	if (geteuid() != 0) {
		/* polkit's org.aurorasilicon.kbd-light.set-idle matches this program and argument. */
		execlp("pkexec", "pkexec", KBD_LIGHT_BIN, "--set-idle", val, (char *)NULL);
		fprintf(stderr, "cannot run pkexec: %s\n", strerror(errno));
		return 1;
	}
	ret = kbd_conf_write_idle(KBD_CONF_PATH, d);
	if (ret) {
		fprintf(stderr, "cannot write %s: %s\n", KBD_CONF_PATH, strerror(-ret));
		return 1;
	}
	warn_env_override();
	return 0;
}

/* aurora-kbd-light --get-idle: the setting, in seconds, or "never". */
static int get_idle(void)
{
	char val[KBD_IDLE_BUF];
	double d = KBD_IDLE_DEFAULT;
	int ret = kbd_conf_read_idle(KBD_CONF_PATH, &d);

	if (ret && ret != -ENOENT && ret != -ENODATA)
		fprintf(stderr, "ignoring %s: %s\n", KBD_CONF_PATH,
			ret == -EINVAL ? "invalid " KBD_IDLE_KEY : strerror(-ret));
	if (d > 0 && !kbd_format_idle(d, val, sizeof(val)) && strcmp(val, "0"))
		printf("%s\n", val);
	else
		printf("never\n");
	warn_env_override();
	return 0;
}

int main(int argc, char **argv)
{
	struct config c = {
		.full_lux = env_double("AURORA_KBD_LIGHT_FULL_LUX", 2),
		.on_lux = env_double("AURORA_KBD_LIGHT_ON_LUX", 60),
		.off_lux = env_double("AURORA_KBD_LIGHT_OFF_LUX", 120),
		.min_pct = env_percent("AURORA_KBD_LIGHT_MIN_PERCENT", 10),
		.max_pct = env_percent("AURORA_KBD_LIGHT_MAX_PERCENT", 50),
		.idle_pct = env_percent("AURORA_KBD_LIGHT_IDLE_PERCENT", 0),
		.poll_s = env_double("AURORA_KBD_LIGHT_POLL_SECONDS", POLL_DEFAULT_S),
	};
	char *led_dir, *als_path, bright_path[512], max_path[512];
	const char *builtin_only_env = getenv("AURORA_KBD_LIGHT_BUILTIN_ONLY");
	double log_lux = NAN, last_t, last_als_t = -1, hold_log_lux = 0;
	long max, cur, written = -1, auto_last = -1, hold_level = 0, target, idle_level;
	bool hold = false, off_latch = false, write_failed = false, was_dark = false;
	bool builtin_only = builtin_only_env && !strcmp(builtin_only_env, "1");
	/* relight: lit when it went dark */
	bool relight = false, als_paused = false;
	/* dimmed: capped at the idle level now; dim_shown: that level is what was last shown */
	bool dimmed = false, dim_shown = false;
	struct settle settle = { 0 };
	const char *idle_from;
	double lid_retry_t, dark_since = -1, last_key, kbd_scan_t, suspended;
	int lid_fd;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
			c.verbose = true;
		} else if (!strcmp(argv[i], "--set-idle") && i + 1 < argc && argc == 3) {
			return set_idle(argv[i + 1]);
		} else if (!strcmp(argv[i], "--get-idle") && argc == 2) {
			return get_idle();
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(stdout);
			return 0;
		} else {
			usage(stderr);
			return 2;
		}
	}
	{
		struct sigaction sa = { .sa_handler = on_signal };

		/* No SA_RESTART: a SIGHUP ends the wait at once. */
		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
	}
	c.idle_s = read_idle(&idle_from);
	if (c.max_pct > 100)
		c.max_pct = 100;
	if (c.min_pct > c.max_pct)
		c.min_pct = c.max_pct;
	if (c.idle_pct > 100)
		c.idle_pct = 100;
	if (c.poll_s < POLL_MIN_S)
		c.poll_s = POLL_MIN_S;
	if (c.poll_s > POLL_MAX_S)
		c.poll_s = POLL_MAX_S;
	if (!(c.full_lux > 0 && c.full_lux < c.on_lux && c.on_lux <= c.off_lux)) {
		fprintf(stderr, "invalid lux thresholds\n");
		return 2;
	}

	led_dir = find_led();
	als_path = find_als();
	if (!led_dir || !als_path) {
		fprintf(stderr, "no %s; nothing to do\n",
			led_dir ? "ambient light sensor" : "keyboard backlight");
		return 0;
	}
	snprintf(bright_path, sizeof(bright_path), "%s/brightness", led_dir);
	snprintf(max_path, sizeof(max_path), "%s/max_brightness", led_dir);
	if (read_int(max_path, &max) || max <= 0) {
		fprintf(stderr, "cannot read %s\n", max_path);
		return 1;
	}
	lid_fd = open_lid();
	idle_level = lround(max * c.idle_pct / 100.0);
	if (c.idle_s > 0)
		open_keyboards(builtin_only);
	fprintf(stderr, "keyboard backlight %s (max %ld), light sensor %s, lid switch %s\n",
		led_dir, max, als_path, lid_fd >= 0 ? "found" : "not found");
	if (c.idle_s > 0)
		fprintf(stderr, "dims to %d%% after %g s without activity on %s (%s; %d devices)\n",
			c.idle_pct, c.idle_s,
			builtin_only ? "the built-in keyboard" : "a keyboard or pointing device",
			idle_from, kbd_count);
	else
		fprintf(stderr, "never dims for idle input (%s)\n", idle_from);
	/* The environment variable, when set, wins: then there is nothing to re-read. */
	if (strcmp(idle_from, KBD_IDLE_ENV))
		watch_conf();
	last_t = lid_retry_t = kbd_scan_t = last_key = now_s();
	suspended = suspended_s();

	while (!stop) {
		double lux, t = now_s(), dt = t - last_t, s = suspended_s();
		bool fading, lid, dark, dark_wake, automatic, idle, off_idle, pause_als, defer_als;
		bool als_due, resumed = s - suspended > 2;

		last_t = t;
		suspended = s;
		if (reload) {
			double idle_s;

			reload = 0;
			idle_s = read_idle(&idle_from);
			if (idle_s != c.idle_s) {
				if (idle_s > 0)
					fprintf(stderr, "idle timeout now %g s (%s)\n", idle_s,
						idle_from);
				else
					fprintf(stderr, "idle timeout now never (%s)\n", idle_from);
				c.idle_s = idle_s;
				/* A new timeout counts from now, as after a key press. */
				last_key = t;
				if (idle_s > 0 && !kbd_count) {
					kbd_scan_t = t;
					open_keyboards(builtin_only);
				} else if (idle_s == 0) {
					close_keyboards();	/* input is not watched when not needed */
				}
			}
		}
		/* The lid switch can register after this starts. */
		if (lid_fd < 0 && t - lid_retry_t > 30) {
			lid_retry_t = t;
			lid_fd = open_lid();
		}
		if (c.idle_s > 0 && t - kbd_scan_t > RESCAN_S) {
			/* Keyboards come and go. */
			kbd_scan_t = t;
			open_keyboards(builtin_only);
		}
		/* Waking from suspend counts as a key press and may have missed the lid close. */
		if (resumed) {
			last_key = t;
			settle_reset(&settle, t);
		}
		if (read_int(bright_path, &cur)) {
			wait_ms(TICK_MS, &lid_fd, &last_key, builtin_only, false);
			continue;
		}

		/* Someone else set the level: respect it. */
		if (written >= 0 && cur != written) {
			if (cur == 0) {
				off_latch = true;
				hold = relight = false;
			} else {
				/* A slider adjustment also counts as activity. */
				last_key = t;
				off_latch = false;
				if (cur == auto_last || (dim_shown && cur == idle_level)) {
					hold = false;	/* restored after desktop idle dimming */
				} else {
					hold = true;
					hold_level = cur;
					/* No fresh, settled reading yet: anchor to the next one. */
					hold_log_lux = (settle.active || als_paused) ? NAN : log_lux;
				}
			}
			if (c.verbose)
				fprintf(stderr, "external change to %ld: %s\n", cur,
					off_latch ? "off until turned on" :
					hold ? "holding" : "resuming");
			written = cur;
		}

		if (written < 0)
			written = cur;	/* first pass: start from what is set */

		if (!displays_off())
			dark_since = -1;
		else if (dark_since < 0)
			dark_since = t;
		lid = lid_closed(lid_fd);
		dark = lid || (dark_since >= 0 && t - dark_since >= DISPLAYS_OFF_S);
		dark_wake = was_dark && !dark;
		if (dark && !was_dark)
			relight = relight || written > 0;
		if (dark) {
			settle_reset(&settle, t);
		} else if (dark_wake) {
			/* Opening the lid or waking a display counts as a key press. */
			last_key = t;
			settle.started = t;
		}
		was_dark = dark;
		idle = c.idle_s > 0 && kbd_count > 0 && t - last_key >= c.idle_s;
		off_idle = idle && idle_level == 0;

		/*
		 * While the backlight is steady and off because of lid/display sleep,
		 * manual off-latch, or zero-level idle timeout, skip sysfs ALS reads
		 * and back off polling to IDLE_TICK_MS to reduce daemon wakeups and
		 * sysfs work. When leaving an input-idle pause with a cached state
		 * that produces a nonzero first step, write that step first and
		 * refresh ALS on the next tick so a slow sensor read does not delay
		 * lighting. On lid or display wake (when the backlight was logically
		 * off) or when the cached target is zero (for instance, paused in
		 * daylight), read ALS immediately before deciding whether to write.
		 */
		pause_als = written == 0 && (dark || off_latch || off_idle);
		defer_als = !pause_als && als_paused && !dark_wake && written == 0 &&
			    cached_wake_target(&c, hold, hold_level, log_lux,
					       dimmed || relight, idle, idle_level, max) > 0;
		als_due = last_als_t < 0 || isnan(log_lux) || settle.active ||
			  dark_wake || als_paused || (hold && isnan(hold_log_lux)) ||
			  (t - last_als_t >= c.poll_s - 0.05);

		/*
		 * The sensor sits in the lid: closed, it reads about 0 lux, and it
		 * takes a few seconds to climb back to the room's light after the lid
		 * opens. Watch it until it stops rising and keep the last reading
		 * meanwhile, so neither ends a held level or shows a dark-room level
		 * for a moment. Every read counts for dt_als, so the first average
		 * step after settling is one tick, while a reading after an idle or
		 * off pause (no settling) catches up at once.
		 */
		if (!dark && !pause_als && !defer_als && als_due && read_lux(als_path, &lux) == 0) {
			double dt_als = last_als_t >= 0 ? t - last_als_t : dt;
			/* Below full_lux the automatic level is flat; clamp 0/1 lux rounding. */
			double l = log10(fmax(lux, c.full_lux));
			bool was_settling = settle.active;

			last_als_t = t;
			if (settle_update(&settle, l, t)) {
				if (was_settling && c.verbose)
					fprintf(stderr,
						"light sensor steady at %.1f lux, %.1f s after waking\n",
						lux, t - settle.started);
				if (hold && isnan(hold_log_lux))
					log_lux = hold_log_lux = l;
				else
					log_lux = isnan(log_lux) ? l :
						  log_lux + (l - log_lux) * (dt_als / (SMOOTH_S + dt_als));
			}
		}
		als_paused = pause_als;
		if (hold && !settle.active && !isnan(log_lux) && !isnan(hold_log_lux) &&
		    fabs(log_lux - hold_log_lux) > log10(HOLD_RATIO))
			hold = false;

		/* A closed lid or sleeping displays win; a held level comes back after. */
		automatic = false;
		if (dark || off_latch) {
			target = 0;
		} else if (hold) {
			target = hold_level;
			relight = false;
		} else if (!isnan(log_lux)) {
			/* Dimmed for idle or dark for a while, it was lit: keep the off threshold. */
			target = auto_level(&c, log_lux, written > 0 || dimmed || relight, max);
			automatic = true;
			/* Preserve wake hysteresis across a failed or idle-suppressed write. */
			if (target == 0 || written > 0)
				relight = false;
		} else if (off_idle) {
			target = 0;
		} else {
			wait_ms(TICK_MS, &lid_fd, &last_key, builtin_only, false);
			continue;
		}
		/* No key press for a while: no brighter than the idle level. */
		dimmed = idle && target > idle_level;
		if (dimmed) {
			target = idle_level;
			automatic = false;
		}
		if (labs(target - written) < DEADBAND && target != 0 && written != 0)
			target = written;
		fading = target != written;
		if (fading) {
			long step = max * FADE_TICK_MS / FADE_MS;
			long next;

			if (step < 1)
				step = 1;
			next = target > written ? written + step : written - step;
			if ((target > written && next > target) || (target < written && next < target))
				next = target;
			if (write_int(bright_path, next) == 0) {
				written = next;
				/* A step of the fade to off is not the wake write. */
				if (written > 0 && target > 0)
					relight = false;
				if (written == target && automatic)
					auto_last = target;
				write_failed = false;
			} else {
				if (!write_failed)
					fprintf(stderr, "cannot write %s: %s\n", bright_path,
						strerror(errno));
				write_failed = true;
				fading = false;	/* retry at the normal pace */
			}
			if (c.verbose && written == target) {
				if (automatic)
					fprintf(stderr, "lux %.2f -> level %ld\n", pow(10, log_lux), target);
				else
					fprintf(stderr, "%s -> level %ld\n", dark ?
						"lid closed or displays asleep" :
						dimmed ? "no key press" : "held level", target);
			}
		} else if (automatic) {
			auto_last = written;
		}
		if (written == target) {
			if (dimmed)
				dim_shown = true;
			else if (automatic || hold)
				dim_shown = false;
		}
		/* While dimmed or paused off (except closed lid / off_latch), wake on a key press. */
		{
			int wait;

			if (fading) {
				wait = FADE_TICK_MS;
			} else if (pause_als) {
				wait = IDLE_TICK_MS;
			} else if (settle.active || (dark_since >= 0 && !dark) || isnan(log_lux)) {
				wait = TICK_MS;
			} else {
				double poll_left_s = last_als_t >= 0 ? c.poll_s - (t - last_als_t) : 0;

				wait = (int)ceil(poll_left_s * 1000.0);
				if (wait < TICK_MS)
					wait = TICK_MS;
				if (c.idle_s > 0 && kbd_count > 0 && !idle) {
					int idle_left = (int)ceil((c.idle_s - (t - last_key)) * 1000.0);

					if (idle_left < 1)
						idle_left = 1;
					if (idle_left < wait)
						wait = idle_left;
				}
			}
			wait_ms(wait, &lid_fd, &last_key, builtin_only,
				dimmed || (pause_als && !off_latch && !lid));
		}
	}

	if (lid_fd >= 0)
		close(lid_fd);
	if (conf_fd >= 0)
		close(conf_fd);
	close_keyboards();
	return 0;
}
