/* simgen.c - gh_simgen: offline SIMULATED dataset generator (B1.3).
 * Owner: Abdullah. Format, grid and rules: include/simgen.h.
 *
 * Structure:
 *   1. argument parsing and checks (strict, no getopt global state);
 *   2. measurements.csv row format and its strict reader (for B3/B5);
 *   3. output files that count bytes and CRC-32 as they are written;
 *   4. the "world": the simulator built exactly like a worker's, from the
 *      scenario + seed + events file (offline) or sim.conf + events.txt
 *      (run dir);
 *   5. the writers, one streaming pass each, in time order;
 *   6. simgen_generate (tmp dir -> fsync -> rename) and simgen_main.
 * The generator itself allocates nothing: every struct is fixed-size, and
 * only stdio's file buffers come from the heap (fopen is checked). */
#include "simgen.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "crc32.h"
#include "evfile.h"
#include "log.h"
#include "sim.h"

#define SIMGEN_VERSION "1"
#define MS_PER_H 3600000.0
#define MAX_DURATION_MS ((uint64_t)(SIM_MAX_T_S * 1000.0))

/* File names inside a dataset; meta.txt is written last. */
enum { F_MEAS, F_TSAMP, F_TEVENTS, F_TENV, F_EVENTS, F_META, F_COUNT };
static const char *const k_file[F_COUNT] = {"measurements.csv", "truth_samples.csv",
                                             "truth_events.csv", "truth_env.csv",
                                             "events.txt",       "meta.txt"};

/* One line per scenario for --list (same order as enum sim_scenario). */
static const char *const k_scn_desc[SIM_SCN_COUNT] = {
    [SIM_SCN_NORMAL] = "owner waters when the soil gets low",
    [SIM_SCN_DROUGHT] = "nobody waters; the soil dries for days",
    [SIM_SCN_HEAT] = "+10 C heat wave, day 2 09:00-19:00",
    [SIM_SCN_LOWLIGHT] = "light cut to 15 % from day 2 on",
    [SIM_SCN_OVERWATER] = "extra 40 % waterings every 4 h on day 1",
    [SIM_SCN_COMBINED] = "heat + clear sky + dry air, nobody waters",
    [SIM_SCN_DROPOUT] = "fault: soil sensor unplugged 10 min at 20:00 day 1",
    [SIM_SCN_MISSING] = "fault: 30 % of climate samples lost, 14-16 h",
    [SIM_SCN_STUCK] = "fault: climate sensor frozen, 26-32 h",
    [SIM_SCN_SPIKE] = "fault: soil +40 % spikes on ~5 % of samples, 12-36 h",
    [SIM_SCN_DRIFT] = "fault: soil reading creeps up 1 %/h, 30-54 h",
    [SIM_SCN_RECOVERY] = "faults: light unplug, soil stuck, climate drift; each recovers",
};

static const char *platform(void)
{
#if defined(__linux__)
#define GH_OS "linux"
#elif defined(__APPLE__)
#define GH_OS "darwin"
#else
#define GH_OS "unknown-os"
#endif
#if defined(__aarch64__)
#define GH_ARCH "aarch64"
#elif defined(__x86_64__)
#define GH_ARCH "x86_64"
#elif defined(__arm__)
#define GH_ARCH "arm"
#else
#define GH_ARCH "unknown-arch"
#endif
    return GH_OS "-" GH_ARCH;
}

static void set_err(char *err, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    if (!err || cap == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

/* ================================================================ 1. args */

void simgen_defaults(struct simgen_cfg *c)
{
    if (!c)
        return;
    memset(c, 0, sizeof *c);
    c->mode = SIMGEN_MODE_OFFLINE;
    c->speed = 1;
    c->period_ms[GH_SENSOR_SOIL] = 5000; /* the simconf_defaults() periods */
    c->period_ms[GH_SENSOR_CLIMATE] = 1000;
    c->period_ms[GH_SENSOR_LIGHT] = 1000;
    c->truth_period_ms = SIMGEN_TRUTH_PERIOD_DEFAULT_MS;
}

/* Plain decimal digits only (no sign, space, fraction or exponent), no
 * overflow. 0 or -1. */
static int parse_u64(const char *s, uint64_t *out)
{
    if (!s || !*s)
        return -1;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

/* Hours: digits with at most one '.', converted to whole milliseconds. */
static int parse_hours_ms(const char *s, uint64_t *out_ms)
{
    if (!s || !*s || strlen(s) > 32)
        return -1;
    int dots = 0, digits = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '.')
            dots++;
        else if (*p >= '0' && *p <= '9')
            digits++;
        else
            return -1;
    }
    if (dots > 1 || digits == 0)
        return -1;
    char *end = NULL;
    errno = 0;
    double h = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || !isfinite(h) || !(h > 0.0))
        return -1;
    double ms = h * MS_PER_H;
    if (ms > (double)MAX_DURATION_MS + 0.5)
        return -1;
    long long r = llround(ms);
    if (r < 1)
        return -1;
    *out_ms = (uint64_t)r;
    return 0;
}

enum opt {
    O_SCENARIO, O_SEED, O_HOURS, O_OUT, O_SPEED, O_P_SOIL, O_P_CLIMATE, O_P_LIGHT, O_EVENTS,
    O_TRUTH, O_EPOCH, O_RUN_DIR, O_LIST, O_HELP, O_COUNT
};
static const struct {
    const char *name;
    int has_value;
} k_opt[O_COUNT] = {
    [O_SCENARIO] = {"--scenario", 1}, [O_SEED] = {"--seed", 1},
    [O_HOURS] = {"--hours", 1},       [O_OUT] = {"--out", 1},
    [O_SPEED] = {"--speed", 1},       [O_P_SOIL] = {"--period-soil", 1},
    [O_P_CLIMATE] = {"--period-climate", 1}, [O_P_LIGHT] = {"--period-light", 1},
    [O_EVENTS] = {"--events", 1},     [O_TRUTH] = {"--truth-period-s", 1},
    [O_EPOCH] = {"--epoch-real-ns", 1}, [O_RUN_DIR] = {"--run-dir", 1},
    [O_LIST] = {"--list", 0},         [O_HELP] = {"--help", 0},
};

static int copy_path(char *dst, size_t cap, const char *v)
{
    size_t n = strlen(v);
    if (n == 0 || n >= cap)
        return -1;
    memcpy(dst, v, n + 1);
    return 0;
}

/* Apply one option's value. NULL, or a reason. */
static const char *apply_opt(int o, const char *v, struct simgen_cfg *c)
{
    uint64_t u;
    switch (o) {
    case O_SCENARIO: {
        enum sim_scenario id;
        if (strlen(v) > SIMCONF_SCENARIO_MAX || sim_scenario_lookup(v, &id) != 0)
            return "unknown scenario (see --list)";
        snprintf(c->scenario, sizeof c->scenario, "%s", v);
        return NULL;
    }
    case O_SEED:
        return parse_u64(v, &c->seed) == 0 ? NULL : "seed must be plain decimal digits (u64)";
    case O_HOURS:
        return parse_hours_ms(v, &c->duration_ms) == 0
                   ? NULL
                   : "hours must be a plain decimal number, > 0 ms and <= 9600 (400 simulated days)";
    case O_OUT:
        return copy_path(c->out_dir, SIMGEN_OUT_MAX, v) == 0 ? NULL : "--out path empty or too long";
    case O_SPEED:
        if (parse_u64(v, &u) != 0 || u < 1 || u > SIMCONF_SPEED_MAX)
            return "speed must be an integer 1..3600";
        c->speed = (uint32_t)u;
        return NULL;
    case O_P_SOIL:
    case O_P_CLIMATE:
    case O_P_LIGHT:
        if (parse_u64(v, &u) != 0 || u < SIMCONF_PERIOD_MIN_MS || u > SIMCONF_PERIOD_MAX_MS)
            return "period must be an integer 100..60000 ms";
        c->period_ms[o == O_P_SOIL ? GH_SENSOR_SOIL
                                   : (o == O_P_CLIMATE ? GH_SENSOR_CLIMATE : GH_SENSOR_LIGHT)] =
            (uint32_t)u;
        return NULL;
    case O_EVENTS:
        return copy_path(c->events_path, sizeof c->events_path, v) == 0
                   ? NULL
                   : "--events path empty or too long";
    case O_TRUTH:
        if (parse_u64(v, &u) != 0 || u < SIMGEN_TRUTH_PERIOD_MIN_MS / 1000 ||
            u > SIMGEN_TRUTH_PERIOD_MAX_MS / 1000)
            return "truth period must be an integer 1..86400 s";
        c->truth_period_ms = u * 1000;
        return NULL;
    case O_EPOCH:
        return parse_u64(v, &c->epoch_real_ns) == 0 ? NULL
                                                     : "epoch must be plain decimal digits (ns)";
    case O_RUN_DIR:
        c->mode = SIMGEN_MODE_RUN_DIR;
        return copy_path(c->run_dir, sizeof c->run_dir, v) == 0 ? NULL
                                                                : "--run-dir path empty or too long";
    default:
        return NULL;
    }
}

int simgen_parse_args(int argc, char **argv, struct simgen_cfg *c, char *err, size_t errcap)
{
    if (!c || argc < 0 || (argc > 0 && !argv)) {
        set_err(err, errcap, "bad arguments");
        return -1;
    }
    simgen_defaults(c);
    unsigned seen = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int o = -1;
        for (int k = 0; k < O_COUNT; k++)
            if (a && strcmp(a, k_opt[k].name) == 0)
                o = k;
        if (o < 0) {
            set_err(err, errcap, "unknown argument \"%.60s\"", a ? a : "(null)");
            return -1;
        }
        if (seen & (1u << o)) {
            set_err(err, errcap, "%s given twice", k_opt[o].name);
            return -1;
        }
        seen |= 1u << o;
        if (!k_opt[o].has_value)
            continue;
        if (i + 1 >= argc || !argv[i + 1]) {
            set_err(err, errcap, "%s needs a value", k_opt[o].name);
            return -1;
        }
        const char *why = apply_opt(o, argv[++i], c);
        if (why) {
            set_err(err, errcap, "%s: %s", k_opt[o].name, why);
            return -1;
        }
    }
    unsigned info = (1u << O_LIST) | (1u << O_HELP);
    if (seen & info) {
        if (seen & ~info) {
            set_err(err, errcap, "--list/--help take no other arguments");
            return -1;
        }
        return 1;
    }
    if (seen & (1u << O_RUN_DIR)) {
        unsigned from_conf = (1u << O_SCENARIO) | (1u << O_SEED) | (1u << O_SPEED) |
                             (1u << O_P_SOIL) | (1u << O_P_CLIMATE) | (1u << O_P_LIGHT) |
                             (1u << O_EVENTS) | (1u << O_EPOCH);
        if (seen & from_conf) {
            set_err(err, errcap, "--run-dir takes scenario, seed, speed, periods, epoch and "
                                 "events from the run directory; do not give them too");
            return -1;
        }
    } else {
        if (!(seen & (1u << O_SCENARIO))) {
            set_err(err, errcap, "--scenario is required (or --run-dir)");
            return -1;
        }
        if (!(seen & (1u << O_SEED))) {
            set_err(err, errcap, "--seed is required (no hidden default seed)");
            return -1;
        }
    }
    if (!(seen & (1u << O_HOURS))) {
        set_err(err, errcap, "--hours is required (simulated hours)");
        return -1;
    }
    if (!(seen & (1u << O_OUT))) {
        set_err(err, errcap, "--out is required (a directory that does not exist yet)");
        return -1;
    }
    return 0;
}

static uint64_t ceil_div(uint64_t a, uint64_t b)
{
    return a / b + (a % b ? 1 : 0);
}

uint64_t simgen_estimate_rows(const struct simgen_cfg *c)
{
    if (!c || c->speed == 0 || c->truth_period_ms == 0)
        return UINT64_MAX;
    uint64_t rows = 0;
    for (int i = 0; i < GH_SENSOR_COUNT; i++) {
        if (c->period_ms[i] == 0)
            return UINT64_MAX;
        uint64_t step = (uint64_t)c->period_ms[i] * c->speed;
        rows += 2 * ceil_div(c->duration_ms, step); /* measurements + truth_samples */
    }
    return rows + ceil_div(c->duration_ms, c->truth_period_ms) + SIM_MAX_EVENTS;
}

/* Checks that hold in both modes. */
static const char *check_common(const struct simgen_cfg *c)
{
    if (c->out_dir[0] == '\0' || strlen(c->out_dir) >= SIMGEN_OUT_MAX)
        return "out_dir empty or too long";
    if (c->duration_ms < 1 || c->duration_ms > MAX_DURATION_MS)
        return "duration must be 1 ms .. 400 simulated days";
    if (c->truth_period_ms < SIMGEN_TRUTH_PERIOD_MIN_MS ||
        c->truth_period_ms > SIMGEN_TRUTH_PERIOD_MAX_MS)
        return "truth period must be 1 s .. 1 day";
    return NULL;
}

/* Everything, once scenario/seed/speed/periods are known. */
static const char *check_full(const struct simgen_cfg *c)
{
    const char *why = check_common(c);
    if (why)
        return why;
    enum sim_scenario id;
    if (sim_scenario_lookup(c->scenario, &id) != 0)
        return "unknown scenario";
    if (c->speed < 1 || c->speed > SIMCONF_SPEED_MAX)
        return "speed must be 1..3600";
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        if (c->period_ms[i] < SIMCONF_PERIOD_MIN_MS || c->period_ms[i] > SIMCONF_PERIOD_MAX_MS)
            return "period must be 100..60000 ms";
    /* largest t_sample_ns = epoch + duration_ms * 1e6 / speed must fit */
    uint64_t span = c->duration_ms * 1000000ull / c->speed; /* <= 3.5e16: no overflow */
    if (c->epoch_real_ns > UINT64_MAX - span)
        return "epoch_real_ns too large: t_sample_ns would overflow";
    if (simgen_estimate_rows(c) > SIMGEN_MAX_ROWS)
        return "dataset would exceed 20000000 rows; shorten --hours or raise the periods/speed";
    return NULL;
}

const char *simgen_check(const struct simgen_cfg *c)
{
    if (!c)
        return "cfg is NULL";
    if (c->mode == SIMGEN_MODE_RUN_DIR)
        return c->run_dir[0] ? check_common(c) : "run_dir is empty";
    if (c->mode != SIMGEN_MODE_OFFLINE)
        return "invalid mode";
    return check_full(c);
}

/* ============================================== 2. measurement rows (CSV) */

/* %.17g round-trips every double; NaN is written "nan". */
static void fmt_d(double v, char *out, size_t cap)
{
    if (isnan(v))
        snprintf(out, cap, "nan");
    else
        snprintf(out, cap, "%.17g", v);
}

/* Shortest text that reads back as exactly v (for the few numbers people
 * read: event windows, parameters). Whole numbers print plainly (72000, not
 * 7.2e+04), like evfile_format_line, so event windows look the same in
 * events.txt and truth_events.csv. */
static void fmt_short(double v, char *out, size_t cap)
{
    if (!isfinite(v)) {
        fmt_d(v, out, cap);
        return;
    }
    if (v == floor(v) && fabs(v) < 1e15) {
        snprintf(out, cap, "%.0f", v);
        return;
    }
    for (int p = 1; p <= 17; p++) {
        snprintf(out, cap, "%.*g", p, v);
        if (strtod(out, NULL) == v)
            return;
    }
}

int simgen_format_meas_row(uint64_t t_sim_ms, const struct gh_msg *m, char *buf, size_t cap)
{
    if (!m || !buf || m->backend != GH_BACKEND_SIM || gh_msg_validate(m) != 0)
        return -1;
    char v[4][32];
    fmt_d(m->soil_pct, v[0], sizeof v[0]);
    fmt_d(m->temp_c, v[1], sizeof v[1]);
    fmt_d(m->rh_pct, v[2], sizeof v[2]);
    fmt_d(m->lux, v[3], sizeof v[3]);
    int n = snprintf(buf, cap, "%" PRIu64 ",%" PRIu64 ",%s,%" PRIu64 ",%s,%s,%s,%s,%s,%s\n",
                     t_sim_ms, m->t_sample_ns, gh_sensor_name(m->sensor_id), m->seq,
                     gh_status_name(m->status), gh_backend_name(m->backend), v[0], v[1], v[2], v[3]);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    return n;
}

/* A value field: "nan", or a finite decimal number with no leading space,
 * no hex, no inf. */
static int parse_value(const char *s, double *out)
{
    if (strcmp(s, "nan") == 0) {
        *out = NAN;
        return 0;
    }
    if (!((*s >= '0' && *s <= '9') || *s == '-'))
        return -1;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.' || *p == 'e' ||
              *p == 'E'))
            return -1;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (!end || *end != '\0' || !isfinite(v))
        return -1;
    *out = v;
    return 0;
}

int simgen_parse_meas_row(const char *line, size_t len, uint64_t *t_sim_ms, struct gh_msg *out,
                          const char **why)
{
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    if (!line || !t_sim_ms || !out) {
        *why = "NULL argument";
        return -1;
    }
    if (len == 0) {
        *why = "empty row";
        return -1;
    }
    if (len >= SIMGEN_ROW_MAX) {
        *why = "row too long";
        return -1;
    }
    char buf[SIMGEN_ROW_MAX];
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\0' || line[i] == '\n' || line[i] == '\r') {
            *why = "control character in row";
            return -1;
        }
        buf[i] = line[i];
    }
    buf[len] = '\0';

    char *f[10];
    int n = 0;
    char *p = buf;
    for (;;) {
        if (n == 10) {
            *why = "more than 10 fields";
            return -1;
        }
        f[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma)
            break;
        *comma = '\0';
        p = comma + 1;
    }
    if (n != 10) {
        *why = "fewer than 10 fields";
        return -1;
    }
    uint64_t t, ts, seq;
    if (parse_u64(f[0], &t) != 0 || parse_u64(f[1], &ts) != 0 || parse_u64(f[3], &seq) != 0) {
        *why = "t_sim_ms, t_sample_ns and seq must be plain decimal digits";
        return -1;
    }
    int sensor = -1, status = -1;
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        if (strcmp(f[2], gh_sensor_name((enum gh_sensor)i)) == 0)
            sensor = i;
    for (int i = 0; i < GH_STATUS_COUNT; i++)
        if (strcmp(f[4], gh_status_name((enum gh_status)i)) == 0)
            status = i;
    if (sensor < 0 || status < 0) {
        *why = "unknown sensor or status name";
        return -1;
    }
    if (strcmp(f[5], gh_backend_name(GH_BACKEND_SIM)) != 0) {
        *why = "backend must be SIMULATED";
        return -1;
    }
    struct gh_msg m;
    gh_msg_init(&m, (enum gh_sensor)sensor, GH_BACKEND_SIM);
    m.status = (enum gh_status)status;
    m.seq = seq;
    m.t_sample_ns = ts;
    if (parse_value(f[6], &m.soil_pct) != 0 || parse_value(f[7], &m.temp_c) != 0 ||
        parse_value(f[8], &m.rh_pct) != 0 || parse_value(f[9], &m.lux) != 0) {
        *why = "a value is not \"nan\" or a finite decimal number";
        return -1;
    }
    if (gh_msg_validate(&m) != 0) {
        *why = "record fails gh_msg_validate (fields do not match sensor/status)";
        return -1;
    }
    *t_sim_ms = t;
    *out = m;
    return 0;
}

/* ===================================================== 3. counted outputs */

struct out {
    FILE *f;
    char path[SIMGEN_PATH_MAX + 96];
    uint32_t crc;
    uint64_t bytes;
};

static void log_file_errno(const char *call, const char *path)
{
    char what[SIMGEN_PATH_MAX + 160];
    snprintf(what, sizeof what, "%s(%s)", call, path);
    log_errno(what);
}

static int out_open(struct out *o, const char *dir, const char *name)
{
    memset(o, 0, sizeof *o);
    snprintf(o->path, sizeof o->path, "%s/%s", dir, name);
    o->f = fopen(o->path, "wx"); /* x: never reuse an existing file */
    if (!o->f) {
        log_file_errno("fopen", o->path);
        return -1;
    }
    return 0;
}

static int out_write(struct out *o, const char *buf, size_t n)
{
    if (fwrite(buf, 1, n, o->f) != n) {
        log_file_errno("fwrite", o->path);
        return -1;
    }
    o->crc = gh_crc32_update(o->crc, buf, n);
    o->bytes += n;
    return 0;
}

static int out_printf(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int out_printf(struct out *o, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof buf) {
        LOG_ERROR("%s: internal error: line longer than %zu bytes", o->path, sizeof buf);
        return -1;
    }
    return out_write(o, buf, (size_t)n);
}

/* Flush, fsync and close. 0, or -1 (logged). The file is closed either way. */
static int out_close(struct out *o)
{
    if (!o->f)
        return 0;
    int rc = 0;
    if (fflush(o->f) != 0) {
        log_file_errno("fflush", o->path);
        rc = -1;
    } else if (fsync(fileno(o->f)) != 0) {
        log_file_errno("fsync", o->path);
        rc = -1;
    }
    if (fclose(o->f) != 0 && rc == 0) {
        log_file_errno("fclose", o->path);
        rc = -1;
    }
    o->f = NULL;
    return rc;
}

/* Error path: close without caring about the data. */
static void out_abort(struct out *o)
{
    if (o->f) {
        fclose(o->f);
        o->f = NULL;
    }
}

/* ============================================================ 4. world */

struct world {
    struct simgen_cfg cfg;     /* resolved: run-dir settings filled in     */
    struct sim base;           /* scenario + extra events, nothing queried */
    size_t n_scn;              /* scenario (built-in) events               */
    size_t n_ev;               /* all events                               */
    struct evfile_stats evst;  /* what reading the events file found       */
    int events_refused;        /* run dir: header of another version       */
    int events_incomplete;     /* run dir: last line without '\n' (ignored) */
};

/* Read the events file into w->base like a worker does. strict: any bad
 * line is a configuration error (offline --events). 0, -1 I/O, -2 config. */
static int load_events(struct world *w, const char *path, int strict, char *err, size_t cap)
{
    static struct evfile ev; /* ~600 bytes; static keeps the stack small */
    if (evfile_init(&ev, path) != 0) {
        set_err(err, cap, "events path too long");
        return -2;
    }
    int rc = evfile_load_sim(&ev, &w->base, w->cfg.scenario, w->cfg.seed);
    if (rc < 0) {
        set_err(err, cap, "sim_init(%s, %" PRIu64 ") failed", w->cfg.scenario, w->cfg.seed);
        return -2;
    }
    if (rc == 1) {
        set_err(err, cap, "could not read %s completely (see log)", path);
        return -1;
    }
    w->evst = ev.st;
    w->events_refused = ev.refused;
    w->events_incomplete = ev.line_len > 0 || ev.skipping;
    if (!strict)
        return 0;
    if (ev.refused) {
        set_err(err, cap, "%s: header names an unsupported version", path);
        return -2;
    }
    if (ev.st.invalid || ev.st.rejected) {
        set_err(err, cap, "%s: %" PRIu64 " invalid and %" PRIu64 " rejected line(s); offline "
                "datasets accept only valid events (see the log for which)", path, ev.st.invalid,
                ev.st.rejected);
        return -2;
    }
    if (w->events_incomplete) {
        set_err(err, cap, "%s: the last line has no newline", path);
        return -2;
    }
    return 0;
}

static int build_world(struct world *w, const struct simgen_cfg *c, char *err, size_t cap)
{
    memset(w, 0, sizeof *w);
    w->cfg = *c;
    char evpath[SIMGEN_PATH_MAX + 32] = "";
    if (c->mode == SIMGEN_MODE_RUN_DIR) {
        char conf[SIMGEN_PATH_MAX + 32], why[200];
        snprintf(conf, sizeof conf, "%s/sim.conf", c->run_dir);
        struct simconf sc;
        if (simconf_load(conf, &sc, why, sizeof why) != 0) {
            set_err(err, cap, "%s: %s", conf, why);
            return -2;
        }
        if (sc.backend != GH_BACKEND_SIM) {
            set_err(err, cap, "%s: backend is not SIMULATED", conf);
            return -2;
        }
        snprintf(w->cfg.scenario, sizeof w->cfg.scenario, "%s", sc.scenario);
        w->cfg.seed = sc.seed;
        w->cfg.speed = sc.speed;
        for (int i = 0; i < GH_SENSOR_COUNT; i++)
            w->cfg.period_ms[i] = sc.period_ms[i];
        w->cfg.epoch_real_ns = sc.epoch_real_ns;
        snprintf(evpath, sizeof evpath, "%s/%s", c->run_dir, EVFILE_NAME);
    }
    const char *why = check_full(&w->cfg);
    if (why) {
        set_err(err, cap, "%s", why);
        return -2;
    }
    if (sim_init(&w->base, w->cfg.scenario, w->cfg.seed, NULL) != 0) {
        set_err(err, cap, "sim_init(%s) failed", w->cfg.scenario);
        return -2;
    }
    enum sim_scenario id;
    sim_scenario_lookup(w->cfg.scenario, &id);
    const struct sim_event *scn;
    w->n_scn = sim_scenario_events(id, &scn);

    int rc = 0;
    if (c->mode == SIMGEN_MODE_RUN_DIR) {
        /* exactly like a worker: a missing events.txt means no events */
        struct stat sb;
        if (stat(evpath, &sb) == 0)
            rc = load_events(w, evpath, 0, err, cap);
        else if (errno != ENOENT) {
            log_file_errno("stat", evpath);
            set_err(err, cap, "cannot stat %s", evpath);
            rc = -1;
        }
    } else if (c->events_path[0]) {
        struct stat sb;
        if (stat(c->events_path, &sb) != 0 || !S_ISREG(sb.st_mode)) {
            set_err(err, cap, "%s: not a readable regular file", c->events_path);
            return -2;
        }
        rc = load_events(w, c->events_path, 1, err, cap);
    }
    if (rc != 0)
        return rc;
    const struct sim_event *all;
    w->n_ev = sim_events(&w->base, &all);
    return 0;
}

/* Index of the fault active on sensor at t_s, or -1. Read from the event
 * table, never from a measurement. */
static int active_fault(const struct sim *s, enum gh_sensor sensor, double t_s)
{
    const struct sim_event *ev;
    size_t n = sim_events(s, &ev);
    for (size_t i = 0; i < n; i++)
        if (sim_event_is_fault(ev[i].type) && ev[i].target == sensor &&
            sim_event_active(&ev[i], t_s))
            return (int)i;
    return -1;
}

/* =========================================================== 5. writers */

/* measurements.csv and truth_samples.csv in one pass: the three sensors'
 * slot grids are merged in time order (ties: SOIL, CLIMATE, LIGHT), as the
 * hub would see them. Each sensor has its own simulator (like a worker);
 * the truth has a separate one. */
static int write_samples(const struct world *w, struct out *meas, struct out *truth,
                         struct simgen_stats *st)
{
    static struct sim msim[GH_SENSOR_COUNT], tsim; /* fixed size, ~1.5 KB each */
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        msim[i] = w->base;
    tsim = w->base;
    const struct simgen_cfg *c = &w->cfg;
    uint64_t step[GH_SENSOR_COUNT], next_k[GH_SENSOR_COUNT] = {0}, seq[GH_SENSOR_COUNT] = {0};
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        step[i] = (uint64_t)c->period_ms[i] * c->speed;

    if (out_printf(meas, "# SIMULATED measurements from gh_simgen: synthesized readings, NOT "
                         "real measurements (analysis input)\n%s\n", SIMGEN_MEAS_HEADER) != 0 ||
        out_printf(truth, "# SIMULATED ground truth from gh_simgen: one row per sampling slot "
                          "(scoring only, never analysis input)\n"
                          "t_sim_ms,sensor,slot,sent,fault,fault_event_id,true_soil_pct,"
                          "true_temp_c,true_rh_pct,true_lux\n") != 0)
        return -1;

    for (;;) {
        int s = -1;
        uint64_t t = 0;
        for (int i = 0; i < GH_SENSOR_COUNT; i++) {
            uint64_t ti = next_k[i] * step[i];
            if (ti < c->duration_ms && (s < 0 || ti < t)) {
                s = i;
                t = ti;
            }
        }
        if (s < 0)
            break;
        uint64_t slot = next_k[s]++;
        double t_s = (double)t / 1000.0;
        enum gh_sensor id = (enum gh_sensor)s;

        struct gh_msg m;
        int rc = sim_measure(&msim[s], id, t_s, &m);
        struct sim_env env;
        if (rc < 0 || sim_truth_at(&tsim, t_s, &env) != 0) {
            LOG_ERROR("internal error: simulator refused %s at t=%.3f s", gh_sensor_name(id), t_s);
            return -1;
        }
        st->slots[s]++;
        if (rc == 1) {
            m.seq = seq[s]++;
            m.t_sample_ns = c->epoch_real_ns + t * 1000000ull / c->speed;
            char row[SIMGEN_ROW_MAX];
            int n = simgen_format_meas_row(t, &m, row, sizeof row);
            if (n < 0) {
                LOG_ERROR("internal error: %s record at t=%.3f s is not valid",
                          gh_sensor_name(id), t_s);
                return -1;
            }
            if (out_write(meas, row, (size_t)n) != 0)
                return -1;
            st->records[s]++;
            st->rows_meas++;
        } else {
            /* missing sample: no measurement row, no seq (as in the live system) */
            st->missing[s]++;
            st->rows_missing++;
        }
        int fid = active_fault(&w->base, id, t_s);
        const struct sim_event *ev;
        sim_events(&w->base, &ev);
        char v[4][32];
        fmt_d(env.soil_pct, v[0], sizeof v[0]);
        fmt_d(env.temp_c, v[1], sizeof v[1]);
        fmt_d(env.rh_pct, v[2], sizeof v[2]);
        fmt_d(env.lux, v[3], sizeof v[3]);
        if (out_printf(truth, "%" PRIu64 ",%s,%" PRIu64 ",%d,%s,%d,%s,%s,%s,%s\n", t,
                       gh_sensor_name(id), slot, rc == 1, fid < 0 ? "none" : sim_event_name(ev[fid].type),
                       fid, v[0], v[1], v[2], v[3]) != 0)
            return -1;
        st->rows_truth_samples++;
    }
    return 0;
}

/* truth_env.csv: the true environment on the fixed truth grid, plus the
 * names of the environment events active at that moment. */
static int write_env(const struct world *w, struct out *o, struct simgen_stats *st)
{
    static struct sim esim;
    esim = w->base;
    const struct sim_event *ev;
    size_t n_ev = sim_events(&w->base, &ev);
    if (out_printf(o, "# SIMULATED true environment from gh_simgen (scoring and plots only)\n"
                      "t_sim_ms,temp_c,rh_pct,lux,soil_pct,vpd_kpa,active_env\n") != 0)
        return -1;
    for (uint64_t t = 0; t < w->cfg.duration_ms; t += w->cfg.truth_period_ms) {
        double t_s = (double)t / 1000.0;
        struct sim_env e;
        if (sim_truth_at(&esim, t_s, &e) != 0) {
            LOG_ERROR("internal error: sim_truth_at(t=%.3f s) failed", t_s);
            return -1;
        }
        char act[SIM_MAX_EVENTS * 12 + 8] = "";
        size_t len = 0;
        for (size_t i = 0; i < n_ev; i++) {
            if (sim_event_is_fault(ev[i].type) || !sim_event_active(&ev[i], t_s))
                continue;
            int k = snprintf(act + len, sizeof act - len, "%s%s", len ? ";" : "",
                             sim_event_name(ev[i].type));
            if (k > 0 && (size_t)k < sizeof act - len)
                len += (size_t)k;
        }
        char v[5][32];
        fmt_d(e.temp_c, v[0], sizeof v[0]);
        fmt_d(e.rh_pct, v[1], sizeof v[1]);
        fmt_d(e.lux, v[2], sizeof v[2]);
        fmt_d(e.soil_pct, v[3], sizeof v[3]);
        fmt_d(e.vpd_kpa, v[4], sizeof v[4]);
        if (out_printf(o, "%" PRIu64 ",%s,%s,%s,%s,%s,%s\n", t, v[0], v[1], v[2], v[3], v[4],
                       len ? act : "none") != 0)
            return -1;
        st->rows_truth_env++;
    }
    return 0;
}

static int is_ramped(enum sim_ev_type t)
{
    return t == SIM_EV_HEAT || t == SIM_EV_LOWLIGHT || t == SIM_EV_CLEARSKY || t == SIM_EV_DRYAIR;
}

/* truth_events.csv: every event in effect, in table order (= the order the
 * simulator applies them). */
static int write_events_truth(const struct world *w, struct out *o, struct simgen_stats *st)
{
    const struct sim_event *ev;
    size_t n = sim_events(&w->base, &ev);
    if (out_printf(o, "# SIMULATED event windows from gh_simgen (scoring only); times are "
                      "simulated seconds since t = 0, windows [start_s, end_s)\n"
                      "event_id,source,kind,type,target,start_s,end_s,mag,prob,ramp_s,"
                      "in_dataset\n") != 0)
        return -1;
    for (size_t i = 0; i < n; i++) {
        const struct sim_event *e = &ev[i];
        double ramp = 0.0;
        if (is_ramped(e->type)) {
            ramp = SIM_EV_RAMP_S;
            if (e->end_s - e->start_s < 2.0 * ramp)
                ramp = 0.5 * (e->end_s - e->start_s);
        }
        char a[32], b[32], m[32], p[32], r[32];
        fmt_short(e->start_s, a, sizeof a);
        fmt_short(e->end_s, b, sizeof b);
        fmt_short(e->mag, m, sizeof m);
        fmt_short(e->prob, p, sizeof p);
        fmt_short(ramp, r, sizeof r);
        int fault = sim_event_is_fault(e->type);
        if (out_printf(o, "%zu,%s,%s,%s,%s,%s,%s,%s,%s,%s,%d\n", i,
                       i < w->n_scn ? "scenario" : "events", fault ? "fault" : "env",
                       sim_event_name(e->type), fault ? gh_sensor_name(e->target) : "none", a, b,
                       m, p, r, e->start_s < (double)w->cfg.duration_ms / 1000.0) != 0)
            return -1;
        st->rows_truth_events++;
    }
    return 0;
}

/* events.txt: the extra (non-scenario) events, canonical lines, so the
 * dataset can be regenerated with --events. */
static int write_events_copy(const struct world *w, struct out *o)
{
    const struct sim_event *ev;
    size_t n = sim_events(&w->base, &ev);
    if (out_printf(o, "# SIMULATED extra events applied by gh_simgen (scenario events not "
                      "included); reuse with --events\n%s", EVFILE_HEADER) != 0)
        return -1;
    for (size_t i = w->n_scn; i < n; i++) {
        char line[EVFILE_LINE_MAX + 2];
        int len = evfile_format_line(&ev[i], line, sizeof line);
        if (len < 0) {
            LOG_ERROR("internal error: event %zu cannot be formatted", i);
            return -1;
        }
        if (out_write(o, line, (size_t)len) != 0)
            return -1;
    }
    return 0;
}

static int write_meta(const struct world *w, const struct out files[F_COUNT],
                      const struct simgen_stats *st, struct out *o)
{
    const struct simgen_cfg *c = &w->cfg;
    const struct sim_params *p = &w->base.p;
    static const char *const lname[GH_SENSOR_COUNT] = {"soil", "climate", "light"};
    char hours[32], wall[32];
    fmt_short((double)c->duration_ms / MS_PER_H, hours, sizeof hours);
    fmt_short((double)c->duration_ms / MS_PER_H / c->speed, wall, sizeof wall);
    int rc = 0;
    rc |= out_printf(o, "# SIMULATED dataset metadata (gh_simgen): synthesized data, NOT real "
                        "measurements\n");
    rc |= out_printf(o, "format=%s\ndata=SIMULATED\nbackend=SIMULATED\ngenerator=gh_simgen %s\n",
                     SIMGEN_FORMAT, SIMGEN_VERSION);
    rc |= out_printf(o, "mode=%s\nscenario=%s\nseed=%" PRIu64 "\nspeed=%u\n",
                     c->mode == SIMGEN_MODE_RUN_DIR ? "run-dir" : "offline", c->scenario, c->seed,
                     c->speed);
    rc |= out_printf(o, "duration_ms=%" PRIu64 "\nhours=%s\nwall_hours=%s\n", c->duration_ms, hours,
                     wall);
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        rc |= out_printf(o, "period_ms_%s=%u\nstep_ms_%s=%" PRIu64 "\n", lname[i], c->period_ms[i],
                         lname[i], (uint64_t)c->period_ms[i] * c->speed);
    rc |= out_printf(o, "epoch_real_ns=%" PRIu64 "\ntruth_period_ms=%" PRIu64 "\n",
                     c->epoch_real_ns, c->truth_period_ms);
    const struct {
        const char *name;
        double v;
    } prm[] = {
        {"start_hour", p->start_hour},       {"t_base_c", p->t_base_c},
        {"t_amp_c", p->t_amp_c},             {"t_weather_c", p->t_weather_c},
        {"rh_base_pct", p->rh_base_pct},     {"lux_max", p->lux_max},
        {"cloud_min", p->cloud_min},         {"soil_start_pct", p->soil_start_pct},
        {"soil_k0_pct_h", p->soil_k0_pct_h}, {"water_trigger_pct", p->water_trigger_pct},
        {"water_amount_pct", p->water_amount_pct}, {"water_duration_s", p->water_duration_s},
        {"noise_temp_c", p->noise_temp_c},   {"noise_rh_pct", p->noise_rh_pct},
        {"noise_lux_frac", p->noise_lux_frac}, {"noise_lux_abs", p->noise_lux_abs},
        {"noise_soil_pct", p->noise_soil_pct},
    };
    for (size_t i = 0; i < sizeof prm / sizeof prm[0]; i++) {
        char v[32];
        fmt_short(prm[i].v, v, sizeof v);
        rc |= out_printf(o, "param_%s=%s\n", prm[i].name, v);
    }
    rc |= out_printf(o, "param_watering=%d\n", p->watering);
    rc |= out_printf(o, "events_scenario=%" PRIu64 "\nevents_extra=%" PRIu64
                        "\nevents_invalid=%" PRIu64 "\nevents_rejected=%" PRIu64
                        "\nevents_file_refused=%d\nevents_incomplete_tail=%d\n",
                     st->events_scenario, st->events_extra, st->events_invalid,
                     st->events_rejected, w->events_refused, w->events_incomplete);
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        rc |= out_printf(o, "slots_%s=%" PRIu64 "\nrecords_%s=%" PRIu64 "\nmissing_%s=%" PRIu64 "\n",
                         lname[i], st->slots[i], lname[i], st->records[i], lname[i], st->missing[i]);
    rc |= out_printf(o, "rows_measurements=%" PRIu64 "\nrows_missing=%" PRIu64
                        "\nrows_truth_samples=%" PRIu64 "\nrows_truth_env=%" PRIu64
                        "\nrows_truth_events=%" PRIu64 "\n",
                     st->rows_meas, st->rows_missing, st->rows_truth_samples, st->rows_truth_env,
                     st->rows_truth_events);
    for (int i = 0; i < F_META; i++)
        rc |= out_printf(o, "crc32_%s=%08x\nbytes_%s=%" PRIu64 "\n", k_file[i],
                         (unsigned)files[i].crc, k_file[i], files[i].bytes);
    rc |= out_printf(o, "platform=%s\ncompiler=%s\n", platform(),
#ifdef __VERSION__
                     __VERSION__
#else
                     "unknown"
#endif
    );
    rc |= out_printf(o, "reproducibility=bit-identical only with the same build and platform "
                        "(compiler, flags, libm)\n");
    rc |= out_printf(o, "reproduce=gh_simgen --scenario %s --seed %" PRIu64 " --hours %s --speed %u "
                        "--period-soil %u --period-climate %u --period-light %u "
                        "--truth-period-s %" PRIu64 " --epoch-real-ns %" PRIu64 "%s --out NEW_DIR\n",
                     c->scenario, c->seed, hours, c->speed, c->period_ms[GH_SENSOR_SOIL],
                     c->period_ms[GH_SENSOR_CLIMATE], c->period_ms[GH_SENSOR_LIGHT],
                     c->truth_period_ms / 1000, c->epoch_real_ns,
                     st->events_extra ? " --events DATASET/events.txt" : "");
    rc |= out_printf(o, "complete=1\n");
    return rc ? -1 : 0;
}

/* ============================================== 6. generate, process */

static void remove_tmp(const char *tmp)
{
    for (int i = 0; i < F_COUNT; i++) {
        char p[SIMGEN_PATH_MAX + 96];
        snprintf(p, sizeof p, "%s/%s", tmp, k_file[i]);
        if (unlink(p) != 0 && errno != ENOENT)
            log_file_errno("unlink", p);
    }
    if (rmdir(tmp) != 0 && errno != ENOENT)
        log_file_errno("rmdir", tmp);
}

static int fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        log_file_errno("open", dir);
        return -1;
    }
    int rc = 0;
    if (fsync(fd) != 0) {
        log_file_errno("fsync", dir);
        rc = -1;
    }
    if (close(fd) != 0) {
        log_file_errno("close", dir);
        rc = -1;
    }
    return rc;
}

int simgen_generate(const struct simgen_cfg *c, struct simgen_stats *st_out, char *err,
                    size_t errcap)
{
    set_err(err, errcap, "%s", "");
    const char *why = simgen_check(c);
    if (why) {
        set_err(err, errcap, "%s", why);
        return -2;
    }
    static struct world w; /* fixed size; static keeps the stack small */
    int rc = build_world(&w, c, err, errcap);
    if (rc != 0)
        return rc;

    struct stat sb;
    if (lstat(c->out_dir, &sb) == 0) {
        set_err(err, errcap, "%s already exists; gh_simgen never overwrites a dataset", c->out_dir);
        return -2;
    }
    if (errno != ENOENT) {
        log_file_errno("lstat", c->out_dir);
        set_err(err, errcap, "cannot check %s", c->out_dir);
        return -1;
    }
    /* out_dir < SIMGEN_OUT_MAX, so tmp and every path inside it fit */
    char tmp[SIMGEN_PATH_MAX + 32];
    snprintf(tmp, sizeof tmp, "%s.tmp-%ld", c->out_dir, (long)getpid());
    if (mkdir(tmp, 0755) != 0) {
        log_file_errno("mkdir", tmp);
        set_err(err, errcap, "cannot create %s", tmp);
        return -1;
    }

    struct simgen_stats st;
    memset(&st, 0, sizeof st);
    st.events_scenario = w.n_scn;
    st.events_extra = w.n_ev - w.n_scn;
    st.events_invalid = w.evst.invalid;
    st.events_rejected = w.evst.rejected;

    struct out o[F_COUNT];
    memset(o, 0, sizeof o);
    int ok = 1;
    for (int i = 0; i < F_META && ok; i++)
        ok = out_open(&o[i], tmp, k_file[i]) == 0;
    ok = ok && write_samples(&w, &o[F_MEAS], &o[F_TSAMP], &st) == 0;
    ok = ok && write_events_truth(&w, &o[F_TEVENTS], &st) == 0;
    ok = ok && write_env(&w, &o[F_TENV], &st) == 0;
    ok = ok && write_events_copy(&w, &o[F_EVENTS]) == 0;
    for (int i = 0; i < F_META; i++)
        ok = (out_close(&o[i]) == 0) && ok; /* close every file, even after a failure */
    ok = ok && out_open(&o[F_META], tmp, k_file[F_META]) == 0;
    ok = ok && write_meta(&w, o, &st, &o[F_META]) == 0;
    ok = (out_close(&o[F_META]) == 0) && ok;
    ok = ok && fsync_dir(tmp) == 0;
    if (ok && rename(tmp, c->out_dir) != 0) {
        log_file_errno("rename", tmp);
        ok = 0;
    }
    if (!ok) {
        for (int i = 0; i < F_COUNT; i++)
            out_abort(&o[i]);
        remove_tmp(tmp);
        set_err(err, errcap, "writing the dataset failed (see log); nothing was left behind");
        return -1;
    }
    /* make the new directory entry durable */
    char parent[SIMGEN_PATH_MAX];
    snprintf(parent, sizeof parent, "%s", c->out_dir);
    if (fsync_dir(dirname(parent)) != 0) {
        set_err(err, errcap, "dataset %s written, but its parent directory could not be "
                             "fsynced (see log)", c->out_dir);
        return -1;
    }
    if (st_out)
        *st_out = st;
    return 0;
}

static void usage(FILE *f)
{
    fprintf(f,
            "usage: gh_simgen --scenario NAME --seed N --hours H --out DIR\n"
            "                 [--speed S] [--period-soil MS] [--period-climate MS]\n"
            "                 [--period-light MS] [--events FILE] [--truth-period-s S]\n"
            "                 [--epoch-real-ns NS]\n"
            "       gh_simgen --run-dir RUN --hours H --out DIR [--truth-period-s S]\n"
            "       gh_simgen --list\n"
            "Writes a SIMULATED dataset (synthesized, NOT real measurements) into DIR:\n"
            "measurements.csv (analysis input) and separate ground truth. --hours is\n"
            "simulated hours. Exit: 0 ok, 1 I/O failure, 2 usage/configuration error.\n");
}

static int list_scenarios(void)
{
    printf("# SIMULATED scenarios (gh_simgen): synthesized data, NOT real measurements\n");
    for (int i = 0; i < SIM_SCN_COUNT; i++)
        printf("%-10s %s\n", sim_scenario_name((enum sim_scenario)i),
               k_scn_desc[i] ? k_scn_desc[i] : "");
    if (fflush(stdout) != 0) {
        log_errno("fflush(stdout)");
        return SIMGEN_EXIT_FAILURE;
    }
    return SIMGEN_EXIT_OK;
}

int simgen_main(int argc, char **argv)
{
    log_init("simgen", NULL);
    log_set_label("SIMULATED");
    static struct simgen_cfg c;
    char err[512];
    int rc = simgen_parse_args(argc, argv, &c, err, sizeof err);
    if (rc < 0) {
        fprintf(stderr, "gh_simgen: %s\n", err);
        usage(stderr);
        log_close();
        return SIMGEN_EXIT_USAGE;
    }
    if (rc == 1) { /* --help: usage and scenarios; --list: scenarios only */
        if (strcmp(argv[1], "--help") == 0)
            usage(stdout);
        int x = list_scenarios();
        log_close();
        return x;
    }
    const char *why = simgen_check(&c);
    if (why) {
        fprintf(stderr, "gh_simgen: %s\n", why);
        log_close();
        return SIMGEN_EXIT_USAGE;
    }
    if (c.mode == SIMGEN_MODE_RUN_DIR)
        LOG_INFO("generating SIMULATED dataset from run dir %s into %s", c.run_dir, c.out_dir);
    else
        LOG_INFO("generating SIMULATED dataset: scenario=%s seed=%" PRIu64 " speed=%u into %s",
                 c.scenario, c.seed, c.speed, c.out_dir);
    struct simgen_stats st;
    rc = simgen_generate(&c, &st, err, sizeof err);
    if (rc != 0) {
        LOG_ERROR("%s", err);
        log_close();
        return rc == -2 ? SIMGEN_EXIT_USAGE : SIMGEN_EXIT_FAILURE;
    }
    printf("[SIMULATED] dataset written to %s: %" PRIu64 " measurement rows (%" PRIu64
           " missing samples), %" PRIu64 " truth sample rows, %" PRIu64 " truth env rows, %" PRIu64
           " events\n",
           c.out_dir, st.rows_meas, st.rows_missing, st.rows_truth_samples, st.rows_truth_env,
           st.rows_truth_events);
    if (fflush(stdout) != 0) {
        log_errno("fflush(stdout)");
        log_close();
        return SIMGEN_EXIT_FAILURE;
    }
    LOG_INFO("done: %" PRIu64 " measurement rows, %" PRIu64 " missing samples", st.rows_meas,
             st.rows_missing);
    log_close();
    return SIMGEN_EXIT_OK;
}
