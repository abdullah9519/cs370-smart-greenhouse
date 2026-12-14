/* test_analysis_scenarios.c - the whole analysis against the real simulator.
 *
 * Each test generates a SIMULATED dataset with gh_simgen's code, replays it
 * through the analysis with gh_analyze's code (areplay_run: it reads only
 * measurements.csv and a whitelist of meta.txt), and then - in THIS file -
 * compares the decisions with the ground truth: the scenario's documented
 * event windows (hard-coded here as an independent oracle) and
 * truth_env.csv. The analysis itself never sees the truth.
 *
 * Tolerances come from the design (dwell times, windows, sample spacing at
 * the dataset's speed), not from observed output: see docs/ANALYSIS.md.
 * Most datasets use speed 10 (one climate sample per 10 simulated s) to keep
 * the run short under valgrind. */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "afeed.h"
#include "areplay.h"
#include "evfile.h"
#include "log.h"
#include "runner.h"
#include "simgen.h"
#include "tmpdir.h"
#include "vpd.h"

#define H 3600.0
#define MINUTE 60.0

static char g_self[1024];
static char g_dir[128];

#define SETF(dst, ...)                                                          \
    do {                                                                        \
        int n_ = snprintf((dst), sizeof(dst), __VA_ARGS__);                     \
        if (n_ < 0 || (size_t)n_ >= sizeof(dst)) {                              \
            fprintf(stderr, "  path too long at %s:%d\n", __FILE__, __LINE__); \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

/* ------------------------------------------------------------- datasets */

/* Generate g_dir/<name> and replay it into g_dir/<name>.csv. 0 or -1. */
static int make_and_replay(const char *name, const char *scenario, uint64_t seed, double hours,
                           uint32_t speed, const char *events)
{
    struct simgen_cfg c;
    simgen_defaults(&c);
    SETF(c.scenario, "%s", scenario);
    c.seed = seed;
    c.duration_ms = (uint64_t)llround(hours * 3600000.0);
    c.speed = speed;
    SETF(c.out_dir, "%s/%s", g_dir, name);
    if (events) {
        char ev[512];
        SETF(ev, "%s/%s.events", g_dir, name);
        char text[1024];
        SETF(text, "%s%s", EVFILE_HEADER, events);
        if (tmp_write_file(ev, (const unsigned char *)text, strlen(text)) != 0)
            return -1;
        SETF(c.events_path, "%s", ev);
    }
    char err[256] = "";
    if (simgen_generate(&c, NULL, err, sizeof err) != 0) {
        fprintf(stderr, "  simgen %s: %s\n", name, err);
        return -1;
    }
    struct areplay_cfg r;
    areplay_defaults(&r);
    SETF(r.dataset, "%s", c.out_dir);
    SETF(r.out, "%s/%s.csv", g_dir, name);
    if (areplay_run(&r, NULL, err, sizeof err) != 0) {
        fprintf(stderr, "  replay %s: %s\n", name, err);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------ decisions file */

struct drow {
    double t;                  /* simulated seconds */
    int degraded;
    int st[GH_DIAG_COUNT];
    double conf[GH_DIAG_COUNT];
    int deg[GH_DIAG_COUNT];
    int sens[GH_SENSOR_COUNT];
};

struct dfile {
    struct drow *r;
    size_t n;
};

static int state_of(const char *s)
{
    for (int i = 0; i < GH_STATE_COUNT; i++)
        if (strcmp(s, gh_state_name((enum gh_state)i)) == 0)
            return i;
    return -1;
}

static int input_of(const char *s)
{
    for (int i = 0; i < GH_INPUT_COUNT; i++)
        if (strcmp(s, gh_input_state_name((enum gh_input_state)i)) == 0)
            return i;
    return -1;
}

/* Parse g_dir/<name>.csv strictly: 19 fields per row, known names. */
static int load_decisions(const char *name, struct dfile *d)
{
    char p[512];
    SETF(p, "%s/%s.csv", g_dir, name);
    FILE *f = fopen(p, "r");
    d->r = NULL;
    d->n = 0;
    if (!f)
        return -1;
    size_t cap = 0;
    char line[1024];
    int lineno = 0, bad = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        if (lineno == 1) {
            bad |= strncmp(line, "# SIMULATED", 11) != 0;
            continue;
        }
        if (lineno == 2) {
            bad |= strncmp(line, AREPLAY_HEADER, strlen(AREPLAY_HEADER)) != 0;
            continue;
        }
        line[strcspn(line, "\n")] = '\0';
        char *fld[32];
        int nf = 0;
        for (char *s = line;; s++) {
            if (nf < 32)
                fld[nf] = s;
            nf++;
            s = strchr(s, ',');
            if (!s)
                break;
            *s = '\0';
        }
        if (nf != 19 || strcmp(fld[2], "SIMULATED") != 0) {
            bad = 1;
            break;
        }
        if (d->n == cap) {
            cap = cap ? cap * 2 : 1024;
            struct drow *nr = realloc(d->r, cap * sizeof *nr);
            if (!nr) {
                bad = 1;
                break;
            }
            d->r = nr;
        }
        struct drow *w = &d->r[d->n++];
        w->t = strtod(fld[0], NULL) / 1000.0;
        w->degraded = atoi(fld[3]);
        for (int k = 0; k < GH_DIAG_COUNT; k++) {
            w->st[k] = state_of(fld[4 + 3 * k]);
            w->conf[k] = strtod(fld[5 + 3 * k], NULL);
            w->deg[k] = atoi(fld[6 + 3 * k]);
            bad |= w->st[k] < 0 || w->conf[k] < 0.0 || w->conf[k] > 1.0;
        }
        for (int k = 0; k < GH_SENSOR_COUNT; k++) {
            w->sens[k] = input_of(fld[13 + k]);
            bad |= w->sens[k] < 0;
        }
    }
    fclose(f);
    if (bad || d->n == 0) {
        fprintf(stderr, "  %s: malformed decisions file (line %d)\n", name, lineno);
        free(d->r);
        d->r = NULL;
        return -1;
    }
    return 0;
}

/* First row time >= t_from where diag d is in a state >= min_state in the
 * order OK < WATCH < ALERT (RECOVERING counts as WATCH-level). -1: never. */
static int rank(int st)
{
    return st == GH_STATE_ALERT ? 2 : (st == GH_STATE_OK ? 0 : 1);
}
static double first_at_least(const struct dfile *f, int d, int min_rank, double t_from)
{
    for (size_t i = 0; i < f->n; i++)
        if (f->r[i].t >= t_from && rank(f->r[i].st[d]) >= min_rank)
            return f->r[i].t;
    return -1;
}
/* The state of d at time t (the last row at or before t). */
static int state_at(const struct dfile *f, int d, double t)
{
    int st = -1;
    for (size_t i = 0; i < f->n && f->r[i].t <= t; i++)
        st = f->r[i].st[d];
    return st;
}
static int ever_in(const struct dfile *f, int d, int state, double t_from, double t_to)
{
    for (size_t i = 0; i < f->n; i++)
        if (f->r[i].t >= t_from && f->r[i].t < t_to && f->r[i].st[d] == state)
            return 1;
    return 0;
}

/* ----------------------------------------------------------- truth file */

struct trow {
    double t, temp, rh, lux, soil;
};
struct tfile {
    struct trow *r;
    size_t n;
};

static int load_truth(const char *name, struct tfile *tf)
{
    char p[512];
    SETF(p, "%s/%s/truth_env.csv", g_dir, name);
    FILE *f = fopen(p, "r");
    tf->r = NULL;
    tf->n = 0;
    if (!f)
        return -1;
    size_t cap = 0;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] < '0' || line[0] > '9')
            continue; /* comment and header */
        struct trow w;
        if (sscanf(line, "%lf,%lf,%lf,%lf,%lf", &w.t, &w.temp, &w.rh, &w.lux, &w.soil) != 5)
            continue;
        w.t /= 1000.0;
        if (tf->n == cap) {
            cap = cap ? cap * 2 : 1024;
            struct trow *nr = realloc(tf->r, cap * sizeof *nr);
            if (!nr) {
                fclose(f);
                return -1;
            }
            tf->r = nr;
        }
        tf->r[tf->n++] = w;
    }
    fclose(f);
    return tf->n ? 0 : -1;
}

static double first_soil_below(const struct tfile *tf, double pct)
{
    for (size_t i = 0; i < tf->n; i++)
        if (tf->r[i].soil < pct)
            return tf->r[i].t;
    return -1;
}

static double soil_at(const struct tfile *tf, double t)
{
    double v = NAN;
    for (size_t i = 0; i < tf->n && tf->r[i].t <= t; i++)
        v = tf->r[i].soil;
    return v;
}

/* The heat ALERT condition evaluated on the TRUE environment, written out
 * here independently (Tetens with FAO-56 constants). */
static double es_ref(double t)
{
    return 0.6108 * exp(17.27 * t / (t + 237.3));
}
static double first_true_heat(const struct tfile *tf)
{
    for (size_t i = 0; i < tf->n; i++) {
        const struct trow *w = &tf->r[i];
        double sun = w->lux / 20000.0 > 1.5 ? 1.5 : w->lux / 20000.0;
        double leaf = w->temp + 2.0 * sun;
        double vpdl = es_ref(leaf) - w->rh / 100.0 * es_ref(w->temp);
        if ((leaf >= 32.0 && vpdl >= 3.0) || leaf >= 35.0)
            return w->t;
    }
    return -1;
}

static void fresh_dir(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(1);
}

/* ======================================================= false positives */

static void check_clean(const char *scenario, uint64_t seed, double hours)
{
    char name[64];
    SETF(name, "%s_%llu", scenario, (unsigned long long)seed);
    CHECK_EQ_INT(make_and_replay(name, scenario, seed, hours, 10, NULL), 0);
    struct dfile d;
    if (load_decisions(name, &d) != 0) {
        CHECK(0);
        return;
    }
    int heat_alert = 0, soil_alert = 0, suspect = 0;
    for (size_t i = 0; i < d.n; i++) {
        heat_alert |= d.r[i].st[GH_DIAG_HEAT_STRESS] == GH_STATE_ALERT;
        soil_alert |= d.r[i].st[GH_DIAG_SOIL_DRYING] == GH_STATE_ALERT;
        suspect |= d.r[i].st[GH_DIAG_SENSOR_SUSPECT] != GH_STATE_OK;
    }
    if (heat_alert || soil_alert || suspect)
        fprintf(stderr, "  %s: heat_alert=%d soil_alert=%d suspect=%d\n", name, heat_alert,
                soil_alert, suspect);
    CHECK(!heat_alert);
    CHECK(!soil_alert);
    CHECK(!suspect);
    free(d.r);
}

static void test_no_false_alarms(void)
{
    fresh_dir("an_fp");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        check_clean("normal", seed, 48);
        check_clean("lowlight", seed, 48);
        check_clean("overwater", seed, 48);
    }
    tmp_rm_rf(g_dir);
}

/* =========================================================== detections */

static void check_heat_detected(const struct dfile *d, const struct tfile *tf, const char *name)
{
    double t_true = first_true_heat(tf);
    double t_alert = first_at_least(d, GH_DIAG_HEAT_STRESS, 2, 0);
    if (!(t_alert >= t_true - 5 * MINUTE && t_alert <= t_true + 30 * MINUTE))
        fprintf(stderr, "  %s: heat true at %.2f h, ALERT at %.2f h\n", name, t_true / H,
                t_alert / H);
    CHECK(t_true >= 33 * H);
    CHECK(t_alert >= t_true - 5 * MINUTE && t_alert <= t_true + 30 * MINUTE);
    CHECK(!ever_in(d, GH_DIAG_HEAT_STRESS, GH_STATE_ALERT, 0, 33 * H));
    CHECK_EQ_INT(state_at(d, GH_DIAG_HEAT_STRESS, 45 * H), GH_STATE_OK);
}

static void test_heat_scenario(void)
{
    fresh_dir("an_heat");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "heat_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "heat", seed, 48, 10, NULL), 0);
        struct dfile d;
        struct tfile tf;
        if (load_decisions(name, &d) != 0 || load_truth(name, &tf) != 0) {
            CHECK(0);
            continue;
        }
        check_heat_detected(&d, &tf, name);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, 48 * H));
        free(d.r);
        free(tf.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_drought_scenario(void)
{
    fresh_dir("an_dry");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "drought_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "drought", seed, 72, 10, NULL), 0);
        struct dfile d;
        struct tfile tf;
        if (load_decisions(name, &d) != 0 || load_truth(name, &tf) != 0) {
            CHECK(0);
            continue;
        }
        double t40 = first_soil_below(&tf, 40), t35 = first_soil_below(&tf, 35);
        double t30 = first_soil_below(&tf, 30);
        double t_watch = first_at_least(&d, GH_DIAG_SOIL_DRYING, 1, 0);
        double t_alert = first_at_least(&d, GH_DIAG_SOIL_DRYING, 2, 0);
        fprintf(stderr, "  %s: truth <40 %.1f h <35 %.1f h <30 %.1f h; WATCH %.1f h ALERT %.1f h\n",
                name, t40 / H, t35 / H, t30 / H, t_watch / H, t_alert / H);
        CHECK(t40 > 0 && t35 > 0 && t30 > 0);
        CHECK(t_watch > 0 && t_watch <= t40 + 30 * MINUTE);
        CHECK(t_alert >= t35 - 15 * MINUTE && t_alert <= t30 + 30 * MINUTE);
        /* never an ALERT while the soil is really still wet */
        for (size_t i = 0; i < d.n; i++)
            if (d.r[i].st[GH_DIAG_SOIL_DRYING] == GH_STATE_ALERT)
                CHECK(soil_at(&tf, d.r[i].t) < 36.0);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, 72 * H));
        free(d.r);
        free(tf.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_combined_scenario(void)
{
    /* hot + clear + dry air on day 2 while nobody waters: heat stress, and
     * the soil ALERT comes BEFORE the soil reaches 30 % because the demand
     * is high ("dry soil + heat + strong light: act sooner", PROBLEM.md) */
    fresh_dir("an_comb");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "combined_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "combined", seed, 48, 10, NULL), 0);
        struct dfile d;
        struct tfile tf;
        if (load_decisions(name, &d) != 0 || load_truth(name, &tf) != 0) {
            CHECK(0);
            continue;
        }
        check_heat_detected(&d, &tf, name);
        double t35 = first_soil_below(&tf, 35), t30 = first_soil_below(&tf, 30);
        double t_alert = first_at_least(&d, GH_DIAG_SOIL_DRYING, 2, 0);
        fprintf(stderr, "  %s: soil truth <35 %.2f h <30 %.2f h; SOIL ALERT %.2f h\n", name,
                t35 / H, t30 / H, t_alert / H);
        CHECK(t35 > 0 && t30 > 0 && t_alert > 0);
        CHECK(t_alert >= t35 - 15 * MINUTE);
        CHECK(t_alert < t30);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, 48 * H));
        free(d.r);
        free(tf.r);
    }
    tmp_rm_rf(g_dir);
}

/* --------------------------------------------------------- sensor faults */

static int load2(const char *name, struct dfile *d)
{
    int rc = load_decisions(name, d);
    CHECK_EQ_INT(rc, 0);
    return rc;
}

static void test_dropout_scenario(void)
{
    fresh_dir("an_drop");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "dropout_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "dropout", seed, 24, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        double t0 = 20 * H, t1 = 20 * H + 600;
        double t_alert = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 2, 0);
        CHECK(t_alert >= t0 && t_alert <= t0 + MINUTE);
        /* the soil sensor is FAULT and the soil diagnosis degraded meanwhile */
        for (size_t i = 0; i < d.n; i++) {
            if (d.r[i].t >= t0 + MINUTE && d.r[i].t < t1) {
                CHECK_EQ_INT(d.r[i].sens[GH_SENSOR_SOIL], GH_INPUT_FAULT);
                CHECK(d.r[i].deg[GH_DIAG_SOIL_DRYING]);
                CHECK(d.r[i].degraded);
            }
        }
        /* recovery: OK again within 15 min of the end (10 good samples at
         * 50 s each at speed 10, plus slack); never an ALERT outside */
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, t1 + 15 * MINUTE), GH_STATE_OK);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, t0));
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, t1 + 15 * MINUTE, 24 * H));
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_missing_scenario(void)
{
    fresh_dir("an_miss");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "missing_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "missing", seed, 24, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        double t_watch = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 1, 0);
        CHECK(t_watch >= 14 * H && t_watch <= 14 * H + 30 * MINUTE);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, 24 * H));
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 17 * H), GH_STATE_OK);
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_stuck_scenario(void)
{
    fresh_dir("an_stuck");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "stuck_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "stuck", seed, 36, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        double t_alert = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 2, 0);
        CHECK(t_alert >= 26 * H && t_alert <= 26 * H + 15 * MINUTE);
        for (size_t i = 0; i < d.n; i++)
            if (d.r[i].t >= 26 * H + 15 * MINUTE && d.r[i].t < 32 * H)
                CHECK_EQ_INT(d.r[i].sens[GH_SENSOR_CLIMATE], GH_INPUT_SUSPECT);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 32 * H + 15 * MINUTE), GH_STATE_OK);
        CHECK(!ever_in(&d, GH_DIAG_HEAT_STRESS, GH_STATE_ALERT, 0, 36 * H));
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_spike_scenario(void)
{
    fresh_dir("an_spike");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "spike_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "spike", seed, 40, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        /* at speed 10 soil comes every 50 s, so ~3.6 spikes an hour: the
         * "2 in 30 min" WATCH needs up to ~2 h to be sure */
        double t_watch = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 1, 0);
        CHECK(t_watch >= 12 * H && t_watch <= 14 * H);
        CHECK(!ever_in(&d, GH_DIAG_SENSOR_SUSPECT, GH_STATE_ALERT, 0, 40 * H));
        CHECK(!ever_in(&d, GH_DIAG_SOIL_DRYING, GH_STATE_ALERT, 0, 40 * H));
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_drift_scenario(void)
{
    fresh_dir("an_drift");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "drift_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "drift", seed, 60, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        double t_watch = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 1, 0);
        fprintf(stderr, "  %s: soil drift from 30 h, SUSPECT WATCH at %.2f h\n", name,
                t_watch / H);
        CHECK(t_watch >= 30 * H && t_watch <= 34 * H);
        /* confirmed (ALERT) after the 90 min hold, before the drift ends */
        double t_alert = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 2, 0);
        CHECK(t_alert >= t_watch + 55 * MINUTE && t_alert <= t_watch + 65 * MINUTE + 1);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 58 * H), GH_STATE_OK);
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

static void test_recovery_scenario(void)
{
    fresh_dir("an_rec");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        char name[32];
        SETF(name, "recovery_%llu", (unsigned long long)seed);
        CHECK_EQ_INT(make_and_replay(name, "recovery", seed, 48, 10, NULL), 0);
        struct dfile d;
        if (load2(name, &d) != 0)
            continue;
        /* light unplugged 10:00-10:30 */
        double t = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 2, 0);
        CHECK(t >= 10 * H && t <= 10 * H + MINUTE);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 10.25 * H), GH_STATE_ALERT);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 10.75 * H), GH_STATE_OK);
        /* soil stuck 20-26 h */
        t = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 2, 11 * H);
        CHECK(t >= 20 * H && t <= 20 * H + 20 * MINUTE);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 25 * H), GH_STATE_ALERT);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 26.5 * H), GH_STATE_OK);
        /* climate drifting +0.5 C/h, 40-46 h */
        t = first_at_least(&d, GH_DIAG_SENSOR_SUSPECT, 1, 27 * H);
        fprintf(stderr, "  %s: climate drift from 40 h, SUSPECT WATCH at %.2f h\n", name, t / H);
        CHECK(t >= 40 * H && t <= 43 * H);
        CHECK_EQ_INT(state_at(&d, GH_DIAG_SENSOR_SUSPECT, 47.5 * H), GH_STATE_OK);
        free(d.r);
    }
    tmp_rm_rf(g_dir);
}

/* ============================================ sampling speed (review C1) */

/* Clean scenarios with waterings, at the accelerated speeds B5 may use and
 * the highest the 48 h soak allows (200): watering must never look like a
 * sensor fault, and nothing may ALERT. */
static void check_quiet(const char *name, const char *scenario, uint64_t seed, double hours,
                        uint32_t speed)
{
    CHECK_EQ_INT(make_and_replay(name, scenario, seed, hours, speed, NULL), 0);
    struct dfile d;
    if (load_decisions(name, &d) != 0) {
        CHECK(0);
        return;
    }
    int suspect = 0, alert = 0;
    for (size_t i = 0; i < d.n; i++) {
        if (d.r[i].st[GH_DIAG_SENSOR_SUSPECT] != GH_STATE_OK && !suspect) {
            suspect = 1;
            fprintf(stderr, "  %s: SUSPECT %s at %.2f h\n", name,
                    gh_state_name((enum gh_state)d.r[i].st[GH_DIAG_SENSOR_SUSPECT]), d.r[i].t / H);
        }
        alert |= d.r[i].st[GH_DIAG_SOIL_DRYING] == GH_STATE_ALERT ||
                 d.r[i].st[GH_DIAG_HEAT_STRESS] == GH_STATE_ALERT;
    }
    CHECK(!suspect);
    CHECK(!alert);
    free(d.r);
}

static void test_watering_at_accelerated_speeds(void)
{
    fresh_dir("an_spd");
    static const uint32_t speeds[] = {30, 60, 200};
    for (int k = 0; k < 3; k++) {
        for (uint64_t seed = 1; seed <= 2; seed++) {
            char name[48];
            SETF(name, "normal_x%u_%llu", speeds[k], (unsigned long long)seed);
            check_quiet(name, "normal", seed, 48, speeds[k]);
            SETF(name, "overwater_x%u_%llu", speeds[k], (unsigned long long)seed);
            check_quiet(name, "overwater", seed, 48, speeds[k]);
        }
    }
    tmp_rm_rf(g_dir);
}

/* The planned soak runs at speed 1: a real-time day with the day-1
 * waterings of `overwater` must stay quiet too. */
static void test_soak_speed_1(void)
{
    fresh_dir("an_rt");
    check_quiet("overwater_x1", "overwater", 4, 24, 1);
    tmp_rm_rf(g_dir);
}

/* ============================== real time vs accelerated, leakage, memory */

static void test_realtime_vs_accelerated(void)
{
    fresh_dir("an_speed");
    const char *ev = "unplug SOIL 3600 4200 0 0\nstuck CLIMATE 5400 6600 0 0\n";
    CHECK_EQ_INT(make_and_replay("rt", "normal", 7, 2, 1, ev), 0);
    CHECK_EQ_INT(make_and_replay("x10", "normal", 7, 2, 10, ev), 0);
    struct dfile a, b;
    if (load2("rt", &a) != 0 || load2("x10", &b) != 0)
        return;
    /* detections: within one sample spacing + one tick of each other */
    double a1 = first_at_least(&a, GH_DIAG_SENSOR_SUSPECT, 2, 0);
    double b1 = first_at_least(&b, GH_DIAG_SENSOR_SUSPECT, 2, 0);
    double a2 = first_at_least(&a, GH_DIAG_SENSOR_SUSPECT, 2, 5000);
    double b2 = first_at_least(&b, GH_DIAG_SENSOR_SUSPECT, 2, 5000);
    fprintf(stderr, "  unplug ALERT: rt %.0f s, x10 %.0f s; stuck ALERT: rt %.0f s, x10 %.0f s\n",
            a1, b1, a2, b2);
    CHECK(a1 >= 3600 && fabs(a1 - b1) <= 60);
    CHECK(a2 >= 6000 && fabs(a2 - b2) <= 60);
    /* recovery needs 10 good samples, so it scales with the sample spacing:
     * equal within 10 soil samples at speed 10 (500 s) */
    double ra = -1, rb = -1;
    for (size_t i = 0; i < a.n; i++)
        if (a.r[i].t > a1 && a.r[i].st[GH_DIAG_SENSOR_SUSPECT] == GH_STATE_OK) {
            ra = a.r[i].t;
            break;
        }
    for (size_t i = 0; i < b.n; i++)
        if (b.r[i].t > b1 && b.r[i].st[GH_DIAG_SENSOR_SUSPECT] == GH_STATE_OK) {
            rb = b.r[i].t;
            break;
        }
    CHECK(ra >= 4200 && rb >= 4200 && fabs(ra - rb) <= 500);
    free(a.r);
    free(b.r);
    tmp_rm_rf(g_dir);
}

static void test_no_truth_leakage(void)
{
    /* The replay output must not change when every truth file is deleted
     * and meta.txt's scenario line is falsified. */
    fresh_dir("an_leak");
    CHECK_EQ_INT(make_and_replay("rec", "recovery", 5, 30, 10, NULL), 0);
    char ds[512], p[600], out2[512];
    SETF(ds, "%s/rec", g_dir);
    const char *truth[] = {"truth_samples.csv", "truth_events.csv", "truth_env.csv", "events.txt"};
    for (int i = 0; i < 4; i++) {
        SETF(p, "%s/%s", ds, truth[i]);
        CHECK_EQ_INT(unlink(p), 0);
    }
    SETF(p, "%s/meta.txt", ds);
    unsigned char *meta = NULL;
    size_t mlen = 0;
    CHECK_EQ_INT(tmp_slurp(p, &meta, &mlen), 0);
    char *txt = calloc(mlen + 32, 1);
    if (txt && meta) {
        memcpy(txt, meta, mlen);
        char *sc = strstr(txt, "\nscenario=recovery\n");
        CHECK(sc != NULL);
        if (sc)
            memcpy(sc, "\nscenario=normal  \n", 19);
        CHECK_EQ_INT(tmp_write_file(p, (unsigned char *)txt, mlen), 0);
    }
    free(txt);
    free(meta);
    struct areplay_cfg r;
    areplay_defaults(&r);
    SETF(r.dataset, "%s", ds);
    SETF(out2, "%s/rec2.csv", g_dir);
    SETF(r.out, "%s", out2);
    char err[256];
    CHECK_EQ_INT(areplay_run(&r, NULL, err, sizeof err), 0);
    unsigned char *a = NULL, *b = NULL;
    size_t la = 0, lb = 0;
    SETF(p, "%s/rec.csv", g_dir);
    CHECK_EQ_INT(tmp_slurp(p, &a, &la), 0);
    CHECK_EQ_INT(tmp_slurp(out2, &b, &lb), 0);
    CHECK(la > 1000 && la == lb && a && b && memcmp(a, b, la) == 0);
    free(a);
    free(b);
    tmp_rm_rf(g_dir);
}

static void feed_many(long ticks)
{
    af_init(60, 0, 0, 0);
    for (long k = 0; k < ticks; k++) {
        double t = 60.0 * (double)k;
        af_tick(t);
        if (k % 5 == 0)
            af_soil(t, 50.0 + af_noise(t, 3.0));
        af_climate(t, 22.0 + af_noise(t, 3.0), 55.0 + af_noise(t, 5.0));
        af_light(t, 5000.0 + af_noise(t, 2000.0));
    }
    analysis_free();
}

static long child_maxrss(long ticks)
{
    pid_t pid = fork();
    if (pid == 0) {
        log_set_stderr(0);
        feed_many(ticks);
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return -1;
    struct rusage ru;
    getrusage(RUSAGE_CHILDREN, &ru);
    return ru.ru_maxrss;
}

static void test_bounded_memory(void)
{
    /* 50 000 ticks at speed 60 = 35 simulated days: every ring wraps many
     * times. The state is static, so memory must not grow. */
    long small = child_maxrss(1000);
    long big = child_maxrss(50000);
    CHECK(small > 0 && big > 0);
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    fprintf(stderr, "  maxrss: 1k ticks %ld KiB, 50k ticks %ld KiB\n", small, big);
    CHECK(big - small <= 512);
#endif
}

/* ===================================================== gh_analyze binary */

static int run_bin(const char *bin, const char *out_path, const char *err_path, char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        int fo = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int fe = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fo < 0 || fe < 0)
            _exit(126);
        dup2(fo, STDOUT_FILENO);
        dup2(fe, STDERR_FILENO);
        execv(bin, argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static char *slurp_str(const char *path)
{
    unsigned char *b = NULL;
    size_t n = 0;
    if (tmp_slurp(path, &b, &n) != 0)
        return NULL;
    char *s = calloc(n + 1, 1);
    if (s)
        memcpy(s, b, n);
    free(b);
    return s;
}

static void test_binary_and_errors(void)
{
    fresh_dir("an_bin");
    char tmp[1024], bin[1100];
    SETF(tmp, "%s", g_self);
    char *testdir = dirname(tmp);
    char *top = dirname(testdir);
    SETF(bin, "%s/bin/gh_analyze", top);
    CHECK(access(bin, X_OK) == 0);
    CHECK_EQ_INT(make_and_replay("ds", "dropout", 3, 21, 60, NULL), 0);
    char ds[512], o1[512], o2[512], so[512], se[512];
    SETF(ds, "%s/ds", g_dir);
    SETF(o1, "%s/o1.csv", g_dir);
    SETF(o2, "%s/o2.csv", g_dir);
    SETF(so, "%s/stdout.txt", g_dir);
    SETF(se, "%s/stderr.txt", g_dir);

    char *none[] = {"gh_analyze", NULL};
    CHECK_EQ_INT(run_bin(bin, so, se, none), 2);
    char *s = slurp_str(se);
    CHECK(s && strstr(s, "usage"));
    free(s);
    char *bad[] = {"gh_analyze", "--dataset", "/nonexistent/x", NULL};
    CHECK_EQ_INT(run_bin(bin, so, se, bad), 2);
    char *badn[] = {"gh_analyze", "--dataset", ds, "--every-s", "0", NULL};
    CHECK_EQ_INT(run_bin(bin, so, se, badn), 2);

    char *run1[] = {"gh_analyze", "--dataset", ds, "--out", o1, NULL};
    CHECK_EQ_INT(run_bin(bin, so, se, run1), 0);
    s = slurp_str(se);
    CHECK(s && strstr(s, "[SIMULATED]"));
    free(s);
    char *a = slurp_str(o1);
    CHECK(a && strncmp(a, "# SIMULATED", 11) == 0);
    /* every data row has exactly 19 fields: no comma inside a reason */
    if (a) {
        int lines = 0, ok = 1;
        for (char *ln = strtok(a, "\n"); ln; ln = strtok(NULL, "\n")) {
            if (++lines <= 2)
                continue;
            int commas = 0;
            for (char *c = ln; *c; c++)
                commas += *c == ',';
            ok &= commas == 18;
        }
        CHECK(ok && lines > 10);
    }
    free(a);
    /* the same dataset to stdout gives the same bytes (deterministic) */
    char *run2[] = {"gh_analyze", "--dataset", ds, NULL};
    CHECK_EQ_INT(run_bin(bin, o2, se, run2), 0);
    a = slurp_str(o1);
    char *b = slurp_str(o2);
    CHECK(a && b && strcmp(a, b) == 0);
    free(a);
    free(b);
    /* an existing --out is refused and left untouched */
    CHECK_EQ_INT(run_bin(bin, so, se, run1), 2);
    a = slurp_str(o1);
    CHECK(a && strncmp(a, "# SIMULATED", 11) == 0);
    free(a);

    /* bad datasets: a non-SIMULATED meta, an incomplete meta, a corrupt row */
    struct areplay_cfg r;
    char err[256], p[600];
    areplay_defaults(&r);
    SETF(r.dataset, "%s", ds);
    SETF(p, "%s/meta.txt", ds);
    char *meta = slurp_str(p);
    CHECK(meta != NULL);
    if (meta) {
        char *m2 = strdup(meta);
        char *k = m2 ? strstr(m2, "\nbackend=SIMULATED") : NULL;
        CHECK(k != NULL);
        if (k) {
            memcpy(k, "\nbackend=REAL     ", 18);
            tmp_write_file(p, (unsigned char *)m2, strlen(m2));
            SETF(r.out, "%s/x1.csv", g_dir);
            CHECK_EQ_INT(areplay_run(&r, NULL, err, sizeof err), -2);
            CHECK(access(r.out, F_OK) != 0);
        }
        free(m2);
        m2 = strdup(meta);
        k = m2 ? strstr(m2, "complete=1") : NULL;
        CHECK(k != NULL);
        if (k) {
            *k = '\0';
            tmp_write_file(p, (unsigned char *)m2, strlen(m2));
            SETF(r.out, "%s/x2.csv", g_dir);
            CHECK_EQ_INT(areplay_run(&r, NULL, err, sizeof err), -2);
        }
        free(m2);
        tmp_write_file(p, (unsigned char *)meta, strlen(meta));
        free(meta);
    }
    SETF(p, "%s/measurements.csv", ds);
    tmp_append_file(p, (const unsigned char *)"12,34,SOIL,zz\n", 14);
    SETF(r.out, "%s/x3.csv", g_dir);
    CHECK_EQ_INT(areplay_run(&r, NULL, err, sizeof err), -2);
    CHECK(strstr(err, "line") != NULL);
    CHECK(access(r.out, F_OK) != 0); /* no partial output left */
    /* an output directory that does not exist: runtime failure, nothing left */
    char outbad[600];
    SETF(outbad, "%s/no/such/dir/o.csv", g_dir);
    SETF(r.out, "%s", outbad);
    CHECK_EQ_INT(areplay_run(&r, NULL, err, sizeof err), -1);
    tmp_rm_rf(g_dir);
}

static void test_args(void)
{
    struct areplay_cfg c;
    char err[256];
    char *ok[] = {"gh_analyze", "--dataset", "d", "--out", "o", "--every-s", "300", "--verbose", NULL};
    CHECK_EQ_INT(areplay_parse_args(8, ok, &c, err, sizeof err), 0);
    CHECK(strcmp(c.dataset, "d") == 0 && strcmp(c.out, "o") == 0 && c.every_s == 300 && c.verbose);
    char *help[] = {"gh_analyze", "--help", NULL};
    CHECK_EQ_INT(areplay_parse_args(2, help, &c, err, sizeof err), 1);
    char *bad1[] = {"gh_analyze", "--out", "o", NULL};                      /* no dataset */
    char *bad2[] = {"gh_analyze", "--dataset", "d", "--every-s", "1x", NULL};
    char *bad3[] = {"gh_analyze", "--dataset", "d", "--every-s", "86401", NULL};
    char *bad4[] = {"gh_analyze", "--dataset", "d", "--dataset", "e", NULL}; /* duplicate */
    char *bad5[] = {"gh_analyze", "--dataset", "d", "--what", NULL};
    char *bad6[] = {"gh_analyze", "--dataset", NULL};                        /* no value */
    CHECK_EQ_INT(areplay_parse_args(3, bad1, &c, err, sizeof err), -1);
    CHECK_EQ_INT(areplay_parse_args(5, bad2, &c, err, sizeof err), -1);
    CHECK_EQ_INT(areplay_parse_args(5, bad3, &c, err, sizeof err), -1);
    CHECK_EQ_INT(areplay_parse_args(5, bad4, &c, err, sizeof err), -1);
    CHECK_EQ_INT(areplay_parse_args(4, bad5, &c, err, sizeof err), -1);
    CHECK_EQ_INT(areplay_parse_args(2, bad6, &c, err, sizeof err), -1);
    char longp[400];
    memset(longp, 'a', sizeof longp - 1);
    longp[sizeof longp - 1] = '\0';
    char *bad7[] = {"gh_analyze", "--dataset", longp, NULL};
    CHECK_EQ_INT(areplay_parse_args(3, bad7, &c, err, sizeof err), -1);
}

int main(int argc, char **argv)
{
    (void)argc;
    SETF(g_self, "%s", argv[0]);
    printf("test_analysis_scenarios\n");
    log_init("test_analysis_scenarios", NULL);
    log_set_label("SIMULATED");
    log_set_level(LOG_LVL_ERROR);
    RUN(test_args);
    RUN(test_no_false_alarms);
    RUN(test_heat_scenario);
    RUN(test_drought_scenario);
    RUN(test_combined_scenario);
    RUN(test_dropout_scenario);
    RUN(test_missing_scenario);
    RUN(test_stuck_scenario);
    RUN(test_spike_scenario);
    RUN(test_drift_scenario);
    RUN(test_recovery_scenario);
    RUN(test_watering_at_accelerated_speeds);
    RUN(test_soak_speed_1);
    RUN(test_realtime_vs_accelerated);
    RUN(test_no_truth_leakage);
    RUN(test_bounded_memory);
    RUN(test_binary_and_errors);
    return TEST_REPORT();
}
