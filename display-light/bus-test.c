// SPDX-License-Identifier: MIT
/*
 * Who sets the brightness under Plasma, on private buses: first what is made
 * of iio-sensor-proxy's answers, then the program itself on a stand-in for a
 * Mac, with a stand-in for PowerDevil that counts the levels set. KWin learns
 * each of those as the user's choice once it has a light sensor, so none may
 * come after iio-sensor-proxy does.
 *
 * Run by `make check-bus`, which needs dbus-daemon and user namespaces. Each
 * test has a /sys of its own with everything in it: no real bus, sensor,
 * backlight or setting is touched, and nothing is left behind.
 */
#define _GNU_SOURCE	/* unshare */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "panel.h"

#define DIR_T "/sys/test"
#define USER_BUS "unix:path=" DIR_T "/user"
#define SYSTEM_BUS "unix:path=" DIR_T "/system"
#define SYSFS_LIGHT "/sys/bus/iio/devices/iio:device0"
#define SYSFS_PANEL "/sys/class/backlight/apple-panel-bl"
#define MAX_NITS 500
#define KDE_MAX 10000

#define SENSOR_NAME "net.hadess.SensorProxy"
#define SENSOR_PATH "/net/hadess/SensorProxy"
#define KDE_NAME "org.kde.ScreenBrightness"
#define KDE_PATH "/org/kde/ScreenBrightness"

static const char *test_name = "", *program;
static double test_t0;
static int failures;

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void __attribute__((format(printf, 1, 2))) note(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%-28s %6.2f s  %s\n", test_name, now_s() - test_t0, buf);
	fflush(stdout);
}

#define CHECK(cond, ...) do {                                             \
	if (!(cond)) {                                                    \
		note("FAILED, line %d: " #cond, __LINE__);                \
		note("  " __VA_ARGS__);                                   \
		failures++;                                               \
	}                                                                 \
} while (0)

static void __attribute__((noreturn)) die(const char *what)
{
	note("cannot run: %s: %s", what, strerror(errno));
	exit(2);
}

static void write_file(const char *path, const char *text, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (fd < 0 || write(fd, text, len) != (ssize_t)len)
		die(path);
	close(fd);
}

static void write_text(const char *path, const char *text)
{
	write_file(path, text, strlen(text));
}

static void make_dirs(const char *dir)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/", dir);
	for (char *p = path + 1; (p = strchr(p, '/')); p++) {
		*p = '\0';
		if (mkdir(path, 0755) < 0 && errno != EEXIST)
			die(path);
		*p = '/';
	}
}

/* --- the stand-ins ------------------------------------------------------ */

/* A program that ends with this one; its output goes to log. */
static pid_t start(char *const argv[], const char *log)
{
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (!pid) {
		int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);

		prctl(PR_SET_PDEATHSIG, SIGKILL);
		dup2(fd, 1);
		dup2(fd, 2);
		execvp(argv[0], argv);
		perror(argv[0]);
		_exit(127);
	}
	return pid;
}

static void stop(pid_t *pid)
{
	if (*pid > 0) {
		kill(*pid, SIGKILL);
		waitpid(*pid, NULL, 0);
	}
	*pid = 0;
}

static sd_bus *connect_bus(const char *address)
{
	sd_bus *bus = NULL;

	if (sd_bus_new(&bus) < 0 || sd_bus_set_address(bus, address) < 0 ||
	    sd_bus_set_bus_client(bus, 1) < 0 || sd_bus_start(bus) < 0)
		die("connecting to a private bus");
	return bus;
}

static pid_t start_bus(const char *address)
{
	const char *path = strchr(address, '=') + 1;
	char config[128], text[1024], option[160];
	sd_id128_t id;
	sd_bus *bus;
	pid_t pid;

	snprintf(config, sizeof(config), "%s.conf", path);
	snprintf(text, sizeof(text),
		 "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\" "
		 "\"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">"
		 "<busconfig><listen>%s</listen><auth>EXTERNAL</auth><policy context=\"default\">"
		 "<allow send_destination=\"*\" eavesdrop=\"true\"/><allow eavesdrop=\"true\"/>"
		 "<allow own=\"*\"/><allow user=\"*\"/>"
		 "</policy></busconfig>", address);
	write_text(config, text);
	snprintf(option, sizeof(option), "--config-file=%s", config);
	unlink(path);
	pid = start((char *[]){ "dbus-daemon", option, "--nofork", "--nopidfile", NULL }, DIR_T "/bus.log");
	for (int i = 0; i < 1000 && access(path, F_OK); i++)
		usleep(10000);
	/* wait until it answers */
	bus = connect_bus(address);
	if (sd_bus_get_bus_id(bus, &id) < 0)
		die("no private bus (is dbus-daemon installed?)");
	sd_bus_flush_close_unref(bus);
	return pid;
}

/* iio-sensor-proxy. Like the real one, it doesn't signal a light sensor to those who haven't claimed it. */
struct proxy {
	sd_bus *bus;
	int has;
	const char *error;	/* answer with this instead */
	bool hangs;		/* don't answer */
	int asked;
	double asked_t;
};

static int proxy_has(sd_bus *bus, const char *path, const char *iface, const char *prop,
		     sd_bus_message *reply, void *userdata, sd_bus_error *err)
{
	struct proxy *s = userdata;

	(void)bus, (void)path, (void)iface, (void)prop;
	s->asked++;
	s->asked_t = now_s();
	if (s->error)
		return sd_bus_error_set(err, s->error, "as asked for by the test");
	return sd_bus_message_append(reply, "b", s->has);
}

static const sd_bus_vtable proxy_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("HasAmbientLight", "b", proxy_has, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_VTABLE_END
};

/* On the bus, but without its name yet. */
static void proxy_connect(struct proxy *s, int has)
{
	s->has = has;
	s->bus = connect_bus(SYSTEM_BUS);
	if (sd_bus_add_object_vtable(s->bus, NULL, SENSOR_PATH, SENSOR_NAME, proxy_vtable, s) < 0 ||
	    sd_bus_get_unique_name(s->bus, &(const char *){ NULL }) < 0)
		die("the stand-in for iio-sensor-proxy");
}

/* It has its name when this returns. */
static void proxy_appear(struct proxy *s)
{
	if (sd_bus_request_name(s->bus, SENSOR_NAME, 0) < 0)
		die("iio-sensor-proxy's name");
}

static void proxy_start(struct proxy *s, int has)
{
	proxy_connect(s, has);
	proxy_appear(s);
}

static void proxy_stop(struct proxy *s)
{
	s->bus = sd_bus_flush_close_unref(s->bus);
}

static void proxy_process(struct proxy *s)
{
	while (s->bus && !s->hangs && sd_bus_process(s->bus, NULL) > 0)
		;
}

/* PowerDevil, with one built-in display. */
struct powerdevil {
	sd_bus *bus;
	int level;
	int sets;		/* levels set so far */
	double first_t, last_t;	/* when */
	bool rewrite_config;	/* mimic KWin saving kwinoutputconfig.json on every brightness change */
};

static void set_automatic(bool on);

static int pd_names(sd_bus *bus, const char *path, const char *iface, const char *prop,
		    sd_bus_message *reply, void *userdata, sd_bus_error *err)
{
	(void)bus, (void)path, (void)iface, (void)prop, (void)userdata, (void)err;
	return sd_bus_message_append(reply, "as", 1, "display0");
}

static int pd_number(sd_bus *bus, const char *path, const char *iface, const char *prop,
		     sd_bus_message *reply, void *userdata, sd_bus_error *err)
{
	struct powerdevil *pd = userdata;

	(void)bus, (void)path, (void)iface, (void)err;
	if (!strcmp(prop, "IsInternal"))
		return sd_bus_message_append(reply, "b", 1);
	return sd_bus_message_append(reply, "i", !strcmp(prop, "Brightness") ? pd->level : KDE_MAX);
}

static int pd_set(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	struct powerdevil *pd = userdata;
	const char *context;
	uint32_t flags;

	(void)err;
	if (sd_bus_message_read(m, "ius", &pd->level, &flags, &context) < 0)
		die("reading a level set");
	pd->last_t = now_s();
	if (!pd->sets++)
		pd->first_t = pd->last_t;
	sd_bus_emit_signal(pd->bus, KDE_PATH, KDE_NAME, "BrightnessChanged", "siss", "display0",
			   pd->level, sd_bus_message_get_sender(m), context);
	if (pd->rewrite_config)
		set_automatic(false);
	return sd_bus_reply_method_return(m, NULL);
}

static const sd_bus_vtable pd_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("DisplaysDBusNames", "as", pd_names, 0, 0),
	SD_BUS_SIGNAL("BrightnessChanged", "siss", 0),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable pd_display_vtable[] = {
	SD_BUS_VTABLE_START(SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("IsInternal", "b", pd_number, 0, 0),
	SD_BUS_PROPERTY("MaxBrightness", "i", pd_number, 0, 0),
	SD_BUS_PROPERTY("Brightness", "i", pd_number, 0, 0),
	SD_BUS_METHOD("SetBrightnessWithContext", "ius", "", pd_set, 0),
	SD_BUS_VTABLE_END
};

/* A Mac with the program on it. */
struct mac {
	pid_t user_bus, system_bus, program;
	struct powerdevil pd;
	struct proxy proxy;
	sd_bus *logind;
	bool appear_on_lid;	/* iio-sensor-proxy comes while the program waits for the lid's state */
};

static void pd_process(struct powerdevil *pd)
{
	while (sd_bus_process(pd->bus, NULL) > 0)
		;
}

/* Take everything that is on its way. */
static void pd_settle(struct powerdevil *pd)
{
	/* the bus has read what was sent before the first of these when it answers the second */
	for (int i = 0; i < 3; i++)
		if (sd_bus_call_method(pd->bus, "org.freedesktop.DBus", "/", "org.freedesktop.DBus.Peer", "Ping",
				       NULL, NULL, NULL) < 0)
			die("a ping on the user bus");
	pd_process(pd);
}

static int logind_lid(sd_bus *bus, const char *path, const char *iface, const char *prop,
		      sd_bus_message *reply, void *userdata, sd_bus_error *err)
{
	struct mac *mac = userdata;

	(void)bus, (void)path, (void)iface, (void)prop, (void)err;
	if (mac->appear_on_lid) {
		mac->appear_on_lid = false;
		/* the program waits for the answer: it sets nothing now */
		pd_settle(&mac->pd);
		mac->pd.sets = 0;
		proxy_appear(&mac->proxy);
	}
	return sd_bus_message_append(reply, "b", 0);
}

static const sd_bus_vtable logind_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("LidClosed", "b", logind_lid, 0, 0),
	SD_BUS_VTABLE_END
};

static void set_lux(int lux)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%d\n", lux);
	write_text(SYSFS_LIGHT "/in_illuminance_input", buf);
}

/* Plasma's automatic brightness, as KWin saves it: a new file in place of the old. */
static void set_automatic(bool on)
{
	char text[256];

	snprintf(text, sizeof(text), "[{\"name\": \"outputs\", \"data\": [{\"connectorName\": \"eDP-1\", "
		 "\"automaticBrightness\": %s}]}]", on ? "true" : "false");
	write_text(DIR_T "/config/new", text);
	if (rename(DIR_T "/config/new", DIR_T "/config/kwinoutputconfig.json") < 0)
		die("KWin's settings");
}

/* The system bus comes up or not, with iio-sensor-proxy on it (a sensor or none) or not (-1). */
static void mac_start(struct mac *mac, const char *desktop, bool system_bus, int has)
{
	memset(mac, 0, sizeof(*mac));
	make_dirs(SYSFS_LIGHT);
	make_dirs(SYSFS_PANEL "/device/of_node");
	set_lux(100);
	write_text(SYSFS_PANEL "/type", "platform\n");
	write_text(SYSFS_PANEL "/max_brightness", "500\n");
	write_text(SYSFS_PANEL "/brightness", "500\n");
	write_file(SYSFS_PANEL "/device/of_node/compatible", "apple,dcp", sizeof("apple,dcp"));
	make_dirs(DIR_T "/config");
	set_automatic(true);
	setenv("XDG_CONFIG_HOME", DIR_T "/config", 1);
	setenv("XDG_CONFIG_DIRS", DIR_T "/none", 1);
	setenv("XDG_STATE_HOME", DIR_T "/state", 1);
	setenv("XDG_RUNTIME_DIR", DIR_T, 1);
	setenv("XDG_CURRENT_DESKTOP", desktop, 1);
	setenv("DBUS_SESSION_BUS_ADDRESS", USER_BUS, 1);

	mac->user_bus = start_bus(USER_BUS);
	mac->pd.level = KDE_MAX;
	mac->pd.bus = connect_bus(USER_BUS);
	if (sd_bus_add_object_vtable(mac->pd.bus, NULL, KDE_PATH, KDE_NAME, pd_vtable, &mac->pd) < 0 ||
	    sd_bus_add_object_vtable(mac->pd.bus, NULL, KDE_PATH "/display0", KDE_NAME ".Display",
				     pd_display_vtable, &mac->pd) < 0 ||
	    sd_bus_request_name(mac->pd.bus, KDE_NAME, 0) < 0)
		die("the stand-in for PowerDevil");
	if (system_bus)
		mac->system_bus = start_bus(SYSTEM_BUS);
	if (has >= 0)
		proxy_start(&mac->proxy, has);
	test_t0 = now_s();
	mac->program = start((char *[]){ (char *)program, "-v", NULL }, DIR_T "/log");
}

/* Run the stand-ins until t, or until a level is set. */
static void run_until(struct mac *mac, double t, bool until_set)
{
	int sets = mac->pd.sets;
	double left;

	while ((left = t - now_s()) > 0 && !(until_set && mac->pd.sets != sets)) {
		struct pollfd fds[3] = { { .fd = -1 }, { .fd = -1 }, { .fd = -1 } };

		pd_process(&mac->pd);
		proxy_process(&mac->proxy);
		while (mac->logind && sd_bus_process(mac->logind, NULL) > 0)
			;
		if (until_set && mac->pd.sets != sets)
			break;
		fds[0] = (struct pollfd){ .fd = sd_bus_get_fd(mac->pd.bus), .events = POLLIN };
		if (mac->proxy.bus && !mac->proxy.hangs)
			fds[1] = (struct pollfd){ .fd = sd_bus_get_fd(mac->proxy.bus), .events = POLLIN };
		if (mac->logind)
			fds[2] = (struct pollfd){ .fd = sd_bus_get_fd(mac->logind), .events = POLLIN };
		poll(fds, 3, (int)ceil(fmin(left, 0.05) * 1000));
	}
}

static void run_for(struct mac *mac, double s)
{
	run_until(mac, now_s() + s, false);
}

/* Run until the program sets a level; false when it sets none in s. */
static bool wait_set(struct mac *mac, double s)
{
	int sets = mac->pd.sets;

	run_until(mac, now_s() + s, true);
	return mac->pd.sets != sets;
}

static const char *program_state(void)
{
	static char buf[64];
	FILE *f = fopen(DIR_T "/aurora-display-light/status", "re");

	buf[0] = '\0';
	if (f && fgets(buf, sizeof(buf), f))
		buf[strcspn(buf, "\n")] = '\0';
	if (f)
		fclose(f);
	return buf;
}

static void mac_stop(struct mac *mac)
{
	int status = 0;

	kill(mac->program, SIGTERM);
	waitpid(mac->program, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the program ended with status 0x%x", status);
	if (failures) {
		char line[512];
		FILE *f = fopen(DIR_T "/log", "re");

		while (f && fgets(line, sizeof(line), f))
			note("  log: %.*s", (int)strcspn(line, "\n"), line);
		if (f)
			fclose(f);
	}
	proxy_stop(&mac->proxy);
	sd_bus_flush_close_unref(mac->logind);
	sd_bus_flush_close_unref(mac->pd.bus);
	stop(&mac->system_bus);
	stop(&mac->user_bus);
}

/* The program goes on, sets no level for s, and leaves the panel to KWin. */
#define CHECK_QUIET(mac, s, what) do {                                                  \
	int before_ = (mac)->pd.sets;                                                   \
	go_on(mac);                                                                     \
	run_for(mac, s);                                                                \
	note("%s: %d levels set in %.1f s", what, (mac)->pd.sets - before_, (double)(s)); \
	CHECK((mac)->pd.sets == before_, "KWin would learn them");                      \
	CHECK(!strcmp(program_state(), "state=plasma"), "%s", program_state());         \
} while (0)

/* Without a sensor since t, the program takes the panel after ten seconds: not before, and soon after. */
static void check_takes_over(struct mac *mac, double since)
{
	double took;

	if (!wait_set(mac, 15)) {
		CHECK(false, "never took the panel");
		return;
	}
	took = mac->pd.last_t - since;
	note("takes the panel %.2f s after the sensor went", took);
	CHECK(took >= DL_PLASMA_SENSOR_GONE_S - 0.01 && took < DL_PLASMA_SENSOR_GONE_S + 1.5, "%.2f s", took);
}

/* Whether the stopped program was waiting for something to do. When that can't be told, it is taken to. */
static bool was_idle(pid_t pid)
{
	char path[64], buf[32] = "";
	FILE *f;
	long nr;

	snprintf(path, sizeof(path), "/proc/%d/syscall", pid);
	f = fopen(path, "re");
	if (!f)
		return true;
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = '\0';
	fclose(f);
	nr = strtol(buf, NULL, 10);
#ifdef SYS_poll
	if (nr == SYS_poll)
		return true;
#endif
	return nr == SYS_ppoll;
}

/*
 * Stop the program between two steps and take everything it has sent: a level
 * that comes after go_on() was set after what the test did in between.
 */
static void hold(struct mac *mac)
{
	for (int i = 0; i < 200; i++) {
		int status;

		run_for(mac, 0.003);
		kill(mac->program, SIGSTOP);
		if (waitpid(mac->program, &status, WUNTRACED) < 0 || !WIFSTOPPED(status))
			die("stopping the program");
		pd_settle(&mac->pd);
		/* not with the answer to a question in hand, either, that it is about to set a level on */
		if (was_idle(mac->program) && mac->proxy.asked_t <= mac->pd.last_t)
			return;
		kill(mac->program, SIGCONT);
	}
	die("the program is never idle");
}

static void go_on(struct mac *mac)
{
	kill(mac->program, SIGCONT);
}

/* s into the transition to 100 lx's level (it takes six); on hold there. */
static void into_transition(struct mac *mac, double s)
{
	int sets = mac->pd.sets;

	run_for(mac, s);
	CHECK(wait_set(mac, 0.5), "not in a transition");
	hold(mac);
	note("%d levels set in %.1f s of a transition", mac->pd.sets - sets, s);
	CHECK(mac->pd.sets - sets >= (int)floor(s * 3) + 1 &&
	      mac->pd.sets - sets <= (int)ceil((s + 0.5) * 6) + 2,
	      "unexpected Plasma transition cadence (%d in %.1f s)", mac->pd.sets - sets, s);
}

/* --- tests -------------------------------------------------------------- */

/* The sensor by panel_sensor(), once it is anything but not, or after a second. Its time is made up. */
static enum dl_sensor sensor_by(struct panel *p, struct proxy *s, double t, enum dl_sensor not)
{
	enum dl_sensor sensor = not;

	for (int i = 0; i < 200 && sensor == not; i++) {
		sensor = panel_sensor(p, t, false);
		proxy_process(s);
		usleep(5000);
	}
	return sensor;
}

static void test_answers(int unused)
{
	static const char *const says_nothing[] = {
		"org.freedesktop.DBus.Error.LimitsExceeded",
		"org.freedesktop.DBus.Error.NoReply",
		"org.freedesktop.DBus.Error.Timeout",
		"org.freedesktop.DBus.Error.TimedOut",
		"org.freedesktop.DBus.Error.Disconnected",
		"org.freedesktop.DBus.Error.AccessDenied",
		"org.freedesktop.DBus.Error.UnknownObject",
		"org.freedesktop.DBus.Error.UnknownProperty",
		"org.freedesktop.DBus.Error.Failed",
	};
	static const char *const says_none[] = {
		"org.freedesktop.DBus.Error.ServiceUnknown",
		"org.freedesktop.DBus.Error.NameHasNoOwner",
	};
	struct proxy s = { 0 };
	struct panel p = { .backend = PANEL_KDE };
	pid_t bus = 0;
	double t = 1000;
	int asked;

	(void)unused;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == DL_SENSOR_UNKNOWN, "no system bus");
	bus = start_bus(SYSTEM_BUS);
	CHECK(sensor_by(&p, &s, t + 0.5, DL_SENSOR_UNKNOWN) == DL_SENSOR_UNKNOWN, "not tried again yet");
	t += 1;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == DL_SENSOR_ABSENT, "a bus, no iio-sensor-proxy");

	proxy_start(&s, 1);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_ABSENT) == DL_SENSOR_PRESENT, "iio-sensor-proxy, with a sensor");
	proxy_stop(&s);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_PRESENT) == DL_SENSOR_ABSENT, "iio-sensor-proxy stopped");

	/* it counts as there before it has said anything */
	s.hangs = true;
	proxy_start(&s, 0);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_ABSENT) == DL_SENSOR_PRESENT, "iio-sensor-proxy, starting");
	s.hangs = false;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_PRESENT) == DL_SENSOR_ABSENT, "iio-sensor-proxy, no light sensor");

	/* one that does signal */
	s.has = 1;
	sd_bus_emit_properties_changed(s.bus, SENSOR_PATH, SENSOR_NAME, "HasAmbientLight", NULL);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_ABSENT) == DL_SENSOR_PRESENT, "a light sensor added, signalled");
	s.has = 0;
	sd_bus_emit_properties_changed(s.bus, SENSOR_PATH, SENSOR_NAME, "HasAmbientLight", NULL);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_PRESENT) == DL_SENSOR_ABSENT, "the light sensor gone, signalled");
	s.has = 1;
	t += 2;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_ABSENT) == DL_SENSOR_PRESENT, "a light sensor added, not signalled");
	proxy_stop(&s);

	for (size_t i = 0; i < sizeof(says_nothing) / sizeof(says_nothing[0]); i++) {
		enum dl_sensor sensor;

		s.error = says_nothing[i];
		proxy_start(&s, 0);
		sensor_by(&p, &s, t, DL_SENSOR_ABSENT);
		sensor = sensor_by(&p, &s, t, DL_SENSOR_PRESENT);
		CHECK(sensor == DL_SENSOR_UNKNOWN, "%s: %d", s.error, sensor);
		s.error = NULL;
		t += 2;
		sensor = sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN);
		CHECK(sensor == DL_SENSOR_ABSENT, "asked again after %s: %d", says_nothing[i], sensor);
		proxy_stop(&s);
	}
	for (size_t i = 0; i < sizeof(says_none) / sizeof(says_none[0]); i++) {
		s.error = says_none[i];
		proxy_start(&s, 0);
		sensor_by(&p, &s, t, DL_SENSOR_ABSENT);
		CHECK(sensor_by(&p, &s, t, DL_SENSOR_PRESENT) == DL_SENSOR_ABSENT, "%s", s.error);
		proxy_stop(&s);
	}
	s.error = NULL;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == DL_SENSOR_ABSENT, "no iio-sensor-proxy");

	/* questions to one that hangs don't add up */
	s.hangs = true;
	proxy_start(&s, 1);
	for (int i = 0; i < 300; i++) {
		CHECK(panel_sensor(&p, t += 2, true) != DL_SENSOR_ABSENT || i < 20, "hanging, look %d", i);
		usleep(1000);
	}
	asked = s.asked;
	s.hangs = false;
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == DL_SENSOR_PRESENT, "answers after all");
	proxy_process(&s);
	CHECK(s.asked - asked <= 2, "%d questions waited for it", s.asked - asked);

	/* the system bus goes, and comes back */
	proxy_stop(&s);
	CHECK(sensor_by(&p, &s, t, DL_SENSOR_PRESENT) == DL_SENSOR_ABSENT, "iio-sensor-proxy stopped");
	for (int has = 0; has < 2; has++) {
		stop(&bus);
		CHECK(sensor_by(&p, &s, t, DL_SENSOR_ABSENT) != DL_SENSOR_ABSENT, "the system bus lost");
		for (int i = 0; i < 100; i++)
			CHECK(panel_sensor(&p, t += 1, true) == DL_SENSOR_UNKNOWN, "no system bus");
		bus = start_bus(SYSTEM_BUS);
		if (has)
			proxy_start(&s, 1);
		t += 10;
		CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == (has ? DL_SENSOR_PRESENT : DL_SENSOR_ABSENT),
		      "the system bus back, sensor %d", has);
		if (has)
			proxy_stop(&s);
		else
			CHECK(sensor_by(&p, &s, t, DL_SENSOR_UNKNOWN) == DL_SENSOR_ABSENT, "stays so");
	}
	panel_close(&p);
	stop(&bus);
	note("%s", failures ? "FAILED" : "every answer, a hanging service and a lost bus");
}

/* iio-sensor-proxy comes ms into the transition that follows the takeover. */
static void test_comes(int ms)
{
	struct mac mac;

	mac_start(&mac, "KDE", true, -1);
	check_takes_over(&mac, test_t0);
	into_transition(&mac, ms / 1000.0);
	proxy_start(&mac.proxy, 1);
	note("iio-sensor-proxy is there");
	CHECK_QUIET(&mac, 4, "with a light sensor");
	set_lux(1000);
	CHECK_QUIET(&mac, 6, "more light");
	mac_stop(&mac);
}

/* The same between the start of a step and its level: the program is waiting for logind then. */
static void test_comes_in_step(int unused)
{
	struct mac mac;

	(void)unused;
	mac_start(&mac, "KDE", true, -1);
	mac.logind = connect_bus(SYSTEM_BUS);
	if (sd_bus_add_object_vtable(mac.logind, NULL, "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
				     logind_vtable, &mac) < 0 ||
	    sd_bus_request_name(mac.logind, "org.freedesktop.login1", 0) < 0)
		die("the stand-in for logind");
	check_takes_over(&mac, test_t0);
	proxy_connect(&mac.proxy, 1);
	into_transition(&mac, 1);
	mac.appear_on_lid = true;
	go_on(&mac);
	run_for(&mac, 4);
	note("iio-sensor-proxy came while the lid was asked for: %d levels set since", mac.pd.sets);
	CHECK(!mac.appear_on_lid && !mac.pd.sets, "KWin would learn them");
	CHECK_QUIET(&mac, 2, "with a light sensor");
	mac_stop(&mac);
}

/* iio-sensor-proxy runs without a light sensor, and gets one in a transition; it may signal that. */
static void test_added(int signals)
{
	struct mac mac;
	double t;

	mac_start(&mac, "KDE", true, -1);
	check_takes_over(&mac, test_t0);
	into_transition(&mac, 1);
	proxy_start(&mac.proxy, 0);
	t = now_s();
	note("iio-sensor-proxy is there, without a light sensor");
	CHECK_QUIET(&mac, 9, "no light sensor for less than ten seconds");
	check_takes_over(&mac, t);
	into_transition(&mac, 1);
	mac.proxy.has = 1;
	if (signals)
		sd_bus_emit_properties_changed(mac.proxy.bus, SENSOR_PATH, SENSOR_NAME, "HasAmbientLight", NULL);
	note("it has a light sensor now");
	CHECK_QUIET(&mac, 4, "with a light sensor");
	set_lux(1000);
	CHECK_QUIET(&mac, 6, "more light");
	mac_stop(&mac);
}

/* iio-sensor-proxy is there, but its answers say nothing (or it hangs): KWin may have a reading. */
static void test_no_use(int hangs)
{
	struct mac mac;

	mac_start(&mac, "KDE", true, -1);
	mac.proxy.hangs = hangs;
	mac.proxy.error = hangs ? NULL : "org.freedesktop.DBus.Error.LimitsExceeded";
	proxy_start(&mac.proxy, 0);
	CHECK_QUIET(&mac, 14, hangs ? "it hangs" : "LimitsExceeded");
	mac.proxy.hangs = false;
	mac.proxy.error = NULL;
	check_takes_over(&mac, now_s());
	/* and in a transition */
	into_transition(&mac, 1);
	mac.proxy.hangs = hangs;
	mac.proxy.error = hangs ? NULL : "org.freedesktop.DBus.Error.LimitsExceeded";
	CHECK_QUIET(&mac, 4, hangs ? "it hangs again" : "LimitsExceeded again");
	mac_stop(&mac);
}

/* The program starts before the system bus: the sensor there is found later. */
static void test_late_bus(int unused)
{
	struct mac mac;

	(void)unused;
	mac_start(&mac, "KDE", false, -1);
	CHECK_QUIET(&mac, 13, "no system bus");
	mac.system_bus = start_bus(SYSTEM_BUS);
	proxy_start(&mac.proxy, 1);
	CHECK_QUIET(&mac, 12, "the system bus is up, with a light sensor");
	proxy_stop(&mac.proxy);
	check_takes_over(&mac, now_s());
	mac_stop(&mac);
}

/* The system bus goes in a transition, and comes back without the sensor, then with it. */
static void test_lost_bus(int unused)
{
	struct mac mac;

	(void)unused;
	mac_start(&mac, "KDE", true, -1);
	check_takes_over(&mac, test_t0);
	into_transition(&mac, 1);
	stop(&mac.system_bus);
	CHECK_QUIET(&mac, 3, "the system bus is gone");
	mac.system_bus = start_bus(SYSTEM_BUS);
	CHECK(wait_set(&mac, 6), "did not go on when the system bus was back without a sensor");
	into_transition(&mac, 1);
	stop(&mac.system_bus);
	CHECK_QUIET(&mac, 3, "the system bus is gone again");
	mac.system_bus = start_bus(SYSTEM_BUS);
	proxy_start(&mac.proxy, 1);
	CHECK_QUIET(&mac, 12, "back, with a light sensor");
	mac_stop(&mac);
}

/* iio-sensor-proxy restarts, as for an update; later it goes for good. */
static void test_restarts(int unused)
{
	struct mac mac;

	(void)unused;
	mac_start(&mac, "KDE", true, 1);
	CHECK_QUIET(&mac, 3, "with a light sensor");
	proxy_stop(&mac.proxy);
	CHECK_QUIET(&mac, 8.5, "stopped for 8.5 s");
	proxy_start(&mac.proxy, 1);
	CHECK_QUIET(&mac, 4, "started again");
	proxy_stop(&mac.proxy);
	check_takes_over(&mac, now_s());
	mac_stop(&mac);
}

/* With Plasma's setting off the program has the panel at once, whatever the sensor does. */
static void test_setting(int unused)
{
	struct mac mac;

	(void)unused;
	mac_start(&mac, "KDE", true, 1);
	CHECK_QUIET(&mac, 2, "Plasma's setting on, with a light sensor");
	mac.proxy.hangs = true;
	set_automatic(false);
	CHECK(wait_set(&mac, 2), "Plasma's setting off: nothing set");
	into_transition(&mac, 1);
	set_automatic(true);
	CHECK_QUIET(&mac, 4, "Plasma's setting on again");
	mac_stop(&mac);
}

/*
 * A full Plasma transition must stay bounded to the 5 Hz Plasma cadence even
 * when PowerDevil echoes BrightnessChanged immediately and KWin rewrites
 * kwinoutputconfig.json on every step.
 */
static void test_plasma_cadence(int unused)
{
	struct mac mac;
	int sets_after_ramp;
	int expected = (int)lround(((170.0 - 1.0) / (MAX_NITS - 1.0)) * KDE_MAX);

	(void)unused;
	mac_start(&mac, "KDE", true, -1);
	mac.pd.rewrite_config = true;
	set_automatic(false);
	CHECK(wait_set(&mac, 3), "transition never started");
	/* 6 s balanced dim from 500 -> 170 nits, plus settling margin */
	run_for(&mac, 6.5);
	sets_after_ramp = mac.pd.sets;
	note("full 6 s Plasma transition: %d levels set, final %d (expected %d)",
	     sets_after_ramp, mac.pd.level, expected);
	CHECK(sets_after_ramp >= 20 && sets_after_ramp <= 36,
	      "expected 20..36 Plasma D-Bus calls over 6 s, got %d", sets_after_ramp);
	CHECK(abs(mac.pd.level - expected) <= KDE_MAX / 50,
	      "final level %d far from expected %d", mac.pd.level, expected);
	run_for(&mac, 1.5);
	CHECK(mac.pd.sets == sets_after_ramp, "extra levels set after transition ended (%d -> %d)",
	      sets_after_ramp, mac.pd.sets);
	CHECK(!strcmp(program_state(), "state=following"), "%s", program_state());
	mac_stop(&mac);
}

/* Elsewhere none of this applies: no wait, and iio-sensor-proxy changes nothing. */
static void test_other_desktop(int unused)
{
	char buf[16] = "";
	struct mac mac;
	FILE *f;

	(void)unused;
	mac_start(&mac, "Hyprland", true, 1);
	run_for(&mac, 8);
	f = fopen(SYSFS_PANEL "/brightness", "re");
	if (!f || !fgets(buf, sizeof(buf), f))
		die("the level");
	fclose(f);
	note("at %d nits after 8 s", atoi(buf));
	CHECK(atoi(buf) == 170, "the level for 100 lx is 170 nits");
	CHECK(!strcmp(program_state(), "state=following"), "%s", program_state());
	CHECK(!mac.proxy.asked && !mac.pd.sets, "asked iio-sensor-proxy %d times, PowerDevil %d", mac.proxy.asked,
	      mac.pd.sets);
	mac_stop(&mac);
}

/* A /sys of its own for this process and its children. */
static void own_sysfs(void)
{
	char map[64];
	uid_t uid = getuid();
	gid_t gid = getgid();

	if (unshare(CLONE_NEWUSER | CLONE_NEWNS) < 0)
		die("a user and mount namespace");
	write_text("/proc/self/setgroups", "deny");
	snprintf(map, sizeof(map), "%u %u 1", uid, uid);
	write_text("/proc/self/uid_map", map);
	snprintf(map, sizeof(map), "%u %u 1", gid, gid);
	write_text("/proc/self/gid_map", map);
	if (mount("none", "/sys", "tmpfs", 0, "mode=0755") < 0)
		die("mounting a /sys");
	make_dirs(DIR_T);
	setenv("DBUS_SYSTEM_BUS_ADDRESS", SYSTEM_BUS, 1);
}

static const struct {
	const char *name;
	void (*run)(int);
	int arg;
} tests[] = {
	{ "answers", test_answers, 0 },
	{ "comes 0.5 s in", test_comes, 500 },
	{ "comes 1.5 s in", test_comes, 1500 },
	{ "comes 2.7 s in", test_comes, 2700 },
	{ "comes in a step", test_comes_in_step, 0 },
	{ "light sensor added", test_added, 0 },
	{ "light sensor added, signal", test_added, 1 },
	{ "errors", test_no_use, 0 },
	{ "hangs", test_no_use, 1 },
	{ "system bus late", test_late_bus, 0 },
	{ "system bus lost", test_lost_bus, 0 },
	{ "restarts", test_restarts, 0 },
	{ "setting", test_setting, 0 },
	{ "plasma cadence", test_plasma_cadence, 0 },
	{ "Hyprland", test_other_desktop, 0 },
};

int main(int argc, char **argv)
{
	static char path[PATH_MAX];
	int status, ran = 0, failed = 0;

	if (argc < 2 || argc > 3 || !realpath(argv[1], path)) {
		fprintf(stderr, "usage: %s aurora-display-light [TEST]\n", argv[0]);
		return 2;
	}
	program = path;
	/* all at once: most of the time is waiting */
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		pid_t pid;

		if (argc > 2 && strcmp(argv[2], tests[i].name))
			continue;
		pid = fork();
		if (pid < 0) {
			perror("fork");
			return 1;
		}
		ran += pid > 0;
		if (!pid) {
			prctl(PR_SET_PDEATHSIG, SIGKILL);
			test_name = tests[i].name;
			test_t0 = now_s();
			own_sysfs();
			tests[i].run(tests[i].arg);
			return failures != 0;
		}
	}
	while (wait(&status) > 0)
		failed += status != 0;
	if (failed || !ran)
		printf("%d of %d FAILED\n", failed, ran);
	else
		printf("all passed\n");
	return failed || !ran;
}
