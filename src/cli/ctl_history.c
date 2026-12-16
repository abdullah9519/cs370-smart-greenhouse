/* ctl_history.c - `greenhousectl history` (stored readings, Mechanism D
 * store read API) and `greenhousectl alerts` (diagnosis state changes from
 * the hub log). Owner: Abdullah (src/cli). Plan: B4. Both work without a
 * running system, for review after a run. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cli_internal.h"
#include "store.h"

#define HIST_MAX_MINUTES 525600u /* one year */
#define ALERTS_MAX_HOURS 8760u   /* one year */
#define ALERTS_DEFAULT_HOURS 24u

/* Print one "DATA:" line per backend seen (mask bit b = backend b), least
 * real first; none_msg if the mask is empty. */
static void print_labels(const struct ctl *c, unsigned mask, const char *none_msg)
{
    if (mask == 0) {
        fprintf(c->out, "DATA: %s\n", none_msg);
        return;
    }
    for (int b = 0; b < GH_BACKEND_COUNT; b++)
        if (mask & (1u << b))
            ctl_print_label(c, gh_backend_name((enum gh_backend)b));
}

/* ------------------------------------------------------------- history */

/* The fields a sensor owns (CONTRACT §1 field rule). */
static const char *const field_names[GH_SENSOR_COUNT][2] = {
    [GH_SENSOR_SOIL] = {"soil_pct", NULL},
    [GH_SENSOR_CLIMATE] = {"temp_c", "rh_pct"},
    [GH_SENSOR_LIGHT] = {"lux", NULL},
};

static int nfields(enum gh_sensor s)
{
    return field_names[s][1] ? 2 : 1;
}

struct hrow {
    uint64_t t_sample_ns;
    uint64_t seq;
    enum gh_status status;
    enum gh_backend backend;
    double v[2];
};

struct hctx {
    enum gh_sensor sensor;
    struct hrow *rows;
    size_t n, cap;
    int oom;
};

static int hist_cb(const struct gh_store_rec *r, void *arg)
{
    struct hctx *h = arg;
    const struct gh_msg *m = &r->msg;
    if (m->sensor_id != h->sensor)
        return 0;
    if (h->n == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : 256;
        struct hrow *nr = realloc(h->rows, nc * sizeof *nr);
        if (!nr) {
            h->oom = 1;
            return 1; /* stop the scan */
        }
        h->rows = nr;
        h->cap = nc;
    }
    struct hrow *w = &h->rows[h->n++];
    w->t_sample_ns = m->t_sample_ns;
    w->seq = m->seq;
    w->status = m->status;
    w->backend = m->backend;
    switch (h->sensor) {
    case GH_SENSOR_SOIL:
        w->v[0] = m->soil_pct;
        w->v[1] = NAN;
        break;
    case GH_SENSOR_CLIMATE:
        w->v[0] = m->temp_c;
        w->v[1] = m->rh_pct;
        break;
    default:
        w->v[0] = m->lux;
        w->v[1] = NAN;
        break;
    }
    return 0;
}

int ctl_cmd_history(const struct ctl *c, int argc, char **argv)
{
    enum gh_sensor s;
    uint64_t minutes;
    if (argc != 2) {
        fprintf(c->err, "greenhousectl: history needs <SOIL|CLIMATE|LIGHT> <minutes>\n");
        return CTL_EXIT_USAGE;
    }
    if (ctl_sensor_parse(argv[0], &s) != 0) {
        fprintf(c->err, "greenhousectl: unknown sensor '%s' (use SOIL, CLIMATE or LIGHT)\n",
                argv[0]);
        return CTL_EXIT_USAGE;
    }
    if (ctl_parse_u64(argv[1], 1, HIST_MAX_MINUTES, &minutes) != 0) {
        fprintf(c->err, "greenhousectl: minutes must be a whole number 1..%u, not '%s'\n",
                HIST_MAX_MINUTES, argv[1]);
        return CTL_EXIT_USAGE;
    }
    char dir[CTL_PATH_MAX];
    if (ctl_path(c, "data", dir, sizeof dir) != 0)
        return CTL_EXIT_USAGE;
    struct stat sb;
    if (stat(dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
        fprintf(c->err,
                "greenhousectl: no storage directory at %s: nothing was stored here (is "
                "GH_RUN_DIR right?)\n",
                dir);
        return CTL_EXIT_DOWN;
    }

    uint64_t span = minutes * 60u * CTL_NS_PER_S;
    struct gh_store_scan_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.t_from_ns = c->now_real_ns > span ? c->now_real_ns - span : 0;
    struct hctx h;
    memset(&h, 0, sizeof h);
    h.sensor = s;
    struct gh_store_scan_stats ss;
    if (gh_store_scan(dir, &opts, hist_cb, &h, &ss) != 0) {
        fprintf(c->err, "greenhousectl: cannot read the store at %s (see the log line above)\n",
                dir);
        free(h.rows);
        return CTL_EXIT_ERROR;
    }
    if (h.oom) {
        fprintf(c->err, "greenhousectl: out of memory after %zu readings\n", h.n);
        free(h.rows);
        return CTL_EXIT_ERROR;
    }

    unsigned mask = 0;
    for (size_t i = 0; i < h.n; i++)
        if ((unsigned)h.rows[i].backend < GH_BACKEND_COUNT)
            mask |= 1u << h.rows[i].backend;
    print_labels(c, mask, "none (no readings in this window)");
    char from[40];
    ctl_fmt_time(opts.t_from_ns, from, sizeof from);
    fprintf(c->out, "history: %s, last %llu min (since %s), from %s\n", gh_sensor_name(s),
            (unsigned long long)minutes, from, dir);
    if (h.n == 0) {
        fprintf(c->out, "no %s readings in the last %llu min\n", gh_sensor_name(s),
                (unsigned long long)minutes);
        free(h.rows);
        return CTL_EXIT_OK;
    }

    int nf = nfields(s);
    fprintf(c->out, "%-24s %8s %-8s", "time (UTC)", "seq", "status");
    for (int f = 0; f < nf; f++)
        fprintf(c->out, " %12s", field_names[s][f]);
    fprintf(c->out, "  backend\n");

    uint64_t n_fault = 0, n_val[2] = {0, 0};
    double mn[2] = {INFINITY, INFINITY}, mx[2] = {-INFINITY, -INFINITY}, sum[2] = {0, 0};
    for (size_t i = 0; i < h.n; i++) {
        const struct hrow *w = &h.rows[i];
        char t[40];
        ctl_fmt_time(w->t_sample_ns, t, sizeof t);
        fprintf(c->out, "%-24s %8llu %-8s", t, (unsigned long long)w->seq,
                gh_status_name(w->status));
        for (int f = 0; f < nf; f++) {
            if (isfinite(w->v[f])) {
                fprintf(c->out, " %12.3f", w->v[f]);
                n_val[f]++;
                sum[f] += w->v[f];
                if (w->v[f] < mn[f])
                    mn[f] = w->v[f];
                if (w->v[f] > mx[f])
                    mx[f] = w->v[f];
            } else {
                fprintf(c->out, " %12s", "nan");
            }
        }
        fprintf(c->out, "  %s\n", gh_backend_name(w->backend));
        n_fault += w->status == GH_STATUS_FAULT;
    }
    fprintf(c->out, "summary: %zu readings, %llu FAULT\n", h.n, (unsigned long long)n_fault);
    for (int f = 0; f < nf; f++) {
        if (n_val[f] == 0)
            fprintf(c->out, "  %-8s n=0 (no values)\n", field_names[s][f]);
        else
            fprintf(c->out, "  %-8s n=%llu min=%.3f mean=%.3f max=%.3f\n", field_names[s][f],
                    (unsigned long long)n_val[f], mn[f], sum[f] / (double)n_val[f], mx[f]);
    }
    if (ss.corrupt_records || ss.rec_no_out_of_order)
        fprintf(c->out, "store warnings: %llu corrupt records skipped, %llu out of order\n",
                (unsigned long long)ss.corrupt_records,
                (unsigned long long)ss.rec_no_out_of_order);
    free(h.rows);
    return CTL_EXIT_OK;
}

/* -------------------------------------------------------------- alerts */

#define DIAG_TAG "analysis: diag "

struct alert {
    uint64_t t_ns;
    char *line; /* malloc'd, without the trailing newline */
};

static void free_alerts(struct alert *a, size_t n)
{
    for (size_t i = 0; i < n; i++)
        free(a[i].line);
    free(a);
}

/* "analysis: diag SOIL_DRYING OK -> WATCH conf=0.62 degraded: reason (X data)" */
static void print_alert(const struct ctl *c, const struct alert *a, uint64_t *into_alert)
{
    char t[40], label[32], diag[32], from[16], to[16];
    double conf;
    ctl_fmt_time(a->t_ns, t, sizeof t);
    ctl_log_label(a->line, label, sizeof label);
    const char *p = strstr(a->line, DIAG_TAG) + strlen(DIAG_TAG);
    const char *reason = strstr(p, ": ");
    if (sscanf(p, "%31s %15s -> %15s conf=%lf", diag, from, to, &conf) != 4 || !reason) {
        fprintf(c->out, "%-24s (unparsed) %s  [%s]\n", t, p, label[0] ? label : "unlabeled");
        return;
    }
    /* "conf=0.62" is followed by ": " or by " degraded: " */
    const char *q = strstr(p, " conf=");
    int degraded = 0;
    if (q) {
        q += 6;
        while (*q && *q != ' ' && *q != ':')
            q++;
        degraded = strncmp(q, " degraded:", 10) == 0;
    }
    char change[40];
    snprintf(change, sizeof change, "%s -> %s", from, to);
    fprintf(c->out, "%-24s %-15s %-20s %5.2f %-8s %s  [%s]\n", t, diag, change, conf,
            degraded ? "yes" : "no", reason + 2, label[0] ? label : "unlabeled");
    *into_alert += strcmp(to, "ALERT") == 0;
}

int ctl_cmd_alerts(const struct ctl *c, int argc, char **argv)
{
    uint64_t hours = ALERTS_DEFAULT_HOURS;
    if (argc > 1) {
        fprintf(c->err, "greenhousectl: alerts takes at most one argument [hours]\n");
        return CTL_EXIT_USAGE;
    }
    if (argc == 1 && ctl_parse_u64(argv[0], 1, ALERTS_MAX_HOURS, &hours) != 0) {
        fprintf(c->err, "greenhousectl: hours must be a whole number 1..%u, not '%s'\n",
                ALERTS_MAX_HOURS, argv[0]);
        return CTL_EXIT_USAGE;
    }
    char path[CTL_PATH_MAX];
    if (ctl_path(c, "logs/hub.log", path, sizeof path) != 0)
        return CTL_EXIT_USAGE;
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT) {
            fprintf(c->err,
                    "greenhousectl: no hub log at %s: the system has not run here (is "
                    "GH_RUN_DIR right?)\n",
                    path);
            return CTL_EXIT_DOWN;
        }
        fprintf(c->err, "greenhousectl: cannot open %s: %s\n", path, strerror(errno));
        return CTL_EXIT_ERROR;
    }
    uint64_t span = hours * 3600u * CTL_NS_PER_S;
    uint64_t since = c->now_real_ns > span ? c->now_real_ns - span : 0;

    struct alert *a = NULL;
    size_t n = 0, cap = 0;
    char *line = NULL;
    size_t lcap = 0;
    ssize_t len;
    int rc = CTL_EXIT_OK;
    unsigned mask = 0;
    errno = 0;
    while ((len = getline(&line, &lcap, f)) >= 0) {
        uint64_t t;
        if (!strstr(line, DIAG_TAG) || ctl_parse_log_time(line, &t) != 0 || t < since)
            continue;
        if (len > 0 && line[len - 1] == '\n')
            line[len - 1] = '\0';
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 32;
            struct alert *na = realloc(a, nc * sizeof *na);
            if (!na) {
                fprintf(c->err, "greenhousectl: out of memory reading %s\n", path);
                rc = CTL_EXIT_ERROR;
                break;
            }
            a = na;
            cap = nc;
        }
        a[n].t_ns = t;
        a[n].line = line; /* take the buffer; getline allocates a new one */
        n++;
        line = NULL;
        lcap = 0;
        char label[32];
        enum gh_backend b;
        ctl_log_label(a[n - 1].line, label, sizeof label);
        if (ctl_backend_parse(label, &b) == 0)
            mask |= 1u << b;
        else
            mask |= 1u << GH_BACKEND_REAL; /* unlabeled line: claims REAL */
    }
    if (rc == CTL_EXIT_OK && ferror(f)) {
        fprintf(c->err, "greenhousectl: error reading %s\n", path);
        rc = CTL_EXIT_ERROR;
    }
    free(line);
    fclose(f); /* read-only stream */
    if (rc != CTL_EXIT_OK) {
        free_alerts(a, n);
        return rc;
    }

    print_labels(c, mask, "none (no diagnosis state changes in this window)");
    char from[40];
    ctl_fmt_time(since, from, sizeof from);
    fprintf(c->out, "alerts: diagnosis state changes in the last %llu h (since %s), from %s\n",
            (unsigned long long)hours, from, path);
    if (n == 0) {
        fprintf(c->out, "no diagnosis state changes in the last %llu h\n",
                (unsigned long long)hours);
        free_alerts(a, n);
        return CTL_EXIT_OK;
    }
    fprintf(c->out, "%-24s %-15s %-20s %5s %-8s %s\n", "time (UTC)", "diagnosis", "change",
            "conf", "degraded", "reason  [label]");
    uint64_t into_alert = 0;
    for (size_t i = 0; i < n; i++)
        print_alert(c, &a[i], &into_alert);
    fprintf(c->out, "%zu state changes, %llu into ALERT\n", n, (unsigned long long)into_alert);
    free_alerts(a, n);
    return CTL_EXIT_OK;
}
