/* replay.c - gh_analyze: replay a SIMULATED gh_simgen dataset through the
 * real analysis pipeline and write its decisions as CSV. See areplay.h.
 * Owner: Abdullah. Reads ONLY measurements.csv and whitelisted meta.txt
 * keys: the ground truth stays invisible to the analysis. */
#include "areplay.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "analysis.h"
#include "log.h"
#include "simgen.h"

#define NS_PER_S 1000000000ull

static void seterr(char *err, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void seterr(char *err, size_t cap, const char *fmt, ...)
{
    if (!err || cap == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------- arguments */

void areplay_defaults(struct areplay_cfg *c)
{
    memset(c, 0, sizeof *c);
    c->every_s = 60;
}

static int copy_path(char *dst, const char *src, const char *what, char *err, size_t cap)
{
    size_t n = strlen(src);
    if (n == 0 || n >= AREPLAY_PATH_MAX) {
        seterr(err, cap, "%s: empty or longer than %d characters", what, AREPLAY_PATH_MAX - 1);
        return -1;
    }
    memcpy(dst, src, n + 1);
    return 0;
}

int areplay_parse_args(int argc, char **argv, struct areplay_cfg *c, char *err, size_t errcap)
{
    areplay_defaults(c);
    int have_ds = 0, have_out = 0, have_every = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0)
            return 1;
        if (strcmp(a, "--verbose") == 0) {
            c->verbose = 1;
            continue;
        }
        int is_ds = strcmp(a, "--dataset") == 0, is_out = strcmp(a, "--out") == 0;
        int is_every = strcmp(a, "--every-s") == 0;
        if (!is_ds && !is_out && !is_every) {
            seterr(err, errcap, "unknown option '%s'", a);
            return -1;
        }
        if (i + 1 >= argc) {
            seterr(err, errcap, "%s needs a value", a);
            return -1;
        }
        const char *v = argv[++i];
        if ((is_ds && have_ds++) || (is_out && have_out++) || (is_every && have_every++)) {
            seterr(err, errcap, "%s given twice", a);
            return -1;
        }
        if (is_ds && copy_path(c->dataset, v, "--dataset", err, errcap) != 0)
            return -1;
        if (is_out && copy_path(c->out, v, "--out", err, errcap) != 0)
            return -1;
        if (is_every) {
            char *end = NULL;
            errno = 0;
            unsigned long n = strtoul(v, &end, 10);
            if (errno || !end || *end || v[0] < '0' || v[0] > '9' || n < 1 || n > 86400) {
                seterr(err, errcap, "--every-s must be an integer 1..86400");
                return -1;
            }
            c->every_s = (uint32_t)n;
        }
    }
    if (!have_ds) {
        seterr(err, errcap, "--dataset DIR is required");
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------- meta.txt */

struct meta {
    int format_ok, backend_ok, complete;
    uint32_t speed;
    uint32_t period_ms[GH_SENSOR_COUNT];
    uint64_t epoch_ns;
    int have_epoch;
};

static int parse_u64(const char *s, uint64_t *out)
{
    if (!s[0] || s[0] < '0' || s[0] > '9')
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end)
        return -1;
    *out = v;
    return 0;
}

/* Reads meta.txt, keeping only the whitelisted keys (areplay.h). */
static int read_meta(const char *dir, struct meta *m, char *err, size_t cap)
{
    memset(m, 0, sizeof *m);
    char path[AREPLAY_PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/meta.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) {
        seterr(err, cap, "cannot open %s: %s", path, strerror(errno));
        return -2;
    }
    char line[1024];
    int rc = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq)
            continue;
        *eq = '\0';
        const char *k = line, *v = eq + 1;
        uint64_t n = 0;
        if (strcmp(k, "format") == 0)
            m->format_ok = strcmp(v, SIMGEN_FORMAT) == 0;
        else if (strcmp(k, "backend") == 0)
            m->backend_ok = strcmp(v, "SIMULATED") == 0;
        else if (strcmp(k, "complete") == 0)
            m->complete = strcmp(v, "1") == 0;
        else if (strcmp(k, "speed") == 0) {
            if (parse_u64(v, &n) != 0 || n < 1 || n > 3600)
                rc = -1;
            m->speed = (uint32_t)n;
        } else if (strcmp(k, "epoch_real_ns") == 0) {
            if (parse_u64(v, &m->epoch_ns) != 0)
                rc = -1;
            m->have_epoch = 1;
        } else {
            static const char *const pk[GH_SENSOR_COUNT] = {"period_ms_soil", "period_ms_climate",
                                                            "period_ms_light"};
            for (int s = 0; s < GH_SENSOR_COUNT; s++)
                if (strcmp(k, pk[s]) == 0) {
                    if (parse_u64(v, &n) != 0 || n < 100 || n > 60000)
                        rc = -1;
                    m->period_ms[s] = (uint32_t)n;
                }
        }
        /* every other key (scenario, events, truth, params) is ignored */
    }
    int rerr = ferror(f);
    fclose(f);
    if (rerr) {
        seterr(err, cap, "read error in %s", path);
        return -2;
    }
    if (rc != 0 || !m->format_ok || !m->backend_ok || !m->complete || !m->speed || !m->have_epoch ||
        !m->period_ms[0] || !m->period_ms[1] || !m->period_ms[2]) {
        seterr(err, cap,
               "%s: not a complete SIMULATED %s dataset (need format backend=SIMULATED speed "
               "period_ms_* epoch_real_ns complete=1)",
               path, SIMGEN_FORMAT);
        return -2;
    }
    return 0;
}

/* ---------------------------------------------------------------- output */

struct out {
    FILE *f;
    int failed;
    uint64_t epoch_ns;
    uint32_t speed;
    struct gh_report last;
    enum gh_input_state last_in[GH_SENSOR_COUNT];
    int have_last;
    uint64_t next_emit_ms;
    uint64_t rows;
};

static void emit(struct out *o, uint64_t tick_ns, const struct gh_report *r,
                 const enum gh_input_state in[GH_SENSOR_COUNT])
{
    uint64_t t_ms = (tick_ns - o->epoch_ns) / 1000000ull * o->speed;
    int n = fprintf(o->f, "%" PRIu64 ",%" PRIu64 ",%s,%d", t_ms, tick_ns, gh_backend_name(r->backend),
                    r->degraded ? 1 : 0);
    if (n < 0)
        o->failed = 1;
    for (int d = 0; d < GH_DIAG_COUNT; d++)
        if (fprintf(o->f, ",%s,%.3f,%d", gh_state_name(r->diag[d].state), r->diag[d].confidence,
                    r->diag[d].degraded ? 1 : 0) < 0)
            o->failed = 1;
    for (int s = 0; s < GH_SENSOR_COUNT; s++)
        if (fprintf(o->f, ",%s", gh_input_state_name(in[s])) < 0)
            o->failed = 1;
    for (int d = 0; d < GH_DIAG_COUNT; d++)
        if (fprintf(o->f, ",%s", r->diag[d].reason) < 0)
            o->failed = 1;
    if (fputc('\n', o->f) == EOF)
        o->failed = 1;
    o->rows++;
}

/* After each tick: a row every every_s simulated seconds, and at every
 * change of a diagnosis state or a sensor state. */
static void after_tick(struct out *o, uint64_t tick_ns, uint32_t every_s)
{
    struct gh_report r;
    enum gh_input_state in[GH_SENSOR_COUNT];
    if (analysis_report(&r) != 0) {
        o->failed = 1;
        return;
    }
    for (int s = 0; s < GH_SENSOR_COUNT; s++) {
        struct gh_sensor_report sr;
        in[s] = analysis_sensor_report((enum gh_sensor)s, &sr) == 0 ? sr.state : GH_INPUT_UNKNOWN;
    }
    uint64_t t_ms = (tick_ns - o->epoch_ns) / 1000000ull * o->speed;
    int changed = !o->have_last;
    for (int d = 0; d < GH_DIAG_COUNT && !changed; d++)
        changed = r.diag[d].state != o->last.diag[d].state;
    for (int s = 0; s < GH_SENSOR_COUNT && !changed; s++)
        changed = in[s] != o->last_in[s];
    if (changed || t_ms >= o->next_emit_ms) {
        emit(o, tick_ns, &r, in);
        while (o->next_emit_ms <= t_ms)
            o->next_emit_ms += (uint64_t)every_s * 1000ull;
    }
    o->last = r;
    memcpy(o->last_in, in, sizeof in);
    o->have_last = 1;
}

/* ------------------------------------------------------------------ run */

static int replay_rows(const struct areplay_cfg *c, struct out *o,
                       struct areplay_stats *st, char *err, size_t cap)
{
    char path[AREPLAY_PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/measurements.csv", c->dataset);
    FILE *f = fopen(path, "r");
    if (!f) {
        seterr(err, cap, "cannot open %s: %s", path, strerror(errno));
        return -2;
    }
    char line[SIMGEN_ROW_MAX + 2];
    uint64_t lineno = 0, next_tick = 0;
    int have_tick = 0, rc = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') {
            seterr(err, cap, "%s line %" PRIu64 ": row too long or not terminated", path, lineno);
            rc = -2;
            break;
        }
        line[--len] = '\0';
        if (lineno == 1 && line[0] == '#')
            continue;
        if (lineno <= 2 && strcmp(line, SIMGEN_MEAS_HEADER) == 0)
            continue;
        uint64_t t_sim_ms = 0;
        struct gh_msg msg;
        const char *why = NULL;
        if (simgen_parse_meas_row(line, len, &t_sim_ms, &msg, &why) != 0) {
            seterr(err, cap, "%s line %" PRIu64 ": %s", path, lineno, why ? why : "bad row");
            rc = -2;
            break;
        }
        if (!have_tick) {
            next_tick = msg.t_sample_ns;
            have_tick = 1;
        }
        /* the hub ticks about once a wall second, independent of the data */
        while (next_tick <= msg.t_sample_ns) {
            analysis_tick(next_tick);
            st->ticks++;
            after_tick(o, next_tick, c->every_s);
            next_tick += NS_PER_S;
        }
        analysis_feed(&msg);
        st->rows++;
    }
    if (rc == 0 && ferror(f)) {
        seterr(err, cap, "read error in %s", path);
        rc = -1;
    }
    fclose(f);
    if (rc == 0 && have_tick) { /* one last tick to judge the final rows */
        analysis_tick(next_tick);
        st->ticks++;
        after_tick(o, next_tick, c->every_s);
    }
    if (rc == 0 && st->rows == 0) {
        seterr(err, cap, "%s: no measurement rows", path);
        rc = -2;
    }
    return rc;
}

int areplay_run(const struct areplay_cfg *c, struct areplay_stats *st, char *err, size_t errcap)
{
    struct areplay_stats dummy;
    if (!st)
        st = &dummy;
    memset(st, 0, sizeof *st);
    if (!c || !c->dataset[0] || c->every_s < 1 || c->every_s > 86400) {
        seterr(err, errcap, "bad settings");
        return -2;
    }
    struct meta m;
    int rc = read_meta(c->dataset, &m, err, errcap);
    if (rc != 0)
        return rc;
    st->speed = m.speed;

    char tmp[AREPLAY_PATH_MAX + 32] = "";
    struct out o;
    memset(&o, 0, sizeof o);
    o.epoch_ns = m.epoch_ns;
    o.speed = m.speed;
    if (c->out[0]) {
        struct stat sb;
        if (lstat(c->out, &sb) == 0) {
            seterr(err, errcap, "%s already exists: refusing to overwrite", c->out);
            return -2;
        }
        snprintf(tmp, sizeof tmp, "%s.tmp-%ld", c->out, (long)getpid());
        o.f = fopen(tmp, "wx");
        if (!o.f) {
            log_errno("gh_analyze: create output");
            seterr(err, errcap, "cannot create %s: %s", tmp, strerror(errno));
            return -1;
        }
    } else {
        o.f = stdout;
    }

    struct gh_analysis_cfg ac;
    ac.backend = GH_BACKEND_SIM; /* meta.txt must say backend=SIMULATED */
    ac.speed = m.speed;
    memcpy(ac.period_ms, m.period_ms, sizeof ac.period_ms);
    if (analysis_init(&ac) != 0) {
        seterr(err, errcap, "analysis_init refused speed %u", m.speed);
        rc = -2;
    }
    if (rc == 0 && fprintf(o.f, "# SIMULATED analysis decisions from gh_analyze: derived from "
                                "synthesized data, NOT real measurements\n%s\n",
                           AREPLAY_HEADER) < 0)
        o.failed = 1;
    if (rc == 0)
        rc = replay_rows(c, &o, st, err, errcap);
    analysis_free();
    st->out_rows = o.rows;

    if (rc == 0 && (o.failed || fflush(o.f) != 0)) {
        log_errno("gh_analyze: write output");
        seterr(err, errcap, "write failed");
        rc = -1;
    }
    if (c->out[0]) {
        if (rc == 0 && fsync(fileno(o.f)) != 0) {
            log_errno("gh_analyze: fsync output");
            seterr(err, errcap, "fsync failed");
            rc = -1;
        }
        if (fclose(o.f) != 0 && rc == 0) {
            log_errno("gh_analyze: close output");
            seterr(err, errcap, "close failed");
            rc = -1;
        }
        if (rc == 0 && rename(tmp, c->out) != 0) {
            log_errno("gh_analyze: rename output");
            seterr(err, errcap, "cannot rename %s to %s: %s", tmp, c->out, strerror(errno));
            rc = -1;
        }
        if (rc != 0 && unlink(tmp) != 0 && errno != ENOENT)
            log_errno("gh_analyze: remove partial output");
    }
    return rc;
}

/* --------------------------------------------------------------- process */

static void usage(FILE *f)
{
    fprintf(f, "usage: gh_analyze --dataset DIR [--out FILE] [--every-s N] [--verbose]\n"
               "  Replays a SIMULATED gh_simgen dataset through the analysis and writes its\n"
               "  decisions as CSV (to FILE, which must not exist, or to stdout).\n"
               "  Reads only measurements.csv and meta.txt (never the ground truth).\n"
               "  --every-s N  a row every N simulated seconds (1..86400, default 60)\n"
               "               plus one at every state change\n"
               "  --verbose    log every state change\n");
}

int areplay_main(int argc, char **argv)
{
    log_init("gh_analyze", NULL);
    log_set_label("SIMULATED");
    struct areplay_cfg c;
    char err[512] = "";
    int p = areplay_parse_args(argc, argv, &c, err, sizeof err);
    if (p == 1) {
        usage(stdout);
        return 0;
    }
    if (p != 0) {
        fprintf(stderr, "gh_analyze: %s\n", err);
        usage(stderr);
        return 2;
    }
    log_set_level(c.verbose ? LOG_LVL_INFO : LOG_LVL_WARN);
    struct areplay_stats st;
    int rc = areplay_run(&c, &st, err, sizeof err);
    if (rc != 0) {
        LOG_ERROR("gh_analyze: %s", err);
        return rc == -2 ? 2 : 1;
    }
    log_set_level(LOG_LVL_INFO);
    LOG_INFO("gh_analyze: %llu rows %llu ticks -> %llu decision rows (speed %u)%s%s",
             (unsigned long long)st.rows, (unsigned long long)st.ticks,
             (unsigned long long)st.out_rows, st.speed, c.out[0] ? " in " : "", c.out);
    return 0;
}
