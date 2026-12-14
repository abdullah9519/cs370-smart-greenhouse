/* test_astats.c - the analysis primitives (astats.h), each checked against a
 * closed form computed here by hand, and the diagnosis state machine checked
 * transition by transition from a table. */
#include <math.h>
#include <string.h>

#include "astats.h"
#include "runner.h"

static int near(double a, double b, double tol)
{
    return fabs(a - b) <= tol;
}

/* ------------------------------------------------------------------ EWMA */

static void test_ewma_closed_form(void)
{
    struct as_ewma e;
    as_ewma_reset(&e);
    as_ewma_add(&e, 10.0, 4.0, 100.0);
    CHECK(e.init && e.value == 4.0); /* first sample sets the value */
    /* irregular steps: 30 s, then 170 s */
    as_ewma_add(&e, 40.0, 10.0, 100.0);
    double v = 4.0 + (1.0 - exp(-30.0 / 100.0)) * (10.0 - 4.0);
    CHECK(near(e.value, v, 1e-12));
    as_ewma_add(&e, 210.0, -2.0, 100.0);
    v = v + (1.0 - exp(-170.0 / 100.0)) * (-2.0 - v);
    CHECK(near(e.value, v, 1e-12));
    /* same time or earlier: no change */
    as_ewma_add(&e, 210.0, 1000.0, 100.0);
    as_ewma_add(&e, 5.0, 1000.0, 100.0);
    CHECK(near(e.value, v, 1e-12));
}

static void test_ewma_rate_independent(void)
{
    /* A step from 0 to 1: after tau seconds the average is 1 - e^-1, whether
     * it saw 1 sample per second or 1 per 10 s (speed 1 vs speed 10). */
    struct as_ewma a, b;
    as_ewma_reset(&a);
    as_ewma_reset(&b);
    as_ewma_add(&a, 0.0, 0.0, 300.0);
    as_ewma_add(&b, 0.0, 0.0, 300.0);
    for (int t = 1; t <= 300; t++)
        as_ewma_add(&a, t, 1.0, 300.0);
    for (int t = 10; t <= 300; t += 10)
        as_ewma_add(&b, t, 1.0, 300.0);
    CHECK(near(a.value, 1.0 - exp(-1.0), 1e-9));
    CHECK(near(b.value, 1.0 - exp(-1.0), 1e-9));
}

/* --------------------------------------------------- window, median, Hampel */

static void test_window_median_mad(void)
{
    struct as_window w;
    as_window_reset(&w);
    double m = -1, d = -1;
    CHECK_EQ_INT(as_window_median(&w, &m, &d), -1);
    double v[] = {5, 1, 4, 2, 3}; /* median 3; |v-3| = 2 2 1 1 0 -> MAD 1 */
    for (int i = 0; i < 5; i++)
        as_window_push(&w, v[i]);
    CHECK_EQ_INT(as_window_median(&w, &m, &d), 0);
    CHECK(m == 3.0 && d == 1.0);
    as_window_push(&w, 6); /* even count: mean of the middle two (3, 4) */
    CHECK_EQ_INT(as_window_median(&w, &m, &d), 0);
    CHECK(m == 3.5);
    /* more than AS_WIN values: only the newest AS_WIN are kept */
    as_window_reset(&w);
    for (int i = 0; i < 20; i++)
        as_window_push(&w, i);
    CHECK_EQ_INT(w.n, AS_WIN);
    CHECK_EQ_INT(as_window_median(&w, &m, &d), 0);
    CHECK(m == 15.0); /* 11..19 */
}

static void test_hampel(void)
{
    struct as_window w;
    as_window_reset(&w);
    as_window_push(&w, 50.0);
    as_window_push(&w, 50.5);
    CHECK_EQ_INT(as_hampel_outlier(&w, 1000.0, 5.0), 0); /* < 3 values: never */
    as_window_push(&w, 49.5);
    for (int i = 0; i < 6; i++)
        as_window_push(&w, 50.0 + (i % 2 ? 0.2 : -0.2));
    /* median 50, MAD 0.2: 3 * 1.4826 * 0.2 = 0.89 < floor 5 -> floor rules */
    CHECK_EQ_INT(as_hampel_outlier(&w, 54.99, 5.0), 0);
    CHECK_EQ_INT(as_hampel_outlier(&w, 55.01, 5.0), 1);
    CHECK_EQ_INT(as_hampel_outlier(&w, 44.99, 5.0), 1);
    /* with floor 0 the MAD rule applies: 50.9 is beyond 0.89 */
    CHECK_EQ_INT(as_hampel_outlier(&w, 50.95, 0.0), 1);
    CHECK_EQ_INT(as_hampel_outlier(&w, 50.85, 0.0), 0);
    /* a noisy window: the MAD rule is wider than the floor */
    as_window_reset(&w);
    double v[] = {0, 10, -10, 10, -10, 10, -10, 10, -10}; /* median 0? MAD 10 */
    for (int i = 0; i < 9; i++)
        as_window_push(&w, v[i]);
    CHECK_EQ_INT(as_hampel_outlier(&w, 40.0, 5.0), 0);  /* 40 < 44.5 */
    CHECK_EQ_INT(as_hampel_outlier(&w, 45.0, 5.0), 1);
    CHECK_EQ_INT(as_hampel_outlier(&w, NAN, 5.0), 1);   /* not a number: never accepted */
}

/* ----------------------------------------------------------------- series */

static void test_series_exact_slope(void)
{
    struct as_series s;
    as_series_init(&s, 60.0);
    /* y = 7 + 0.01 t, irregular times: any bucket mean lies on the line, so
     * the least-squares slope is exact. */
    double t = 0;
    for (int i = 0; i < 400; i++) {
        t += (i % 3 == 0) ? 7.0 : (i % 3 == 1 ? 23.0 : 41.0);
        CHECK_EQ_INT(as_series_add(&s, t, 7.0 + 0.01 * t), 0);
    }
    double slope = 0, mean = 0;
    CHECK_EQ_INT(as_series_slope(&s, t, 3600.0, 600.0, 6, &slope, &mean), 0);
    CHECK(near(slope, 0.01, 1e-9));
    CHECK(mean > 7.0 + 0.01 * (t - 3600.0) && mean < 7.0 + 0.01 * t);
    double lo = 0, hi = 0;
    CHECK_EQ_INT(as_series_minmax(&s, t, 600.0, &lo, &hi), 0);
    CHECK(lo < hi && hi <= 7.0 + 0.01 * t && lo >= 7.0 + 0.01 * (t - 660.0));
}

static void test_series_slope_between(void)
{
    /* rising 0.002/s for the first hour, flat after: a range that ends at
     * 1 h sees the rise exactly; a range of the second hour sees 0; the
     * whole range sees something in between */
    struct as_series s;
    as_series_init(&s, 60.0);
    for (int t = 0; t < 7200; t += 10)
        as_series_add(&s, t, t < 3600 ? t * 0.002 : 7.2);
    double a = -1, b = -1, all = -1;
    CHECK_EQ_INT(as_series_slope_between(&s, 0, 3540, 1800, 6, &a, NULL), 0);
    CHECK(near(a, 0.002, 1e-9));
    CHECK_EQ_INT(as_series_slope_between(&s, 3600, 7200, 1800, 6, &b, NULL), 0);
    CHECK(near(b, 0.0, 1e-12));
    CHECK_EQ_INT(as_series_slope_between(&s, 0, 7200, 1800, 6, &all, NULL), 0);
    CHECK(all > 0.0005 && all < 0.0015);
    /* the same as as_series_slope when the range ends at the newest bucket */
    double x = 0, y = 0;
    as_series_slope(&s, 7200, 5000, 600, 6, &x, NULL);
    as_series_slope_between(&s, 7200 - 5000, INFINITY, 600, 6, &y, NULL);
    CHECK(x == y);
    /* span and point limits apply inside the range only */
    CHECK_EQ_INT(as_series_slope_between(&s, 3000, 3500, 600, 2, &a, NULL), -1);
    CHECK_EQ_INT(as_series_slope_between(&s, 3000, 3700, 600, 20, &a, NULL), -1);
    CHECK_EQ_INT(as_series_slope_between(&s, 9000, 9900, 0, 1, &a, NULL), -1); /* empty */
    CHECK_EQ_INT(as_series_slope_between(&s, 600, 100, 0, 1, &a, NULL), -1);   /* reversed */
}

/* The fit also gives the slope's standard error, so a caller can ask
 * whether a trend is real or could be noise. Worked by hand: buckets at
 * t = 0 60 120 180 with means 0 1 0 1: slope 1/300, residuals
 * -0.2 0.6 -0.6 0.2, SSR 0.8, Sxx 18000, se = sqrt(0.8 / 2 / 18000). */
static void test_series_fit_standard_error(void)
{
    struct as_series s;
    as_series_init(&s, 60.0);
    const double v[4] = {0, 1, 0, 1};
    for (int i = 0; i < 4; i++)
        as_series_add(&s, 60.0 * i, v[i]);
    struct as_fit f;
    CHECK_EQ_INT(as_series_fit(&s, 0, INFINITY, 0, 2, &f), 0);
    CHECK_EQ_INT(f.n, 4);
    CHECK(near(f.slope, 1.0 / 300.0, 1e-12));
    CHECK(near(f.mean, 0.5, 1e-12));
    CHECK(near(f.se, sqrt(0.8 / 2.0 / 18000.0), 1e-12));
    /* a perfect line: no doubt at all */
    as_series_init(&s, 60.0);
    for (int i = 0; i < 30; i++)
        as_series_add(&s, 60.0 * i, 3.0 - 0.001 * 60.0 * i);
    CHECK_EQ_INT(as_series_fit(&s, 0, INFINITY, 0, 2, &f), 0);
    CHECK(near(f.slope, -0.001, 1e-12) && f.se < 1e-12);
    /* two points fit any line: the error is unknown (infinite) */
    as_series_init(&s, 60.0);
    as_series_add(&s, 0, 1);
    as_series_add(&s, 60, 2);
    CHECK_EQ_INT(as_series_fit(&s, 0, INFINITY, 0, 2, &f), 0);
    CHECK(isinf(f.se));
    CHECK_EQ_INT(as_series_fit(&s, 0, INFINITY, 0, 3, &f), -1); /* too few */
}

static void test_series_window_and_limits(void)
{
    struct as_series s;
    as_series_init(&s, 60.0);
    double slope = 0;
    CHECK_EQ_INT(as_series_slope(&s, 0, 3600, 0, 1, &slope, NULL), -1); /* empty */
    double lo, hi;
    CHECK_EQ_INT(as_series_minmax(&s, 0, 600, &lo, &hi), -1);
    /* old part slopes up, the last hour is flat: a 1 h window sees 0 */
    for (int t = 0; t < 7200; t += 10)
        as_series_add(&s, t, t < 3600 ? t * 0.001 : 3.6);
    CHECK_EQ_INT(as_series_slope(&s, 7190, 3000, 600, 6, &slope, NULL), 0);
    CHECK(near(slope, 0.0, 1e-12));
    /* too short a span, or too few points */
    CHECK_EQ_INT(as_series_slope(&s, 7190, 300, 600, 2, &slope, NULL), -1);
    CHECK_EQ_INT(as_series_slope(&s, 7190, 3000, 600, 1000, &slope, NULL), -1);
    /* out-of-order sample (older bucket) is refused, same bucket accepted */
    CHECK_EQ_INT(as_series_add(&s, 100.0, 1.0), -1);
    CHECK_EQ_INT(as_series_add(&s, 7195.0, 3.6), 0);
    CHECK_EQ_INT(as_series_add(&s, NAN, 1.0), -1);
    CHECK_EQ_INT(as_series_add(&s, 7196.0, INFINITY), -1);
    /* capacity is fixed: 10 000 buckets later it still holds AS_BUCKETS */
    for (int i = 0; i < 10000; i++)
        as_series_add(&s, 7200.0 + 60.0 * i, 1.0);
    CHECK_EQ_INT(s.count, AS_BUCKETS);
    as_series_reset(&s);
    CHECK_EQ_INT(s.count, 0);
    CHECK(s.bucket_s == 60.0);
}

static void test_series_bucket_means(void)
{
    struct as_series s;
    as_series_init(&s, 60.0);
    /* two buckets: [0,60) holds 1 and 3, [60,120) holds 10 -> means 2 and 10 */
    as_series_add(&s, 10.0, 1.0);
    as_series_add(&s, 50.0, 3.0);
    as_series_add(&s, 70.0, 10.0);
    double lo, hi;
    CHECK_EQ_INT(as_series_minmax(&s, 70.0, 1000.0, &lo, &hi), 0);
    CHECK(lo == 2.0 && hi == 10.0);
    double slope;
    /* line through (30, 2) and (70, 10): slope 0.2 */
    CHECK_EQ_INT(as_series_slope(&s, 70.0, 1000.0, 0.0, 2, &slope, NULL), 0);
    CHECK(near(slope, 0.2, 1e-12));
}

/* -------------------------------------------------------------- loss EWMA */

static void test_loss_closed_form(void)
{
    struct as_loss l;
    as_loss_reset(&l);
    CHECK(l.rate == 0.0);
    as_loss_update(&l, 0, 0.02);
    CHECK(l.rate == 0.0);
    as_loss_update(&l, 3, 0.02); /* three misses then one arrival */
    double r = (1.0 - pow(0.98, 3)) * 0.98;
    CHECK(near(l.rate, r, 1e-12));
    /* the same as applying the slots one by one */
    struct as_loss k;
    as_loss_reset(&k);
    double x = 0;
    for (int i = 0; i < 3; i++)
        x += 0.02 * (1.0 - x);
    x += 0.02 * (0.0 - x);
    CHECK(near(x, r, 1e-12));
    /* a steady 30 % loss converges near 0.3 */
    for (int i = 0; i < 5000; i++)
        as_loss_update(&k, (i % 10) < 3 ? 1 : 0, 0.02);
    CHECK(k.rate > 0.15 && k.rate < 0.45);
    /* huge gaps stay finite and below 1 */
    as_loss_update(&k, UINT64_MAX, 0.02);
    CHECK(k.rate >= 0.0 && k.rate < 1.0);
}

/* ------------------------------------------------------------ state machine */

struct step {
    double t;
    enum as_level lvl;
    enum gh_state want;
};

static int run_steps(const struct as_fsm_cfg *c, const struct step *s, size_t n)
{
    struct as_fsm f;
    as_fsm_reset(&f);
    int ok = 1;
    for (size_t i = 0; i < n; i++) {
        as_fsm_step(&f, c, s[i].lvl, s[i].t);
        if (f.state != s[i].want) {
            fprintf(stderr, "  step %zu (t=%g lvl=%d): state %d, want %d\n", i, s[i].t,
                    (int)s[i].lvl, (int)f.state, (int)s[i].want);
            ok = 0;
        }
    }
    return ok;
}

static void test_fsm_paths(void)
{
    const struct as_fsm_cfg c = {10.0, 20.0, 30.0};
    /* OK -> WATCH -> ALERT -> RECOVERING -> OK, dwell boundaries exact */
    const struct step a[] = {
        {0, AS_NONE, GH_STATE_OK},
        {5, AS_WATCH, GH_STATE_OK},      /* WATCH starts at 5           */
        {14.5, AS_WATCH, GH_STATE_OK},
        {15, AS_WATCH, GH_STATE_WATCH},  /* held exactly 10 s           */
        {16, AS_ALERT, GH_STATE_WATCH},  /* ALERT starts at 16          */
        {25.5, AS_ALERT, GH_STATE_WATCH},
        {26, AS_ALERT, GH_STATE_ALERT},
        {30, AS_WATCH, GH_STATE_ALERT},  /* below ALERT from 30         */
        {49.5, AS_NONE, GH_STATE_ALERT},
        {50, AS_NONE, GH_STATE_RECOVERING}, /* below ALERT for 20 s     */
        {60, AS_NONE, GH_STATE_RECOVERING}, /* NONE since 49.5          */
        {79, AS_NONE, GH_STATE_RECOVERING},
        {79.5, AS_NONE, GH_STATE_OK},    /* NONE held 30 s              */
    };
    CHECK(run_steps(&c, a, sizeof a / sizeof a[0]));

    /* OK -> ALERT directly; RECOVERING -> ALERT; RECOVERING -> WATCH */
    const struct step b[] = {
        {0, AS_ALERT, GH_STATE_OK},
        {10, AS_ALERT, GH_STATE_ALERT},
        {11, AS_NONE, GH_STATE_ALERT},
        {31, AS_NONE, GH_STATE_RECOVERING},
        {32, AS_ALERT, GH_STATE_RECOVERING},
        {42, AS_ALERT, GH_STATE_ALERT},
        {43, AS_WATCH, GH_STATE_ALERT},
        {63, AS_WATCH, GH_STATE_RECOVERING},
        {72.9, AS_WATCH, GH_STATE_RECOVERING},
        {73, AS_WATCH, GH_STATE_WATCH},  /* exactly WATCH held 30 s     */
        {74, AS_NONE, GH_STATE_WATCH},
        {94, AS_NONE, GH_STATE_OK},      /* WATCH -> OK after exit_s    */
    };
    CHECK(run_steps(&c, b, sizeof b / sizeof b[0]));
}

static void test_fsm_no_flapping(void)
{
    /* A level that alternates every second never stays anywhere for the
     * dwell time: the state must not move at all. */
    const struct as_fsm_cfg c = {10.0, 20.0, 30.0};
    struct as_fsm f;
    as_fsm_reset(&f);
    int changes = 0;
    for (int t = 0; t < 1000; t++)
        changes += as_fsm_step(&f, &c, (t % 2) ? AS_ALERT : AS_NONE, t);
    CHECK_EQ_INT(changes, 0);
    CHECK_EQ_INT(f.state, GH_STATE_OK);
    /* WATCH <-> ALERT alternating: reaches WATCH (>= WATCH held), never ALERT */
    as_fsm_reset(&f);
    for (int t = 0; t < 1000; t++)
        as_fsm_step(&f, &c, (t % 2) ? AS_ALERT : AS_WATCH, t);
    CHECK_EQ_INT(f.state, GH_STATE_WATCH);
}

/* Regression (review m3): while a diagnosis has no usable input it is not
 * stepped. When the input returns, the dwell must start again: evidence
 * from before the gap does not count. The state itself is kept. */
static void test_fsm_hold_restarts_dwell(void)
{
    const struct as_fsm_cfg c = {600.0, 900.0, 1800.0};
    struct as_fsm f;
    as_fsm_reset(&f);
    for (double t = 0; t <= 500; t += 1)
        as_fsm_step(&f, &c, AS_ALERT, t); /* 500 s of a 600 s dwell */
    CHECK_EQ_INT(f.state, GH_STATE_OK);
    as_fsm_hold(&f); /* input lost for an hour */
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_ALERT, 4100.0), 0);
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_ALERT, 4600.0), 0); /* 500 s after return */
    CHECK_EQ_INT(f.state, GH_STATE_OK);
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_ALERT, 4700.0), 1); /* 600 s after return */
    CHECK_EQ_INT(f.state, GH_STATE_ALERT);
    /* holding keeps the state */
    as_fsm_hold(&f);
    CHECK_EQ_INT(f.state, GH_STATE_ALERT);
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_NONE, 9000.0), 0);
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_NONE, 9899.0), 0);
    CHECK_EQ_INT(as_fsm_step(&f, &c, AS_NONE, 9900.0), 1); /* exit 900 s after return */
    CHECK_EQ_INT(f.state, GH_STATE_RECOVERING);
}

static void test_fsm_zero_dwell_and_time_back(void)
{
    const struct as_fsm_cfg z = {0.0, 0.0, 0.0};
    struct as_fsm f;
    as_fsm_reset(&f);
    CHECK_EQ_INT(as_fsm_step(&f, &z, AS_ALERT, 0.0), 1);
    CHECK_EQ_INT(f.state, GH_STATE_ALERT);
    CHECK_EQ_INT(as_fsm_step(&f, &z, AS_NONE, 1.0), 1);
    CHECK_EQ_INT(f.state, GH_STATE_RECOVERING);
    CHECK_EQ_INT(as_fsm_step(&f, &z, AS_NONE, 2.0), 1);
    CHECK_EQ_INT(f.state, GH_STATE_OK);
    /* time going back restarts the timers: no transition on old evidence */
    const struct as_fsm_cfg c = {10.0, 10.0, 10.0};
    as_fsm_reset(&f);
    as_fsm_step(&f, &c, AS_ALERT, 100.0);
    as_fsm_step(&f, &c, AS_ALERT, 50.0);  /* back in time: restart at 50 */
    as_fsm_step(&f, &c, AS_ALERT, 59.0);
    CHECK_EQ_INT(f.state, GH_STATE_OK);
    as_fsm_step(&f, &c, AS_ALERT, 60.0);
    CHECK_EQ_INT(f.state, GH_STATE_ALERT);
}

int main(void)
{
    printf("test_astats\n");
    RUN(test_ewma_closed_form);
    RUN(test_ewma_rate_independent);
    RUN(test_window_median_mad);
    RUN(test_hampel);
    RUN(test_series_exact_slope);
    RUN(test_series_slope_between);
    RUN(test_series_fit_standard_error);
    RUN(test_series_window_and_limits);
    RUN(test_series_bucket_means);
    RUN(test_loss_closed_form);
    RUN(test_fsm_paths);
    RUN(test_fsm_no_flapping);
    RUN(test_fsm_zero_dwell_and_time_back);
    RUN(test_fsm_hold_restarts_dwell);
    return TEST_REPORT();
}
