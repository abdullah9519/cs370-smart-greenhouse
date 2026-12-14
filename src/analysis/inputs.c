/* inputs.c - stage 1: one tracker per sensor. It decides whether each
 * reading can be trusted (range, spike, stuck, drift, step) and whether the
 * sensor is delivering at all (reported fault, process down, stale, lost
 * samples), and it holds a sensor in RECOVERING after a problem until enough
 * good samples arrive. Accepted readings go on to the features (stage 2).
 * Thresholds: analysis_internal.h; reasons: docs/ANALYSIS.md. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "analysis_internal.h"
#include "log.h"
#include "vpd.h"

#define WATCH_ISSUES                                                                  \
    (GH_ISSUE_DRIFT_WATCH | GH_ISSUE_LOSS_WATCH | GH_ISSUE_SPIKES | GH_ISSUE_STEP | \
     GH_ISSUE_DEGRADED)
#define GAP_ISSUES (GH_ISSUE_FAULT | GH_ISSUE_DOWN | GH_ISSUE_STALE)

static const char *backend_label(void)
{
    return gh_backend_name(g_an.backend);
}

/* ---------------------------------------------------------------- helpers */

static unsigned values_of(const struct gh_msg *m, double v[AN_MAX_CH])
{
    switch (m->sensor_id) {
    case GH_SENSOR_SOIL:
        v[0] = m->soil_pct;
        return 1;
    case GH_SENSOR_CLIMATE:
        v[0] = m->temp_c;
        v[1] = m->rh_pct;
        return 2;
    default:
        v[0] = m->lux;
        return 1;
    }
}

static bool in_range(enum gh_sensor id, unsigned c, double x)
{
    switch (id) {
    case GH_SENSOR_SOIL:
        return x >= TH_SOIL_MIN && x <= TH_SOIL_MAX;
    case GH_SENSOR_CLIMATE:
        return c == 0 ? (x >= TH_TEMP_MIN && x <= TH_TEMP_MAX) : (x >= TH_RH_MIN && x <= TH_RH_MAX);
    default:
        return x >= TH_LUX_MIN && x <= TH_LUX_MAX;
    }
}

/* Smallest deviation from the median that can count as a spike. */
static double spike_floor(const struct an_sensor *s, unsigned c)
{
    switch (s->id) {
    case GH_SENSOR_SOIL:
        return TH_HAMPEL_SOIL;
    case GH_SENSOR_CLIMATE:
        return c == 0 ? TH_HAMPEL_TEMP : TH_HAMPEL_RH;
    default: {
        double med = 0.0;
        as_window_median(&s->win[0], &med, NULL);
        return TH_HAMPEL_LUX_FRAC * fabs(med) + TH_HAMPEL_LUX_ABS;
    }
    }
}

/* Values that may legitimately repeat exactly (saturation, night). */
static bool stuck_exempt(enum gh_sensor id, const double v[AN_MAX_CH])
{
    switch (id) {
    case GH_SENSOR_SOIL:
        return v[0] <= TH_STUCK_SOIL_LO || v[0] >= TH_STUCK_SOIL_HI;
    case GH_SENSOR_CLIMATE:
        return v[1] >= TH_STUCK_RH_HI;
    default:
        return v[0] <= TH_STUCK_LUX_LO;
    }
}

static uint64_t stale_ns(const struct an_sensor *s)
{
    double ms = (double)s->period_ms * TH_STALE_PERIODS;
    if (ms < TH_STALE_MIN_WALL_S * 1000.0)
        ms = TH_STALE_MIN_WALL_S * 1000.0;
    return (uint64_t)ms * 1000000ull;
}

/* Forget the short-term history (after a data gap or a clock step). */
static void reset_windows(struct an_sensor *s)
{
    for (unsigned c = 0; c < AN_MAX_CH; c++)
        as_window_reset(&s->win[c]);
    s->prev_accepted = false;
    s->spike_pending = false;
    s->have_shift_ref = false;
    s->have_last_rej = false;
    s->in_doubt = false;
    s->stuck_n = 0;
    s->issues &= ~GH_ISSUE_STUCK;
}

static void reset_trend(struct an_sensor *s)
{
    as_series_reset(&s->series);
    if (s->id == GH_SENSOR_SOIL)
        as_series_reset(&g_an.soil_med);
    s->have_bucket = false;
    s->slope_ok = false;
    s->drift_since = NAN;
    s->issues &= ~(GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH);
}

void in_reset(struct an_sensor *s, enum gh_sensor id, uint32_t period_ms)
{
    memset(s, 0, sizeof *s);
    s->id = id;
    s->nch = id == GH_SENSOR_CLIMATE ? 2 : 1;
    s->period_ms = period_ms;
    for (unsigned c = 0; c < AN_MAX_CH; c++) {
        as_window_reset(&s->win[c]);
        as_ewma_reset(&s->ew[c]);
        s->val[c] = NAN;
        s->stuck_val[c] = NAN;
    }
    as_loss_reset(&s->loss);
    as_series_init(&s->series, TH_BUCKET_S);
    s->drift_since = NAN;
    s->step_until = -INFINITY;
    s->last_water_t = -INFINITY;
    s->good_t0 = NAN;
    s->state = GH_INPUT_UNKNOWN;
    s->level = GH_STATE_OK;
}

/* ------------------------------------------------------------ reasons */

const char *in_reason(const struct an_sensor *s, char *buf, size_t cap)
{
    const char *n = gh_sensor_name(s->id);
    uint32_t i = s->issues;
    double age = s->seen ? (double)(g_an.now_ns > s->last_rx_ns ? g_an.now_ns - s->last_rx_ns : 0) / 1e9
                         : (double)(g_an.now_ns > g_an.t0_ns ? g_an.now_ns - g_an.t0_ns : 0) / 1e9;
    if (i & GH_ISSUE_DOWN)
        an_reason(buf, cap, "%s process down", n);
    else if (i & GH_ISSUE_FAULT)
        an_reason(buf, cap, "%s reports FAULT (no reading)", n);
    else if (i & GH_ISSUE_STALE)
        an_reason(buf, cap, "%s no data for %.0fs", n, age);
    else if (i & GH_ISSUE_STUCK)
        an_reason(buf, cap, "%s stuck %.0f min (identical readings)", n,
                  (s->last_rx_t - s->stuck_t0) / 60.0);
    else if (i & GH_ISSUE_RANGE)
        an_reason(buf, cap, "%s out of range x%u", n, s->range_run);
    else if (i & GH_ISSUE_LOSS)
        an_reason(buf, cap, "%s %.0f%% samples lost", n, 100.0 * s->loss.rate);
    else if (i & (GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH))
        an_reason(buf, cap, "%s %sdrift %+.2f%s/h for %.0f min", n,
                  s->id == GH_SENSOR_CLIMATE ? "dew point " : "", s->drift_rate,
                  s->id == GH_SENSOR_CLIMATE ? "C" : "%",
                  isnan(s->drift_since) ? 0.0 : (s->last_rx_t - s->drift_since) / 60.0);
    else if (i & GH_ISSUE_LOSS_WATCH)
        an_reason(buf, cap, "%s %.0f%% samples lost", n, 100.0 * s->loss.rate);
    else if (i & GH_ISSUE_SPIKES)
        an_reason(buf, cap, "%s repeated spikes (%llu total)", n, (unsigned long long)s->spikes);
    else if (i & GH_ISSUE_STEP)
        an_reason(buf, cap, "%s step %+.1f%% in 10 min", n, s->step_size);
    else if (i & GH_ISSUE_DEGRADED)
        an_reason(buf, cap, "%s reports degraded readings", n);
    else if (s->recovering)
        an_reason(buf, cap, "%s recovering (%u/%d good samples)", n, s->good_n, TH_RECOVER_SAMPLES);
    else if (!s->seen)
        an_reason(buf, cap, "%s waiting for data", n);
    else
        an_reason(buf, cap, "%s ok", n);
    return buf;
}

static const char *issue_words(uint32_t i)
{
    if (i & GH_ISSUE_DOWN)
        return "process down";
    if (i & GH_ISSUE_FAULT)
        return "fault";
    if (i & GH_ISSUE_STALE)
        return "no data";
    if (i & GH_ISSUE_STUCK)
        return "stuck";
    if (i & GH_ISSUE_RANGE)
        return "out of range";
    if (i & GH_ISSUE_LOSS)
        return "samples lost";
    if (i & GH_ISSUE_DRIFT)
        return "drift";
    return "problem";
}

/* ------------------------------------------------- state and recovery */

/* Track ALERT-level problems: their start (an "episode") and their end,
 * which starts the RECOVERING holdoff. */
static void update_episode(struct an_sensor *s, double t)
{
    uint32_t a = s->issues & GH_ISSUE_ALERT_MASK;
    if (a) {
        if (!s->in_episode) {
            s->in_episode = true;
            s->episode_t0 = t;
            s->episode_issues = 0;
            g_an.stats.episodes[s->id]++;
        }
        if ((a & GAP_ISSUES) && !(s->episode_issues & GAP_ISSUES))
            reset_windows(s); /* data stops: old history says nothing about new data */
        s->episode_issues |= a;
        s->recovering = false;
        s->good_n = 0;
    } else if (s->in_episode) {
        s->in_episode = false;
        s->recovering = true;
        s->good_n = 0;
        s->good_t0 = NAN;
    }
}

static void update_state(struct an_sensor *s)
{
    uint32_t i = s->issues;
    enum gh_input_state st;
    if (i & GH_ISSUE_DOWN)
        st = GH_INPUT_DOWN;
    else if (i & GH_ISSUE_FAULT)
        st = GH_INPUT_FAULT;
    else if (i & GH_ISSUE_STALE)
        st = GH_INPUT_STALE;
    else if (!s->seen)
        st = GH_INPUT_UNKNOWN;
    else if (i)
        st = GH_INPUT_SUSPECT;
    else if (s->recovering)
        st = GH_INPUT_RECOVERING;
    else
        st = GH_INPUT_OK;
    s->level = (i & GH_ISSUE_ALERT_MASK) ? GH_STATE_ALERT
               : i                       ? GH_STATE_WATCH
               : s->recovering           ? GH_STATE_RECOVERING
                                         : GH_STATE_OK;
    if (st == s->state)
        return;
    char why[GH_REASON_MAX];
    in_reason(s, why, sizeof why);
    bool bad = st == GH_INPUT_FAULT || st == GH_INPUT_STALE || st == GH_INPUT_DOWN ||
               st == GH_INPUT_SUSPECT;
    log_msg(bad ? LOG_LVL_WARN : LOG_LVL_INFO, "analysis: sensor %s %s -> %s: %s (%s data)",
            gh_sensor_name(s->id), gh_input_state_name(s->state), gh_input_state_name(st), why,
            backend_label());
    s->state = st;
}

/* Issues that depend on the current time. */
static void refresh_issues(struct an_sensor *s, double t)
{
    unsigned n = 0;
    double sp = (double)s->period_ms / 1000.0 * (double)g_an.cfg.speed;
    double win = fmax(TH_SPIKE_WINDOW_S, TH_SPIKE_WIN_READINGS * sp);
    for (unsigned k = 0; k < s->spike_n; k++)
        if (t - s->spike_t[k] <= win)
            n++;
    if (n >= TH_SPIKE_COUNT)
        s->issues |= GH_ISSUE_SPIKES;
    else
        s->issues &= ~GH_ISSUE_SPIKES;

    if (t < s->step_until)
        s->issues |= GH_ISSUE_STEP;
    else
        s->issues &= ~GH_ISSUE_STEP;

    double r = s->loss.rate;
    s->loss_alert = s->loss_alert ? r >= TH_LOSS_ALERT_EXIT : r >= TH_LOSS_ALERT;
    s->loss_watch = s->loss_watch ? r >= TH_LOSS_WATCH_EXIT : r >= TH_LOSS_WATCH;
    s->issues &= ~(GH_ISSUE_LOSS | GH_ISSUE_LOSS_WATCH);
    if (s->loss_alert)
        s->issues |= GH_ISSUE_LOSS;
    else if (s->loss_watch)
        s->issues |= GH_ISSUE_LOSS_WATCH;
}

/* ------------------------------------------------------------- features */

/* Drift: a slow steady trend the physics does not allow (soil rising with
 * no watering; dew point climbing for hours). Evaluated once per bucket. */
static void check_drift(struct an_sensor *s, double t)
{
    struct as_fit f;
    bool cond = false;
    if (s->id == GH_SENSOR_SOIL) {
        double med = 0.0;
        as_window_median(&s->win[0], &med, NULL);
        /* at high speed 3 h holds few readings (11 at speed 200) and noise
         * swamps the slope: the window then grows to 30 readings */
        double sp = (double)s->period_ms / 1000.0 * (double)g_an.cfg.speed;
        double win = fmax(TH_DRIFT_SOIL_WIN_S, TH_DRIFT_WIN_READINGS * sp);
        double span = fmax(TH_DRIFT_SOIL_SPAN_S, TH_DRIFT_SPAN_READINGS * sp);
        if (t - s->last_water_t >= TH_DRIFT_SOIL_BLACKOUT_S && med < TH_DRIFT_SOIL_SAT_PCT &&
            as_series_fit(&s->series, t - win, INFINITY, span, TH_DRIFT_MIN_POINTS, &f) == 0) {
            s->drift_rate = f.slope * 3600.0;
            cond = s->drift_rate >= (isnan(s->drift_since) ? TH_DRIFT_SOIL_PCT_H : TH_DRIFT_SOIL_EXIT_PCT_H) &&
                   f.slope >= TH_DRIFT_SIG * f.se;
        }
    } else if (s->id == GH_SENSOR_CLIMATE) {
        /* The air's moisture can change fast for real (vents, misting, a
         * dry-air spell ending): that is a step. A drifting sensor is a
         * steady ramp, so both halves of the window must rise too. */
        double half = TH_DRIFT_DEW_WIN_S / 2.0, older = 0.0, newer = 0.0;
        if (as_series_fit(&s->series, t - TH_DRIFT_DEW_WIN_S, INFINITY, TH_DRIFT_DEW_SPAN_S,
                          TH_DRIFT_MIN_POINTS, &f) == 0) {
            double slope = f.slope;
            s->drift_rate = slope * 3600.0;
            cond = s->drift_rate >= (isnan(s->drift_since) ? TH_DRIFT_DEW_C_H : TH_DRIFT_DEW_EXIT_C_H) &&
                   slope >= TH_DRIFT_SIG * f.se;
            if (cond)
                cond = as_series_slope_between(&s->series, t - 2.0 * half, t - half, half / 2.0,
                                               TH_DRIFT_MIN_POINTS / 2, &older, NULL) == 0 &&
                       as_series_slope_between(&s->series, t - half, INFINITY, half / 2.0,
                                               TH_DRIFT_MIN_POINTS / 2, &newer, NULL) == 0 &&
                       older >= TH_DRIFT_HALF_FRAC * slope && newer >= TH_DRIFT_HALF_FRAC * slope;
        }
    }
    if (!cond) {
        s->drift_since = NAN;
        s->issues &= ~(GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH);
        return;
    }
    if (isnan(s->drift_since))
        s->drift_since = t;
    double held = t - s->drift_since;
    s->issues &= ~(GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH);
    if (held >= TH_DRIFT_ALERT_S)
        s->issues |= GH_ISSUE_DRIFT;
    else if (held >= TH_DRIFT_WATCH_S)
        s->issues |= GH_ISSUE_DRIFT_WATCH;
}

/* Soil only: a fast rise is watering (real); a fast fall is not physical
 * (soil dries at most ~1-2 %/h): the sensor stepped. Both restart the trend. */
static void soil_events(struct an_sensor *s, double x, double t)
{
    /* the window covers at least 2.5 readings: at speed 200 soil comes
     * every 1000 simulated s, longer than the 10 min window itself */
    double spacing = (double)s->period_ms / 1000.0 * (double)g_an.cfg.speed;
    double win = TH_EVENT_WIN_READINGS * spacing;
    if (win < TH_WATER_WIN_S)
        win = TH_WATER_WIN_S;
    double lo, hi;
    bool have = as_series_minmax(&g_an.soil_med, t, win, &lo, &hi) == 0;
    if (s->have_shift_ref) {
        /* the median just moved after a run of rejected readings (a jump
         * too big for the spike test): compare with the level before the
         * run, however long the run took (review C1) */
        lo = have ? fmin(lo, s->shift_ref) : s->shift_ref;
        hi = have ? fmax(hi, s->shift_ref) : s->shift_ref;
        have = true;
        s->have_shift_ref = false;
    }
    if (!have)
        return;
    if (x - lo > TH_WATER_RISE_PCT) {
        if (t - s->last_water_t >= TH_WATER_REPEAT_S) {
            g_an.stats.waterings++;
            LOG_INFO("analysis: watering seen: SOIL %.1f%% -> %.1f%% (%s data)", lo, x, backend_label());
        }
        s->last_water_t = t;
        reset_trend(s);
    } else if (hi - x > TH_SOIL_STEP_PCT) {
        s->step_until = t + TH_SOIL_STEP_HOLD_S;
        s->step_size = x - hi;
        reset_trend(s);
    }
}

static void accept_features(struct an_sensor *s, const double v[AN_MAX_CH], double t)
{
    double tau = s->id == GH_SENSOR_SOIL ? TH_TAU_SOIL_S : TH_TAU_AIR_S;
    for (unsigned c = 0; c < s->nch; c++) {
        s->val[c] = v[c];
        as_ewma_add(&s->ew[c], t, v[c], tau);
    }
    s->val_t = t;
    s->have_val = true;

    double x = NAN;
    if (s->id == GH_SENSOR_SOIL) {
        /* events use the median of the last 9 readings: soil noise (~0.8 %)
         * would fake "waterings". The trend uses the raw reading. */
        double med = 0.0;
        as_window_median(&s->win[0], &med, NULL);
        soil_events(s, med, t);
        as_series_add(&g_an.soil_med, t, med);
        x = v[0];
    } else if (s->id == GH_SENSOR_CLIMATE && v[1] < TH_STUCK_RH_HI) {
        x = gh_dewpoint_c(v[0], v[1]); /* saturated air says nothing about drift */
    }
    if (!isfinite(x) || as_series_add(&s->series, t, x) != 0)
        return;
    int64_t k = (int64_t)floor(t / TH_BUCKET_S);
    if (s->have_bucket && k == s->last_bucket)
        return;
    s->have_bucket = true;
    s->last_bucket = k;
    if (s->id == GH_SENSOR_SOIL) {
        struct as_fit f;
        double sp = (double)s->period_ms / 1000.0 * (double)g_an.cfg.speed;
        double win = fmax(TH_SOIL_SLOPE_WIN_S, TH_SOIL_SLOPE_READINGS * sp);
        s->slope_ok = as_series_fit(&s->series, t - win, INFINITY, TH_SOIL_SLOPE_SPAN_S,
                                    TH_SOIL_SLOPE_POINTS, &f) == 0 &&
                      f.se * 3600.0 <= TH_SOIL_SLOPE_MAX_SE_H;
        s->slope_h = s->slope_ok ? f.slope * 3600.0 : 0.0;
    }
    check_drift(s, t);
}

static void stuck_update(struct an_sensor *s, const double v[AN_MAX_CH], double t)
{
    bool same = s->stuck_n > 0;
    for (unsigned c = 0; c < s->nch && same; c++)
        if (fabs(v[c] - s->stuck_val[c]) > TH_STUCK_EPS * fmax(1.0, fabs(v[c])))
            same = false;
    if (stuck_exempt(s->id, v) || !same) {
        memcpy(s->stuck_val, v, sizeof s->stuck_val);
        s->stuck_n = 1;
        s->stuck_t0 = t;
    } else {
        s->stuck_n++;
    }
    s->stuck = s->stuck_n >= TH_STUCK_SAMPLES && t - s->stuck_t0 >= TH_STUCK_S;
    if (s->stuck)
        s->issues |= GH_ISSUE_STUCK;
    else
        s->issues &= ~GH_ISSUE_STUCK;
}

/* Range and spike checks. Returns true if the reading is accepted. */
static bool check_values(struct an_sensor *s, const struct gh_msg *m, double t)
{
    double v[AN_MAX_CH] = {NAN, NAN};
    unsigned n = values_of(m, v);
    for (unsigned c = 0; c < n; c++) {
        if (!in_range(s->id, c, v[c])) {
            s->rejected++;
            g_an.stats.rejected_range++;
            s->range_run++;
            if (s->range_run >= TH_RANGE_RUN)
                s->issues |= GH_ISSUE_RANGE;
            s->prev_accepted = false;
            s->spike_pending = false;
            s->have_last_rej = false;
            s->in_doubt = false;
            return false; /* never enters the windows: it would move the median */
        }
    }
    s->range_run = 0;
    s->issues &= ~GH_ISSUE_RANGE;

    bool spike = false, out[AN_MAX_CH] = {false, false};
    double med[AN_MAX_CH] = {0.0, 0.0};
    for (unsigned c = 0; c < n; c++) {
        out[c] = as_hampel_outlier(&s->win[c], v[c], spike_floor(s, c));
        spike |= out[c];
        as_window_median(&s->win[c], &med[c], NULL);
    }
    if (spike && s->have_last_rej) {
        /* Two jumps in a row that agree with each other (same side, within
         * the spike floor) are a real level change, e.g. a watering: believe
         * it at the second reading instead of waiting for 5 of 9 (review M2) */
        bool agree = true;
        for (unsigned c = 0; c < n; c++) {
            if (fabs(v[c] - s->last_rej[c]) > spike_floor(s, c) ||
                (v[c] - med[c]) * (s->last_rej[c] - med[c]) < 0.0)
                agree = false;
        }
        if (agree) {
            for (unsigned c = 0; c < n; c++) {
                as_window_reset(&s->win[c]);
                as_window_push(&s->win[c], s->last_rej[c]);
            }
            spike = false;
            s->spike_pending = false; /* a level change, not a spike */
            s->have_last_rej = false;
        }
    }
    for (unsigned c = 0; c < n; c++)
        as_window_push(&s->win[c], v[c]); /* a level that persists moves the median */
    if (spike) {
        memcpy(s->last_rej, v, sizeof s->last_rej);
        s->have_last_rej = true;
        s->in_doubt = true;
        s->rejected++;
        g_an.stats.rejected_spike++;
        /* isolated only if the reading before was fine; a second outlier in
         * a row means a real level shift (e.g. watering), not a spike */
        if (s->prev_accepted) {
            for (unsigned c = 0; c < n; c++) {
                s->spike_med[c] = med[c];
                s->spike_dev[c] = out[c] ? v[c] - med[c] : 0.0;
            }
            if (s->id == GH_SENSOR_SOIL) {
                s->shift_ref = med[0];
                s->have_shift_ref = true;
            }
        }
        s->spike_pending = s->prev_accepted;
        s->spike_pending_t = t;
        s->prev_accepted = false;
        return false;
    }
    bool came_back = true; /* a spike returns to the old level; a trend does not */
    for (unsigned c = 0; c < n; c++)
        if (s->spike_dev[c] != 0.0 &&
            fabs(v[c] - s->spike_med[c]) > TH_SPIKE_RETURN_FRAC * fabs(s->spike_dev[c]))
            came_back = false;
    if (s->spike_pending && came_back) {
        s->spike_pending = false;
        s->spikes++;
        g_an.stats.spikes++;
        s->spike_t[s->spike_next] = s->spike_pending_t;
        s->spike_next = (s->spike_next + 1) % 8;
        if (s->spike_n < 8)
            s->spike_n++;
    }
    s->spike_pending = false;
    s->have_last_rej = false;
    s->in_doubt = false;
    s->prev_accepted = true;
    stuck_update(s, v, t);
    accept_features(s, v, t);
    return true;
}

/* ------------------------------------------------------------------ feed */

void in_feed(const struct gh_msg *m)
{
    struct an_sensor *s = &g_an.sens[m->sensor_id];
    double t = an_sim_t(m->t_sample_ns);

    if (s->have_seq) {
        if (m->seq > s->last_seq + 1)
            g_an.stats.seq_gaps += m->seq - s->last_seq - 1;
        else if (m->seq < s->last_seq) {
            g_an.stats.restarts++;
            LOG_INFO("analysis: sensor %s seq %llu -> %llu: new worker process (%s data)",
                     gh_sensor_name(s->id), (unsigned long long)s->last_seq,
                     (unsigned long long)m->seq, backend_label());
        }
    }
    s->have_seq = true;
    s->last_seq = m->seq;

    bool newest = !s->seen || m->t_sample_ns > s->last_rx_ns;
    if (s->seen && m->t_sample_ns + (uint64_t)(TH_TIME_BACK_WALL_S * 1e9) < s->last_rx_ns) {
        g_an.stats.time_regressions++;
        if (++s->warn_n <= 3 || s->warn_n % 100 == 0)
            LOG_WARN("analysis: sensor %s time went back %.1fs: history reset (%s data)",
                     gh_sensor_name(s->id), (double)(s->last_rx_ns - m->t_sample_ns) / 1e9,
                     backend_label());
        reset_windows(s);
        reset_trend(s);
        for (unsigned c = 0; c < AN_MAX_CH; c++)
            as_ewma_reset(&s->ew[c]);
        newest = true;
    } else if (s->seen && m->t_sample_ns > s->last_rx_ns) {
        /* lost samples: slots skipped in a short gap (a long gap is STALE) */
        uint64_t gap = m->t_sample_ns - s->last_rx_ns;
        uint64_t missed = 0;
        if (gap < stale_ns(s) && !(s->issues & GAP_ISSUES)) {
            double slots = (double)gap / ((double)s->period_ms * 1e6);
            long r = lround(slots);
            if (r > 1)
                missed = (uint64_t)(r - 1);
        }
        as_loss_update(&s->loss, missed, TH_LOSS_BETA);
    }
    if (newest) {
        s->last_rx_ns = m->t_sample_ns;
        s->last_rx_t = t;
    }
    s->seen = true;
    s->down = false;
    s->records++;
    s->last_status = m->status;
    s->issues &= ~(GH_ISSUE_DOWN | GH_ISSUE_STALE);

    bool accepted = false;
    if (m->status == GH_STATUS_FAULT) {
        s->issues |= GH_ISSUE_FAULT;
        s->issues &= ~GH_ISSUE_DEGRADED;
        s->prev_accepted = false;
        s->spike_pending = false;
    } else {
        s->issues &= ~GH_ISSUE_FAULT;
        if (m->status == GH_STATUS_DEGRADED)
            s->issues |= GH_ISSUE_DEGRADED;
        else
            s->issues &= ~GH_ISSUE_DEGRADED;
        accepted = check_values(s, m, t);
    }
    refresh_issues(s, t);
    update_episode(s, t);

    if (accepted && s->recovering) {
        if (s->good_n == 0)
            s->good_t0 = t;
        s->good_n++;
        if (s->good_n >= TH_RECOVER_SAMPLES && t - s->good_t0 >= TH_RECOVER_S) {
            s->recovering = false;
            g_an.stats.recoveries[s->id]++;
            LOG_INFO("analysis: sensor %s recovered after %.1f min (%s) (%s data)",
                     gh_sensor_name(s->id), (t - s->episode_t0) / 60.0,
                     issue_words(s->episode_issues), backend_label());
        }
    }
    update_state(s);
}

void in_health(enum gh_sensor id, enum gh_status st)
{
    struct an_sensor *s = &g_an.sens[id];
    /* Only a death is news. "Process up again" is not data: the next record
     * clears DOWN (CONTRACT section 2). */
    if (st != GH_STATUS_FAULT || s->down)
        return;
    s->down = true;
    s->issues |= GH_ISSUE_DOWN;
    update_episode(s, g_an.ticked ? g_an.now_t : s->last_rx_t);
    update_state(s);
}

void in_tick(void)
{
    for (int k = 0; k < GH_SENSOR_COUNT; k++) {
        struct an_sensor *s = &g_an.sens[k];
        uint64_t ref = s->seen ? s->last_rx_ns : g_an.t0_ns;
        uint64_t limit = stale_ns(s);
        if (!s->seen) { /* startup grace (PROPOSED, see analysis_internal.h) */
            uint64_t grace = (uint64_t)(TH_STARTUP_GRACE_WALL_S * 1e9) +
                             (uint64_t)s->period_ms * 1000000ull;
            if (grace > limit)
                limit = grace;
        }
        if (g_an.now_ns >= ref && g_an.now_ns - ref >= limit)
            s->issues |= GH_ISSUE_STALE;
        else
            s->issues &= ~GH_ISSUE_STALE;
        refresh_issues(s, g_an.now_t);
        update_episode(s, g_an.now_t);
        update_state(s);
    }
}

bool in_usable(const struct an_sensor *s)
{
    return s->have_val && !(s->issues & GH_ISSUE_ALERT_MASK);
}

double in_quality(const struct an_sensor *s)
{
    double q = 1.0;
    if (s->recovering)
        q *= Q_RECOVERING;
    if (s->issues & WATCH_ISSUES)
        q *= Q_WATCH_ISSUE;
    return q;
}
