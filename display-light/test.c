// SPDX-License-Identifier: MIT
/* Checks of the brightness model, and replays of light sequences (fixtures/). */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "model.h"
#include "profiles.h"
#include "plasma.h"
#include "settings.h"

static int failures;

#define CHECK(cond, ...)                                                       \
	do {                                                                   \
		if (!(cond)) {                                                 \
			failures++;                                            \
			printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
			printf(__VA_ARGS__);                                   \
			putchar('\n');                                         \
		}                                                              \
	} while (0)

static void params(struct dl_params *p, const char *profile, const char *response, double max)
{
	struct dl_settings s;

	dl_settings_defaults(&s);
	snprintf(s.profile, sizeof(s.profile), "%s", profile);
	snprintf(s.response, sizeof(s.response), "%s", response);
	dl_settings_params(&s, max, p);
}

/* A small deterministic noise source, so traces are the same on every run. */
static double noise(unsigned *state)
{
	*state = *state * 1103515245u + 12345u;
	return ((*state >> 8) & 0xffff) / 65535.0 * 2 - 1;
}

struct run {
	int transitions;
	double first_t;		/* time of the first transition */
	double last_target;
};

/* Feed lux(t) at 5 Hz from t0 to t1, running transitions to completion. */
static void feed(struct dl_controller *c, double t0, double t1, double (*lux)(double, void *),
		 void *arg, struct run *r)
{
	for (double t = t0; t < t1; t += 0.2) {
		double nits;

		dl_controller_level(c, t, &nits);
		if (dl_controller_sample(c, t, lux(t, arg))) {
			if (!r->transitions)
				r->first_t = t;
			r->transitions++;
			r->last_target = c->target;
		}
	}
}

static double constant(double t, void *arg)
{
	(void)t;
	return *(double *)arg;
}

struct step { double at, before, after; };

static double step(double t, void *arg)
{
	struct step *s = arg;

	return t < s->at ? s->before : s->after;
}

struct noisy { double level, amp; unsigned seed; };

static double noisy(double t, void *arg)
{
	struct noisy *n = arg;

	(void)t;
	return n->level * (1 + n->amp * noise(&n->seed));
}

struct dip { double level, at, length, depth; };

static double dip(double t, void *arg)
{
	struct dip *d = arg;

	return t >= d->at && t < d->at + d->length ? d->level * d->depth : d->level;
}

static void test_perceptual(void)
{
	struct dl_params p;

	params(&p, "balanced", "balanced", 500);
	CHECK(fabs(dl_perceptual(&p, 1)) < 1e-9, "floor");
	CHECK(fabs(dl_perceptual(&p, 500) - 1) < 1e-9, "top");
	for (double n = 1; n <= 500; n *= 1.7)
		CHECK(fabs(dl_nits(&p, dl_perceptual(&p, n)) - n) < 1e-6, "round trip at %.1f", n);
}

static void test_profiles(void)
{
	for (const struct dl_profile *pr = dl_profiles; pr->name; pr++) {
		struct dl_params p;
		double last = 0;

		params(&p, pr->name, "balanced", 500);
		for (int i = 0; i < DL_POINTS; i++)
			CHECK(fabs(dl_curve(&p, NULL, dl_point_lux[i]) - p.nits[i]) < 1e-6,
			      "%s passes its point %d", pr->name, i);
		for (double lux = 0; lux < 6000; lux = lux * 1.3 + 0.5) {
			double n = dl_curve(&p, NULL, lux);

			CHECK(n >= last - 1e-9, "%s rises with the light at %.1f lx", pr->name, lux);
			CHECK(n >= 1 && n <= 500, "%s within the panel at %.1f lx", pr->name, lux);
			last = n;
		}
	}
	/* a dimmer panel caps the curve, and the curve still rises */
	{
		struct dl_params p;

		params(&p, "brighter", "balanced", 400);
		CHECK(fabs(dl_curve(&p, NULL, 3000) - 400) < 1e-6, "capped to a 400-nit panel");
	}
}

static void test_settings_file(void)
{
	const char *path = "test-settings.tmp";
	struct dl_settings s;
	struct dl_params p;
	FILE *f = fopen(path, "w");

	fprintf(f, "# comment\n[General]\nEnabled=false\nProfile=custom\nResponse=calm\nLearn=false\n"
		   "[Custom]\nDarkNits=20\nDimNits=10\nIndoorNits=150\nBrightNits=300\nDaylightNits=900\n"
		   "[Advanced]\nDeadband[$i]=0.08\nMinNits=nonsense\n");
	fclose(f);
	dl_settings_defaults(&s);
	CHECK(dl_settings_read(&s, path) == 0, "read");
	remove(path);
	CHECK(!s.enabled && !s.learn, "booleans");
	CHECK(!strcmp(s.profile, "custom") && !strcmp(s.response, "calm"), "names");
	CHECK(fabs(s.deadband - 0.08) < 1e-9, "KConfig key flags are ignored");
	CHECK(s.min_nits == 1, "a bad value keeps the default");
	dl_settings_params(&s, 500, &p);
	CHECK(p.nits[1] == 20, "a custom curve that falls is lifted: %.1f", p.nits[1]);
	CHECK(p.nits[4] == 500, "and capped to the panel: %.1f", p.nits[4]);
	CHECK(p.response.dim_wait > 5, "calm response");

	dl_settings_defaults(&s);
	CHECK(dl_settings_read(&s, "does-not-exist") == 0, "a missing file is fine");

	/* A comment longer than fgets's buffer must not split into a live setting. */
	f = fopen(path, "w");
	CHECK(f != NULL, "create long-comment settings file");
	if (f) {
		fputs("[General]\n# ", f);
		for (int i = 0; i < 509; i++)
			fputc('x', f);
		fputs("Enabled=false\nLearn=false\n", f);
		fclose(f);
	}
	dl_settings_defaults(&s);
	CHECK(dl_settings_read(&s, path) == 0, "read long-comment file");
	remove(path);
	CHECK(s.enabled, "long comment tail did not disable Enabled");
	CHECK(!s.learn, "following line still parsed after long comment");

	/* Malformed or trailing-garbage section headers must not reuse the previous group. */
	f = fopen(path, "w");
	CHECK(f != NULL, "create malformed-section settings file");
	if (f) {
		fputs("[General]\nEnabled=true\n"
		      "[Broken\nEnabled=false\n"
		      "[General] trailing\nLearn=false\n"
		      "[]\nEnabled=false\n"
		      "[Advanced]\nBacklight=apple-panel-bl\n"
		      "Backlight=../../leds/kbd_backlight\n"
		      "Backlight=foo/bar\n"
		      "Backlight=..\n"
		      "Backlight=.\n", f);
		fclose(f);
	}
	dl_settings_defaults(&s);
	CHECK(dl_settings_read(&s, path) == 0, "read malformed-section file");
	remove(path);
	CHECK(s.enabled, "unclosed/empty section did not mutate General.Enabled");
	CHECK(s.learn, "trailing-garbage section header was not treated as General");
	CHECK(!strcmp(s.backlight, "apple-panel-bl"),
	      "path-traversal Backlight values rejected: '%s'", s.backlight);

	/* Non-finite max_nits and MinNits >= max_nits must still produce finite, bounded params. */
	dl_settings_defaults(&s);
	dl_settings_params(&s, INFINITY, &p);
	CHECK(isfinite(p.min_nits) && isfinite(p.max_nits) && p.max_nits > p.min_nits,
	      "infinite max_nits sanitized: min=%.2f max=%.2f", p.min_nits, p.max_nits);
	CHECK(isfinite(dl_curve(&p, NULL, 100)), "curve finite after +inf max_nits");

	dl_settings_defaults(&s);
	s.min_nits = 600;
	dl_settings_params(&s, 500, &p);
	CHECK(fabs(p.max_nits - 500) < 1e-9 && p.min_nits > 0 && p.min_nits < p.max_nits,
	      "MinNits >= panel max_nits does not inflate max_nits: min=%.2f max=%.2f",
	      p.min_nits, p.max_nits);
	CHECK(dl_curve(&p, NULL, 3000) <= 500 + 1e-9,
	      "curve stays within panel max_nits: %.2f", dl_curve(&p, NULL, 3000));
}

static void test_learned_file(void)
{
	const char *path = "test-learned.tmp";
	const char *dir_path = "test-learned-dir.tmp";
	const char *dir_tmp = "test-learned-dir.tmp.new";
	double a[DL_POINTS] = { 0.1, -0.2, 0.05, 0, 0.3 }, b[DL_POINTS] = { 0.01, 0, 0, 0, 0 };
	double bad[DL_POINTS] = { NAN, INFINITY, -INFINITY, 0.25, -0.25 };
	double r[DL_POINTS];
	FILE *f;

	remove(path);
	CHECK(dl_learned_save(path, "balanced", a) == 0, "save");
	CHECK(dl_learned_save(path, "dimmer", b) == 0, "save another");
	CHECK(dl_learned_save(path, "balanced", b) == 0, "replace");
	dl_learned_load(path, "balanced", r);
	CHECK(fabs(r[0] - 0.01) < 1e-9 && r[4] == 0, "replaced, not appended");
	dl_learned_load(path, "brighter", r);
	CHECK(r[0] == 0 && r[1] == 0, "a profile with nothing learned");

	/* A preserved line without a trailing newline must not absorb the new entry. */
	f = fopen(path, "w");
	CHECK(f != NULL, "create unterminated learned file");
	if (f) {
		fputs("dimmer 0.0100 0.0000 0.0000 0.0000 0.0000", f);
		fclose(f);
	}
	CHECK(dl_learned_save(path, "balanced", a) == 0, "save after unterminated line");
	dl_learned_load(path, "dimmer", r);
	CHECK(fabs(r[0] - 0.01) < 1e-9, "dimmer preserved after unterminated line");
	dl_learned_load(path, "balanced", r);
	CHECK(fabs(r[0] - 0.1) < 1e-6 && fabs(r[4] - 0.3) < 1e-6,
	      "balanced readable after unterminated line: %.4f %.4f", r[0], r[4]);

	/* Non-finite offsets are sanitized to zero rather than written as nan/inf. */
	CHECK(dl_learned_save(path, "balanced", bad) == 0, "save with non-finite offsets");
	f = fopen(path, "r");
	CHECK(f != NULL, "reopen learned file");
	if (f) {
		char buf[512] = { 0 };
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);

		buf[n] = '\0';
		fclose(f);
		CHECK(!strstr(buf, "nan") && !strstr(buf, "NAN") && !strstr(buf, "inf") &&
		      !strstr(buf, "INF"), "no nan/inf written: %s", buf);
	}
	remove(path);

	/* Failed rename (target is a directory) must remove the .new temporary file. */
	rmdir(dir_path);
	remove(dir_tmp);
	CHECK(mkdir(dir_path, 0700) == 0, "create blocking directory");
	CHECK(dl_learned_save(dir_path, "balanced", a) < 0, "rename over directory fails");
	CHECK(access(dir_tmp, F_OK) != 0 && errno == ENOENT, "temp file unlinked on rename error");
	remove(dir_tmp);
	rmdir(dir_path);

	/* Paths longer than 512 bytes must work up to PATH_MAX, and overlong paths return -ENAMETOOLONG. */
	{
		char base[] = "/tmp/dl-long-XXXXXX";
		char long_path[800];
		char *d = mkdtemp(base);

		CHECK(d != NULL, "create temp dir for long path");
		if (d) {
			size_t off = (size_t)snprintf(long_path, sizeof(long_path), "%s", d);

			for (int i = 0; i < 8; i++)
				off += (size_t)snprintf(long_path + off, sizeof(long_path) - off,
							"/subdir-%02d-0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
							i);
			snprintf(long_path + off, sizeof(long_path) - off, "/learned");
			CHECK(strlen(long_path) > 520, "long path exceeds 520 bytes");
			CHECK(dl_learned_save(long_path, "balanced", a) == 0,
			      "save at >520-byte nested path");
			dl_learned_load(long_path, "balanced", r);
			CHECK(fabs(r[0] - 0.1) < 1e-6 && fabs(r[4] - 0.3) < 1e-6,
			      "load back from >520-byte nested path");
			remove(long_path);
			while (strlen(long_path) > strlen(d)) {
				char *slash = strrchr(long_path, '/');

				if (!slash)
					break;
				*slash = '\0';
				rmdir(long_path);
			}
			rmdir(d);
		}
	}
	{
		char overlong[PATH_MAX + 32];

		memset(overlong, 'a', sizeof(overlong) - 1);
		overlong[0] = '/';
		overlong[10] = '/';
		overlong[sizeof(overlong) - 1] = '\0';
		CHECK(dl_learned_save(overlong, "balanced", a) == -ENAMETOOLONG,
		      "overlong path rejected with ENAMETOOLONG");
	}

	/* An overlong line for the replaced profile must not spill its tail into another entry. */
	f = fopen(path, "w");
	CHECK(f != NULL, "create overlong learned file");
	if (f) {
		fputs("balanced", f);
		for (int i = 0; i < 260; i++)
			fputc(' ', f);
		fputs("ghost 0.1 0.1 0.1 0.1 0.1\n", f);
		fputs("dimmer 0.0200 0.0000 0.0000 0.0000 0.0000\n", f);
		fclose(f);
	}
	CHECK(dl_learned_save(path, "balanced", b) == 0, "save replacing overlong balanced line");
	dl_learned_load(path, "ghost", r);
	CHECK(r[0] == 0, "overlong replaced line tail did not become a ghost profile: %.4f", r[0]);
	dl_learned_load(path, "dimmer", r);
	CHECK(fabs(r[0] - 0.02) < 1e-6, "dimmer preserved after overlong line");
	remove(path);

	/* Invalid profile names (empty, whitespace, overlong) must be rejected without writing. */
	CHECK(dl_learned_save(path, "", a) == -EINVAL, "empty profile rejected");
	CHECK(dl_learned_save(path, "bad profile", a) == -EINVAL, "whitespace profile rejected");
	CHECK(dl_learned_save(path, "bad\nprofile", a) == -EINVAL, "newline profile rejected");
	CHECK(dl_learned_save(path, "01234567890123456789012345678901", a) == -EINVAL,
	      "32-char profile rejected");
	CHECK(access(path, F_OK) != 0 && errno == ENOENT, "rejected profile did not create file");

	/* Unreadable existing learned file must fail instead of wiping other profiles. */
	if (geteuid() != 0) {
		CHECK(dl_learned_save(path, "dimmer", b) == 0, "seed learned file");
		CHECK(chmod(path, 0000) == 0, "make learned file unreadable");
		CHECK(dl_learned_save(path, "balanced", a) == -EACCES,
		      "unreadable existing file returns -EACCES");
		CHECK(access("test-learned.tmp.new", F_OK) != 0 && errno == ENOENT,
		      "temp file unlinked on unreadable existing file");
		CHECK(chmod(path, 0600) == 0, "restore learned file permissions");
		dl_learned_load(path, "dimmer", r);
		CHECK(fabs(r[0] - 0.01) < 1e-6, "existing dimmer profile preserved after EACCES");
		remove(path);
	}
}

/* A pick moves the curve through it, a little, locally, and keeps it rising. */
static void test_learning(void)
{
	struct dl_params p;
	double off[DL_POINTS] = { 0 }, before[DL_POINTS], n;

	params(&p, "balanced", "balanced", 500);
	CHECK(dl_learn(&p, off, 100, 250), "passes through a pick at a point");
	CHECK(fabs(dl_curve(&p, off, 100) - 250) < 0.01, "exactly: %.2f", dl_curve(&p, off, 100));
	CHECK(off[0] == 0 && off[1] == 0, "the dark end stays: %.3f %.3f", off[0], off[1]);

	CHECK(dl_learn(&p, off, 40, 120), "between points");
	CHECK(fabs(dl_curve(&p, off, 40) - 120) < 0.01, "exactly: %.2f", dl_curve(&p, off, 40));

	/* a pick far off the curve moves it only so far */
	memset(off, 0, sizeof(off));
	CHECK(!dl_learn(&p, off, 100, 2), "a far pick is not reached in one go");
	for (int i = 0; i < DL_POINTS; i++)
		CHECK(fabs(off[i]) <= DL_MAX_LEARN_STEP + 1e-9 || i != 2, "bounded step at %d: %.3f", i,
		      off[i]);

	/* a pick that would make the curve fall pushes the neighbours along */
	memset(off, 0, sizeof(off));
	dl_learn(&p, off, 10, 300);
	for (double lux = 0, last = 0; lux < 3000; lux = lux * 1.2 + 0.5, last = n) {
		n = dl_curve(&p, off, lux);
		CHECK(n >= last - 1e-6, "still rising at %.1f lx after a bright pick in the dark", lux);
	}

	/* brightening near the lower knot of a segment must not invert [j, j+1] */
	memset(off, 0, sizeof(off));
	dl_learn(&p, off, 110, 480);
	for (double lux = 0, last = 0; lux < 3000; lux = lux * 1.2 + 0.5, last = n) {
		n = dl_curve(&p, off, lux);
		CHECK(n >= last - 1e-6, "still rising at %.1f lx after brightening near lower knot",
		      lux);
	}

	/* dimming near the upper knot of a segment must not invert [j, j+1] */
	memset(off, 0, sizeof(off));
	dl_learn(&p, off, 90, 20);
	for (double lux = 0, last = 0; lux < 3000; lux = lux * 1.2 + 0.5, last = n) {
		n = dl_curve(&p, off, lux);
		CHECK(n >= last - 1e-6, "still rising at %.1f lx after dimming near upper knot",
		      lux);
	}

	/* the same two picks made back and forth settle the curve between them */
	memset(off, 0, sizeof(off));
	for (int i = 0; i < 40; i++) {
		memcpy(before, off, sizeof(off));
		dl_learn(&p, off, 98, i % 2 ? 226 : 332);
	}
	n = dl_curve(&p, off, 98);
	CHECK(n >= 225 && n <= 333, "between the picks: %.1f", n);
	CHECK(dl_curve(&p, off, 0) < 60, "a dark room is not dragged up: %.1f", dl_curve(&p, off, 0));

	/* Repeated dimming toward the panel floor must not drag the curve below DL_LEARN_MIN_NITS. */
	memset(off, 0, sizeof(off));
	for (int i = 0; i < 6; i++)
		dl_learn(&p, off, 0, 1);
	CHECK(dl_curve(&p, off, 0) >= DL_LEARN_MIN_NITS - 1e-6,
	      "learned dark floor stays usable: %.2f", dl_curve(&p, off, 0));

	/* A pre-existing poisoned learned file (-0.49) is also clamped to a usable floor. */
	{
		double poisoned[DL_POINTS] = { -0.49, -0.20, -0.07, 0, 0 };

		CHECK(dl_curve(&p, poisoned, 0) >= DL_LEARN_MIN_NITS - 1e-6,
		      "poisoned learned offset clamped at 0 lx: %.2f", dl_curve(&p, poisoned, 0));
		CHECK(dl_curve(&p, poisoned, 1) >= DL_LEARN_MIN_NITS - 1e-6,
		      "poisoned learned offset clamped at 1 lx: %.2f", dl_curve(&p, poisoned, 1));
	}

	/* A custom profile explicitly below DL_LEARN_MIN_NITS still keeps its configured dark point. */
	{
		struct dl_settings cs;
		struct dl_params cp;

		dl_settings_defaults(&cs);
		snprintf(cs.profile, sizeof(cs.profile), "custom");
		cs.custom[0] = 3;
		dl_settings_params(&cs, 500, &cp);
		CHECK(fabs(dl_curve(&cp, NULL, 0) - 3) < 1e-6,
		      "explicit custom dark point respected: %.2f", dl_curve(&cp, NULL, 0));
	}

	/* Turning brightness all the way down to min_nits holds instead of permanently learning it. */
	{
		struct dl_controller c;
		double lux = 1;
		struct run r = { 0 };

		dl_controller_init(&c, &p, NULL, 30);
		feed(&c, 0, 5, constant, &lux, &r);
		CHECK(!dl_controller_adjusted(&c, 5, 1, DL_ADJUST_LEARN),
		      "panel-floor dimming is held, not learned");
		CHECK(c.hold && c.offset[0] == 0,
		      "panel-floor dimming leaves offsets clean: hold=%d off0=%.4f", c.hold, c.offset[0]);
	}

	/* Non-finite or non-positive inputs must not poison learned offsets or controller state. */
	memset(off, 0, sizeof(off));
	CHECK(!dl_learn(&p, off, 100, NAN), "dl_learn rejects NaN nits");
	CHECK(!dl_learn(&p, off, 100, INFINITY), "dl_learn rejects +inf nits");
	CHECK(!dl_learn(&p, off, NAN, 200), "dl_learn rejects NaN lux");
	CHECK(!dl_learn(&p, off, 100, 0), "dl_learn rejects zero nits");
	for (int i = 0; i < DL_POINTS; i++)
		CHECK(isfinite(off[i]) && off[i] == 0, "offset[%d] stayed clean: %f", i, off[i]);

	{
		struct dl_controller c;
		double lux = 100;
		struct run r = { 0 };

		dl_controller_init(&c, &p, NULL, 170);
		feed(&c, 0, 5, constant, &lux, &r);
		CHECK(!dl_controller_adjusted(&c, 5, NAN, DL_ADJUST_LEARN),
		      "adjusted rejects NaN");
		CHECK(!dl_controller_adjusted(&c, 5, INFINITY, DL_ADJUST_LEARN),
		      "adjusted rejects +inf");
		CHECK(isfinite(c.shown) && isfinite(c.target), "controller state stays finite");
		for (int i = 0; i < DL_POINTS; i++)
			CHECK(isfinite(c.offset[i]), "controller offset[%d] stays finite", i);
	}
}

static void test_steady_and_noise(void)
{
	struct dl_params p;
	struct dl_controller c;
	struct run r = { 0 };
	struct noisy n = { 100, 0.15, 1 };

	params(&p, "balanced", "balanced", 500);
	dl_controller_init(&c, &p, NULL, 170);
	feed(&c, 0, 600, noisy, &n, &r);
	/* the first sample sets the level; noise of +-15 % must not move it after */
	CHECK(r.transitions <= 1, "steady light with noise: %d transitions", r.transitions);
}

static void test_spikes(void)
{
	struct dl_params p;
	struct dl_controller c;
	struct run r = { 0 };
	struct dip d = { 200, 30, 1.0, 0.2 };	/* a hand over the sensor for a second */
	double l = 200;

	params(&p, "balanced", "balanced", 500);
	dl_controller_init(&c, &p, NULL, dl_curve(&p, NULL, 200));
	feed(&c, 0, 0.2, constant, &l, &r);
	r.transitions = 0;
	feed(&c, 0.2, 120, dip, &d, &r);
	CHECK(r.transitions == 0, "a passing shadow: %d transitions", r.transitions);

	d.at = 200;
	d.length = 4;	/* someone leaning in for a few seconds */
	feed(&c, 120, 300, dip, &d, &r);
	CHECK(r.transitions == 0, "a short shadow: %d transitions", r.transitions);
}

static void test_steps(void)
{
	struct dl_params p;
	struct dl_controller c;
	struct run r = { 0 };
	struct step off = { 60, 300, 3 }, on = { 60, 3, 300 };

	params(&p, "balanced", "balanced", 500);
	dl_controller_init(&c, &p, NULL, dl_curve(&p, NULL, 300));
	feed(&c, 0, 0.2, step, &off, &r);
	r.transitions = 0;
	feed(&c, 0.2, 120, step, &off, &r);
	CHECK(r.transitions == 1, "lights off: %d transitions", r.transitions);
	CHECK(r.first_t >= 60 + p.response.dim_wait && r.first_t < 60 + p.response.dim_wait + 1.5,
	      "after waiting %.1f s: at %.1f s", p.response.dim_wait, r.first_t);
	CHECK(fabs(r.last_target - dl_curve(&p, NULL, 3)) / r.last_target < 0.1,
	      "to the dark level: %.1f", r.last_target);

	dl_controller_init(&c, &p, NULL, dl_curve(&p, NULL, 3));
	memset(&r, 0, sizeof(r));
	feed(&c, 0, 0.2, step, &on, &r);
	r.transitions = 0;
	feed(&c, 0.2, 120, step, &on, &r);
	CHECK(r.transitions == 1, "lights on: %d transitions", r.transitions);
	CHECK(r.first_t < 60 + p.response.brighten_wait + 1.5, "brightening waits less: %.1f s",
	      r.first_t);
}

/* After the user picks a level, light moving around it doesn't pull the screen away. */
static void test_no_ramp_away(void)
{
	struct dl_params p;
	struct dl_controller c;
	struct run r = { 0 };
	struct noisy n = { 95, 0.2, 7 };
	double l = 111;

	params(&p, "balanced", "balanced", 500);
	dl_controller_init(&c, &p, NULL, 170);
	feed(&c, 0, 3, constant, &l, &r);
	feed(&c, 3, 40, constant, &l, &r);
	CHECK(dl_controller_adjusted(&c, 40, 327, DL_ADJUST_LEARN), "learned");
	memset(&r, 0, sizeof(r));
	feed(&c, 40, 400, noisy, &n, &r);
	CHECK(r.transitions == 0, "light 76-114 lx after a pick at 111: %d transitions",
	      r.transitions);
	CHECK(fabs(c.shown - 327) < 1, "kept: %.1f", c.shown);
}

static void test_hold(void)
{
	struct dl_params p;
	struct dl_controller c;
	struct run r = { 0 };
	struct step brighter = { 100, 100, 400 };

	params(&p, "balanced", "balanced", 500);
	dl_controller_init(&c, &p, NULL, 170);
	feed(&c, 0, 30, step, &brighter, &r);
	CHECK(!dl_controller_adjusted(&c, 30, 40, DL_ADJUST_HOLD), "a hold is not learned");
	memset(&r, 0, sizeof(r));
	feed(&c, 30, 99, step, &brighter, &r);
	CHECK(r.transitions == 0 && c.hold, "held");
	feed(&c, 100, 200, step, &brighter, &r);
	CHECK(r.transitions == 1 && !c.hold, "a fourfold change ends the hold: %d", r.transitions);

	/* the level coming back to the automatic one ends a hold too (idle dimming over) */
	dl_controller_init(&c, &p, NULL, 170);
	memset(&r, 0, sizeof(r));
	feed(&c, 0, 30, constant, &(double){ 100 }, &r);
	c.automatic = c.shown;
	dl_controller_adjusted(&c, 30, 50, DL_ADJUST_HOLD);
	CHECK(c.hold, "dimmed: held");
	dl_controller_adjusted(&c, 60, c.automatic, DL_ADJUST_HOLD);
	CHECK(!c.hold, "restored: automatic again");
}

/* Replay a CSV of t,lux[,picked nits]; returns the number of transitions. */
static int replay(const char *path, const char *response, int *learned)
{
	struct dl_params p;
	struct dl_controller c;
	char line[256];
	int transitions = 0;
	FILE *f = fopen(path, "r");

	if (!f) {
		printf("FAIL cannot open %s\n", path);
		failures++;
		return -1;
	}
	params(&p, "balanced", response, 500);
	dl_controller_init(&c, &p, NULL, 226);
	*learned = 0;
	while (fgets(line, sizeof(line), f)) {
		double t, lux, pick = 0, nits;
		int n = sscanf(line, "%lf,%lf,%lf", &t, &lux, &pick);

		if (n < 2)
			continue;
		dl_controller_level(&c, t, &nits);
		if (n == 3 && pick > 0)
			*learned += dl_controller_adjusted(&c, t, pick, DL_ADJUST_LEARN);
		transitions += dl_controller_sample(&c, t, lux);
	}
	fclose(f);
	return transitions - 1;	/* not the first sample, which sets the level */
}

/* The lid opened at t = 100: the sensor climbs from 0 to the room's light in 3 s. */
static double lid_opened(double t, void *arg)
{
	return *(double *)arg * fmin(fmax(t - 100, 0) / 3, 1);
}

static void test_lid(void)
{
	static const char *const responses[] = { "calm", "balanced", "quick" };
	double room = 120, dark = 0, level;
	struct dl_controller c;
	struct dl_params p;

	for (int i = 0; i < 3; i++) {
		struct run before = { 0 }, after = { 0 }, night = { 0 };

		params(&p, "balanced", responses[i], 500);
		dl_controller_init(&c, &p, NULL, 100);
		feed(&c, 0, 30, constant, &room, &before);
		level = c.shown;
		dl_controller_restart(&c);
		feed(&c, 100, 130, lid_opened, &room, &after);
		CHECK(!after.transitions, "%s: the same room after the lid opened: %d transitions, the last to %.0f nits",
		      responses[i], after.transitions, after.last_target);
		CHECK(fabs(c.shown - level) < 1, "%s: %.0f nits before, %.0f after", responses[i], level, c.shown);

		/* a room that did go dark is followed, after a second */
		dl_controller_restart(&c);
		feed(&c, 200, 230, constant, &dark, &night);
		CHECK(night.transitions == 1 && night.first_t < 201.5,
		      "%s: opened in the dark: %d transitions, the first after %.1f s",
		      responses[i], night.transitions, night.first_t - 200);
	}

	/* a level set by hand is kept: from before the lid closed, or set while the sensor climbs */
	for (int climbing = 0; climbing < 2; climbing++) {
		struct run r = { 0 };

		params(&p, "balanced", "balanced", 500);
		dl_controller_init(&c, &p, NULL, 100);
		feed(&c, 0, 30, constant, &room, &r);
		if (!climbing)
			dl_controller_adjusted(&c, 30, 300, DL_ADJUST_HOLD);
		dl_controller_restart(&c);
		feed(&c, 100, 101, lid_opened, &room, &r);
		if (climbing)
			dl_controller_adjusted(&c, 101, 300, DL_ADJUST_HOLD);
		feed(&c, 101, 130, lid_opened, &room, &r);
		CHECK(c.hold && c.shown == 300, "set %s: hold %d, %.0f nits",
		      climbing ? "while the sensor climbs" : "before the lid closed", c.hold, c.shown);
	}
}

static void test_fixtures(const char *dir)
{
	char path[512];
	int learned, n;

	/*
	 * Rebuilt from the old controller's log of a J815 under Plasma (boot
	 * c7e566d8, 240 s of a lit room): the light levels at each of its eight
	 * transitions, held as plateaus, with noise.
	 */
	snprintf(path, sizeof(path), "%s/j815-room-swings.csv", dir);
	n = replay(path, "calm", &learned);
	CHECK(n >= 0 && n <= 2, "room swings, calm: %d transitions", n);
	n = replay(path, "balanced", &learned);
	CHECK(n >= 0 && n <= 4, "room swings, balanced: %d transitions", n);
	printf("room swings: balanced %d transitions\n", n);

	/*
	 * Rebuilt the same way from boot a6b02ab2: a pick of 327 nits at 111 lux,
	 * then the light at 68-97 lux; the old controller dimmed away 8 s later.
	 */
	snprintf(path, sizeof(path), "%s/j815-after-pick.csv", dir);
	n = replay(path, "balanced", &learned);
	CHECK(learned == 1, "the pick is learned");
	CHECK(n == 0, "no transition away from the pick: %d", n);
}

static void test_plasma_outputs(void)
{
	/* KWin's output settings, as it writes them (shortened) */
	static const char on[] =
		"[\n    {\n        \"data\": [\n            {\n                \"autoBrightnessCurve\": [[0, 0.2], [300, 0.7]],\n"
		"                \"automaticBrightness\": true,\n                \"brightness\": 0.75,\n"
		"                \"connectorName\": \"eDP-1\",\n                \"edidIdentifier\": \"APP 41744 0 0 0\"\n            },\n"
		"            {\n                \"automaticBrightness\": false,\n                \"connectorName\": \"DP-1\"\n            }\n"
		"        ],\n        \"name\": \"outputs\"\n    },\n"
		"    {\n        \"data\": [{\"lidClosed\": false, \"outputs\": [{\"enabled\": true, \"outputIndex\": 0}]}],\n"
		"        \"name\": \"setups\"\n    }\n]\n";
	static const char off[] = "[{\"data\": [{\"automaticBrightness\": false, \"connectorName\": \"eDP-1\"}], \"name\": \"outputs\"}]";
	static const char external[] =
		"[{\"data\": [{\"connectorName\": \"eDP-1\"}, {\"automaticBrightness\": true, \"connectorName\": \"HDMI-A-1\"}],"
		" \"name\": \"outputs\"}]";
	static const char escaped[] = "[{\"data\": [{\"x\": \"a\\\"}{,\", \"connectorName\": \"eDP-1\", \"automaticBrightness\": true}]}]";
	static const char stale[] =
		"[{\"data\": ["
		"{\"automaticBrightness\": true, \"connectorName\": \"eDP-1\"},"
		"{\"automaticBrightness\": false, \"connectorName\": \"eDP-1\", \"edidHash\": \"ab\"}"
		"], \"name\": \"outputs\"}]";
	static const char current[] =
		"[{\"data\": ["
		"{\"automaticBrightness\": false, \"connectorName\": \"eDP-1\"},"
		"{\"automaticBrightness\": true, \"connectorName\": \"eDP-1\", \"edidHash\": \"ab\"}"
		"], \"name\": \"outputs\"}]";

	CHECK(dl_plasma_auto_brightness_in(on), "on for the built-in panel");
	CHECK(!dl_plasma_auto_brightness_in(off), "off");
	CHECK(!dl_plasma_auto_brightness_in(external), "on only for an external screen");
	CHECK(!dl_plasma_auto_brightness_in(stale), "on only in an entry from before the panel had an EDID");
	CHECK(dl_plasma_auto_brightness_in(current), "off only in an entry from before the panel had an EDID");
	CHECK(dl_plasma_auto_brightness_in(escaped), "escaped quotes and brackets in strings");
	CHECK(!dl_plasma_auto_brightness_in(""), "an empty file");
	CHECK(!dl_plasma_auto_brightness_in("[{\"data\": [{\"automaticBrightness\": tr"), "a cut-off file");
	CHECK(!dl_plasma_auto_brightness_in("[{\"data\": [{\"connectorName\": \"eDP-1\", \"automaticBrightness\": truefalse}]}]"),
	      "truefalse is not true");
	CHECK(!dl_plasma_auto_brightness_in("[{\"data\": [{\"connectorName\": \"eDP-1\", \"automaticBrightness\": true1}]}]"),
	      "true1 is not true");
	CHECK(!dl_plasma_auto_brightness("does-not-exist"), "no file");

	{
		const char *saved = getenv("XDG_CONFIG_HOME");
		char *saved_copy = saved ? strdup(saved) : NULL;
		char tiny[8], ok[256];

		setenv("XDG_CONFIG_HOME", "/tmp/xdg-test", 1);
		CHECK(dl_plasma_outputs_path(tiny, sizeof(tiny)) < 0,
		      "truncated outputs path returns error");
		CHECK(dl_plasma_outputs_path(ok, sizeof(ok)) == 0 &&
		      !strcmp(ok, "/tmp/xdg-test/" DL_KWIN_OUTPUTS_NAME),
		      "outputs path fits in sufficient buffer");
		if (saved_copy) {
			setenv("XDG_CONFIG_HOME", saved_copy, 1);
			free(saved_copy);
		} else {
			unsetenv("XDG_CONFIG_HOME");
		}
	}
}

static void test_ambient_nonfinite(void)
{
	struct dl_params p;
	struct dl_ambient a = { 0 };
	int changed = 0;

	params(&p, "balanced", "balanced", 500);
	CHECK(dl_ambient_sample(&a, &p.response, 0, INFINITY) == DL_AMBIENT_SAME,
	      "initial +inf ignored");
	CHECK(!a.valid, "still invalid after initial +inf");
	CHECK(dl_ambient_sample(&a, &p.response, 0.2, NAN) == DL_AMBIENT_SAME,
	      "initial NaN ignored");
	CHECK(dl_ambient_sample(&a, &p.response, 0.4, -1) == DL_AMBIENT_SAME,
	      "negative lux ignored");

	CHECK(dl_ambient_sample(&a, &p.response, 1.0, 100) == DL_AMBIENT_CHANGED,
	      "first finite sample initializes");
	CHECK(dl_ambient_sample(&a, &p.response, 1.2, INFINITY) == DL_AMBIENT_SAME,
	      "mid-stream +inf ignored");
	CHECK(isfinite(a.fast) && isfinite(a.ambient), "tracker state stays finite");

	for (double t = 1.4; t <= 12.0; t += 0.2)
		changed += dl_ambient_sample(&a, &p.response, t, 500) == DL_AMBIENT_CHANGED;
	CHECK(changed >= 1, "tracker still responds after +inf sample: %d", changed);
}

/* Ask at every second from t to t + len whether KWin has the panel; returns for how many it has. */
static int plasma_seconds(struct dl_plasma *k, double *t, int len, enum dl_sensor sensor)
{
	int follows = 0;

	for (int i = 0; i < len; i++, *t += 1) {
		dl_plasma_set_sensor(k, *t, sensor);
		follows += dl_plasma_follows_light(k, *t);
	}
	return follows;
}

static void test_plasma_follows_light(void)
{
	const int gone = (int)DL_PLASMA_SENSOR_GONE_S;
	struct dl_plasma k = { 0 };
	double t = 1000, left;
	int n;

	n = plasma_seconds(&k, &t, 60, DL_SENSOR_PRESENT);
	CHECK(n == 0, "the setting off, with a sensor: the service has the panel (%d s)", n);

	k.automatic = true;
	n = plasma_seconds(&k, &t, 600, DL_SENSOR_PRESENT);
	CHECK(n == 600, "the setting on, with a sensor: KWin has the panel throughout (%d s)", n);

	n = plasma_seconds(&k, &t, gone / 2, DL_SENSOR_ABSENT);
	CHECK(n == gone / 2, "iio-sensor-proxy restarting: KWin keeps it (%d s)", n);
	n = plasma_seconds(&k, &t, 60, DL_SENSOR_PRESENT);
	CHECK(n == 60, "and has it after the restart (%d s)", n);

	/* the time runs from when the sensor is first seen absent, not from when it was last there */
	t += 1.9;
	dl_plasma_set_sensor(&k, t, DL_SENSOR_ABSENT);
	left = dl_plasma_time_left(&k, t);
	CHECK(left == DL_PLASMA_SENSOR_GONE_S, "%.1f s left when the sensor is seen gone", left);
	n = plasma_seconds(&k, &t, 600, DL_SENSOR_ABSENT);
	CHECK(n == gone, "the sensor gone for good: the service takes over (%d s)", n);
	n = plasma_seconds(&k, &t, 1, DL_SENSOR_PRESENT);
	CHECK(n == 1, "the sensor back: KWin has it at once");

	k.automatic = false;
	n = plasma_seconds(&k, &t, 60, DL_SENSOR_PRESENT);
	CHECK(n == 0, "the setting turned off: the service has it at once (%d s)", n);

	/* nothing known yet, or a system bus that never answers */
	k = (struct dl_plasma){ .automatic = true };
	CHECK(dl_plasma_follows_light(&k, t), "nothing known at the start: KWin has it");
	n = plasma_seconds(&k, &t, 600, DL_SENSOR_UNKNOWN);
	CHECK(n == 600, "nothing known for long: KWin keeps it (%d s)", n);

	/* no iio-sensor-proxy at all, as on a system that doesn't enable it */
	n = plasma_seconds(&k, &t, 600, DL_SENSOR_ABSENT);
	CHECK(n == gone, "the setting on, never a sensor: the service has it after %d s (%d s)", gone, n);
	n = plasma_seconds(&k, &t, 30, DL_SENSOR_UNKNOWN);
	CHECK(n == 30, "not known any more: KWin has it at once (%d s)", n);
	n = plasma_seconds(&k, &t, 60, DL_SENSOR_ABSENT);
	CHECK(n == 0, "still absent after that: the service has it at once (%d s)", n);
}

/* Plasma's brightness value: a share of the nits, or lightness with Aurora's KWin. */
static void test_plasma_scale(void)
{
	CHECK(dl_plasma_from_share(0.246, false) == 0.246, "a share is passed on");
	CHECK(dl_plasma_to_share(0.246, false) == 0.246, "and read back");
	for (int max = 500; max <= 600; max += 100)
		for (int nits = 1; nits <= max; nits++) {
			double share = (nits - 1.0) / (max - 1);
			long v = lround(dl_plasma_from_share(share, true) * 10000);
			double back = 1 + (max - 1) * dl_plasma_to_share(v / 10000.0, true);

			CHECK(lround(back) == nits, "%d of %d nits reads back %.2f", nits, max, back);
		}
	/* KWin's own numbers: half the slider is 93 of 500 nits */
	CHECK(lround(1 + 499 * dl_plasma_to_share(0.5, true)) == 93, "half the slider");
	CHECK(dl_plasma_to_share(1, true) == 1 && dl_plasma_to_share(0, true) == 0, "ends");
}

int main(int argc, char **argv)
{
	const char *fixtures = argc > 1 ? argv[1] : "fixtures";

	test_perceptual();
	test_profiles();
	test_settings_file();
	test_learned_file();
	test_learning();
	test_ambient_nonfinite();
	test_steady_and_noise();
	test_spikes();
	test_steps();
	test_no_ramp_away();
	test_hold();
	test_lid();
	test_plasma_outputs();
	test_plasma_follows_light();
	test_plasma_scale();
	test_fixtures(fixtures);
	printf("%s\n", failures ? "FAILED" : "all passed");
	return failures != 0;
}
