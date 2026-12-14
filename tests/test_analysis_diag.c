/* test_analysis_diag.c - stages 2 and 3 of the analysis (the three
 * diagnoses), driven with synthetic sensor streams written in this file.
 * The main point: every diagnosis needs a COMBINATION of sensors, so the
 * same value of one sensor gives different answers depending on the others
 * (one threshold could not do this). Also hysteresis, dwell, recovery,
 * degraded operation, and speed 1 vs accelerated equivalence. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "afeed.h"
#include "log.h"
#include "runner.h"

/* The environment is set through these globals so one set of functions
 * serves every test. */
static double g_soil = 60, g_soil_rate_h = 0, g_temp = 22, g_rh = 55, g_lux = 5000;

static double f_soil(double t) { return g_soil + g_soil_rate_h * t / 3600.0; }
static double f_temp(double t) { (void)t; return g_temp; }
static double f_rh(double t) { (void)t; return g_rh; }
static double f_lux(double t) { (void)t; return g_lux; }
static const struct af_env k_all = {f_soil, f_temp, f_rh, f_lux};

static void set_env(double soil, double rate_h, double temp, double rh, double lux)
{
    g_soil = soil;
    g_soil_rate_h = rate_h;
    g_temp = temp;
    g_rh = rh;
    g_lux = lux;
}

/* Run [0, t_end) from a fresh analysis and return the state of d at the end;
 * *ever_alert is set if d was ALERT at any tick. */
static int g_ever_alert, g_track;
static void hook_alert(double t)
{
    (void)t;
    if (af_state((enum gh_diag)g_track) == GH_STATE_ALERT)
        g_ever_alert = 1;
}

static enum gh_state run_fresh(const struct af_env *e, double t_end, enum gh_diag d, int *ever_alert)
{
    af_init(1, 0, 0, 0);
    g_ever_alert = 0;
    g_track = d;
    af_run(e, 0, t_end, hook_alert);
    if (ever_alert)
        *ever_alert = g_ever_alert;
    return af_state(d);
}

/* ------------------------------------------------------------ HEAT_STRESS */

static void test_heat_needs_heat_and_dry_air(void)
{
    int ever;
    /* hot and dry (night, no sun): ALERT after the 10 min dwell */
    set_env(60, 0, 33.0, 30.0, 0);
    af_init(1, 0, 0, 0);
    af_run(&k_all, 0, 590, NULL);
    CHECK(af_state(GH_DIAG_HEAT_STRESS) != GH_STATE_ALERT);
    af_run(&k_all, 590, 700, NULL);
    struct gh_report r = af_report();
    CHECK_EQ_INT(r.diag[GH_DIAG_HEAT_STRESS].state, GH_STATE_ALERT);
    CHECK(r.diag[GH_DIAG_HEAT_STRESS].confidence > 0.6);
    CHECK(!r.diag[GH_DIAG_HEAT_STRESS].degraded);
    CHECK(strstr(r.diag[GH_DIAG_HEAT_STRESS].reason, "VPD") != NULL);
    /* the same 33 C in humid air (leaves can still cool): only WATCH */
    set_env(60, 0, 33.0, 80.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 7200, GH_DIAG_HEAT_STRESS, &ever), GH_STATE_WATCH);
    CHECK(!ever);
    /* extreme heat is an ALERT even in humid air */
    set_env(60, 0, 35.5, 80.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 1800, GH_DIAG_HEAT_STRESS, NULL), GH_STATE_ALERT);
    /* very dry but cool air: WATCH (high VPD), not ALERT */
    set_env(60, 0, 25.0, 10.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 7200, GH_DIAG_HEAT_STRESS, &ever), GH_STATE_WATCH);
    CHECK(!ever);
    /* mild conditions: OK */
    set_env(60, 0, 24.0, 55.0, 8000);
    CHECK_EQ_INT(run_fresh(&k_all, 3600, GH_DIAG_HEAT_STRESS, &ever), GH_STATE_OK);
    CHECK(!ever);
}

static void test_heat_light_fusion(void)
{
    int ever;
    /* 31 C dry air in the dark: leaf = air = 31 < 32: WATCH only */
    set_env(60, 0, 31.0, 30.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 3600, GH_DIAG_HEAT_STRESS, &ever), GH_STATE_WATCH);
    CHECK(!ever);
    double conf_dark = af_report().diag[GH_DIAG_HEAT_STRESS].confidence;
    /* the same air in full sun: sunlit leaves are ~2 C warmer -> ALERT */
    set_env(60, 0, 31.0, 30.0, 20000);
    CHECK_EQ_INT(run_fresh(&k_all, 3600, GH_DIAG_HEAT_STRESS, NULL), GH_STATE_ALERT);
    /* light sensor missing: no sun offset, WATCH, degraded, less confident */
    struct af_env no_light = k_all;
    no_light.lux = NULL;
    set_env(60, 0, 31.0, 30.0, 20000);
    CHECK_EQ_INT(run_fresh(&no_light, 3600, GH_DIAG_HEAT_STRESS, &ever), GH_STATE_WATCH);
    CHECK(!ever);
    struct gh_report r = af_report();
    CHECK(r.diag[GH_DIAG_HEAT_STRESS].degraded);
    CHECK(r.degraded);
    CHECK(r.diag[GH_DIAG_HEAT_STRESS].confidence < conf_dark);
    CHECK(strstr(r.diag[GH_DIAG_HEAT_STRESS].reason, "no light") != NULL);
}

static void test_heat_hysteresis_and_recovery(void)
{
    set_env(60, 0, 33.0, 30.0, 0);
    af_init(1, 0, 0, 0);
    af_run(&k_all, 0, 3600, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_ALERT);
    /* 31.5 C is below the 32 C ALERT entry but above the 31 C exit: stays */
    set_env(60, 0, 31.5, 30.0, 0);
    g_track = GH_DIAG_HEAT_STRESS;
    af_run(&k_all, 3600, 7200, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_ALERT);
    /* mild: below ALERT for 15 min -> RECOVERING, NONE for 30 min -> OK */
    set_env(60, 0, 26.0, 50.0, 0);
    af_run(&k_all, 7200, 7200 + 25 * 60, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_RECOVERING);
    af_run(&k_all, 7200 + 25 * 60, 7200 + 60 * 60, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_OK);
}

static double osc_temp(double t) { return ((long)t % 2) ? 32.1 : 31.9; }

static void test_heat_no_flapping_on_boundary(void)
{
    struct af_env e = k_all;
    e.temp = osc_temp;
    set_env(60, 0, 0, 30.0, 0);
    af_init(1, 0, 0, 0);
    af_run(&e, 0, 7200, NULL);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK(st.transitions[GH_DIAG_HEAT_STRESS] >= 1);  /* at least WATCH */
    CHECK(st.transitions[GH_DIAG_HEAT_STRESS] <= 2);  /* no flapping   */
}

/* ------------------------------------------------------------ SOIL_DRYING */

static void test_soil_demand_combination(void)
{
    int ever;
    /* 34 % soil on a hot dry bright afternoon: ALERT (water sooner) */
    set_env(34.0, -0.5, 28.0, 35.0, 15000);
    CHECK_EQ_INT(run_fresh(&k_all, 900, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_ALERT);
    struct gh_report r = af_report();
    CHECK(strstr(r.diag[GH_DIAG_SOIL_DRYING].reason, "demand high") != NULL);
    /* the same 34 % on a cool humid night: only WATCH */
    set_env(34.0, -0.5, 20.0, 70.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 7200, GH_DIAG_SOIL_DRYING, &ever), GH_STATE_WATCH);
    CHECK(!ever);
    /* ... and in hot dry air with no light: the dry air alone is high demand */
    set_env(34.0, -0.5, 30.0, 30.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 900, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_ALERT);
    /* ... and in bright light with cool humid air: the light alone is */
    set_env(34.0, -0.5, 20.0, 70.0, 15000);
    CHECK_EQ_INT(run_fresh(&k_all, 900, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_ALERT);
    /* below 30 % it is an ALERT whatever the demand */
    set_env(29.0, -0.5, 20.0, 70.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 900, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_ALERT);
    /* wet soil: OK even on a hot afternoon */
    set_env(70.0, -0.8, 28.0, 35.0, 15000);
    CHECK_EQ_INT(run_fresh(&k_all, 3600, GH_DIAG_SOIL_DRYING, &ever), GH_STATE_OK);
    CHECK(!ever);
    /* climate missing: the demand is unknown -> degraded */
    struct af_env no_climate = k_all;
    no_climate.temp = NULL;
    set_env(50.0, -0.5, 20.0, 70.0, 0);
    run_fresh(&no_climate, 1200, GH_DIAG_SOIL_DRYING, NULL);
    CHECK(af_report().diag[GH_DIAG_SOIL_DRYING].degraded);
}

static void test_soil_projection_watch(void)
{
    /* 44 % falling 2 %/h reaches 30 % in 7 h: early WATCH while still > 40 */
    set_env(44.0, -2.0, 20.0, 70.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 3000, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_WATCH);
    CHECK(strstr(af_report().diag[GH_DIAG_SOIL_DRYING].reason, "%/h") != NULL);
    /* 44 % falling 0.5 %/h: 28 h away: OK */
    set_env(44.0, -0.5, 20.0, 70.0, 0);
    CHECK_EQ_INT(run_fresh(&k_all, 3000, GH_DIAG_SOIL_DRYING, NULL), GH_STATE_OK);
}

static double g_water_t = 1e18;
static double water_soil(double t)
{
    if (t < g_water_t)
        return 29.0;
    if (t < g_water_t + 300)
        return 29.0 + 40.0 * (t - g_water_t) / 300.0;
    return 69.0;
}

static void test_soil_recovers_after_watering(void)
{
    struct af_env e = k_all;
    e.soil = water_soil;
    set_env(0, 0, 20.0, 70.0, 0);
    g_water_t = 1800;
    af_init(1, 0, 0, 0);
    af_run(&e, 0, 1800, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_ALERT);
    af_run(&e, 1800, 1800 + 20 * 60, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_RECOVERING);
    af_run(&e, 1800 + 20 * 60, 1800 + 60 * 60, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_OK);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK(st.waterings >= 1);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK); /* watering is not a fault */
    g_water_t = 1e18;
}

static void test_soil_dead_reckoning_when_stale(void)
{
    /* 40 % falling 2 %/h for an hour, then the soil sensor goes silent */
    set_env(40.0, -2.0, 20.0, 70.0, 0);
    af_init(1, 0, 0, 0);
    af_run(&k_all, 0, 3600, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_WATCH);
    struct af_env no_soil = k_all;
    no_soil.soil = NULL;
    af_run(&no_soil, 3600, 2 * 3600, NULL);
    struct gh_report r = af_report();
    CHECK(r.diag[GH_DIAG_SOIL_DRYING].degraded);
    CHECK(strstr(r.diag[GH_DIAG_SOIL_DRYING].reason, "est") != NULL);
    double c1 = r.diag[GH_DIAG_SOIL_DRYING].confidence;
    /* about 38 - 2 * 4.5 = 29 % estimated after 4.5 h: ALERT, still degraded */
    af_run(&no_soil, 2 * 3600, 5.5 * 3600, NULL);
    r = af_report();
    CHECK_EQ_INT(r.diag[GH_DIAG_SOIL_DRYING].state, GH_STATE_ALERT);
    CHECK(r.diag[GH_DIAG_SOIL_DRYING].degraded);
    CHECK(r.diag[GH_DIAG_SOIL_DRYING].confidence < c1);
    CHECK(r.diag[GH_DIAG_SOIL_DRYING].confidence > 0.0);
}

/* Review M2 (seen in normal at speeds 60 and 200): the soil sits just
 * above 35 % on a hot dry afternoon and the owner waters. The analysis
 * must not ALERT on the old level while the watering is being confirmed,
 * nor on one coarse reading: a dwell spans at least 2 readings. */
static double g_wt;
static double coarse_soil(double t) { return t < g_wt ? 35.6 - 0.4 * t / 3600.0 : 75.0; }

static void test_no_soil_alert_across_watering_at_speed_200(void)
{
    static const double water_at[] = {3000.0, 4400.0, 5600.0};
    for (int k = 0; k < 3; k++) {
        g_wt = water_at[k];
        struct af_env e = k_all;
        e.soil = coarse_soil;
        set_env(0, 0, 28.0, 35.0, 15000); /* high demand */
        af_init(200, 0, 0, 0);            /* soil every 1000 simulated s */
        g_ever_alert = 0;
        g_track = GH_DIAG_SOIL_DRYING;
        af_run(&e, 0, 6 * 3600, hook_alert);
        CHECK(!g_ever_alert);
        CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_OK);
    }
    /* every watering time from 25 min to 2.5 h, 37 s apart: the analysis
     * may ALERT on the old level before it can know about the watering,
     * but never from the first watered reading on (without the hold while
     * a jump is in doubt, 27 of these 203 runs did) */
    int late = 0;
    for (g_wt = 1500.0; g_wt < 9000.0; g_wt += 37.0) {
        struct af_env e = k_all;
        e.soil = coarse_soil;
        set_env(0, 0, 28.0, 35.0, 15000);
        af_init(200, 0, 0, 0);
        double first_wet = ceil(g_wt / 1000.0) * 1000.0; /* soil every 1000 s */
        int was_alert = 0;
        for (double t = 0; t < 4 * 3600; t += 200) {
            af_run(&e, t, t + 200, NULL);
            int a = af_state(GH_DIAG_SOIL_DRYING) == GH_STATE_ALERT;
            if (a && !was_alert && t >= first_wet)
                late++;
            was_alert |= a;
        }
    }
    CHECK_EQ_INT(late, 0);
    /* but a soil that really stays at 34 % for long under high demand still
     * gives an ALERT at this speed */
    set_env(34.0, -0.4, 28.0, 35.0, 15000);
    af_init(200, 0, 0, 0);
    af_run(&k_all, 0, 3 * 3600, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_ALERT);
    analysis_free();
}

/* Review: evidence from before a climate gap must not count toward the
 * dwell after it. 8 min of heat, 2 min with no climate data, then heat
 * again: the 10 min dwell starts over when the data returns. */
static void test_heat_dwell_restarts_after_gap(void)
{
    struct af_env no_climate = k_all;
    no_climate.temp = NULL;
    no_climate.rh = NULL;
    set_env(60, 0, 33.0, 30.0, 0); /* hot and dry: ALERT level */
    af_init(1, 0, 0, 0);
    af_run(&k_all, 0, 480, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_OK);
    af_run(&no_climate, 480, 600, NULL);
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_OK);
    CHECK(af_report().diag[GH_DIAG_HEAT_STRESS].degraded);
    af_run(&k_all, 600, 1150, NULL); /* 550 s back: not yet */
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_OK);
    af_run(&k_all, 1150, 1260, NULL); /* 600 s after the return */
    CHECK_EQ_INT(af_state(GH_DIAG_HEAT_STRESS), GH_STATE_ALERT);
    analysis_free();
}

/* Review M2: a drying rate fitted to few noisy soil readings (young trend,
 * or high speed: 7 readings in 2 h at speed 200) can double by noise and
 * project "30 % in 9 h" for a soil 17 h away. The rate is used only when
 * its standard error is <= 0.35 %/h, and at high speed the window holds
 * >= 30 readings. Soil 50 % drying 0.95 %/h (>= 17 h to 30 % throughout)
 * with the simulator's noise (0.8 %), 20 noise seeds at speeds 10 and 200:
 * measured over 50 seeds each: 0 and 4 false WATCHes with the rule, 9 and
 * 19 without.
 * A soil really drying 2.5 %/h still gives a WATCH at both speeds. */
static int soil_watch_run(uint32_t speed, double start, double rate_h, double hours)
{
    af_init(speed, 0, 0, 0);
    int watch = 0;
    for (long k = 0; (double)k * speed < hours * 3600.0; k++) {
        double t = (double)k * speed;
        af_tick(t);
        af_climate(t, 25.0 + af_noise(t, 0.1), 45.0 + af_noise(t + 7.0, 0.5));
        af_light(t, 12000.0 + af_noise(t + 3.0, 20.0));
        if (k % 5 == 0)
            af_soil(t, start - rate_h * t / 3600.0 + 0.8 * af_gauss());
        if (af_state(GH_DIAG_SOIL_DRYING) != GH_STATE_OK)
            watch = 1;
    }
    analysis_free();
    return watch;
}

static void test_soil_projection_noise_at_high_speed(void)
{
    int n10 = 0, n200 = 0;
    for (int rep = 0; rep < 20; rep++) {
        af_gauss_seed(1000 + 7919ull * (unsigned long long)rep);
        n10 += soil_watch_run(10, 50.0, 0.95, 4.0);
        n200 += soil_watch_run(200, 50.0, 0.95, 4.0);
    }
    printf("  false WATCH: speed 10 %d/20, speed 200 %d/20\n", n10, n200);
    CHECK_EQ_INT(n10, 0);
    CHECK(n200 <= 5); /* measured 3 (Mac); margin for libm last-bit differences.
                       * Without the rule about 8 of 20. */
    CHECK(soil_watch_run(10, 47.0, 2.5, 4.0)); /* 6.8 h to 30 % at 4 h */
    CHECK(soil_watch_run(200, 47.0, 2.5, 4.0));
}

/* ------------------------------------------------- speed 1 vs accelerated */

static double ramp_temp(double t)
{
    if (t < 3600)
        return 22.0;
    if (t < 10800)
        return 22.0 + 14.0 * (t - 3600) / 7200.0;
    if (t < 18000)
        return 36.0;
    if (t < 25200)
        return 36.0 - 14.0 * (t - 18000) / 7200.0;
    return 22.0;
}
static double ramp_rh(double t)
{
    double tc = ramp_temp(t); /* constant vapor: RH falls as the air warms */
    return 100.0 * 1.586 / (0.6108 * exp(17.27 * tc / (tc + 237.3)));
}
static double ramp_soil(double t) { return 45.0 - 2.0 * t / 3600.0; }
static double ramp_lux(double t) { (void)t; return 0.0; }

#define MAXTR 32
struct trace {
    int n;
    int diag[MAXTR];
    int state[MAXTR];
    double t[MAXTR];
};
static struct trace g_tr;
static enum gh_state g_prev[GH_DIAG_COUNT];
static void hook_trace(double t)
{
    struct gh_report r = af_report();
    for (int d = 0; d < 2; d++) { /* SOIL_DRYING, HEAT_STRESS */
        if (r.diag[d].state != g_prev[d] && g_tr.n < MAXTR) {
            g_tr.diag[g_tr.n] = d;
            g_tr.state[g_tr.n] = r.diag[d].state;
            g_tr.t[g_tr.n] = t;
            g_tr.n++;
        }
        g_prev[d] = r.diag[d].state;
    }
}

static void run_trace(uint32_t speed, struct trace *out)
{
    const struct af_env e = {ramp_soil, ramp_temp, ramp_rh, ramp_lux};
    memset(&g_tr, 0, sizeof g_tr);
    for (int d = 0; d < GH_DIAG_COUNT; d++)
        g_prev[d] = GH_STATE_OK;
    af_init(speed, 0, 0, 0);
    af_run(&e, 0, 30000, hook_trace);
    *out = g_tr;
}

static void test_speed_equivalence(void)
{
    struct trace a, b;
    run_trace(1, &a);
    run_trace(60, &b);
    /* the same transitions in the same order ... */
    CHECK_EQ_INT(a.n, b.n);
    CHECK(a.n >= 5); /* heat WATCH/ALERT/RECOVERING, soil WATCH/ALERT at least */
    int n = a.n < b.n ? a.n : b.n;
    for (int i = 0; i < n; i++) {
        CHECK_EQ_INT(a.diag[i], b.diag[i]);
        CHECK_EQ_INT(a.state[i], b.state[i]);
        /* ... at the same simulated time, within one sample of the slowest
         * input involved (speed 60: climate every 60 s, soil every 300 s)
         * plus one tick */
        double tol = a.diag[i] == GH_DIAG_HEAT_STRESS ? 120.0 : 420.0;
        if (fabs(a.t[i] - b.t[i]) > tol)
            fprintf(stderr, "  transition %d: speed 1 at %.0f s, speed 60 at %.0f s\n", i,
                    a.t[i], b.t[i]);
        CHECK(fabs(a.t[i] - b.t[i]) <= tol);
    }
}

/* ---------------------------------------------------------- report shape */

static void test_report_invariants(void)
{
    set_env(36.0, -1.0, 36.0, 20.0, 30000);
    af_init(1, 0, 0, 0);
    af_run(&k_all, 0, 1800, NULL);
    struct gh_report r = af_report();
    CHECK(r.generated_ns == af_ns(1799));
    CHECK_EQ_INT(r.backend, GH_BACKEND_SIM);
    for (int d = 0; d < GH_DIAG_COUNT; d++) {
        CHECK((unsigned)r.diag[d].state < GH_STATE_COUNT);
        CHECK(r.diag[d].confidence >= 0.0 && r.diag[d].confidence <= 1.0);
        CHECK(memchr(r.diag[d].reason, '\0', sizeof r.diag[d].reason) != NULL);
        CHECK(strchr(r.diag[d].reason, ',') == NULL);
        CHECK(strlen(r.diag[d].reason) > 0);
    }
    analysis_free();
}

int main(void)
{
    printf("test_analysis_diag\n");
    log_set_stderr(0);
    RUN(test_heat_needs_heat_and_dry_air);
    RUN(test_heat_light_fusion);
    RUN(test_heat_hysteresis_and_recovery);
    RUN(test_heat_no_flapping_on_boundary);
    RUN(test_soil_demand_combination);
    RUN(test_soil_projection_watch);
    RUN(test_soil_recovers_after_watering);
    RUN(test_soil_dead_reckoning_when_stale);
    RUN(test_no_soil_alert_across_watering_at_speed_200);
    RUN(test_heat_dwell_restarts_after_gap);
    RUN(test_soil_projection_noise_at_high_speed);
    RUN(test_speed_equivalence);
    RUN(test_report_invariants);
    analysis_free();
    return TEST_REPORT();
}
