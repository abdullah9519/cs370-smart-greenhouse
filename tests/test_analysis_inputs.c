/* test_analysis_inputs.c - stage 1 of the analysis (per-sensor input
 * checks), driven through the public API with hand-made records: reported
 * faults, dead processes, staleness, lost samples, range and spike
 * rejection, stuck sensors, soil steps, recovery holdoff, time/seq
 * anomalies, labeling, and calls in the wrong order. No simulator. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "afeed.h"
#include "log.h"
#include "runner.h"
#include "tmpdir.h"

static double env_soil(double t) { (void)t; return 60.0; }
static double env_temp(double t) { (void)t; return 22.0; }
static double env_rh(double t) { (void)t; return 55.0; }
static double env_lux(double t) { (void)t; return 5000.0; }
static const struct af_env k_env = {env_soil, env_temp, env_rh, env_lux};

static int has(const char *s, const char *sub)
{
    return strstr(s, sub) != NULL;
}

static void steady(double t_from, double t_to)
{
    af_run(&k_env, t_from, t_to, NULL);
}

/* ------------------------------------------------------------ API order */

static void test_calls_before_init(void)
{
    analysis_free();
    struct gh_report r;
    CHECK_EQ_INT(analysis_report(&r), -1);
    struct gh_sensor_report s;
    CHECK_EQ_INT(analysis_sensor_report(GH_SENSOR_SOIL, &s), -1);
    struct analysis_stats st;
    CHECK_EQ_INT(analysis_get_stats(&st), -1);
    af_soil(0, 50); /* ignored, must not crash */
    analysis_sensor_health(GH_SENSOR_SOIL, GH_STATUS_FAULT);
    analysis_tick(AF_BASE_NS);
    analysis_free();
    analysis_free();
    CHECK(1);
}

static void test_init_cfg_validation(void)
{
    struct gh_analysis_cfg ok = {GH_BACKEND_SIM, 1, {5000, 1000, 1000}};
    struct gh_analysis_cfg c = ok;
    CHECK_EQ_INT(analysis_init(NULL), 0); /* NULL: speed 1, 5000/1000/1000 ms */
    CHECK_EQ_INT(analysis_init(&c), 0);
    c.speed = 0;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c.speed = 3601;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c = ok;
    c.period_ms[GH_SENSOR_LIGHT] = 99;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c.period_ms[GH_SENSOR_LIGHT] = 60001;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c = ok;
    c.backend = GH_BACKEND_COUNT;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c.backend = (enum gh_backend)-1;
    CHECK_EQ_INT(analysis_init(&c), -1);
    c = ok;
    c.period_ms[GH_SENSOR_LIGHT] = 60000;
    c.speed = 3600;
    CHECK_EQ_INT(analysis_init(&c), 0);
    /* a refused config leaves the analysis uninitialised */
    c.speed = 0;
    CHECK_EQ_INT(analysis_init(&c), -1);
    struct gh_report r;
    CHECK_EQ_INT(analysis_report(&r), -1);
    /* the configured backend labels the report before any record */
    c = ok;
    c.backend = GH_BACKEND_REPLAY;
    CHECK_EQ_INT(analysis_init(&c), 0);
    analysis_tick(AF_BASE_NS);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_REPLAY);
    /* NULL: the defaults (speed 1: one wall second = one simulated second) */
    CHECK_EQ_INT(analysis_init(NULL), 0);
    analysis_tick(AF_BASE_NS);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_SIM);
    af_speed = 1;
    af_light(0, 100.0);
    af_tick(9.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_OK); /* 1000 ms period */
    af_tick(10.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE);
    analysis_free();
}

static void test_report_before_data(void)
{
    CHECK_EQ_INT(analysis_init(NULL), 0);
    af_speed = 1;
    af_tick(0);
    struct gh_report r = af_report();
    CHECK_EQ_INT(r.backend, GH_BACKEND_SIM); /* never REAL without evidence */
    CHECK(r.degraded);
    for (int d = 0; d < GH_DIAG_COUNT; d++) {
        CHECK_EQ_INT(r.diag[d].state, GH_STATE_OK);
        CHECK(r.diag[d].confidence == 0.0);
        CHECK(r.diag[d].degraded);
        CHECK(has(r.diag[d].reason, "waiting"));
    }
    for (int s = 0; s < GH_SENSOR_COUNT; s++)
        CHECK_EQ_INT(af_sensor((enum gh_sensor)s).state, GH_INPUT_UNKNOWN);
    CHECK(af_sensor(GH_SENSOR_SOIL).age_s < 0);
    analysis_free();
}

static void test_all_ok_steady(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 900);
    struct gh_report r = af_report();
    CHECK(!r.degraded);
    for (int d = 0; d < GH_DIAG_COUNT; d++) {
        CHECK_EQ_INT(r.diag[d].state, GH_STATE_OK);
        CHECK(!r.diag[d].degraded);
        CHECK(r.diag[d].confidence >= 0.5 && r.diag[d].confidence <= 1.0);
        CHECK(strchr(r.diag[d].reason, ',') == NULL);
    }
    for (int s = 0; s < GH_SENSOR_COUNT; s++) {
        struct gh_sensor_report sr = af_sensor((enum gh_sensor)s);
        CHECK_EQ_INT(sr.state, GH_INPUT_OK);
        CHECK_EQ_INT(sr.level, GH_STATE_OK);
        CHECK_EQ_INT(sr.issues, 0);
        CHECK(sr.records > 0 && sr.rejected == 0);
        CHECK(sr.age_s >= 0.0 && sr.age_s < 6.0);
    }
    struct analysis_stats st;
    CHECK_EQ_INT(analysis_get_stats(&st), 0);
    CHECK_EQ_INT(st.records, 180 + 900 + 900);
    CHECK_EQ_INT(st.ticks, 900);
    analysis_free();
}

/* ------------------------------------------- reported fault and recovery */

static void test_fault_status_and_recovery_holdoff(void)
{
    /* soil sampled every 15 s, so 10 good samples take 135 s (> 120 s):
     * the sample count is the binding rule. */
    CHECK_EQ_INT(af_init(1, 15000, 0, 0), 0);
    double t = 0;
    for (; t < 600; t += 1) {
        af_tick(t);
        if ((long)t % 15 == 0)
            af_soil(t, 60.0 + af_noise(t, 0.3));
        af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t, 0.5));
        af_light(t, 5000.0 + af_noise(t, 20.0));
    }
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    af_fault(GH_SENSOR_SOIL, 600.0); /* unplugged */
    af_tick(600.0);
    struct gh_report r = af_report();
    CHECK_EQ_INT(r.diag[GH_DIAG_SENSOR_SUSPECT].state, GH_STATE_ALERT); /* at once */
    CHECK(r.diag[GH_DIAG_SENSOR_SUSPECT].confidence >= 0.99);
    CHECK(has(r.diag[GH_DIAG_SENSOR_SUSPECT].reason, "SOIL"));
    CHECK(r.diag[GH_DIAG_SOIL_DRYING].degraded);
    CHECK(r.degraded);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_SOIL);
    CHECK_EQ_INT(sr.state, GH_INPUT_FAULT);
    CHECK(sr.issues & GH_ISSUE_FAULT);
    /* plugged back in at 615: good samples every 15 s */
    int n_good = 0;
    for (t = 601; t < 1000; t += 1) {
        af_tick(t);
        af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t, 0.5));
        af_light(t, 5000.0 + af_noise(t, 20.0));
        if ((long)t % 15 == 0) {
            af_soil(t, 60.0 + af_noise(t, 0.3));
            n_good++;
            af_tick(t);
            enum gh_input_state want = n_good < 10 ? GH_INPUT_RECOVERING : GH_INPUT_OK;
            if (n_good <= 11)
                CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, want);
            if (n_good == 9)
                CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_RECOVERING);
            if (n_good == 10)
                CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
        }
    }
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.episodes[GH_SENSOR_SOIL], 1);
    CHECK_EQ_INT(st.recoveries[GH_SENSOR_SOIL], 1);
    analysis_free();
}

static void test_recovery_time_rule(void)
{
    /* climate at 1 s: 10 samples come after 9 s, but 120 s must pass too */
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 300);
    af_fault(GH_SENSOR_CLIMATE, 300);
    af_tick(300);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_FAULT);
    struct af_env e = k_env;
    steady(301, 301 + 119); /* first good sample at 301; 119 s later: not yet */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_RECOVERING);
    af_run(&e, 420, 425, NULL);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_OK);
    analysis_free();
}

/* --------------------------------------------- process death, staleness */

static void test_process_down_then_record(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 300);
    analysis_sensor_health(GH_SENSOR_CLIMATE, GH_STATUS_FAULT);
    af_tick(300);
    struct gh_report r = af_report();
    CHECK_EQ_INT(r.diag[GH_DIAG_SENSOR_SUSPECT].state, GH_STATE_ALERT);
    CHECK(has(r.diag[GH_DIAG_SENSOR_SUSPECT].reason, "CLIMATE"));
    CHECK(has(r.diag[GH_DIAG_SENSOR_SUSPECT].reason, "down"));
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_DOWN);
    CHECK(r.diag[GH_DIAG_HEAT_STRESS].degraded);
    /* "process restarted" (OK) is not data: still DOWN */
    analysis_sensor_health(GH_SENSOR_CLIMATE, GH_STATUS_OK);
    af_tick(301);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_DOWN);
    /* the first record of the new process: recovering, then OK */
    af_climate(302, 22.0, 55.0);
    af_tick(302);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_RECOVERING);
    steady(303, 600);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_OK);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    /* a dead process whose first new record is FAULT (restarted during an
     * unplug) goes straight to FAULT */
    analysis_sensor_health(GH_SENSOR_SOIL, GH_STATUS_FAULT);
    af_tick(601);
    af_fault(GH_SENSOR_SOIL, 602);
    af_tick(602);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_FAULT);
    analysis_free();
}

static void test_stale_boundary_and_ok_health(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 100); /* last light record at t = 99 */
    struct af_env no_light = k_env;
    no_light.lux = NULL;
    af_run(&no_light, 100, 109, NULL);
    af_tick(108.999);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_OK); /* 9.999 s */
    af_tick(109.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE); /* exactly 10 s */
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_ALERT);
    /* the hub saying "process OK" does not make data appear */
    analysis_sensor_health(GH_SENSOR_LIGHT, GH_STATUS_OK);
    af_tick(110);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE);
    CHECK(af_sensor(GH_SENSOR_LIGHT).issues & GH_ISSUE_STALE);
    /* soil period 5 s: stale after 50 s, not 10 */
    struct af_env no_soil = k_env;
    no_soil.soil = NULL;
    af_init(1, 0, 0, 0);
    steady(0, 100); /* last soil at 95 */
    af_run(&no_soil, 100, 144, NULL);
    af_tick(144.9);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_OK);
    af_tick(145.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_STALE);
    analysis_free();
}

/* Startup grace (PROPOSED, pending Awwad: hub start order and the sim
 * epoch lead). The hub may tick before the workers' first records: the
 * epoch can be up to 60 s ahead and connect backoff reaches 5 s. A sensor
 * never seen since init is UNKNOWN (degraded, not an alert) until
 * max(10 periods, 60 s + 1 period) after the first tick. */
static void test_never_seen_becomes_stale(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    struct af_env e = k_env;
    e.lux = NULL;
    af_run(&e, 0, 61, NULL); /* last tick at 60 s: light grace = 60 + 1 s */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_UNKNOWN);
    CHECK(af_report().diag[GH_DIAG_SENSOR_SUSPECT].degraded);
    CHECK(af_state(GH_DIAG_SENSOR_SUSPECT) != GH_STATE_ALERT);
    af_tick(60.999);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_UNKNOWN);
    af_run(&e, 61, 62, NULL); /* exactly 61 s: a genuinely missing sensor */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_ALERT);
    CHECK(strstr(af_report().diag[GH_DIAG_SENSOR_SUSPECT].reason, "LIGHT") != NULL);
    /* soil (period 5 s): max(50 s, 65 s) = 65 s */
    af_init(1, 0, 0, 0);
    e = k_env;
    e.soil = NULL;
    af_run(&e, 0, 65, NULL);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_UNKNOWN);
    af_run(&e, 65, 66, NULL);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_STALE);
    /* a slow sensor (period 20 s): 10 periods = 200 s is longer than the grace */
    af_init(1, 0, 0, 20000);
    e = k_env;
    e.lux = NULL;
    af_run(&e, 0, 200, NULL);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_UNKNOWN);
    af_run(&e, 200, 201, NULL);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE);
    analysis_free();
}

/* Regression (review M1): the hub ticks from t = 0, the workers' first
 * records arrive 20-58 s later. No false alarm, no problem episode. */
static void test_late_start_no_false_alarm(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    int alerts = 0;
    for (double t = 0; t < 400; t += 1) {
        af_tick(t);
        if (t >= 58 && (long)t % 5 == 3)
            af_soil(t, 60.0 + af_noise(t, 0.3));
        if (t >= 20)
            af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t, 0.5));
        if (t >= 45)
            af_light(t, 5000.0 + af_noise(t, 20.0));
        alerts += af_state(GH_DIAG_SENSOR_SUSPECT) == GH_STATE_ALERT;
    }
    CHECK_EQ_INT(alerts, 0);
    struct analysis_stats st;
    analysis_get_stats(&st);
    for (int k = 0; k < GH_SENSOR_COUNT; k++) {
        CHECK_EQ_INT(st.episodes[k], 0);
        CHECK_EQ_INT(af_sensor((enum gh_sensor)k).state, GH_INPUT_OK);
    }
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    /* a sensor that was seen and then stops is stale after 10 periods as
     * before: the grace is for startup only */
    struct af_env e = k_env;
    e.lux = NULL;
    af_run(&e, 400, 410, NULL); /* last light at 399 */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_STALE);
    analysis_free();
}

/* ------------------------------------------------------- lost samples */

static void test_intermittent_loss(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 300);
    /* drop 3 of every 10 climate samples for 20 min */
    for (double t = 300; t < 1500; t += 1) {
        af_tick(t);
        if ((long)t % 5 == 0)
            af_soil(t, 60.0 + af_noise(t, 0.3));
        if ((long)t % 10 >= 3)
            af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t, 0.5));
        af_light(t, 5000.0 + af_noise(t, 20.0));
    }
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_CLIMATE);
    CHECK(sr.loss > 0.15 && sr.loss < 0.45);
    CHECK(sr.issues & GH_ISSUE_LOSS_WATCH);
    CHECK(!(sr.issues & GH_ISSUE_LOSS));
    CHECK_EQ_INT(sr.state, GH_INPUT_SUSPECT);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_WATCH); /* not ALERT */
    CHECK(has(af_report().diag[GH_DIAG_SENSOR_SUSPECT].reason, "lost"));
    /* the link heals: the estimate decays and the issue clears (no holdoff:
     * it was only a WATCH-level issue) */
    steady(1500, 1800);
    sr = af_sensor(GH_SENSOR_CLIMATE);
    CHECK(sr.loss < 0.05);
    CHECK_EQ_INT(sr.state, GH_INPUT_OK);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    analysis_free();
}

static void test_stale_gap_is_not_counted_as_loss(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 100);
    struct af_env e = k_env;
    e.temp = NULL;
    af_run(&e, 100, 160, NULL); /* climate silent 60 s: STALE */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_STALE);
    steady(160, 162); /* back: the 60 s silence must not count as 59 lost samples */
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_CLIMATE);
    CHECK(sr.loss < 0.05);
    CHECK(!(sr.issues & (GH_ISSUE_LOSS | GH_ISSUE_LOSS_WATCH)));
    steady(162, 400);
    sr = af_sensor(GH_SENSOR_CLIMATE);
    CHECK(sr.loss < 0.05); /* the outage was reported as STALE, not as loss */
    CHECK_EQ_INT(sr.state, GH_INPUT_OK);
    analysis_free();
}

/* ------------------------------------------------ range and spike checks */

static void test_range_boundaries(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    af_tick(0);
    /* values near the edges, so the spike test (median) is not involved */
    for (int i = 0; i < 9; i++) {
        af_soil(i, 99.9 - 0.01 * i);
        af_climate(i, 84.7 + 0.01 * i, 99.9 - 0.01 * i);
        af_light(i, 199900.0 + i);
    }
    uint64_t rej0 = af_sensor(GH_SENSOR_SOIL).rejected;
    af_soil(10, 100.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej0);
    af_soil(11, 100.001);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej0 + 1);
    uint64_t c0 = af_sensor(GH_SENSOR_CLIMATE).rejected;
    af_climate(10, 85.0, 100.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).rejected, c0);
    af_climate(11, 85.01, 99.9);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).rejected, c0 + 1);
    af_climate(12, 84.9, 100.01);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).rejected, c0 + 2);
    uint64_t l0 = af_sensor(GH_SENSOR_LIGHT).rejected;
    af_light(10, 200000.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).rejected, l0);
    af_light(11, 200000.5);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).rejected, l0 + 1);
    /* negative values on the low side */
    af_init(1, 0, 0, 0);
    af_tick(0);
    for (int i = 0; i < 9; i++)
        af_soil(i, 0.1 + 0.01 * i);
    rej0 = af_sensor(GH_SENSOR_SOIL).rejected;
    af_soil(10, 0.0);
    af_soil(11, -0.001);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej0 + 1);
    analysis_free();
}

static void test_range_run_alert(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 100);
    for (int i = 0; i < 4; i++)
        af_soil(100 + 5 * i, 140.0);
    af_tick(116);
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_RANGE));
    af_soil(120, 140.0); /* the fifth in a row */
    af_tick(120);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_SOIL);
    CHECK(sr.issues & GH_ISSUE_RANGE);
    CHECK_EQ_INT(sr.state, GH_INPUT_SUSPECT);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_ALERT);
    CHECK(has(af_report().diag[GH_DIAG_SENSOR_SUSPECT].reason, "range"));
    /* back in range: the problem ends, recovery starts */
    af_soil(125, 60.0);
    af_tick(125);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_RECOVERING);
    analysis_free();
}

static void test_spike_isolated_vs_level_shift(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 300);
    struct analysis_stats st0;
    analysis_get_stats(&st0);
    /* one isolated spike: rejected at once, counted when the next sample is
     * normal again */
    af_soil(300, 95.0);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_SOIL);
    CHECK_EQ_INT(sr.rejected, 1);
    CHECK_EQ_INT(sr.spikes, 0);
    steady(301, 400);
    sr = af_sensor(GH_SENSOR_SOIL);
    CHECK_EQ_INT(sr.spikes, 1);
    CHECK_EQ_INT(sr.state, GH_INPUT_OK); /* one spike is not a problem */
    /* a second one within 30 min: WATCH */
    af_soil(400, 20.0);
    steady(401, 500);
    sr = af_sensor(GH_SENSOR_SOIL);
    CHECK_EQ_INT(sr.spikes, 2);
    CHECK(sr.issues & GH_ISSUE_SPIKES);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_WATCH);
    CHECK(has(af_report().diag[GH_DIAG_SENSOR_SUSPECT].reason, "spike"));
    /* the soil diagnosis did not see the spikes: still OK */
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_OK);
    /* 30 min after the last spike the WATCH clears */
    steady(500, 400 + 1800 + 5);
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_SPIKES));
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    /* a level shift (watering at high speed: a jump that stays) is not a
     * spike: the first readings are held back, none is counted */
    uint64_t sp = af_sensor(GH_SENSOR_SOIL).spikes;
    double t0 = 2300;
    for (int i = 0; i < 10; i++)
        af_soil(t0 + 5 * i, 85.0 + af_noise(i, 0.3));
    af_tick(t0 + 50);
    sr = af_sensor(GH_SENSOR_SOIL);
    CHECK_EQ_INT(sr.spikes, sp);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK(st.waterings >= 1); /* the rise was seen as watering */
    analysis_free();
}

/* Regression (review, speed 200): light every 200 simulated s while the
 * morning brightens. The 9-reading median (30 min wide here) lags the real
 * rise, so a reading can be rejected and the next one accepted. A spike
 * COMES BACK to the old level; a trend keeps going. Only the first counts.
 * The readings are SIMULATED (gh_simgen normal, seed 2, speed 200, LIGHT,
 * 25.0-32.7 h): before the fix they gave "LIGHT repeated spikes". */
static void test_trend_is_not_spike(void)
{
    static const double lux[] = {
        0, 0, 0, 1, 0, 0, 0, 0, 3, 0, 3, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 3, 3, 0, 1,
        5, 2, 2, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 2, 0, 3, 0, 1, 1, 0, 0, 0, 0, 3, 2, 5, 1,
        0, 1, 2, 0, 0, 0, 0, 0, 0, 4, 1, 0, 0, 1, 0, 0, 0, 0, 3, 0, 0, 2, 2, 0, 0, 0, 0, 2,
        2, 1, 0, 5, 4, 0, 3, 272, 521, 807, 1043, 1189, 1394, 1502, 1702, 1918, 1970, 1991,
        2063, 2136, 2211, 2332, 2239, 2477, 2659, 2543, 2771, 2698, 3092, 3236, 3050, 3118,
        3187, 3072, 3205, 3168, 3077, 3033, 3089, 3099, 2918, 3010, 3119, 3343, 3314, 3508,
        3641, 4067, 4391, 4561, 5106, 5684, 5754, 6402, 6663
    };
    CHECK_EQ_INT(af_init(200, 0, 0, 0), 0); /* 1 wall s = 200 simulated s */
    double t = 0;
    for (size_t k = 0; k < sizeof lux / sizeof lux[0]; k++, t += 200) {
        af_tick(t);
        af_light(t, lux[k]);
    }
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_LIGHT);
    CHECK_EQ_INT(sr.spikes, 0);
    CHECK(!(sr.issues & GH_ISSUE_SPIKES));
    /* a real spike at the same spacing still counts */
    for (int k = 0; k < 9; k++, t += 200) {
        af_tick(t);
        af_light(t, 6600.0 + af_noise(t, 60.0));
    }
    af_tick(t);
    af_light(t, 15000.0);
    t += 200;
    af_tick(t);
    af_light(t, 6600.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).spikes, 1);
    analysis_free();
}

/* Regression (review C1): at speed 200 soil arrives every 1000 simulated s.
 * A watering is one +40 % jump; the median needs 5 readings (> 1 h) to
 * follow it. It must still be seen as watering (trend restarted), not as a
 * +16 %/h "drift". */
static void test_watering_at_coarse_spacing(void)
{
    CHECK_EQ_INT(af_init(200, 0, 0, 0), 0);
    double t = 0;
    int suspect = 0;
    for (; t < 30 * 3600; t += 200) {
        af_tick(t);
        long k = (long)(t / 200);
        double soil = t < 12 * 3600 ? 45.0 - 0.8 * t / 3600 : 75.4 - 0.8 * (t - 12 * 3600) / 3600;
        if (k % 5 == 0)
            af_soil(t, soil + af_noise(t, 0.6));
        af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t, 0.5));
        af_light(t, 5000.0 + af_noise(t, 20.0));
        suspect |= af_state(GH_DIAG_SENSOR_SUSPECT) != GH_STATE_OK;
    }
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.waterings, 1);
    CHECK(!suspect);
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & (GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH)));
    CHECK_EQ_INT(af_state(GH_DIAG_SOIL_DRYING), GH_STATE_OK);
    CHECK(!af_report().diag[GH_DIAG_SOIL_DRYING].degraded);
    analysis_free();
}

/* Review M2: a level change must not take 5 readings to be believed (25
 * simulated min at speed 60, 83 at 200). Two readings in a row that agree
 * with each other are a real level change: accepted at the second. */
static void test_level_shift_confirmed_by_two_readings(void)
{
    CHECK_EQ_INT(af_init(60, 0, 0, 0), 0); /* soil every 300 simulated s */
    double t = 0;
    for (; t < 3 * 3600; t += 300) {
        af_tick(t);
        af_soil(t, 36.0 + af_noise(t, 0.4));
    }
    uint64_t rej = af_sensor(GH_SENSOR_SOIL).rejected;
    af_tick(t);
    af_soil(t, 75.0); /* first watered reading: in doubt (could be a spike) */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej + 1);
    t += 300;
    af_tick(t);
    af_soil(t, 75.3); /* agrees: watering confirmed and accepted */
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej + 1);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.waterings, 1);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).spikes, 0);
    /* readings at the new level are accepted from now on */
    for (int k = 0; k < 5; k++) {
        t += 300;
        af_tick(t);
        af_soil(t, 75.0 + af_noise(t, 0.4));
    }
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej + 1);
    /* two outliers that do NOT agree (75 then 20) stay rejected */
    t += 300;
    af_tick(t);
    af_soil(t, 20.0);
    t += 300;
    af_tick(t);
    af_soil(t, 95.0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej + 3);
    /* and two outliers in a row are not an isolated spike, even when the
     * readings then come back to the old level */
    for (int k = 0; k < 3; k++) {
        t += 300;
        af_tick(t);
        af_soil(t, 75.0 + af_noise(t, 0.4));
    }
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).rejected, rej + 3);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).spikes, 0);
    analysis_free();
}

/* Feed soil only (every 5 wall s) with climate and light kept fresh, for
 * `hours` simulated hours at `speed`; returns 1 if DRIFT (WATCH or ALERT)
 * was ever set, and the first time the ALERT bit appeared in *t_alert. */
static int soil_drift_run(uint32_t speed, double hours, double base, double dry_h, double rate_h,
                          double t_on, double sigma, double *t_alert)
{
    af_init(speed, 0, 0, 0);
    int seen = 0;
    if (t_alert)
        *t_alert = NAN;
    for (long k = 0; (double)k * speed < hours * 3600.0; k++) {
        double t = (double)k * speed;
        af_tick(t);
        af_climate(t, 22.0 + af_noise(t, 0.1), 55.0 + af_noise(t + 7.0, 0.5));
        af_light(t, 5000.0 + af_noise(t + 3.0, 20.0));
        if (k % 5 == 0) {
            double x = base - dry_h * t / 3600.0 + (t > t_on ? rate_h * (t - t_on) / 3600.0 : 0.0);
            af_soil(t, x + sigma * af_gauss());
        }
        uint32_t is = af_sensor(GH_SENSOR_SOIL).issues;
        if (is & (GH_ISSUE_DRIFT | GH_ISSUE_DRIFT_WATCH))
            seen = 1;
        if ((is & GH_ISSUE_DRIFT) && t_alert && isnan(*t_alert))
            *t_alert = t;
    }
    analysis_free();
    return seen;
}

/* Review M2: at high speed a 3 h window holds few soil readings, so noise
 * alone fakes slopes beyond 0.2 %/h. On a flat soil (the hardest case: no
 * drying to hide an upward noise slope), measured over 90 such runs at
 * speeds 30..200: 69 raised DRIFT with neither guard, 35 with only the
 * 30-reading window, 0 with both (4 standard errors). */
static void test_soil_drift_noise_at_high_speed(void)
{
    static const uint32_t speeds[] = {50, 60, 70, 80, 90, 150};
    for (int i = 0; i < 6; i++)
        for (int rep = 0; rep < 5; rep++) {
            int d = soil_drift_run(speeds[i], 72.0, 40.0, 0.0, 0.0, INFINITY, 0.8, NULL);
            if (d)
                printf("  false DRIFT at speed %u (run %d)\n", speeds[i], rep);
            CHECK(!d);
        }
    /* a real drift (+1 %/h on a soil drying 0.5 %/h, so net +0.5 %/h) is
     * still found at speed 200: ALERT within one window (30 readings =
     * 8.3 h at this speed) plus the 1.5 h ALERT dwell, so 10 h */
    for (int rep = 0; rep < 3; rep++) {
        double ta;
        soil_drift_run(200, 30.0, 60.0, 0.5, 1.0, 10.0 * 3600.0, 0.8, &ta);
        CHECK(!isnan(ta) && ta > 10.0 * 3600.0 && ta <= 20.0 * 3600.0);
        if (!isnan(ta))
            printf("  speed 200 drift ALERT %.1f h after the start\n", (ta - 36000.0) / 3600.0);
    }
}

/* Review M2: "2 isolated spikes in 30 min" can never happen at speed 200,
 * where soil comes every 1000 simulated s. The window holds at least 12
 * readings (as at speed 60): two spikes 50 min apart are then "repeated". */
static void test_spikes_counted_at_high_speed(void)
{
    CHECK_EQ_INT(af_init(200, 0, 0, 0), 0);
    double t = 0;
    for (int k = 0; k < 40; k++, t += 1000) {
        af_tick(t);
        double x = 50.0 + af_noise(t, 0.4);
        if (k == 20 || k == 23)
            x += 40.0; /* isolated: the next reading is back at 50 */
        af_soil(t, x);
        if (k == 24) /* the second spike is counted when the reading after it is fine */
            CHECK(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_SPIKES);
    }
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).spikes, 2);
    /* 16 readings after the last spike: outside the 12-reading window */
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_SPIKES));
    analysis_free();
}

/* ----------------------------------------------------------------- stuck */

static void test_stuck_climate(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 300);
    /* T and RH frozen from t = 300 */
    for (double t = 300; t < 900; t += 1) {
        af_tick(t);
        if ((long)t % 5 == 0)
            af_soil(t, 60.0 + af_noise(t, 0.3));
        af_climate(t, 21.53, 54.2);
        af_light(t, 5000.0 + af_noise(t, 20.0));
        if (t == 899) /* 600 identical samples spanning 599 s: not yet */
            CHECK(!(af_sensor(GH_SENSOR_CLIMATE).issues & GH_ISSUE_STUCK));
    }
    af_climate(900, 21.53, 54.2); /* spans exactly 600 s */
    af_tick(900);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_CLIMATE);
    CHECK(sr.issues & GH_ISSUE_STUCK);
    CHECK_EQ_INT(sr.state, GH_INPUT_SUSPECT);
    struct gh_report r = af_report();
    CHECK_EQ_INT(r.diag[GH_DIAG_SENSOR_SUSPECT].state, GH_STATE_ALERT);
    CHECK(has(r.diag[GH_DIAG_SENSOR_SUSPECT].reason, "stuck"));
    CHECK(r.diag[GH_DIAG_HEAT_STRESS].degraded); /* frozen climate is not used */
    /* the values move again: recovering, then OK */
    steady(901, 901 + 200);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_CLIMATE).state, GH_INPUT_OK);
    analysis_free();
}

static void test_stuck_needs_both_channels_and_exemptions(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    af_tick(0);
    /* only T frozen, RH moving: not stuck */
    for (double t = 0; t < 1200; t += 1) {
        af_tick(t);
        af_climate(t, 21.53, 54.2 + af_noise(t, 0.5));
    }
    CHECK(!(af_sensor(GH_SENSOR_CLIMATE).issues & GH_ISSUE_STUCK));
    /* light exactly 0 for 20 min: night, not stuck */
    af_init(1, 0, 0, 0);
    for (double t = 0; t < 1200; t += 1) {
        af_tick(t);
        af_light(t, 0.0);
    }
    CHECK(!(af_sensor(GH_SENSOR_LIGHT).issues & GH_ISSUE_STUCK));
    /* saturated soil 100 % for 20 min: not stuck ... */
    af_init(1, 0, 0, 0);
    for (double t = 0; t < 1200; t += 5) {
        af_tick(t);
        af_soil(t, 100.0);
    }
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_STUCK));
    /* ... but 50 % for 20 min is */
    af_init(1, 0, 0, 0);
    for (double t = 0; t < 1200; t += 5) {
        af_tick(t);
        af_soil(t, 50.0);
    }
    CHECK(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_STUCK);
    /* 12-sample rule: soil every 60 s identical for 11 samples (600 s) is
     * not enough; the 12th is */
    af_init(1, 60000, 0, 0);
    for (int k = 0; k < 11; k++) {
        af_tick(60.0 * k);
        af_soil(60.0 * k, 50.0);
    }
    af_tick(600);
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_STUCK));
    af_soil(660, 50.0);
    af_tick(660);
    CHECK(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_STUCK);
    analysis_free();
}

/* ------------------------------------------------------------- soil step */

static double step_soil(double t) { return t < 600 ? 60.0 : 50.0; }

static void test_soil_step(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    struct af_env e = k_env;
    e.soil = step_soil;
    af_run(&e, 0, 700, NULL);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_SOIL);
    CHECK(sr.issues & GH_ISSUE_STEP);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_WATCH);
    CHECK(has(af_report().diag[GH_DIAG_SENSOR_SUSPECT].reason, "step"));
    /* it is a WATCH for 30 min only */
    af_run(&e, 700, 600 + 1800 + 60, NULL);
    CHECK(!(af_sensor(GH_SENSOR_SOIL).issues & GH_ISSUE_STEP));
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    analysis_free();
}

/* ------------------------------------------------- time and seq anomalies */

static void test_time_regression_and_seq(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 100);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.time_regressions, 0);
    CHECK_EQ_INT(st.seq_gaps, 0);
    CHECK_EQ_INT(st.restarts, 0);
    af_soil(99.5, 60.0);
    af_soil(99.0, 60.0); /* 0.5 s back: tolerated */
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.time_regressions, 0);
    af_soil(90.0, 60.0); /* 9 s back: counted, windows reset */
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.time_regressions, 1);
    /* transport loss: seq jumps by 3 */
    af_seq[GH_SENSOR_LIGHT] += 3;
    af_light(101, 5000.0);
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.seq_gaps, 3);
    /* a new worker process: seq starts again at 0 */
    af_seq[GH_SENSOR_LIGHT] = 0;
    af_light(102, 5000.0);
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.restarts, 1);
    CHECK_EQ_INT(st.seq_gaps, 3);
    steady(103, 400);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_OK);
    analysis_free();
}

static void test_invalid_records_ignored(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    analysis_feed(NULL);
    struct gh_msg m;
    gh_msg_init(&m, GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.soil_pct = NAN; /* OK status with no value: invalid */
    analysis_feed(&m);
    gh_msg_init(&m, GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.soil_pct = 50;
    m.sensor_id = (enum gh_sensor)7;
    analysis_feed(&m);
    gh_msg_init(&m, GH_SENSOR_CLIMATE, GH_BACKEND_SIM);
    m.temp_c = 20;
    m.rh_pct = 50;
    m.soil_pct = 3; /* a field the climate sensor does not own */
    analysis_feed(&m);
    analysis_sensor_health((enum gh_sensor)9, GH_STATUS_FAULT);
    analysis_sensor_health(GH_SENSOR_SOIL, (enum gh_status)9);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.ignored, 4);
    CHECK_EQ_INT(st.records, 0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_UNKNOWN);
    struct gh_sensor_report sr;
    CHECK_EQ_INT(analysis_sensor_report((enum gh_sensor)3, &sr), -1);
    CHECK_EQ_INT(analysis_sensor_report(GH_SENSOR_SOIL, NULL), -1);
    CHECK_EQ_INT(analysis_get_stats(NULL), -1);
    analysis_free();
}

static void test_degraded_status_record(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 200);
    af_feed(GH_SENSOR_LIGHT, 200, GH_STATUS_DEGRADED, 5000.0, 0);
    af_tick(200);
    struct gh_sensor_report sr = af_sensor(GH_SENSOR_LIGHT);
    CHECK(sr.issues & GH_ISSUE_DEGRADED);
    CHECK_EQ_INT(af_state(GH_DIAG_SENSOR_SUSPECT), GH_STATE_WATCH);
    steady(201, 260);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_LIGHT).state, GH_INPUT_OK);
    analysis_free();
}

/* --------------------------------------------------------- reinit, labels */

static void test_init_twice_resets(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 100);
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    struct analysis_stats st;
    analysis_get_stats(&st);
    CHECK_EQ_INT(st.records, 0);
    CHECK_EQ_INT(st.ticks, 0);
    CHECK_EQ_INT(af_sensor(GH_SENSOR_SOIL).state, GH_INPUT_UNKNOWN);
    analysis_free();
}

static void test_backend_precedence(void)
{
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    af_backend = GH_BACKEND_REAL;
    af_soil(0, 50);
    af_tick(0);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_SIM); /* configured SIM: stays SIM */
    struct gh_analysis_cfg real = {GH_BACKEND_REAL, 1, {5000, 1000, 1000}};
    CHECK_EQ_INT(analysis_init(&real), 0);
    af_soil(0, 50);
    af_tick(0);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_REAL);
    af_backend = GH_BACKEND_REPLAY;
    af_soil(5, 50);
    af_tick(5);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_REPLAY);
    af_backend = GH_BACKEND_SIM;
    af_soil(10, 50);
    af_backend = GH_BACKEND_REAL;
    af_soil(15, 50);
    af_tick(15);
    CHECK_EQ_INT(af_report().backend, GH_BACKEND_SIM); /* once SIM, always labeled */
    analysis_free();
}

static void test_names(void)
{
    CHECK(strcmp(gh_diag_name(GH_DIAG_SOIL_DRYING), "SOIL_DRYING") == 0);
    CHECK(strcmp(gh_diag_name(GH_DIAG_HEAT_STRESS), "HEAT_STRESS") == 0);
    CHECK(strcmp(gh_diag_name(GH_DIAG_SENSOR_SUSPECT), "SENSOR_SUSPECT") == 0);
    CHECK(strcmp(gh_diag_name(GH_DIAG_COUNT), "INVALID") == 0);
    CHECK(strcmp(gh_state_name(GH_STATE_OK), "OK") == 0);
    CHECK(strcmp(gh_state_name(GH_STATE_WATCH), "WATCH") == 0);
    CHECK(strcmp(gh_state_name(GH_STATE_ALERT), "ALERT") == 0);
    CHECK(strcmp(gh_state_name(GH_STATE_RECOVERING), "RECOVERING") == 0);
    CHECK(strcmp(gh_state_name((enum gh_state)-1), "INVALID") == 0);
    const char *in[] = {"UNKNOWN", "OK", "SUSPECT", "FAULT", "STALE", "DOWN", "RECOVERING"};
    for (int i = 0; i < GH_INPUT_COUNT; i++)
        CHECK(strcmp(gh_input_state_name((enum gh_input_state)i), in[i]) == 0);
    CHECK(strcmp(gh_input_state_name(GH_INPUT_COUNT), "INVALID") == 0);
}

/* The recovery (and the fault) appear in the log, labeled SIMULATED. */
static void test_fault_and_recovery_logged(void)
{
    char dir[512], path[600];
    if (tmp_make(dir, sizeof dir, "an_log") != 0) {
        CHECK(0);
        return;
    }
    snprintf(path, sizeof path, "%s/hub.log", dir);
    log_init("hub", path);
    log_set_label("SIMULATED");
    log_set_stderr(0);
    CHECK_EQ_INT(af_init(1, 0, 0, 0), 0);
    steady(0, 200);
    af_fault(GH_SENSOR_LIGHT, 200);
    af_tick(200);
    steady(201, 400);
    analysis_free();
    log_close();
    log_init("test", NULL);
    log_set_label(NULL);
    unsigned char *buf = NULL;
    size_t len = 0;
    CHECK_EQ_INT(tmp_slurp(path, &buf, &len), 0);
    char *txt = calloc(len + 1, 1);
    if (txt && buf) {
        memcpy(txt, buf, len);
        CHECK(has(txt, "[SIMULATED]"));
        CHECK(has(txt, "LIGHT OK -> FAULT"));
        CHECK(has(txt, "LIGHT recovered"));
        CHECK(has(txt, "SENSOR_SUSPECT OK -> ALERT"));
    }
    free(txt);
    free(buf);
    tmp_rm_rf(dir);
}

int main(void)
{
    printf("test_analysis_inputs\n");
    log_set_stderr(0);
    RUN(test_calls_before_init);
    RUN(test_init_cfg_validation);
    RUN(test_report_before_data);
    RUN(test_all_ok_steady);
    RUN(test_fault_status_and_recovery_holdoff);
    RUN(test_recovery_time_rule);
    RUN(test_process_down_then_record);
    RUN(test_stale_boundary_and_ok_health);
    RUN(test_never_seen_becomes_stale);
    RUN(test_late_start_no_false_alarm);
    RUN(test_intermittent_loss);
    RUN(test_stale_gap_is_not_counted_as_loss);
    RUN(test_range_boundaries);
    RUN(test_range_run_alert);
    RUN(test_spike_isolated_vs_level_shift);
    RUN(test_trend_is_not_spike);
    RUN(test_watering_at_coarse_spacing);
    RUN(test_level_shift_confirmed_by_two_readings);
    RUN(test_soil_drift_noise_at_high_speed);
    RUN(test_spikes_counted_at_high_speed);
    RUN(test_stuck_climate);
    RUN(test_stuck_needs_both_channels_and_exemptions);
    RUN(test_soil_step);
    RUN(test_time_regression_and_seq);
    RUN(test_invalid_records_ignored);
    RUN(test_degraded_status_record);
    RUN(test_init_twice_resets);
    RUN(test_backend_precedence);
    RUN(test_names);
    RUN(test_fault_and_recovery_logged);
    return TEST_REPORT();
}
