/* astats.h - small streaming statistics and the diagnosis state machine used
 * by the analysis pipeline. Owner: Abdullah (src/analysis/astats.c).
 *
 * Every function works on a fixed-size struct the caller owns: no heap, no
 * globals, no I/O. Times are seconds as doubles (the analysis passes
 * SIMULATED seconds). Each piece is small enough to check by hand, and
 * tests/test_astats.c checks each one against a closed form. */
#ifndef GH_ASTATS_H
#define GH_ASTATS_H

#include <stdint.h>

#include "analysis.h"

/* ---- time-aware EWMA ------------------------------------------------------
 * Exponentially weighted moving average for samples that do not arrive at a
 * fixed rate. With time constant tau, a new sample x at time t moves the
 * average by
 *     a = 1 - exp(-(t - t_last) / tau),   value += a * (x - value)
 * so after tau seconds an old value keeps exp(-1) = 37 % of its weight, no
 * matter how many samples arrived in between (this is what keeps speed 1 and
 * accelerated runs equal). The first sample sets value = x. A sample at the
 * same time or earlier (dt <= 0) changes nothing. */
struct as_ewma {
    double value;
    double t_last;
    int init;
};
void as_ewma_reset(struct as_ewma *e);
void as_ewma_add(struct as_ewma *e, double t, double x, double tau_s);

/* ---- raw window: median and MAD, Hampel outlier test --------------------- */
#define AS_WIN 9
struct as_window {
    double v[AS_WIN];
    unsigned n;    /* values held, 0..AS_WIN */
    unsigned next; /* slot the next value goes to */
};
void as_window_reset(struct as_window *w);
void as_window_push(struct as_window *w, double x);
/* Median and MAD (median of |v - median|) of the values held. 0, or -1 if
 * the window is empty. */
int as_window_median(const struct as_window *w, double *median, double *mad);
/* Hampel test: 1 if x is an outlier against the window,
 *     |x - median| > max(3 * 1.4826 * MAD, floor)
 * (1.4826 * MAD estimates the standard deviation of normal noise; the floor
 * keeps a very quiet sensor from calling every small change an outlier).
 * 0 if x is not an outlier or the window holds fewer than 3 values. */
int as_hampel_outlier(const struct as_window *w, double x, double floor);

/* ---- bucketed series: slope, min/max over a time window ------------------
 * Samples are averaged into fixed buckets of bucket_s seconds (bucket k
 * covers [k*bucket_s, (k+1)*bucket_s)); the last AS_BUCKETS buckets are
 * kept. A least-squares line through the bucket means gives the trend. The
 * memory is fixed whatever the sampling rate: a 1 Hz sensor and a sensor
 * sampled once an hour both use at most AS_BUCKETS buckets. */
#define AS_BUCKETS 240
struct as_bucket {
    int64_t idx;  /* bucket number k */
    double t_sum; /* sum of sample times  */
    double v_sum; /* sum of sample values */
    uint32_t n;
};
struct as_series {
    double bucket_s;
    struct as_bucket b[AS_BUCKETS]; /* ring, oldest at (head - count) */
    unsigned count;
    unsigned head;                  /* slot of the newest (open) bucket */
};
void as_series_init(struct as_series *s, double bucket_s);
void as_series_reset(struct as_series *s); /* keeps bucket_s */
/* Add a sample. 0, or -1 if t is not finite or lies in a bucket older than
 * the newest one (out of order: ignored). */
int as_series_add(struct as_series *s, double t, double v);
/* Least-squares slope (value units per second) through the means of the
 * buckets whose mean time is >= t_now - window_s. 0 on success; -1 if fewer
 * than min_points buckets qualify or their times span less than min_span_s.
 * mean may be NULL. */
int as_series_slope(const struct as_series *s, double t_now, double window_s,
                    double min_span_s, unsigned min_points, double *slope, double *mean);
/* The slope over the buckets whose mean time lies in [t_from, t_to] (use
 * INFINITY for "up to the newest"). Lets a caller compare the older and the
 * newer half of a window: a steady ramp rises in both, a step in only one. */
int as_series_slope_between(const struct as_series *s, double t_from, double t_to,
                            double min_span_s, unsigned min_points, double *slope, double *mean);
/* The full least-squares fit over [t_from, t_to] (same rules as above):
 * slope (units per second), mean, the slope's standard error from the
 * residuals (INFINITY with only 2 buckets) and the number of buckets. */
struct as_fit {
    double slope;
    double mean;
    double se;
    unsigned n;
};
int as_series_fit(const struct as_series *s, double t_from, double t_to, double min_span_s,
                  unsigned min_points, struct as_fit *out);
/* Smallest and largest bucket mean with mean time >= t_now - window_s.
 * 0, or -1 if no bucket qualifies. */
int as_series_minmax(const struct as_series *s, double t_now, double window_s, double *min,
                     double *max);

/* ---- lost-sample estimate -------------------------------------------------
 * An EWMA of "this expected slot was lost" (1) or "arrived" (0), updated per
 * expected slot with weight beta. A record that arrives after `missed` lost
 * slots applies `missed` ones and then one zero, in closed form:
 *     rate = 1 - (1 - rate) * (1 - beta)^missed;   rate *= (1 - beta)
 * With beta = 1/50 it reflects roughly the last 50 slots. */
struct as_loss {
    double rate;
};
void as_loss_reset(struct as_loss *l);
void as_loss_update(struct as_loss *l, uint64_t missed, double beta);

/* ---- diagnosis state machine ----------------------------------------------
 * Each tick, a diagnosis computes a raw level (NONE, WATCH, ALERT) from its
 * inputs; this machine turns it into the reported state, using dwell times
 * so that one noisy tick never changes the state:
 *   OK         -> ALERT      ALERT held for enter_s
 *   OK         -> WATCH      WATCH or more held for enter_s
 *   WATCH      -> ALERT      ALERT held for enter_s
 *   WATCH      -> OK         NONE held for exit_s
 *   ALERT      -> RECOVERING below ALERT held for exit_s
 *   RECOVERING -> ALERT      ALERT held for enter_s
 *   RECOVERING -> OK         NONE held for clear_s
 *   RECOVERING -> WATCH      exactly WATCH held for clear_s
 * "Held for d" means the condition has been true at every step for at least
 * d seconds, counted from the first step where it became true (so a dwell
 * of 0 acts at once). Hysteresis (different enter and exit thresholds) is
 * the caller's job: it chooses the thresholds from the current state. */
enum as_level { AS_NONE = 0, AS_WATCH = 1, AS_ALERT = 2 };

struct as_fsm_cfg {
    double enter_s;
    double exit_s;
    double clear_s;
};

struct as_fsm {
    enum gh_state state;
    double t_last;     /* time of the last step (NaN before the first) */
    double t_state;    /* time the current state was entered            */
    double since_ge_watch, since_ge_alert, since_lt_alert, since_none, since_watch;
};
void as_fsm_reset(struct as_fsm *f);
/* Feed the raw level seen at time t. Returns 1 if the state changed, else 0.
 * A step back in time restarts all the dwell timers at t. */
/* The input is gone: keep the state, forget the dwell timers, so evidence
 * from before the gap is not combined with evidence after it. */
void as_fsm_hold(struct as_fsm *f);
int as_fsm_step(struct as_fsm *f, const struct as_fsm_cfg *c, enum as_level lvl, double t);

#endif
