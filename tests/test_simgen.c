/* test_simgen.c - gh_simgen, the offline SIMULATED dataset generator (B1.3).
 *
 * The tests check the generator against independent references: the
 * simulator itself (sim_measure / sim_truth_at on fresh simulators), the real
 * sensor worker code (sensor_tick with a fake clock, Linux), and event windows
 * written out by hand from the scenario definitions. They also check that no
 * ground truth leaks into measurements.csv, that every file is labeled
 * SIMULATED, that output is deterministic and atomic, and that memory does
 * not grow with the dataset's length. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crc32.h"
#include "evfile.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "sim.h"
#include "simconf.h"
#include "simgen.h"
#include "tmpdir.h"
#ifdef __linux__
#include "hubstub.h"
#include "sensor.h"
#endif

#define H 3600.0
#define MAXROWS 60000

static char g_self[1024]; /* argv[0], to find build/.../bin/gh_simgen */
static char g_dir[128];   /* this test's scratch directory (short: it goes into cfg paths) */

/* ------------------------------------------------------------------ helpers */

/* snprintf into a fixed-size array; a path that does not fit stops the test
 * run (a truncated path would silently test the wrong directory). */
#define SETF(dst, ...)                                                          \
    do {                                                                        \
        int n_ = snprintf((dst), sizeof(dst), __VA_ARGS__);                     \
        if (n_ < 0 || (size_t)n_ >= sizeof(dst)) {                              \
            fprintf(stderr, "  path too long at %s:%d\n", __FILE__, __LINE__); \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

static void fresh_dir(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(1);
}

static void path_of(char *out, size_t cap, const char *dir, const char *file)
{
    int n = snprintf(out, cap, "%s/%s", dir, file);
    if (n < 0 || (size_t)n >= cap) {
        fprintf(stderr, "  path too long: %s/%s\n", dir, file);
        exit(1);
    }
}

/* A valid offline configuration writing to g_dir/name. */
static void make_cfg(struct simgen_cfg *c, const char *name, const char *scenario, uint64_t seed,
                     double hours, uint32_t speed, uint32_t period_ms)
{
    simgen_defaults(c);
    SETF(c->scenario, "%s", scenario);
    c->seed = seed;
    c->duration_ms = (uint64_t)llround(hours * 3600000.0);
    c->speed = speed;
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        c->period_ms[i] = period_ms;
    SETF(c->out_dir, "%s/%s", g_dir, name);
}

static int gen(const struct simgen_cfg *c, struct simgen_stats *st)
{
    char err[256] = "";
    int rc = simgen_generate(c, st, err, sizeof err);
    if (rc != 0)
        fprintf(stderr, "  simgen_generate(%s) = %d: %s\n", c->out_dir, rc, err);
    return rc;
}

/* Whole file as a NUL-terminated string (malloc), or NULL. */
static char *load(const char *dir, const char *file)
{
    char p[1024];
    path_of(p, sizeof p, dir, file);
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(p, &buf, &len) != 0)
        return NULL;
    char *s = malloc(len + 1);
    if (s) {
        memcpy(s, buf, len);
        s[len] = '\0';
    }
    free(buf);
    return s;
}

static int same_file(const char *d1, const char *d2, const char *file)
{
    char *a = load(d1, file), *b = load(d2, file);
    int same = a && b && strcmp(a, b) == 0;
    if (!same)
        fprintf(stderr, "  %s differs between %s and %s\n", file, d1, d2);
    free(a);
    free(b);
    return same;
}

static int exists(const char *path)
{
    struct stat sb;
    return lstat(path, &sb) == 0;
}

/* Next line of *cur (in place: the '\n' becomes NUL). NULL at the end. */
static char *next_line(char **cur)
{
    char *s = *cur;
    if (!s || !*s)
        return NULL;
    char *nl = strchr(s, '\n');
    if (nl) {
        *nl = '\0';
        *cur = nl + 1;
    } else {
        *cur = s + strlen(s);
    }
    return s;
}

/* Split a line on ',' in place. Returns the field count. */
static int split(char *line, char **f, int max)
{
    int n = 0;
    char *p = line;
    while (n < max) {
        f[n++] = p;
        char *c = strchr(p, ',');
        if (!c)
            break;
        *c = '\0';
        p = c + 1;
    }
    return n;
}

static int sensor_of(const char *name)
{
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        if (strcmp(name, gh_sensor_name((enum gh_sensor)i)) == 0)
            return i;
    return -1;
}

/* Same double, NaN == NaN, otherwise bit for bit. */
static int same_d(double a, double b)
{
    if (isnan(a) || isnan(b))
        return isnan(a) && isnan(b);
    return memcmp(&a, &b, sizeof a) == 0;
}

static int same_reading(const struct gh_msg *a, const struct gh_msg *b)
{
    return a->sensor_id == b->sensor_id && a->status == b->status && a->backend == b->backend &&
           same_d(a->soil_pct, b->soil_pct) && same_d(a->temp_c, b->temp_c) &&
           same_d(a->rh_pct, b->rh_pct) && same_d(a->lux, b->lux);
}

/* measurements.csv rows, parsed by the generator's own strict reader. */
struct mrow {
    uint64_t t_ms;
    struct gh_msg m;
};
static struct mrow g_ma[MAXROWS], g_mb[MAXROWS];

/* Returns the row count, or -1 if any row fails to parse or the header is
 * not the expected two lines. */
static int load_meas(const char *dir, struct mrow *rows, int max)
{
    char *s = load(dir, "measurements.csv");
    if (!s)
        return -1;
    char *cur = s, *line;
    int n = 0, bad = 0, lineno = 0;
    while ((line = next_line(&cur)) != NULL) {
        lineno++;
        if (lineno == 1) {
            bad += line[0] != '#';
            continue;
        }
        if (lineno == 2) {
            bad += strcmp(line, SIMGEN_MEAS_HEADER) != 0;
            continue;
        }
        const char *why = NULL;
        if (n >= max ||
            simgen_parse_meas_row(line, strlen(line), &rows[n].t_ms, &rows[n].m, &why) != 0) {
            fprintf(stderr, "  bad row %d: %s (%s)\n", lineno, line, why ? why : "full");
            bad++;
            break;
        }
        n++;
    }
    free(s);
    return bad ? -1 : n;
}

/* truth_samples.csv rows. */
struct trow {
    uint64_t t_ms, slot;
    int sensor, sent, fid;
    char fault[16];
    double soil, temp, rh, lux;
};
static struct trow g_ta[MAXROWS], g_tb[MAXROWS];

static int load_truth(const char *dir, struct trow *rows, int max)
{
    char *s = load(dir, "truth_samples.csv");
    if (!s)
        return -1;
    char *cur = s, *line, *f[16];
    int n = 0, bad = 0, lineno = 0;
    while ((line = next_line(&cur)) != NULL) {
        if (++lineno <= 2)
            continue;
        if (n >= max || split(line, f, 16) != 10) {
            bad++;
            break;
        }
        struct trow *r = &rows[n++];
        r->t_ms = strtoull(f[0], NULL, 10);
        r->sensor = sensor_of(f[1]);
        r->slot = strtoull(f[2], NULL, 10);
        r->sent = atoi(f[3]);
        SETF(r->fault, "%s", f[4]);
        r->fid = atoi(f[5]);
        r->soil = strtod(f[6], NULL);
        r->temp = strtod(f[7], NULL);
        r->rh = strtod(f[8], NULL);
        r->lux = strtod(f[9], NULL);
        bad += r->sensor < 0;
    }
    free(s);
    return bad ? -1 : n;
}

/* Value of key in meta.txt (copied into out), 0 if found. */
static int meta_get(const char *dir, const char *key, char *out, size_t cap)
{
    char *s = load(dir, "meta.txt");
    if (!s)
        return -1;
    char *cur = s, *line;
    int rc = -1;
    size_t kl = strlen(key);
    while ((line = next_line(&cur)) != NULL) {
        if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
            snprintf(out, cap, "%s", line + kl + 1);
            rc = 0;
            break;
        }
    }
    free(s);
    return rc;
}

static uint64_t meta_u64(const char *dir, const char *key)
{
    char v[64];
    if (meta_get(dir, key, v, sizeof v) != 0)
        return UINT64_MAX;
    return strtoull(v, NULL, 10);
}

static int count_lines(const char *dir, const char *file)
{
    char *s = load(dir, file);
    if (!s)
        return -1;
    int n = 0;
    for (char *p = s; *p; p++)
        n += *p == '\n';
    free(s);
    return n;
}

static const char *const k_files[] = {"measurements.csv", "truth_samples.csv", "truth_events.csv",
                                      "truth_env.csv",    "events.txt",        "meta.txt"};
#define N_FILES 6

static int write_text(const char *path, const char *text)
{
    return tmp_write_file(path, (const unsigned char *)text, strlen(text));
}

/* Parse a NULL-terminated argument list (program name added). */
static int pa(struct simgen_cfg *c, char *err, size_t cap, ...)
{
    char *argv[40];
    int argc = 0;
    argv[argc++] = "gh_simgen";
    va_list ap;
    va_start(ap, cap);
    const char *a;
    while ((a = va_arg(ap, const char *)) != NULL && argc < 39)
        argv[argc++] = (char *)a;
    va_end(ap);
    argv[argc] = NULL;
    err[0] = '\0';
    return simgen_parse_args(argc, argv, c, err, cap);
}

/* --------------------------------------------------------------- 1. args */

static void test_args_valid(void)
{
    struct simgen_cfg c;
    char err[256];
    CHECK_EQ_INT(pa(&c, err, sizeof err, "--scenario", "drought", "--seed", "42", "--hours", "72",
                    "--out", "/tmp/x", NULL),
                 0);
    CHECK(c.mode == SIMGEN_MODE_OFFLINE && strcmp(c.scenario, "drought") == 0 && c.seed == 42);
    CHECK(c.duration_ms == 72ull * 3600000ull && c.speed == 1);
    CHECK(c.period_ms[GH_SENSOR_SOIL] == 5000 && c.period_ms[GH_SENSOR_CLIMATE] == 1000 &&
          c.period_ms[GH_SENSOR_LIGHT] == 1000);
    CHECK(c.truth_period_ms == SIMGEN_TRUTH_PERIOD_DEFAULT_MS && c.epoch_real_ns == 0);
    CHECK(strcmp(c.out_dir, "/tmp/x") == 0 && c.events_path[0] == '\0');
    CHECK(simgen_check(&c) == NULL);

    CHECK_EQ_INT(pa(&c, err, sizeof err, "--scenario", "recovery", "--seed",
                    "18446744073709551615", "--hours", "0.5", "--speed", "600", "--period-soil",
                    "100", "--period-climate", "60000", "--period-light", "2500", "--events",
                    "ev.txt", "--truth-period-s", "5", "--epoch-real-ns", "1765530000000000000",
                    "--out", "o", NULL),
                 0);
    CHECK(c.seed == UINT64_MAX && c.duration_ms == 1800000 && c.speed == 600);
    CHECK(c.period_ms[0] == 100 && c.period_ms[1] == 60000 && c.period_ms[2] == 2500);
    CHECK(strcmp(c.events_path, "ev.txt") == 0 && c.truth_period_ms == 5000);
    CHECK(c.epoch_real_ns == 1765530000000000000ull);
    CHECK(simgen_check(&c) == NULL);

    CHECK_EQ_INT(pa(&c, err, sizeof err, "--run-dir", "run", "--hours", "48", "--out", "o", NULL), 0);
    CHECK(c.mode == SIMGEN_MODE_RUN_DIR && strcmp(c.run_dir, "run") == 0);
    CHECK(simgen_check(&c) == NULL);

    CHECK_EQ_INT(pa(&c, err, sizeof err, "--list", NULL), 1);
    CHECK_EQ_INT(pa(&c, err, sizeof err, "--help", NULL), 1);
}

static void test_args_invalid(void)
{
    struct simgen_cfg c;
    char err[256];
#define BAD(...)                                                                       \
    do {                                                                               \
        int rc_ = pa(&c, err, sizeof err, __VA_ARGS__, NULL);                          \
        CHECK_EQ_INT(rc_, -1);                                                         \
        CHECK(err[0] != '\0');                                                         \
    } while (0)
#define OK3 "--hours", "1", "--out", "o"
    BAD("--scenario", "normal", OK3);                              /* no seed      */
    BAD("--seed", "1", OK3);                                       /* no scenario  */
    BAD("--scenario", "normal", "--seed", "1", "--out", "o");      /* no hours     */
    BAD("--scenario", "normal", "--seed", "1", "--hours", "1");    /* no out       */
    BAD("--scenario", "nope", "--seed", "1", OK3);
    BAD("--scenario", "normal", "--seed", "-1", OK3);
    BAD("--scenario", "normal", "--seed", "12x", OK3);
    BAD("--scenario", "normal", "--seed", "1e3", OK3);
    BAD("--scenario", "normal", "--seed", "", OK3);
    BAD("--scenario", "normal", "--seed", " 1", OK3);
    BAD("--scenario", "normal", "--seed", "18446744073709551616", OK3); /* 2^64 */
    BAD("--scenario", "normal", "--seed", "1", "--hours", "0", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "-1", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "nan", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "inf", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "1e3", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "1.2.3", "--out", "o");
    BAD("--scenario", "normal", "--seed", "1", "--hours", "9600.001", "--out", "o"); /* > 400 d */
    BAD("--scenario", "normal", "--seed", "1", "--hours", "0.0000001", "--out", "o"); /* 0 ms */
    BAD("--scenario", "normal", "--seed", "1", OK3, "--speed", "0");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--speed", "3601");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--period-soil", "99");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--period-light", "60001");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--truth-period-s", "0");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--truth-period-s", "86401");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--bogus", "1");
    BAD("--scenario", "normal", "--seed", "1", OK3, "--seed", "2");     /* duplicate */
    BAD("--scenario", "normal", "--seed", "1", OK3, "--speed");         /* no value  */
    BAD("--scenario", "normal", "--seed", "1", OK3, "extra");           /* stray arg */
    BAD("--run-dir", "r", "--scenario", "normal", OK3);
    BAD("--run-dir", "r", "--seed", "1", OK3);
    BAD("--run-dir", "r", "--speed", "2", OK3);
    BAD("--run-dir", "r", "--events", "e", OK3);
    BAD("--run-dir", "r", "--period-soil", "1000", OK3);
    BAD("--run-dir", "r", "--epoch-real-ns", "5", OK3);
    BAD("--list", "--seed", "1");
    char longp[400];
    memset(longp, 'a', sizeof longp - 1);
    longp[sizeof longp - 1] = '\0';
    BAD("--scenario", "normal", "--seed", "1", "--hours", "1", "--out", longp);
    BAD("--scenario", "normal", "--seed", "1", OK3, "--events", longp);
#undef BAD
#undef OK3

    /* the row cap is checked before anything is written */
    CHECK_EQ_INT(pa(&c, err, sizeof err, "--scenario", "normal", "--seed", "1", "--hours", "9600",
                    "--period-climate", "100", "--out", "o", NULL),
                 0);
    const char *why = simgen_check(&c);
    CHECK(why != NULL && strstr(why, "rows") != NULL);
    CHECK(simgen_estimate_rows(&c) > SIMGEN_MAX_ROWS);
    /* epoch_real_ns + the last t_sample_ns must not overflow */
    CHECK_EQ_INT(pa(&c, err, sizeof err, "--scenario", "normal", "--seed", "1", "--hours", "1",
                    "--epoch-real-ns", "18446744073709551615", "--out", "o", NULL),
                 0);
    CHECK(simgen_check(&c) != NULL);
}

/* ------------------------------------------------------ 2, 3. labels, leakage */

static void test_every_file_labeled_simulated(void)
{
    fresh_dir("sg_label");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "recovery", 7, 12, 60, 1000);
    CHECK_EQ_INT(gen(&c, NULL), 0);
    for (int i = 0; i < N_FILES; i++) {
        char *s = load(c.out_dir, k_files[i]);
        CHECK(s != NULL);
        if (!s)
            continue;
        char *nl = strchr(s, '\n');
        if (nl)
            *nl = '\0';
        if (strncmp(s, "# SIMULATED", 11) != 0) {
            fprintf(stderr, "  %s line 1: %s\n", k_files[i], s);
            CHECK(0);
        }
        free(s);
    }
    int n = load_meas(c.out_dir, g_ma, MAXROWS);
    CHECK(n > 0);
    int not_sim = 0;
    for (int i = 0; i < n; i++)
        not_sim += g_ma[i].m.backend != GH_BACKEND_SIM;
    CHECK_EQ_INT(not_sim, 0);
    /* the backend column says SIMULATED in text, on every row */
    char *s = load(c.out_dir, "measurements.csv"), *cur = s, *line, *f[12];
    int rows = 0, labeled = 0;
    next_line(&cur);
    next_line(&cur);
    while ((line = next_line(&cur)) != NULL) {
        rows++;
        labeled += split(line, f, 12) == 10 && strcmp(f[5], "SIMULATED") == 0;
    }
    CHECK_EQ_INT(labeled, rows);
    free(s);
    char v[64];
    CHECK(meta_get(c.out_dir, "data", v, sizeof v) == 0 && strcmp(v, "SIMULATED") == 0);
    CHECK(meta_get(c.out_dir, "backend", v, sizeof v) == 0 && strcmp(v, "SIMULATED") == 0);
    CHECK(meta_get(c.out_dir, "format", v, sizeof v) == 0 && strcmp(v, SIMGEN_FORMAT) == 0);
    tmp_rm_rf(g_dir);
}

static void test_no_truth_leaks_into_measurements(void)
{
    fresh_dir("sg_leak");
    const char *scn[] = {"dropout", "missing", "stuck", "spike", "drift", "recovery"};
    for (size_t k = 0; k < sizeof scn / sizeof scn[0]; k++) {
        struct simgen_cfg c;
        char name[32];
        SETF(name, "ds_%s", scn[k]);
        make_cfg(&c, name, scn[k], 11, 56, 60, 1000);
        CHECK_EQ_INT(gen(&c, NULL), 0);
        char *s = load(c.out_dir, "measurements.csv");
        CHECK(s != NULL);
        if (!s)
            continue;
        const char *banned[] = {"fault", "true", "event", "unplug", "missing",
                                "stuck", "spike", "drift", "truth"};
        for (size_t b = 0; b < sizeof banned / sizeof banned[0]; b++)
            if (strstr(s, banned[b])) {
                fprintf(stderr, "  %s: measurements.csv contains \"%s\"\n", scn[k], banned[b]);
                CHECK(0);
            }
        free(s);
        int n = load_meas(c.out_dir, g_ma, MAXROWS);
        CHECK(n > 0);
        /* only an unplugged sensor reports FAULT, like a real one would */
        int faults = 0;
        for (int i = 0; i < n; i++)
            faults += g_ma[i].m.status != GH_STATUS_OK;
        if (strcmp(scn[k], "dropout") == 0 || strcmp(scn[k], "recovery") == 0)
            CHECK(faults > 0);
        else
            CHECK_EQ_INT(faults, 0);
    }
    /* truth options never change the measurements */
    struct simgen_cfg a, b;
    make_cfg(&a, "t60", "recovery", 11, 24, 60, 1000);
    make_cfg(&b, "t600", "recovery", 11, 24, 60, 1000);
    b.truth_period_ms = 600000;
    CHECK_EQ_INT(gen(&a, NULL), 0);
    CHECK_EQ_INT(gen(&b, NULL), 0);
    CHECK(same_file(a.out_dir, b.out_dir, "measurements.csv"));
    CHECK(same_file(a.out_dir, b.out_dir, "truth_samples.csv"));
    CHECK(!same_file(a.out_dir, b.out_dir, "truth_env.csv"));
    tmp_rm_rf(g_dir);
}

/* --------------------------------------------------- 4, 5. grid, seq, values */

static void test_grid_seq_and_counts(void)
{
    fresh_dir("sg_grid");
    struct simgen_cfg c;
    /* missing scenario: climate loses ~30 % of samples 14..16 h */
    make_cfg(&c, "ds", "missing", 5, 17, 10, 1000);
    c.period_ms[GH_SENSOR_SOIL] = 3000; /* soil every 30 simulated s */
    struct simgen_stats st;
    CHECK_EQ_INT(gen(&c, &st), 0);
    int n = load_meas(c.out_dir, g_ma, MAXROWS);
    int nt = load_truth(c.out_dir, g_ta, MAXROWS);
    CHECK(n > 0 && nt > 0);
    uint64_t step[3] = {30000, 10000, 10000};
    uint64_t want_slots[3] = {17 * 3600 / 30, 17 * 3600 / 10, 17 * 3600 / 10};
    uint64_t seq[3] = {0, 0, 0}, rows[3] = {0, 0, 0}, slots[3] = {0, 0, 0}, missing[3] = {0, 0, 0};
    int bad_seq = 0, bad_grid = 0, bad_order = 0, bad_ts = 0;
    uint64_t last_t = 0;
    for (int i = 0; i < n; i++) {
        int s = (int)g_ma[i].m.sensor_id;
        bad_seq += g_ma[i].m.seq != seq[s]++;
        bad_grid += g_ma[i].t_ms % step[s] != 0;
        bad_order += g_ma[i].t_ms < last_t;
        /* same simulated time: rows in SOIL, CLIMATE, LIGHT order (as documented) */
        if (i > 0 && g_ma[i].t_ms == last_t)
            bad_order += g_ma[i].m.sensor_id <= g_ma[i - 1].m.sensor_id;
        last_t = g_ma[i].t_ms;
        /* speed 10: wall ns = sim ms * 1e6 / 10 */
        bad_ts += g_ma[i].m.t_sample_ns != g_ma[i].t_ms * 1000000ull / 10;
        rows[s]++;
    }
    for (int i = 0; i < nt; i++) {
        int s = g_ta[i].sensor;
        bad_grid += g_ta[i].t_ms != g_ta[i].slot * step[s] || g_ta[i].slot != slots[s];
        slots[s]++;
        missing[s] += g_ta[i].sent == 0;
    }
    CHECK_EQ_INT(bad_seq, 0);
    CHECK_EQ_INT(bad_grid, 0);
    CHECK_EQ_INT(bad_order, 0);
    CHECK_EQ_INT(bad_ts, 0);
    for (int s = 0; s < 3; s++) {
        CHECK_EQ_INT(slots[s], want_slots[s]);
        CHECK_EQ_INT(rows[s], slots[s] - missing[s]);
        CHECK_EQ_INT(st.slots[s], slots[s]);
        CHECK_EQ_INT(st.records[s], rows[s]);
        CHECK_EQ_INT(st.missing[s], missing[s]);
    }
    CHECK(missing[GH_SENSOR_CLIMATE] > 100 && missing[GH_SENSOR_CLIMATE] < 330); /* ~30 % of 720 */
    CHECK_EQ_INT(missing[GH_SENSOR_SOIL] + missing[GH_SENSOR_LIGHT], 0);
    CHECK_EQ_INT(st.rows_meas, (uint64_t)n);
    CHECK_EQ_INT(st.rows_truth_samples, (uint64_t)nt);
    tmp_rm_rf(g_dir);
}

static void test_rows_equal_simulator(void)
{
    fresh_dir("sg_ref");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "recovery", 99, 48, 60, 1000);
    c.epoch_real_ns = 1765530000000000000ull;
    CHECK_EQ_INT(gen(&c, NULL), 0);
    int n = load_meas(c.out_dir, g_ma, MAXROWS);
    CHECK_EQ_INT(n, 3 * 2880);
    static struct sim ref[3];
    for (int s = 0; s < 3; s++)
        CHECK_EQ_INT(sim_init(&ref[s], "recovery", 99, NULL), 0);
    int bad = 0, bad_ts = 0, bad_enc = 0, faults = 0;
    for (int i = 0; i < n; i++) {
        struct gh_msg want;
        int s = (int)g_ma[i].m.sensor_id;
        CHECK_EQ_INT(sim_measure(&ref[s], (enum gh_sensor)s, (double)g_ma[i].t_ms / 1000.0, &want),
                     1);
        bad += !same_reading(&g_ma[i].m, &want);
        bad_ts += g_ma[i].m.t_sample_ns != c.epoch_real_ns + g_ma[i].t_ms * 1000000ull / 60;
        uint8_t wire[GH_MSG_WIRE_SIZE];
        bad_enc += gh_msg_validate(&g_ma[i].m) != 0 || gh_msg_encode(&g_ma[i].m, wire) != 0;
        faults += g_ma[i].m.status == GH_STATUS_FAULT;
    }
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(bad_ts, 0);
    CHECK_EQ_INT(bad_enc, 0);
    CHECK_EQ_INT(faults, 30); /* light unplugged 10..10.5 h = 30 slots of 60 s */
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------------ 6. equal to the real worker */

#ifdef __linux__
#define MS 1000000ull
#define SEC 1000000000ull
static struct sensor g_s;

/* Drive the real worker core over n slots with a fake clock; the records
 * the test hub receives are returned in out. */
static int run_worker(const char *run_dir, const struct simconf *c, enum gh_sensor id, int n,
                      struct hubstub *h, struct gh_msg *out, int max)
{
    struct sensor_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sensor = id;
    SETF(cfg.run_dir, "%s", run_dir);
    cfg.conf = *c;
    cfg.hb_fd = -1;
    char err[200];
    if (sensor_open(&g_s, &cfg, err, sizeof err) != 0) {
        fprintf(stderr, "  sensor_open: %s\n", err);
        return -1;
    }
    int got = 0;
    struct gh_msg m;
    for (uint64_t k = 0; k < (uint64_t)n; k++) {
        uint64_t mono = c->epoch_mono_ns + k * (uint64_t)c->period_ms[id] * MS;
        uint64_t real = c->epoch_real_ns + k * (uint64_t)c->period_ms[id] * MS + 2 * MS + 7;
        sensor_tick(&g_s, mono, real);
        while (got < max && hub_recv(h, &m, 0) == 1)
            out[got++] = m;
    }
    sensor_close(&g_s, "test");
    while (got < max && hub_recv(h, &m, 50) == 1)
        out[got++] = m;
    return got;
}

static void worker_case(uint32_t speed, int slots, const char *extra_events)
{
    fresh_dir("sg_worker");
    char logs[600], conf_path[600], ev_path[600];
    SETF(logs, "%s/logs", g_dir);
    mkdir(logs, 0755);
    path_of(conf_path, sizeof conf_path, g_dir, "sim.conf");
    path_of(ev_path, sizeof ev_path, g_dir, EVFILE_NAME);
    struct simconf c;
    simconf_defaults(&c);
    SETF(c.scenario, "recovery");
    c.seed = 2026;
    c.speed = speed;
    c.epoch_mono_ns = 1000 * SEC;
    c.epoch_real_ns = 1765530000000000000ull;
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        c.period_ms[i] = 1000;
    CHECK_EQ_INT(simconf_write_atomic(conf_path, &c), 0);
    CHECK_EQ_INT(evfile_create(ev_path), 0);
    if (extra_events) {
        char *copy = strdup(extra_events), *cur = copy, *line;
        while (copy && (line = next_line(&cur)) != NULL) {
            struct sim_event e;
            const char *why;
            CHECK_EQ_INT(evfile_parse_line(line, strlen(line), &e, &why), 0);
            CHECK_EQ_INT(evfile_append(ev_path, &e), 0);
        }
        free(copy);
    }
    struct hubstub h;
    CHECK_EQ_INT(hub_open(&h, g_dir), 0);
    static struct gh_msg got[3][4000];
    int ngot[3];
    for (int s = 0; s < 3; s++)
        ngot[s] = run_worker(g_dir, &c, (enum gh_sensor)s, slots, &h, got[s], 4000);
    hub_close(&h);

    struct simgen_cfg g;
    simgen_defaults(&g);
    g.mode = SIMGEN_MODE_RUN_DIR;
    SETF(g.run_dir, "%s", g_dir);
    g.duration_ms = (uint64_t)slots * 1000ull * speed;
    SETF(g.out_dir, "%s/ds", g_dir);
    CHECK_EQ_INT(gen(&g, NULL), 0);
    int n = load_meas(g.out_dir, g_ma, MAXROWS);
    int idx[3] = {0, 0, 0}, bad = 0, compared = 0, faulty = 0;
    for (int i = 0; i < n; i++) {
        int s = (int)g_ma[i].m.sensor_id;
        if (idx[s] >= ngot[s]) {
            bad++;
            continue;
        }
        const struct gh_msg *w = &got[s][idx[s]++];
        uint64_t slot = g_ma[i].t_ms / (1000ull * speed);
        bad += !same_reading(&g_ma[i].m, w) || w->seq != g_ma[i].m.seq ||
               w->t_sample_ns != g_ma[i].m.t_sample_ns + 2 * MS + 7 ||
               g_ma[i].m.t_sample_ns != c.epoch_real_ns + slot * 1000ull * MS;
        faulty += w->status != GH_STATUS_OK;
        compared++;
    }
    for (int s = 0; s < 3; s++)
        CHECK_EQ_INT(idx[s], ngot[s]); /* every worker record has its row */
    CHECK_EQ_INT(bad, 0);
    CHECK(compared > 3 * slots / 2);
    CHECK(faulty > 0); /* the compared range really contains faults */
    tmp_rm_rf(g_dir);
}

static void test_rows_equal_real_worker(void)
{
    /* speed 1: faults from events.txt inside the first 300 s */
    worker_case(1, 300,
                "unplug LIGHT 50 60 0 0\n"
                "spike SOIL 0 200 5 0.5\n"
                "missing CLIMATE 100 250 0 0.4\n"
                "drift CLIMATE 250 300 30 0\n");
    /* speed 600: the built-in recovery faults (10 h, 20 h, 40 h) */
    worker_case(600, 300, NULL);
}
#endif

/* ----------------------------------------------- 7. real-time vs accelerated */

static void test_realtime_and_accelerated_agree(void)
{
    fresh_dir("sg_speed");
    char ev[600];
    path_of(ev, sizeof ev, g_dir, "ev.txt");
    CHECK_EQ_INT(write_text(ev, "# extra faults inside the first 2 h\n"
                                "spike SOIL 600 3600 40 0.5\n"
                                "drift CLIMATE 1200 5400 2 0\n"
                                "unplug LIGHT 1800 2400 0 0\n"
                                "missing CLIMATE 6000 7000 0 0.5\n"
                                "heat none 0 7200 6 0\n"),
                 0);
    struct simgen_cfg a, b;
    make_cfg(&a, "x1", "normal", 3, 2, 1, 1000);
    make_cfg(&b, "x60", "normal", 3, 2, 60, 1000);
    SETF(a.events_path, "%s", ev);
    SETF(b.events_path, "%s", ev);
    struct simgen_stats sa, sb;
    CHECK_EQ_INT(gen(&a, &sa), 0);
    CHECK_EQ_INT(gen(&b, &sb), 0);
    for (int s = 0; s < 3; s++)
        CHECK_EQ_INT(sa.slots[s], 60 * sb.slots[s]);
    int ta = load_truth(a.out_dir, g_ta, MAXROWS), tb = load_truth(b.out_dir, g_tb, MAXROWS);
    int na = load_meas(a.out_dir, g_ma, MAXROWS), nb = load_meas(b.out_dir, g_mb, MAXROWS);
    CHECK(ta > 0 && tb > 0 && na > 0 && nb > 0);
    /* index A's rows by (sensor, t) through the truth table: A's slot k of
     * sensor s is at t = k * period (speed 1) */
    int bad = 0, matched = 0, missing_both = 0;
    for (int j = 0; j < nb; j++) {
        const struct mrow *r = &g_mb[j];
        int hit = 0;
        for (int i = 0; i < na; i++)
            if (g_ma[i].t_ms == r->t_ms && g_ma[i].m.sensor_id == r->m.sensor_id) {
                hit = 1;
                bad += !same_reading(&g_ma[i].m, &r->m);
                matched++;
                break;
            }
        bad += !hit;
    }
    for (int j = 0; j < tb; j++) {
        const struct trow *t = &g_tb[j];
        int hit = 0;
        for (int i = 0; i < ta; i++)
            if (g_ta[i].t_ms == t->t_ms && g_ta[i].sensor == t->sensor) {
                hit = 1;
                bad += g_ta[i].sent != t->sent || strcmp(g_ta[i].fault, t->fault) != 0 ||
                       !same_d(g_ta[i].soil, t->soil) || !same_d(g_ta[i].temp, t->temp) ||
                       !same_d(g_ta[i].rh, t->rh) || !same_d(g_ta[i].lux, t->lux);
                missing_both += t->sent == 0;
                break;
            }
        bad += !hit;
    }
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(matched, nb);
    CHECK(missing_both > 0); /* a missing sample is missing at both speeds */
    char v[64];
    CHECK(meta_get(b.out_dir, "speed", v, sizeof v) == 0 && strcmp(v, "60") == 0);
    CHECK(meta_get(b.out_dir, "step_ms_climate", v, sizeof v) == 0 && strcmp(v, "60000") == 0);
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------- 8. truth events (hand oracle) */

struct want_ev {
    const char *type, *target;
    double start, end, mag, prob;
};

static void check_events(const char *scenario, const struct want_ev *w, int nw)
{
    struct simgen_cfg c;
    char name[64];
    SETF(name, "ev_%s", scenario);
    make_cfg(&c, name, scenario, 1, 30, 60, 1000); /* 30 h: some windows fall later */
    CHECK_EQ_INT(gen(&c, NULL), 0);
    char *s = load(c.out_dir, "truth_events.csv"), *cur = s, *line, *f[16];
    CHECK(s != NULL);
    int n = 0, lineno = 0;
    while (s && (line = next_line(&cur)) != NULL) {
        if (++lineno == 2)
            CHECK(strcmp(line, "event_id,source,kind,type,target,start_s,end_s,mag,prob,ramp_s,"
                               "in_dataset") == 0);
        if (lineno <= 2)
            continue;
        CHECK_EQ_INT(split(line, f, 16), 11);
        if (n >= nw) {
            n++;
            continue;
        }
        const struct want_ev *e = &w[n];
        int fault = strcmp(e->target, "none") != 0;
        int ok = atoi(f[0]) == n && strcmp(f[1], "scenario") == 0 &&
                 strcmp(f[2], fault ? "fault" : "env") == 0 && strcmp(f[3], e->type) == 0 &&
                 strcmp(f[4], e->target) == 0 && strtod(f[5], NULL) == e->start &&
                 strtod(f[6], NULL) == e->end && strtod(f[7], NULL) == e->mag &&
                 strtod(f[8], NULL) == e->prob && atoi(f[10]) == (e->start < 30 * H);
        double ramp = strtod(f[9], NULL);
        int ramped = strcmp(e->type, "heat") == 0 || strcmp(e->type, "lowlight") == 0 ||
                     strcmp(e->type, "clearsky") == 0 || strcmp(e->type, "dryair") == 0;
        ok = ok && ramp == (ramped ? 1800.0 : 0.0);
        if (!ok) {
            fprintf(stderr, "  %s event %d wrong\n", scenario, n);
            CHECK(0);
        }
        n++;
    }
    CHECK_EQ_INT(n, nw);
    CHECK_EQ_INT(meta_u64(c.out_dir, "events_scenario"), (uint64_t)nw);
    CHECK_EQ_INT(meta_u64(c.out_dir, "events_extra"), 0);
    free(s);
}

static void test_truth_events_match_scenarios(void)
{
    fresh_dir("sg_events");
    check_events("normal", NULL, 0);
    check_events("drought", NULL, 0);
    const struct want_ev heat[] = {{"heat", "none", 33 * H, 43 * H, 10, 0}};
    check_events("heat", heat, 1);
    const struct want_ev low[] = {{"lowlight", "none", 24 * H, 72 * H, 0.15, 0}};
    check_events("lowlight", low, 1);
    const struct want_ev over[] = {{"water", "none", 8 * H, 8 * H + 300, 40, 0},
                                   {"water", "none", 12 * H, 12 * H + 300, 40, 0},
                                   {"water", "none", 16 * H, 16 * H + 300, 40, 0},
                                   {"water", "none", 20 * H, 20 * H + 300, 40, 0},
                                   {"water", "none", 24 * H, 24 * H + 300, 40, 0}};
    check_events("overwater", over, 5);
    const struct want_ev comb[] = {{"heat", "none", 33 * H, 43 * H, 12, 0},
                                   {"clearsky", "none", 33 * H, 43 * H, 0, 0},
                                   {"dryair", "none", 33 * H, 43 * H, 0.6, 0}};
    check_events("combined", comb, 3);
    const struct want_ev drop[] = {{"unplug", "SOIL", 72000, 72600, 0, 0}};
    check_events("dropout", drop, 1);
    const struct want_ev miss[] = {{"missing", "CLIMATE", 14 * H, 16 * H, 0, 0.3}};
    check_events("missing", miss, 1);
    const struct want_ev stuck[] = {{"stuck", "CLIMATE", 26 * H, 32 * H, 0, 0}};
    check_events("stuck", stuck, 1);
    const struct want_ev spike[] = {{"spike", "SOIL", 12 * H, 36 * H, 40, 0.05}};
    check_events("spike", spike, 1);
    const struct want_ev drift[] = {{"drift", "SOIL", 30 * H, 54 * H, 1, 0}};
    check_events("drift", drift, 1);
    const struct want_ev rec[] = {{"unplug", "LIGHT", 10 * H, 10.5 * H, 0, 0},
                                  {"stuck", "SOIL", 20 * H, 26 * H, 0, 0},
                                  {"drift", "CLIMATE", 40 * H, 46 * H, 0.5, 0}};
    check_events("recovery", rec, 3);
    tmp_rm_rf(g_dir);
}

/* ----------------------------------------- 9, 10, 11. boundaries, missing, recovery */

static const struct trow *truth_at(const struct trow *t, int n, int sensor, uint64_t t_ms)
{
    for (int i = 0; i < n; i++)
        if (t[i].sensor == sensor && t[i].t_ms == t_ms)
            return &t[i];
    return NULL;
}

static const struct mrow *meas_at(const struct mrow *m, int n, int sensor, uint64_t t_ms)
{
    for (int i = 0; i < n; i++)
        if ((int)m[i].m.sensor_id == sensor && m[i].t_ms == t_ms)
            return &m[i];
    return NULL;
}

static void test_fault_boundaries_half_open(void)
{
    fresh_dir("sg_bound");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "dropout", 8, 21, 10, 1000);
    c.period_ms[GH_SENSOR_SOIL] = 500; /* soil every 5 simulated s */
    CHECK_EQ_INT(gen(&c, NULL), 0);
    int n = load_meas(c.out_dir, g_ma, MAXROWS), nt = load_truth(c.out_dir, g_ta, MAXROWS);
    CHECK(n > 0 && nt > 0);
    const uint64_t probe[] = {71995000, 72000000, 72595000, 72600000};
    const int in_fault[] = {0, 1, 1, 0};
    for (int i = 0; i < 4; i++) {
        const struct mrow *m = meas_at(g_ma, n, GH_SENSOR_SOIL, probe[i]);
        const struct trow *t = truth_at(g_ta, nt, GH_SENSOR_SOIL, probe[i]);
        CHECK(m != NULL && t != NULL);
        if (!m || !t)
            continue;
        CHECK_EQ_INT(m->m.status, in_fault[i] ? GH_STATUS_FAULT : GH_STATUS_OK);
        CHECK(in_fault[i] ? isnan(m->m.soil_pct) : isfinite(m->m.soil_pct));
        CHECK(strcmp(t->fault, in_fault[i] ? "unplug" : "none") == 0);
        CHECK_EQ_INT(t->fid, in_fault[i] ? 0 : -1);
        CHECK_EQ_INT(t->sent, 1); /* unplug still sends (FAULT records) */
    }
    int faults = 0, labeled = 0;
    for (int i = 0; i < n; i++)
        faults += g_ma[i].m.status == GH_STATUS_FAULT;
    for (int i = 0; i < nt; i++)
        labeled += strcmp(g_ta[i].fault, "none") != 0;
    CHECK_EQ_INT(faults, 120); /* 600 s / 5 s */
    CHECK_EQ_INT(labeled, 120);
    /* the other sensors are never labeled */
    int other = 0;
    for (int i = 0; i < nt; i++)
        other += g_ta[i].sensor != GH_SENSOR_SOIL && strcmp(g_ta[i].fault, "none") != 0;
    CHECK_EQ_INT(other, 0);
    tmp_rm_rf(g_dir);
}

static void test_missing_samples(void)
{
    fresh_dir("sg_missing");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "missing", 21, 17, 10, 1000);
    struct simgen_stats st;
    CHECK_EQ_INT(gen(&c, &st), 0);
    int n = load_meas(c.out_dir, g_ma, MAXROWS), nt = load_truth(c.out_dir, g_ta, MAXROWS);
    CHECK(n > 0 && nt > 0);
    int unsent = 0, bad = 0, window = 0;
    for (int i = 0; i < nt; i++) {
        const struct trow *t = &g_ta[i];
        int in_win = t->sensor == GH_SENSOR_CLIMATE && t->t_ms >= 14 * 3600000ull &&
                     t->t_ms < 16 * 3600000ull;
        window += in_win;
        bad += in_win != (strcmp(t->fault, "missing") == 0);
        if (t->sent == 0) {
            unsent++;
            bad += !in_win;
            bad += meas_at(g_ma, n, t->sensor, t->t_ms) != NULL; /* no row at all */
        } else {
            bad += meas_at(g_ma, n, t->sensor, t->t_ms) == NULL;
        }
    }
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(window, 720);
    CHECK(unsent > 150 && unsent < 290);
    CHECK_EQ_INT((uint64_t)unsent, st.rows_missing);
    CHECK_EQ_INT((uint64_t)unsent, meta_u64(c.out_dir, "rows_missing"));
    /* seq has no gap for missing samples */
    uint64_t seq = 0;
    int gaps = 0;
    for (int i = 0; i < n; i++)
        if (g_ma[i].m.sensor_id == GH_SENSOR_CLIMATE)
            gaps += g_ma[i].m.seq != seq++;
    CHECK_EQ_INT(gaps, 0);
    tmp_rm_rf(g_dir);
}

static void test_recovery_returns_to_clean_readings(void)
{
    fresh_dir("sg_recover");
    struct simgen_cfg r, nrm;
    make_cfg(&r, "rec", "recovery", 77, 48, 60, 1000);
    make_cfg(&nrm, "nrm", "normal", 77, 48, 60, 1000);
    CHECK_EQ_INT(gen(&r, NULL), 0);
    CHECK_EQ_INT(gen(&nrm, NULL), 0);
    int nr = load_meas(r.out_dir, g_ma, MAXROWS), nn = load_meas(nrm.out_dir, g_mb, MAXROWS);
    CHECK_EQ_INT(nr, nn);
    /* each sensor's fault window in recovery (ms) */
    const uint64_t win[3][2] = {{20 * 3600000ull, 26 * 3600000ull},   /* soil stuck     */
                                {40 * 3600000ull, 46 * 3600000ull},   /* climate drift  */
                                {36000000ull, 37800000ull}};          /* light unplug   */
    int outside_bad = 0, inside_diff[3] = {0, 0, 0}, after[3] = {0, 0, 0};
    for (int i = 0; i < nr && i < nn; i++) {
        int s = (int)g_ma[i].m.sensor_id;
        CHECK(g_ma[i].t_ms == g_mb[i].t_ms && s == (int)g_mb[i].m.sensor_id);
        int inside = g_ma[i].t_ms >= win[s][0] && g_ma[i].t_ms < win[s][1];
        if (inside) {
            inside_diff[s] += !same_reading(&g_ma[i].m, &g_mb[i].m);
        } else {
            outside_bad += !same_reading(&g_ma[i].m, &g_mb[i].m) || g_ma[i].m.seq != g_mb[i].m.seq;
            after[s] += g_ma[i].t_ms >= win[s][1];
        }
    }
    CHECK_EQ_INT(outside_bad, 0);
    for (int s = 0; s < 3; s++) {
        CHECK(inside_diff[s] > 0);
        CHECK(after[s] > 0); /* readings after the end exist and are clean */
    }
    CHECK_EQ_INT(inside_diff[GH_SENSOR_LIGHT], 30);
    /* truth labels return to none after each window */
    int nt = load_truth(r.out_dir, g_ta, MAXROWS), bad = 0;
    for (int i = 0; i < nt; i++) {
        int s = g_ta[i].sensor;
        int inside = g_ta[i].t_ms >= win[s][0] && g_ta[i].t_ms < win[s][1];
        bad += inside != (strcmp(g_ta[i].fault, "none") != 0);
    }
    CHECK_EQ_INT(bad, 0);
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------------- 12. truth independence */

static void test_truth_is_independent(void)
{
    fresh_dir("sg_truth");
    struct simgen_cfg c;
    make_cfg(&c, "rec", "recovery", 31, 48, 60, 1000);
    CHECK_EQ_INT(gen(&c, NULL), 0);
    int nt = load_truth(c.out_dir, g_ta, MAXROWS);
    CHECK_EQ_INT(nt, 3 * 2880);
    static struct sim ref;
    CHECK_EQ_INT(sim_init(&ref, "recovery", 31, NULL), 0);
    int bad = 0;
    for (int i = 0; i < nt; i++) {
        struct sim_env e;
        CHECK_EQ_INT(sim_truth_at(&ref, (double)g_ta[i].t_ms / 1000.0, &e), 0);
        bad += !same_d(e.soil_pct, g_ta[i].soil) || !same_d(e.temp_c, g_ta[i].temp) ||
               !same_d(e.rh_pct, g_ta[i].rh) || !same_d(e.lux, g_ta[i].lux);
    }
    CHECK_EQ_INT(bad, 0);
    /* during stuck soil (20..26 h) the reading is frozen but the truth moves */
    double lo = 1e9, hi = -1e9;
    for (int i = 0; i < nt; i++)
        if (g_ta[i].sensor == GH_SENSOR_SOIL && g_ta[i].t_ms >= 20 * 3600000ull &&
            g_ta[i].t_ms < 26 * 3600000ull) {
            lo = fmin(lo, g_ta[i].soil);
            hi = fmax(hi, g_ta[i].soil);
        }
    CHECK(hi - lo > 0.5);

    /* faults change only readings: the true environment equals normal's */
    const char *faulty[] = {"dropout", "stuck", "spike", "drift", "missing"};
    struct simgen_cfg n;
    make_cfg(&n, "normal", "normal", 31, 48, 60, 1000);
    CHECK_EQ_INT(gen(&n, NULL), 0);
    for (int k = 0; k < 5; k++) {
        struct simgen_cfg f;
        make_cfg(&f, faulty[k], faulty[k], 31, 48, 60, 1000);
        CHECK_EQ_INT(gen(&f, NULL), 0);
        CHECK(same_file(n.out_dir, f.out_dir, "truth_env.csv"));
        int nf = load_truth(f.out_dir, g_tb, MAXROWS), nn = load_truth(n.out_dir, g_ta, MAXROWS);
        CHECK_EQ_INT(nf, nn);
        int diff = 0;
        for (int i = 0; i < nf && i < nn; i++)
            diff += !same_d(g_ta[i].soil, g_tb[i].soil) || !same_d(g_ta[i].temp, g_tb[i].temp) ||
                    !same_d(g_ta[i].rh, g_tb[i].rh) || !same_d(g_ta[i].lux, g_tb[i].lux);
        CHECK_EQ_INT(diff, 0);
    }

    /* an environment event does change the truth, only inside its window */
    struct simgen_cfg h;
    make_cfg(&h, "heat", "heat", 31, 48, 60, 1000);
    CHECK_EQ_INT(gen(&h, NULL), 0);
    char *sh = load(h.out_dir, "truth_env.csv"), *sn = load(n.out_dir, "truth_env.csv");
    CHECK(sh && sn);
    char *ch = sh, *cn = sn, *lh, *ln, *fh[8], *fn[8];
    int lineno = 0, hot = 0, same_outside = 0, rows = 0, labeled = 0;
    while (sh && sn && (lh = next_line(&ch)) != NULL && (ln = next_line(&cn)) != NULL) {
        if (++lineno <= 2)
            continue;
        CHECK_EQ_INT(split(lh, fh, 8), 7);
        CHECK_EQ_INT(split(ln, fn, 8), 7);
        uint64_t t = strtoull(fh[0], NULL, 10);
        double th = strtod(fh[1], NULL), tn = strtod(fn[1], NULL);
        rows++;
        if (t >= 35 * 3600000ull && t < 41 * 3600000ull)
            hot += th > tn + 9.0;
        if (t < 33 * 3600000ull || t >= 43 * 3600000ull)
            same_outside += th == tn;
        int in = t >= 33 * 3600000ull && t < 43 * 3600000ull;
        labeled += in == (strcmp(fh[6], "heat") == 0) && strcmp(fn[6], "none") == 0;
    }
    CHECK_EQ_INT(rows, 2880);
    CHECK_EQ_INT(hot, 360);
    CHECK_EQ_INT(same_outside, 2880 - 600);
    CHECK_EQ_INT(labeled, 2880);
    free(sh);
    free(sn);
    tmp_rm_rf(g_dir);
}

/* ----------------------------------------------------- 13. determinism */

static void test_deterministic_and_seed_dependent(void)
{
    fresh_dir("sg_det");
    struct simgen_cfg a, b, c;
    make_cfg(&a, "a", "recovery", 42, 24, 60, 1000);
    make_cfg(&b, "b", "recovery", 42, 24, 60, 1000);
    make_cfg(&c, "c", "recovery", 43, 24, 60, 1000);
    CHECK_EQ_INT(gen(&a, NULL), 0);
    CHECK_EQ_INT(gen(&b, NULL), 0);
    CHECK_EQ_INT(gen(&c, NULL), 0);
    for (int i = 0; i < N_FILES; i++)
        CHECK(same_file(a.out_dir, b.out_dir, k_files[i]));
    CHECK(!same_file(a.out_dir, c.out_dir, "measurements.csv"));
    CHECK(!same_file(a.out_dir, c.out_dir, "truth_env.csv"));
    CHECK(same_file(a.out_dir, c.out_dir, "truth_events.csv"));
    CHECK(same_file(a.out_dir, c.out_dir, "events.txt"));
    tmp_rm_rf(g_dir);
}

/* --------------------------------------------------- 14. offline --events */

static void test_events_file_offline(void)
{
    fresh_dir("sg_evfile");
    char ev[600];
    path_of(ev, sizeof ev, g_dir, "ev.txt");
    CHECK_EQ_INT(write_text(ev, "# gh-events v1: type target start_s end_s mag prob\n"
                                "\n"
                                "# a hand-written comment\n"
                                "heat none 3600 7200 5 0\n"
                                "unplug CLIMATE 600 1200 0 0\n"),
                 0);
    struct simgen_cfg c;
    make_cfg(&c, "ds", "dropout", 4, 3, 10, 1000);
    SETF(c.events_path, "%s", ev);
    struct simgen_stats st;
    CHECK_EQ_INT(gen(&c, &st), 0);
    CHECK_EQ_INT(st.events_scenario, 1);
    CHECK_EQ_INT(st.events_extra, 2);
    char *s = load(c.out_dir, "truth_events.csv");
    CHECK(s && strstr(s, "\n1,events,env,heat,none,3600,7200,5,0,1800,1\n") != NULL);
    CHECK(s && strstr(s, "\n2,events,fault,unplug,CLIMATE,600,1200,0,0,0,1\n") != NULL);
    CHECK(s && strstr(s, "\n0,scenario,fault,unplug,SOIL,72000,72600,0,0,0,0\n") != NULL);
    free(s);
    s = load(c.out_dir, "events.txt");
    CHECK(s && strstr(s, EVFILE_HEADER) != NULL);
    CHECK(s && strstr(s, "heat none 3600 7200 5 0\nunplug CLIMATE 600 1200 0 0\n") != NULL);
    CHECK(s && strstr(s, "comment") == NULL);
    free(s);
    /* regenerate from the dataset's own events.txt: identical dataset */
    struct simgen_cfg r = c;
    SETF(r.out_dir, "%s/again", g_dir);
    SETF(r.events_path, "%s/events.txt", c.out_dir);
    CHECK_EQ_INT(gen(&r, NULL), 0);
    for (int i = 0; i < N_FILES; i++)
        CHECK(same_file(c.out_dir, r.out_dir, k_files[i]));
    char rep[512];
    CHECK(meta_get(c.out_dir, "reproduce", rep, sizeof rep) == 0);
    CHECK(strstr(rep, "--scenario dropout") && strstr(rep, "--seed 4") &&
          strstr(rep, "--events DATASET/events.txt"));

    /* strict offline mode: any bad line refuses the whole dataset */
    const char *bad[] = {"heat none 3600 7200 5\n",                 /* 5 fields        */
                         ("unplug CLIMATE 600 1200 0 0\n"
                          "stuck CLIMATE 900 2000 0 0\n"),          /* overlap         */
                         "heat none 3600 7200 5 0",                 /* no final '\n'   */
                         "# gh-events v2: future\nheat none 1 2 3 0\n", /* version     */
                         "heat none 3600 7200 45 0\n"};             /* too hot         */
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        char p[600];
        SETF(p, "%s/bad%zu.txt", g_dir, k);
        CHECK_EQ_INT(write_text(p, bad[k]), 0);
        struct simgen_cfg b;
        char name[32];
        SETF(name, "bad%zu", k);
        make_cfg(&b, name, "normal", 4, 3, 10, 1000);
        SETF(b.events_path, "%s", p);
        char err[256] = "";
        CHECK_EQ_INT(simgen_generate(&b, NULL, err, sizeof err), -2);
        CHECK(err[0] != '\0');
        CHECK(!exists(b.out_dir));
    }
    struct simgen_cfg m;
    make_cfg(&m, "nofile", "normal", 4, 3, 10, 1000);
    SETF(m.events_path, "%s/does_not_exist.txt", g_dir);
    char err[256];
    CHECK_EQ_INT(simgen_generate(&m, NULL, err, sizeof err), -2);
    CHECK(!exists(m.out_dir));
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------------------- 15. --run-dir */

static void test_run_dir_mode(void)
{
    fresh_dir("sg_rundir");
    char run[160], conf[200], ev[200];
    SETF(run, "%s/run", g_dir);
    mkdir(run, 0755);
    path_of(conf, sizeof conf, run, "sim.conf");
    path_of(ev, sizeof ev, run, EVFILE_NAME);
    struct simconf sc;
    simconf_defaults(&sc);
    SETF(sc.scenario, "normal");
    sc.seed = 555;
    sc.speed = 60;
    sc.epoch_mono_ns = 123456789000ull;
    sc.epoch_real_ns = 1765530000000000000ull;
    sc.period_ms[GH_SENSOR_SOIL] = 2000;
    CHECK_EQ_INT(simconf_write_atomic(conf, &sc), 0);
    CHECK_EQ_INT(evfile_create(ev), 0);
    struct sim_event e1 = {SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 3600, 7200, 0, 0};
    struct sim_event e2 = {SIM_EV_STUCK, GH_SENSOR_LIGHT, 5000, 9000, 0, 0}; /* overlaps e1 */
    CHECK_EQ_INT(evfile_append(ev, &e1), 0);
    CHECK_EQ_INT(tmp_append_file(ev, (const unsigned char *)"bogus line here\n", 16), 0);
    /* e2 must reach the file (the reader's rejection is under test), so it
     * bypasses evfile_append's admission check, which would refuse it. */
    CHECK_EQ_INT(evfile_append(ev, &e2), EVFILE_APPEND_REJECTED);
    CHECK_EQ_INT(evfile_append_raw(ev, &e2), 0);

    struct simgen_cfg c;
    simgen_defaults(&c);
    c.mode = SIMGEN_MODE_RUN_DIR;
    SETF(c.run_dir, "%s", run);
    c.duration_ms = 6 * 3600000ull;
    SETF(c.out_dir, "%s/ds", g_dir);
    struct simgen_stats st;
    CHECK_EQ_INT(gen(&c, &st), 0);
    CHECK_EQ_INT(st.events_extra, 1);
    CHECK_EQ_INT(st.events_invalid, 1);
    CHECK_EQ_INT(st.events_rejected, 1);
    CHECK_EQ_INT(meta_u64(c.out_dir, "events_invalid"), 1);
    CHECK_EQ_INT(meta_u64(c.out_dir, "events_rejected"), 1);
    CHECK_EQ_INT(meta_u64(c.out_dir, "seed"), 555);
    CHECK_EQ_INT(meta_u64(c.out_dir, "speed"), 60);
    CHECK_EQ_INT(meta_u64(c.out_dir, "period_ms_soil"), 2000);
    CHECK_EQ_INT(meta_u64(c.out_dir, "epoch_real_ns"), 1765530000000000000ull);
    char v[64];
    CHECK(meta_get(c.out_dir, "mode", v, sizeof v) == 0 && strcmp(v, "run-dir") == 0);
    char *s = load(c.out_dir, "events.txt");
    CHECK(s && strstr(s, "unplug LIGHT 3600 7200 0 0\n") && !strstr(s, "bogus") &&
          !strstr(s, "stuck"));
    free(s);
    int n = load_meas(c.out_dir, g_ma, MAXROWS);
    CHECK(n > 0);
    int bad_ts = 0;
    for (int i = 0; i < n; i++)
        bad_ts += g_ma[i].m.t_sample_ns != sc.epoch_real_ns + g_ma[i].t_ms * 1000000ull / 60;
    CHECK_EQ_INT(bad_ts, 0);

    /* the same run, regenerated offline from the meta settings and the
     * dataset's events.txt, has identical data files */
    struct simgen_cfg o;
    make_cfg(&o, "offline", "normal", 555, 6, 60, 1000);
    o.period_ms[GH_SENSOR_SOIL] = 2000;
    o.epoch_real_ns = sc.epoch_real_ns;
    SETF(o.events_path, "%s/events.txt", c.out_dir);
    CHECK_EQ_INT(gen(&o, NULL), 0);
    for (int i = 0; i < 5; i++)
        CHECK(same_file(c.out_dir, o.out_dir, k_files[i]));

    /* no events.txt at all is fine (no extra events) */
    CHECK_EQ_INT(unlink(ev), 0);
    SETF(c.out_dir, "%s/noev", g_dir);
    CHECK_EQ_INT(gen(&c, &st), 0);
    CHECK_EQ_INT(st.events_extra, 0);

    /* a sim.conf that is not SIMULATED, or none at all: configuration error */
    CHECK_EQ_INT(write_text(conf, "version=1\nbackend=REPLAY\nscenario=normal\nseed=1\nspeed=1\n"
                                  "epoch_mono_ns=1\nepoch_real_ns=1\n"),
                 0);
    SETF(c.out_dir, "%s/replay", g_dir);
    char err[256] = "";
    CHECK_EQ_INT(simgen_generate(&c, NULL, err, sizeof err), -2);
    CHECK(err[0] != '\0' && !exists(c.out_dir));
    CHECK_EQ_INT(unlink(conf), 0);
    CHECK_EQ_INT(simgen_generate(&c, NULL, err, sizeof err), -2);
    CHECK(!exists(c.out_dir));
    tmp_rm_rf(g_dir);
}

/* ---------------------------------------------------- 16. robust output */

static int leftovers(const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        n += strncmp(e->d_name, prefix, strlen(prefix)) == 0;
    closedir(d);
    return n;
}

static void test_output_is_atomic_and_never_overwrites(void)
{
    fresh_dir("sg_atomic");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "normal", 1, 2, 60, 1000);
    CHECK_EQ_INT(mkdir(c.out_dir, 0755), 0);
    char err[256] = "";
    CHECK_EQ_INT(simgen_generate(&c, NULL, err, sizeof err), -2); /* exists: refused */
    CHECK(strstr(err, "exists") != NULL);
    CHECK_EQ_INT(leftovers(c.out_dir, ""), 2); /* still only . and .. */

    /* parent directory missing: runtime failure, nothing created */
    SETF(c.out_dir, "%s/no/such/dir", g_dir);
    CHECK_EQ_INT(simgen_generate(&c, NULL, err, sizeof err), -1);
    CHECK(!exists(c.out_dir));

    /* a write fails half way (file size limit): -1, and neither the dataset
     * nor its tmp directory is left behind */
    SETF(c.out_dir, "%s/big", g_dir);
    c.duration_ms = 6 * 3600000ull;
    c.speed = 1;
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGXFSZ, SIG_IGN);
        struct rlimit rl = {200000, 200000};
        setrlimit(RLIMIT_FSIZE, &rl);
        log_set_stderr(0);
        char e2[256];
        _exit(simgen_generate(&c, NULL, e2, sizeof e2) == -1 ? 0 : 1);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!exists(c.out_dir));
    CHECK_EQ_INT(leftovers(g_dir, "big"), 0);
    tmp_rm_rf(g_dir);
}

/* -------------------------------------------------------------- 17. meta */

static void test_meta_complete_and_checksums(void)
{
    fresh_dir("sg_meta");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "missing", 12, 17, 10, 1000);
    struct simgen_stats st;
    CHECK_EQ_INT(gen(&c, &st), 0);
    const char *keys[] = {"format", "data", "backend", "generator", "mode", "scenario", "seed",
                          "speed", "duration_ms", "hours", "wall_hours", "period_ms_soil",
                          "period_ms_climate", "period_ms_light", "step_ms_soil", "step_ms_climate",
                          "step_ms_light", "epoch_real_ns", "truth_period_ms", "param_start_hour",
                          "param_t_base_c", "param_soil_k0_pct_h", "param_watering",
                          "param_noise_soil_pct", "events_scenario", "events_extra",
                          "events_invalid", "events_rejected", "rows_measurements", "rows_missing",
                          "rows_truth_samples", "rows_truth_env", "rows_truth_events", "platform",
                          "compiler", "reproducibility", "reproduce", "complete"};
    char v[512];
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (meta_get(c.out_dir, keys[i], v, sizeof v) != 0) {
            fprintf(stderr, "  meta.txt lacks %s\n", keys[i]);
            CHECK(0);
        }
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_measurements"), (uint64_t)count_lines(c.out_dir, "measurements.csv") - 2);
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_truth_samples"), (uint64_t)count_lines(c.out_dir, "truth_samples.csv") - 2);
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_truth_env"), (uint64_t)count_lines(c.out_dir, "truth_env.csv") - 2);
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_truth_events"), (uint64_t)count_lines(c.out_dir, "truth_events.csv") - 2);
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_truth_env"), 17 * 60);
    CHECK_EQ_INT(meta_u64(c.out_dir, "rows_measurements"), st.rows_meas);
    /* checksums and sizes of every other file */
    for (int i = 0; i < N_FILES - 1; i++) {
        char p[700], key[64];
        path_of(p, sizeof p, c.out_dir, k_files[i]);
        unsigned char *buf;
        size_t len;
        CHECK_EQ_INT(tmp_slurp(p, &buf, &len), 0);
        SETF(key, "crc32_%s", k_files[i]);
        CHECK(meta_get(c.out_dir, key, v, sizeof v) == 0);
        char want[16];
        SETF(want, "%08x", (unsigned)gh_crc32(buf, len));
        CHECK(strcmp(v, want) == 0);
        SETF(key, "bytes_%s", k_files[i]);
        CHECK_EQ_INT(meta_u64(c.out_dir, key), (uint64_t)len);
        free(buf);
    }
    /* complete=1 is the very last line */
    char *s = load(c.out_dir, "meta.txt");
    size_t L = s ? strlen(s) : 0;
    CHECK(L > 11 && strcmp(s + L - 11, "complete=1\n") == 0);
    free(s);
    tmp_rm_rf(g_dir);
}

/* ---------------------------------------------------------- 18. row parser */

static void test_row_parser_round_trip_and_rejects(void)
{
    fresh_dir("sg_parse");
    struct simgen_cfg c;
    make_cfg(&c, "ds", "recovery", 3, 48, 60, 1000);
    CHECK_EQ_INT(gen(&c, NULL), 0);
    char *s = load(c.out_dir, "measurements.csv"), *cur = s, *line;
    next_line(&cur);
    next_line(&cur);
    int rows = 0, bad = 0;
    while (s && (line = next_line(&cur)) != NULL) {
        uint64_t t;
        struct gh_msg m;
        const char *why;
        char again[SIMGEN_ROW_MAX];
        if (simgen_parse_meas_row(line, strlen(line), &t, &m, &why) != 0 ||
            simgen_format_meas_row(t, &m, again, sizeof again) < 0 ||
            strncmp(again, line, strlen(line)) != 0 || again[strlen(line)] != '\n')
            bad++;
        rows++;
    }
    CHECK(rows > 0);
    CHECK_EQ_INT(bad, 0);
    free(s);

    const char *good = "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan";
    uint64_t t = 0;
    struct gh_msg m;
    const char *why = NULL;
    CHECK_EQ_INT(simgen_parse_meas_row(good, strlen(good), &t, &m, &why), 0);
    CHECK(t == 60000 && m.sensor_id == GH_SENSOR_CLIMATE && m.seq == 1 && m.temp_c == 21.5);
    const char *rejects[] = {
        "",
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25",            /* 9 fields          */
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan,1",      /* 11 fields         */
        "60000,0,CLIMATE,1,OK,REAL,nan,21.5,60.25,nan",             /* not SIMULATED     */
        "60000,0,CLIMATE,1,OK,REPLAY,nan,21.5,60.25,nan",
        "60000,0,climate,1,OK,SIMULATED,nan,21.5,60.25,nan",        /* case              */
        "60000,0,WIND,1,OK,SIMULATED,nan,21.5,60.25,nan",
        "60000,0,CLIMATE,1,FINE,SIMULATED,nan,21.5,60.25,nan",
        "-1,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan",
        "6e4,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan",
        "60000,0,CLIMATE,x,OK,SIMULATED,nan,21.5,60.25,nan",
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5x,60.25,nan",
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,inf,60.25,nan",
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,,60.25,nan",
        "60000,0,CLIMATE,1,OK,SIMULATED,nan, 21.5,60.25,nan",
        "60000,0,CLIMATE,1,OK,SIMULATED,1,21.5,60.25,nan",           /* soil on CLIMATE   */
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,nan,60.25,nan",          /* OK needs a value  */
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan\r",       /* CR                */
        "60000,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan\n",       /* newline inside    */
        "99999999999999999999,0,CLIMATE,1,OK,SIMULATED,nan,21.5,60.25,nan", /* overflow  */
    };
    for (size_t i = 0; i < sizeof rejects / sizeof rejects[0]; i++) {
        struct gh_msg keep;
        memset(&keep, 0xAB, sizeof keep);
        struct gh_msg out = keep;
        why = NULL;
        if (simgen_parse_meas_row(rejects[i], strlen(rejects[i]), &t, &out, &why) != -1 ||
            why == NULL || memcmp(&out, &keep, sizeof keep) != 0) {
            fprintf(stderr, "  accepted bad row %zu: %s\n", i, rejects[i]);
            CHECK(0);
        }
    }
    /* the formatter refuses a record that is not SIMULATED or not valid */
    char buf[SIMGEN_ROW_MAX];
    struct gh_msg r;
    gh_msg_init(&r, GH_SENSOR_SOIL, GH_BACKEND_REAL);
    r.soil_pct = 40.0;
    CHECK_EQ_INT(simgen_format_meas_row(0, &r, buf, sizeof buf), -1);
    gh_msg_init(&r, GH_SENSOR_SOIL, GH_BACKEND_SIM);
    CHECK_EQ_INT(simgen_format_meas_row(0, &r, buf, sizeof buf), -1); /* OK without value */
    r.soil_pct = 40.0;
    CHECK(simgen_format_meas_row(0, &r, buf, sizeof buf) > 0);
    CHECK_EQ_INT(simgen_format_meas_row(0, &r, buf, 10), -1);           /* too small */
    tmp_rm_rf(g_dir);
}

/* ----------------------------------------- 19. 48 h counts, bounded memory */

static long child_maxrss_after(const struct simgen_cfg *c, struct simgen_stats *st)
{
    int p[2];
    if (pipe(p) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        log_set_stderr(0);
        struct simgen_stats s;
        char err[256];
        int rc = simgen_generate(c, &s, err, sizeof err);
        ssize_t w = write(p[1], &s, sizeof s);
        _exit(rc == 0 && w == (ssize_t)sizeof s ? 0 : 1);
    }
    close(p[1]);
    ssize_t r = read(p[0], st, sizeof *st);
    close(p[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        r != (ssize_t)sizeof *st)
        return -1;
    struct rusage ru;
    getrusage(RUSAGE_CHILDREN, &ru);
    return ru.ru_maxrss; /* the max over all children waited for so far */
}

static void test_48h_counts_and_bounded_memory(void)
{
    fresh_dir("sg_mem");
    struct simgen_cfg small, big;
    make_cfg(&small, "h2", "normal", 9, 2, 1, 1000);
    make_cfg(&big, "h48", "normal", 9, 48, 1, 1000);
    for (int i = 0; i < GH_SENSOR_COUNT; i++) { /* the default worker periods */
        small.period_ms[i] = big.period_ms[i] = i == GH_SENSOR_SOIL ? 5000 : 1000;
    }
    struct simgen_stats s1, s2;
    long rss_small = child_maxrss_after(&small, &s1);
    long rss_big = child_maxrss_after(&big, &s2);
    CHECK(rss_small > 0 && rss_big > 0);
    CHECK_EQ_INT(s2.slots[GH_SENSOR_SOIL], 34560);
    CHECK_EQ_INT(s2.slots[GH_SENSOR_CLIMATE], 172800);
    CHECK_EQ_INT(s2.slots[GH_SENSOR_LIGHT], 172800);
    CHECK_EQ_INT(s2.rows_meas, 380160);
    CHECK_EQ_INT(s2.rows_missing, 0);
    CHECK_EQ_INT(s2.rows_truth_env, 2880);
    CHECK_EQ_INT(meta_u64(big.out_dir, "rows_measurements"), 380160);
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    /* ru_maxrss is in KiB on Linux: 24x more rows, at most 2 MiB more memory */
    fprintf(stderr, "  maxrss: 2 h %ld KiB, 48 h %ld KiB\n", rss_small, rss_big);
    CHECK(rss_big - rss_small <= 2048);
#endif
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------------------ 20. real binary */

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

static void test_real_binary(void)
{
    fresh_dir("sg_bin");
    char tmp[1024], bin[1100];
    SETF(tmp, "%s", g_self);
    char *testdir = dirname(tmp);   /* build/tests or build/asan/tests */
    char *top = dirname(testdir);   /* build or build/asan */
    SETF(bin, "%s/bin/gh_simgen", top);
    CHECK(access(bin, X_OK) == 0);
    char out[700], err[700], ds[700];
    path_of(out, sizeof out, g_dir, "stdout.txt");
    path_of(err, sizeof err, g_dir, "stderr.txt");
    path_of(ds, sizeof ds, g_dir, "ds");

    char *list[] = {"gh_simgen", "--list", NULL};
    CHECK_EQ_INT(run_bin(bin, out, err, list), 0);
    char *s = load(g_dir, "stdout.txt");
    CHECK(s && strstr(s, "SIMULATED") && strstr(s, "dropout") && strstr(s, "recovery"));
    free(s);

    char *none[] = {"gh_simgen", NULL};
    CHECK_EQ_INT(run_bin(bin, out, err, none), 2);
    s = load(g_dir, "stderr.txt");
    CHECK(s && strstr(s, "usage"));
    free(s);

    char *run[] = {"gh_simgen", "--scenario", "dropout", "--seed", "42", "--hours", "21",
                   "--speed", "60", "--out", ds, NULL};
    CHECK_EQ_INT(run_bin(bin, out, err, run), 0);
    s = load(g_dir, "stderr.txt");
    CHECK(s && strstr(s, "[SIMULATED]"));
    free(s);
    s = load(g_dir, "stdout.txt");
    CHECK(s && strstr(s, "SIMULATED") && strstr(s, ds));
    free(s);
    CHECK(exists(ds));
    CHECK_EQ_INT(run_bin(bin, out, err, run), 2); /* exists: refused */

    char *badev[] = {"gh_simgen", "--scenario", "normal", "--seed", "1", "--hours", "1",
                     "--events", "/nonexistent/ev.txt", "--out", out, NULL};
    CHECK_EQ_INT(run_bin(bin, out, err, badev), 2);
    tmp_rm_rf(g_dir);
}

int main(int argc, char **argv)
{
    (void)argc;
    SETF(g_self, "%s", argv[0]);
    log_init("test_simgen", NULL);
    log_set_label("SIMULATED");
    log_set_level(LOG_LVL_ERROR); /* the WARNs for bad event lines are expected */
    RUN(test_args_valid);
    RUN(test_args_invalid);
    RUN(test_every_file_labeled_simulated);
    RUN(test_no_truth_leaks_into_measurements);
    RUN(test_grid_seq_and_counts);
    RUN(test_rows_equal_simulator);
#ifdef __linux__
    RUN(test_rows_equal_real_worker);
#endif
    RUN(test_realtime_and_accelerated_agree);
    RUN(test_truth_events_match_scenarios);
    RUN(test_fault_boundaries_half_open);
    RUN(test_missing_samples);
    RUN(test_recovery_returns_to_clean_readings);
    RUN(test_truth_is_independent);
    RUN(test_deterministic_and_seed_dependent);
    RUN(test_events_file_offline);
    RUN(test_run_dir_mode);
    RUN(test_output_is_atomic_and_never_overwrites);
    RUN(test_meta_complete_and_checksums);
    RUN(test_row_parser_round_trip_and_rejects);
    RUN(test_48h_counts_and_bounded_memory);
    RUN(test_real_binary);
    log_close();
    return TEST_REPORT();
}
