/* diagnose.c - stages 2 and 3: fuse the trusted readings into features
 * (leaf temperature, leaf VPD, soil level and drying rate) and run the three
 * diagnoses. Each one combines at least two sensors. HEAT_STRESS and
 * SOIL_DRYING go through a state machine with dwell times and hysteresis
 * (astats.c), so a single noisy reading can never change what the user is
 * told. SENSOR_SUSPECT has no state machine of its own: it is the worst
 * per-sensor state, and each sensor's issues already have their own dwell
 * and recovery holdoff (inputs.c).
 * Thresholds: analysis_internal.h; reasons: docs/ANALYSIS.md. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "analysis_internal.h"
#include "log.h"
#include "vpd.h"

static const struct as_fsm_cfg k_heat = {TH_HEAT_ENTER_S, TH_HEAT_EXIT_S, TH_HEAT_CLEAR_S};
static const struct as_fsm_cfg k_soil = {TH_SOIL_ENTER_S, TH_SOIL_EXIT_S, TH_SOIL_CLEAR_S};

/* Dwell times, stretched so that each spans >= 2 readings of the input
 * the diagnosis is about. Below speed 60 this changes nothing. */
static struct as_fsm_cfg dwell(const struct as_fsm_cfg *c, double spacing_s)
{
    double m = TH_DWELL_READINGS * spacing_s;
    struct as_fsm_cfg r = {fmax(c->enter_s, m), fmax(c->exit_s, m), fmax(c->clear_s, m)};
    return r;
}

static double spacing(enum gh_sensor s)
{
    return (double)g_an.sens[s].period_ms / 1000.0 * (double)g_an.cfg.speed;
}

static double clamp01(double x)
{
    return x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x);
}

/* confidence = input quality x evidence; evidence = 0.5 + 0.5 * margin.
 * The plain numbers below (0.5, 0.6 and the margin divisors) are scaling
 * constants chosen by hand so that confidence reads as "how sure", not
 * calibrated probabilities; docs/ANALYSIS.md section 5 lists them. */
static double conf_of(double quality, double margin)
{
    return clamp01(clamp01(quality) * (0.5 + 0.5 * clamp01(margin)));
}

static void log_change(enum gh_diag d, enum gh_state from, const struct gh_diag_report *r)
{
    g_an.stats.transitions[d]++;
    log_msg(r->state == GH_STATE_ALERT ? LOG_LVL_WARN : LOG_LVL_INFO,
            "analysis: diag %s %s -> %s conf=%.2f%s: %s (%s data)", gh_diag_name(d),
            gh_state_name(from), gh_state_name(r->state), r->confidence,
            r->degraded ? " degraded" : "", r->reason, gh_backend_name(g_an.backend));
}

/* Step the state machine of d with this tick's level; log a change. */
static void step(enum gh_diag d, const struct as_fsm_cfg *c, enum as_level lvl)
{
    struct an_diag *g = &g_an.diag[d];
    as_fsm_step(&g->fsm, c, lvl, g_an.now_t);
}

static void publish(enum gh_diag d, enum gh_state st, double conf, bool degraded, const char *why)
{
    struct gh_diag_report *r = &g_an.diag[d].rep;
    enum gh_state from = r->state;
    r->state = st;
    r->confidence = clamp01(conf);
    r->degraded = degraded;
    snprintf(r->reason, sizeof r->reason, "%s", why);
    if (st != from)
        log_change(d, from, r);
}

/* Time a diagnosis has been without usable input, for the held state. */
static double held_quality(const struct an_sensor *s)
{
    double since = s->in_episode ? s->episode_t0 : s->val_t;
    double q = 1.0 - (g_an.now_t - since) / TH_HOLD_DECAY_S;
    return q < Q_HOLD_MIN ? Q_HOLD_MIN : q;
}

/* ------------------------------------------------------------- features */

static void features(void)
{
    const struct an_sensor *cl = &g_an.sens[GH_SENSOR_CLIMATE];
    const struct an_sensor *li = &g_an.sens[GH_SENSOR_LIGHT];
    g_an.climate_ok = in_usable(cl);
    g_an.light_ok = in_usable(li);
    g_an.soil_ok = in_usable(&g_an.sens[GH_SENSOR_SOIL]);
    if (g_an.climate_ok) {
        g_an.air_c = cl->ew[0].value;
        g_an.rh = cl->ew[1].value < 0 ? 0 : (cl->ew[1].value > 100 ? 100 : cl->ew[1].value);
    }
    g_an.lux = g_an.light_ok ? (li->ew[0].value > 0 ? li->ew[0].value : 0.0) : 0.0;
    if (g_an.climate_ok) {
        /* sunlit leaves run warmer than the air (+2 C per 20 000 lux, at most +3 C) */
        double sun = g_an.lux * TH_LEAF_C_PER_LUX;
        if (sun > TH_LEAF_SUN_CAP * 20000.0 * TH_LEAF_C_PER_LUX)
            sun = TH_LEAF_SUN_CAP * 20000.0 * TH_LEAF_C_PER_LUX;
        g_an.leaf_c = g_an.air_c + sun;
        /* leaf-to-air VPD: saturation at the leaf minus the air's actual vapor */
        g_an.leaf_vpd = gh_es_kpa(g_an.leaf_c) - g_an.rh / 100.0 * gh_es_kpa(g_an.air_c);
    }
}

/* ----------------------------------------------------------- HEAT_STRESS */

static void heat(void)
{
    const struct an_sensor *cl = &g_an.sens[GH_SENSOR_CLIMATE];
    const struct an_sensor *li = &g_an.sens[GH_SENSOR_LIGHT];
    struct an_diag *g = &g_an.diag[GH_DIAG_HEAT_STRESS];
    char why[GH_REASON_MAX];
    if (!g_an.climate_ok) {
        if (!cl->have_val) {
            publish(GH_DIAG_HEAT_STRESS, GH_STATE_OK, 0.0, true, "waiting for climate data");
            return;
        }
        /* keep the last decision; say so; trust it less and less. The dwell
         * restarts when data returns (evidence across the gap is not joined) */
        as_fsm_hold(&g->fsm); /* heat: no dwell across the gap */
        double q = held_quality(cl);
        double since = cl->in_episode ? cl->episode_t0 : cl->val_t;
        an_reason(why, sizeof why, "no usable climate data %.0f min: state held", (g_an.now_t - since) / 60.0);
        publish(GH_DIAG_HEAT_STRESS, g->fsm.state, 0.5 * q, true, why);
        return;
    }
    double L = g_an.leaf_c, V = g_an.leaf_vpd;
    enum gh_state st = g->fsm.state;
    bool alert = st == GH_STATE_ALERT
                     ? (L >= TH_HEAT_ALERT_EXIT_LEAF_C && V >= TH_HEAT_ALERT_EXIT_VPD) ||
                           L >= TH_HEAT_EXTREME_EXIT_C
                     : (L >= TH_HEAT_ALERT_LEAF_C && V >= TH_HEAT_ALERT_VPD) || L >= TH_HEAT_EXTREME_C;
    bool watch = st == GH_STATE_OK ? L >= TH_HEAT_WATCH_LEAF_C || V >= TH_HEAT_WATCH_VPD
                                   : L >= TH_HEAT_WATCH_EXIT_LEAF_C || V >= TH_HEAT_WATCH_EXIT_VPD;
    struct as_fsm_cfg hc = dwell(&k_heat, fmax(spacing(GH_SENSOR_CLIMATE), spacing(GH_SENSOR_LIGHT)));
    step(GH_DIAG_HEAT_STRESS, &hc, alert ? AS_ALERT : (watch ? AS_WATCH : AS_NONE));
    st = g->fsm.state;

    double m;
    switch (st) {
    case GH_STATE_ALERT:
        m = fmax(fmin((L - TH_HEAT_ALERT_LEAF_C) / 3.0, (V - TH_HEAT_ALERT_VPD) / 1.5),
                 (L - TH_HEAT_EXTREME_C) / 3.0);
        break;
    case GH_STATE_WATCH:
        m = fmax((L - TH_HEAT_WATCH_LEAF_C) / 3.0, (V - TH_HEAT_WATCH_VPD) / 1.0);
        break;
    case GH_STATE_RECOVERING:
        m = fmax((TH_HEAT_ALERT_LEAF_C - L) / 3.0, (TH_HEAT_ALERT_VPD - V) / 1.5);
        break;
    default:
        m = fmin((TH_HEAT_WATCH_LEAF_C - L) / 5.0, (TH_HEAT_WATCH_VPD - V) / 1.0);
        break;
    }
    double q = in_quality(cl) * (g_an.light_ok ? in_quality(li) : Q_NO_LIGHT);
    bool degraded = !g_an.light_ok || q < 1.0;
    an_reason(why, sizeof why, "leaf %.1fC VPD %.1fkPa (air %.1fC RH %.0f%%)%s", L, V, g_an.air_c,
              g_an.rh, g_an.light_ok ? "" : "; no light: sun not counted");
    publish(GH_DIAG_HEAT_STRESS, st, conf_of(q, m), degraded, why);
}

/* ----------------------------------------------------------- SOIL_DRYING */

static void soil(void)
{
    struct an_sensor *so = &g_an.sens[GH_SENSOR_SOIL];
    struct an_diag *g = &g_an.diag[GH_DIAG_SOIL_DRYING];
    char why[GH_REASON_MAX];
    double L, slope_h, q;
    bool slope_ok, est = false;
    double age = 0.0;

    if (g_an.soil_ok) {
        L = so->ew[0].value;
        slope_ok = so->slope_ok;
        slope_h = so->slope_h;
        q = in_quality(so);
        g_an.soil_have_last = true;
        g_an.soil_last_level = L;
        g_an.soil_last_slope_ok = slope_ok;
        g_an.soil_last_slope_h = slope_h;
        g_an.soil_last_t = g_an.now_t;
    } else if (g_an.soil_have_last && g_an.now_t - g_an.soil_last_t <= TH_SOIL_EXTRAP_MAX_S) {
        /* dead reckoning: the soil keeps drying at the last measured rate */
        est = true;
        age = g_an.now_t - g_an.soil_last_t;
        slope_ok = g_an.soil_last_slope_ok;
        slope_h = g_an.soil_last_slope_h;
        L = g_an.soil_last_level;
        if (slope_ok && slope_h < 0.0)
            L += slope_h * age / 3600.0;
        double f = 1.0 - age / TH_SOIL_EXTRAP_MAX_S;
        q = 0.6 * (f < Q_HOLD_MIN ? Q_HOLD_MIN : f);
    } else {
        if (!so->have_val)
            publish(GH_DIAG_SOIL_DRYING, GH_STATE_OK, 0.0, true, "waiting for soil data");
        else {
            as_fsm_hold(&g->fsm);
            publish(GH_DIAG_SOIL_DRYING, g->fsm.state, 0.5 * Q_HOLD_MIN, true,
                    "no usable soil data for over 12 h: state held");
        }
        return;
    }

    bool falling = !slope_ok || slope_h < TH_SOIL_FALLING_PCT_H;
    bool rising = slope_ok && slope_h > -TH_SOIL_FALLING_PCT_H;
    bool demand_high = (g_an.climate_ok && g_an.leaf_vpd >= TH_DEMAND_VPD) ||
                       (g_an.light_ok && g_an.lux >= TH_DEMAND_LUX);
    double hours = (slope_ok && slope_h < TH_SOIL_FALLING_PCT_H)
                       ? (L - TH_SOIL_CRIT_PCT) / -slope_h
                       : INFINITY;
    enum gh_state st = g->fsm.state;
    bool alert = st == GH_STATE_ALERT
                     ? L <= TH_SOIL_CRIT_EXIT_PCT || (L <= TH_SOIL_LOW_EXIT_PCT && !rising)
                     : L <= TH_SOIL_CRIT_PCT || (L <= TH_SOIL_LOW_PCT && falling && demand_high);
    bool watch = st == GH_STATE_OK
                     ? (L <= TH_SOIL_WATCH_PCT && falling) || hours <= TH_SOIL_WATCH_HOURS
                     : L <= TH_SOIL_WATCH_EXIT_PCT || hours <= TH_SOIL_WATCH_EXIT_HOURS;
    if (so->in_doubt) /* a jump waits for the next reading: no escalation on the old level */
        as_fsm_hold(&g->fsm);
    struct as_fsm_cfg sc = dwell(&k_soil, spacing(GH_SENSOR_SOIL));
    step(GH_DIAG_SOIL_DRYING, &sc, alert ? AS_ALERT : (watch ? AS_WATCH : AS_NONE));
    st = g->fsm.state;

    double m;
    switch (st) {
    case GH_STATE_ALERT:
        m = (TH_SOIL_LOW_EXIT_PCT - L) / 8.0;
        break;
    case GH_STATE_WATCH:
        m = fmax((TH_SOIL_WATCH_EXIT_PCT - L) / 7.0, isfinite(hours) ? (TH_SOIL_WATCH_EXIT_HOURS - hours) / 12.0 : 0.0);
        break;
    case GH_STATE_RECOVERING:
        m = (L - TH_SOIL_LOW_PCT) / 10.0;
        break;
    default:
        m = (L - TH_SOIL_WATCH_PCT) / 20.0;
        break;
    }
    if (!g_an.climate_ok)
        q *= Q_NO_DEMAND;
    bool degraded = est || !g_an.climate_ok || q < 1.0;

    char trend[32];
    if (slope_ok)
        snprintf(trend, sizeof trend, "%+.2f%%/h", slope_h);
    else
        snprintf(trend, sizeof trend, "trend n/a");
    const char *dem = (!g_an.climate_ok && !g_an.light_ok) ? "unknown" : (demand_high ? "high" : "low");
    if (est)
        an_reason(why, sizeof why, "soil est %.0f%% (no data %.1fh) %s", L, age / 3600.0, trend);
    else if (isfinite(hours) && hours < 48.0)
        an_reason(why, sizeof why, "soil %.0f%% %s %.1fh to %.0f%%; demand %s", L, trend, hours,
                  TH_SOIL_CRIT_PCT, dem);
    else if (g_an.climate_ok)
        an_reason(why, sizeof why, "soil %.0f%% %s demand %s (VPD %.1f)", L, trend, dem, g_an.leaf_vpd);
    else
        an_reason(why, sizeof why, "soil %.0f%% %s demand %s (no climate)", L, trend, dem);
    publish(GH_DIAG_SOIL_DRYING, st, conf_of(q, m), degraded, why);
}

/* -------------------------------------------------------- SENSOR_SUSPECT */

static void suspect(void)
{
    const struct an_sensor *worst = NULL;
    int n_bad = 0, n_seen = 0, n_unknown = 0;
    enum gh_state lvl = GH_STATE_OK;
    static const int rank[GH_STATE_COUNT] = {0, 2, 3, 1}; /* OK < RECOVERING < WATCH < ALERT */
    for (int k = 0; k < GH_SENSOR_COUNT; k++) {
        const struct an_sensor *s = &g_an.sens[k];
        if (s->state == GH_INPUT_UNKNOWN)
            n_unknown++;
        else
            n_seen++;
        if (s->level != GH_STATE_OK)
            n_bad++;
        if (rank[s->level] > rank[lvl]) {
            lvl = s->level;
            worst = s;
        }
    }
    char why[GH_REASON_MAX];
    if (n_seen == 0) {
        publish(GH_DIAG_SENSOR_SUSPECT, GH_STATE_OK, 0.0, true, "waiting for data");
        return;
    }
    double conf;
    if (!worst) {
        conf = n_unknown ? 0.5 : 0.9;
        if (n_unknown) {
            char first[GH_REASON_MAX];
            for (int k = 0; k < GH_SENSOR_COUNT; k++)
                if (g_an.sens[k].state == GH_INPUT_UNKNOWN) {
                    in_reason(&g_an.sens[k], first, sizeof first);
                    break;
                }
            an_reason(why, sizeof why, "inputs ok so far; %s", first);
        } else {
            an_reason(why, sizeof why, "all 3 sensors ok");
        }
    } else {
        uint32_t a = worst->issues & GH_ISSUE_ALERT_MASK;
        if (lvl == GH_STATE_ALERT)
            conf = (a & (GH_ISSUE_FAULT | GH_ISSUE_DOWN | GH_ISSUE_STALE)) ? 1.0
                   : (a & (GH_ISSUE_STUCK | GH_ISSUE_RANGE))               ? 0.9
                                                                            : 0.8;
        else if (lvl == GH_STATE_WATCH)
            conf = 0.6;
        else
            conf = 0.7;
        char one[GH_REASON_MAX];
        in_reason(worst, one, sizeof one);
        if (n_bad > 1)
            an_reason(why, sizeof why, "%s; +%d more", one, n_bad - 1);
        else
            an_reason(why, sizeof why, "%s", one);
    }
    publish(GH_DIAG_SENSOR_SUSPECT, lvl, conf, n_unknown > 0, why);
}

void dg_tick(void)
{
    features();
    heat();
    soil();
    suspect();
}
