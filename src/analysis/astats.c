/* astats.c - streaming statistics and the diagnosis state machine.
 * See astats.h for what each piece computes and why. */
#include "astats.h"

#include <math.h>
#include <string.h>

/* ---------------------------------------------------------------- EWMA */

void as_ewma_reset(struct as_ewma *e)
{
    e->value = 0.0;
    e->t_last = 0.0;
    e->init = 0;
}

void as_ewma_add(struct as_ewma *e, double t, double x, double tau_s)
{
    if (!isfinite(x) || !isfinite(t))
        return;
    if (!e->init) {
        e->value = x;
        e->t_last = t;
        e->init = 1;
        return;
    }
    double dt = t - e->t_last;
    if (dt <= 0.0)
        return;
    double a = 1.0 - exp(-dt / tau_s);
    e->value += a * (x - e->value);
    e->t_last = t;
}

/* ------------------------------------------------ window, median, Hampel */

void as_window_reset(struct as_window *w)
{
    memset(w, 0, sizeof *w);
}

void as_window_push(struct as_window *w, double x)
{
    w->v[w->next] = x;
    w->next = (w->next + 1) % AS_WIN;
    if (w->n < AS_WIN)
        w->n++;
}

/* Median of a[0..n) (n >= 1); sorts a in place (n <= AS_WIN: insertion
 * sort is enough). */
static double median_of(double *a, unsigned n)
{
    for (unsigned i = 1; i < n; i++) {
        double x = a[i];
        unsigned j = i;
        while (j > 0 && a[j - 1] > x) {
            a[j] = a[j - 1];
            j--;
        }
        a[j] = x;
    }
    return (n % 2) ? a[n / 2] : 0.5 * (a[n / 2 - 1] + a[n / 2]);
}

int as_window_median(const struct as_window *w, double *median, double *mad)
{
    if (w->n == 0)
        return -1;
    double a[AS_WIN];
    memcpy(a, w->v, w->n * sizeof a[0]);
    double m = median_of(a, w->n);
    for (unsigned i = 0; i < w->n; i++)
        a[i] = fabs(w->v[i] - m);
    double d = median_of(a, w->n);
    if (median)
        *median = m;
    if (mad)
        *mad = d;
    return 0;
}

int as_hampel_outlier(const struct as_window *w, double x, double floor)
{
    if (!isfinite(x))
        return 1;
    if (w->n < 3)
        return 0;
    double m, d;
    as_window_median(w, &m, &d);
    double limit = 3.0 * 1.4826 * d;
    if (limit < floor)
        limit = floor;
    return fabs(x - m) > limit;
}

/* ----------------------------------------------------------------- series */

void as_series_init(struct as_series *s, double bucket_s)
{
    memset(s, 0, sizeof *s);
    s->bucket_s = bucket_s;
}

void as_series_reset(struct as_series *s)
{
    s->count = 0;
    s->head = 0;
}

int as_series_add(struct as_series *s, double t, double v)
{
    if (!isfinite(t) || !isfinite(v))
        return -1;
    int64_t k = (int64_t)floor(t / s->bucket_s);
    if (s->count > 0) {
        struct as_bucket *b = &s->b[s->head];
        if (k < b->idx)
            return -1; /* older than the newest bucket: out of order */
        if (k == b->idx) {
            b->t_sum += t;
            b->v_sum += v;
            b->n++;
            return 0;
        }
        s->head = (s->head + 1) % AS_BUCKETS;
    }
    struct as_bucket *b = &s->b[s->head];
    b->idx = k;
    b->t_sum = t;
    b->v_sum = v;
    b->n = 1;
    if (s->count < AS_BUCKETS)
        s->count++;
    return 0;
}

/* Copy the buckets whose mean time lies in [t_from, t_to], newest first.
 * Bucket mean times only grow from oldest to newest, so the walk stops at
 * the first one that is too old. Returns how many were copied. */
static unsigned recent(const struct as_series *s, double t_from, double t_to, double *t, double *v)
{
    unsigned n = 0;
    for (unsigned i = 0; i < s->count; i++) {
        const struct as_bucket *b = &s->b[(s->head + AS_BUCKETS - i) % AS_BUCKETS];
        double tm = b->t_sum / b->n;
        if (tm < t_from)
            break;
        if (tm > t_to)
            continue;
        t[n] = tm;
        v[n] = b->v_sum / b->n;
        n++;
    }
    return n;
}

int as_series_slope(const struct as_series *s, double t_now, double window_s,
                    double min_span_s, unsigned min_points, double *slope, double *mean)
{
    return as_series_slope_between(s, t_now - window_s, INFINITY, min_span_s, min_points, slope,
                                   mean);
}

int as_series_fit(const struct as_series *s, double t_from, double t_to, double min_span_s,
                  unsigned min_points, struct as_fit *out)
{
    double t[AS_BUCKETS], v[AS_BUCKETS];
    unsigned n = recent(s, t_from, t_to, t, v);
    if (n < 2 || n < min_points || t[0] - t[n - 1] < min_span_s)
        return -1;
    /* least squares around the mean (numerically stable) */
    double tm = 0, vm = 0;
    for (unsigned i = 0; i < n; i++) {
        tm += t[i];
        vm += v[i];
    }
    tm /= n;
    vm /= n;
    double sxx = 0, sxy = 0;
    for (unsigned i = 0; i < n; i++) {
        sxx += (t[i] - tm) * (t[i] - tm);
        sxy += (t[i] - tm) * (v[i] - vm);
    }
    if (!(sxx > 0.0))
        return -1;
    double b = sxy / sxx, ssr = 0;
    for (unsigned i = 0; i < n; i++) {
        double r = v[i] - (vm + b * (t[i] - tm));
        ssr += r * r;
    }
    if (out) {
        out->slope = b;
        out->mean = vm;
        out->se = n > 2 ? sqrt(ssr / (double)(n - 2) / sxx) : INFINITY;
        out->n = n;
    }
    return 0;
}

int as_series_slope_between(const struct as_series *s, double t_from, double t_to,
                            double min_span_s, unsigned min_points, double *slope, double *mean)
{
    struct as_fit f;
    if (as_series_fit(s, t_from, t_to, min_span_s, min_points, &f) != 0)
        return -1;
    if (slope)
        *slope = f.slope;
    if (mean)
        *mean = f.mean;
    return 0;
}

int as_series_minmax(const struct as_series *s, double t_now, double window_s, double *min,
                     double *max)
{
    double t[AS_BUCKETS], v[AS_BUCKETS];
    unsigned n = recent(s, t_now - window_s, INFINITY, t, v);
    if (n == 0)
        return -1;
    double lo = v[0], hi = v[0];
    for (unsigned i = 1; i < n; i++) {
        lo = v[i] < lo ? v[i] : lo;
        hi = v[i] > hi ? v[i] : hi;
    }
    if (min)
        *min = lo;
    if (max)
        *max = hi;
    return 0;
}

/* ------------------------------------------------------------------ loss */

void as_loss_reset(struct as_loss *l)
{
    l->rate = 0.0;
}

void as_loss_update(struct as_loss *l, uint64_t missed, double beta)
{
    if (missed > 0)
        l->rate = 1.0 - (1.0 - l->rate) * pow(1.0 - beta, (double)missed);
    l->rate *= 1.0 - beta;
}

/* --------------------------------------------------------- state machine */

void as_fsm_reset(struct as_fsm *f)
{
    f->state = GH_STATE_OK;
    f->t_last = NAN;
    f->t_state = NAN;
    f->since_ge_watch = f->since_ge_alert = f->since_lt_alert = NAN;
    f->since_none = f->since_watch = NAN;
}

/* Keep the start time of a run in which cond has been true at every step. */
static void track(double *since, int cond, double t)
{
    if (!cond)
        *since = NAN;
    else if (isnan(*since))
        *since = t;
}

static int held(double since, double t, double d)
{
    return !isnan(since) && t - since >= d;
}

static int go(struct as_fsm *f, enum gh_state s, double t)
{
    f->state = s;
    f->t_state = t;
    return 1;
}

int as_fsm_step(struct as_fsm *f, const struct as_fsm_cfg *c, enum as_level lvl, double t)
{
    if (!isfinite(t))
        return 0;
    if (!isnan(f->t_last) && t < f->t_last) /* time went back: restart timers */
        f->since_ge_watch = f->since_ge_alert = f->since_lt_alert = f->since_none =
            f->since_watch = NAN;
    f->t_last = t;
    track(&f->since_ge_watch, lvl >= AS_WATCH, t);
    track(&f->since_ge_alert, lvl == AS_ALERT, t);
    track(&f->since_lt_alert, lvl < AS_ALERT, t);
    track(&f->since_none, lvl == AS_NONE, t);
    track(&f->since_watch, lvl == AS_WATCH, t);

    switch (f->state) {
    case GH_STATE_OK:
        if (held(f->since_ge_alert, t, c->enter_s))
            return go(f, GH_STATE_ALERT, t);
        if (held(f->since_ge_watch, t, c->enter_s))
            return go(f, GH_STATE_WATCH, t);
        return 0;
    case GH_STATE_WATCH:
        if (held(f->since_ge_alert, t, c->enter_s))
            return go(f, GH_STATE_ALERT, t);
        if (held(f->since_none, t, c->exit_s))
            return go(f, GH_STATE_OK, t);
        return 0;
    case GH_STATE_ALERT:
        if (held(f->since_lt_alert, t, c->exit_s))
            return go(f, GH_STATE_RECOVERING, t);
        return 0;
    case GH_STATE_RECOVERING:
        if (held(f->since_ge_alert, t, c->enter_s))
            return go(f, GH_STATE_ALERT, t);
        if (held(f->since_none, t, c->clear_s))
            return go(f, GH_STATE_OK, t);
        if (held(f->since_watch, t, c->clear_s))
            return go(f, GH_STATE_WATCH, t);
        return 0;
    default:
        return go(f, GH_STATE_OK, t);
    }
}

void as_fsm_hold(struct as_fsm *f)
{
    f->since_ge_watch = f->since_ge_alert = f->since_lt_alert = NAN;
    f->since_none = f->since_watch = NAN;
}
