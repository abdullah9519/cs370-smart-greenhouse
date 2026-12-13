/* test_sim_model.c - environment model, measurement noise, scenarios
 * (normal, drought), determinism, restart consistency, incremental cost. */
#include <math.h>
#include <string.h>

#include "runner.h"
#include "sim.h"
#include "vpd.h"

#define HOUR 3600.0
#define SOIL_STEPS_PER_HOUR ((uint64_t)(HOUR / SIM_SOIL_STEP_S))

static int same_bits(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

static int same_msg(const struct gh_msg *a, const struct gh_msg *b)
{
    return a->version == b->version && a->sensor_id == b->sensor_id &&
           a->status == b->status && a->backend == b->backend && a->seq == b->seq &&
           a->t_sample_ns == b->t_sample_ns && same_bits(a->soil_pct, b->soil_pct) &&
           same_bits(a->temp_c, b->temp_c) && same_bits(a->rh_pct, b->rh_pct) &&
           same_bits(a->lux, b->lux);
}

static int same_env(const struct sim_env *a, const struct sim_env *b)
{
    return same_bits(a->t_s, b->t_s) && same_bits(a->temp_c, b->temp_c) &&
           same_bits(a->rh_pct, b->rh_pct) && same_bits(a->lux, b->lux) &&
           same_bits(a->soil_pct, b->soil_pct) && same_bits(a->vpd_kpa, b->vpd_kpa);
}

/* Checked wrappers. They CHECK the return code, and if the call failed they
 * hand back a fully initialized (NaN) value, so a test never reads
 * uninitialized output; the failed CHECK still fails the test. */
static struct gh_msg measure(struct sim *s, enum gh_sensor id, double t_s)
{
    struct gh_msg m;
    int rc = sim_measure(s, id, t_s, &m);
    CHECK_EQ_INT(rc, 1);
    if (rc != 1)
        gh_msg_init(&m, id, GH_BACKEND_SIM);
    return m;
}

static struct sim_env truth(struct sim *s, double t_s)
{
    struct sim_env e;
    int rc = sim_truth_at(s, t_s, &e);
    CHECK_EQ_INT(rc, 0);
    if (rc != 0)
        e = (struct sim_env){t_s, NAN, NAN, NAN, NAN, NAN};
    return e;
}

static double soil_at(struct sim *s, double t_s)
{
    return truth(s, t_s).soil_pct;
}

/* ---- setup and names ---- */

static void test_init_and_scenario_names(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, NULL), 0);
    CHECK(s.scenario == SIM_SCN_NORMAL && s.p.watering == 1);
    CHECK_EQ_INT(sim_init(&s, "drought", 1, NULL), 0);
    CHECK(s.scenario == SIM_SCN_DROUGHT && s.p.watering == 0);
    CHECK_EQ_INT(sim_init(&s, "no-such-scenario", 1, NULL), -1);
    CHECK_EQ_INT(sim_init(&s, NULL, 1, NULL), -1);
    CHECK_EQ_INT(sim_init(NULL, "normal", 1, NULL), -1);

    CHECK(strcmp(sim_scenario_name(SIM_SCN_NORMAL), "normal") == 0);
    CHECK(strcmp(sim_scenario_name(SIM_SCN_DROUGHT), "drought") == 0);
    CHECK(strcmp(sim_scenario_name((enum sim_scenario)99), "invalid") == 0);
    enum sim_scenario id = SIM_SCN_COUNT;
    CHECK_EQ_INT(sim_scenario_lookup("drought", &id), 0);
    CHECK(id == SIM_SCN_DROUGHT);
    CHECK_EQ_INT(sim_scenario_lookup("Drought", &id), -1); /* exact names only */
}

static void test_bad_arguments_rejected(void)
{
    struct sim s;
    struct sim_env e;
    struct gh_msg m;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, NULL), 0);
    CHECK_EQ_INT(sim_truth_at(&s, NAN, &e), -1);
    CHECK_EQ_INT(sim_truth_at(&s, -1.0, &e), -1);
    CHECK_EQ_INT(sim_truth_at(&s, SIM_MAX_T_S + 1.0, &e), -1);
    CHECK_EQ_INT(sim_truth_at(&s, 0.0, NULL), -1);
    CHECK_EQ_INT(sim_truth_at(NULL, 0.0, &e), -1);
    CHECK_EQ_INT(sim_measure(&s, (enum gh_sensor)7, 0.0, &m), -1);
    CHECK_EQ_INT(sim_measure(&s, GH_SENSOR_SOIL, INFINITY, &m), -1);
    CHECK_EQ_INT(sim_measure(&s, GH_SENSOR_SOIL, 0.0, NULL), -1);
}

/* ---- labeling ---- */

static void test_measurements_labeled_simulated(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 3, NULL), 0);
    for (int id = 0; id < GH_SENSOR_COUNT; id++) {
        struct gh_msg m = measure(&s, (enum gh_sensor)id, 12.0 * HOUR);
        CHECK(m.backend == GH_BACKEND_SIM);
        CHECK(strcmp(gh_backend_name(m.backend), "SIMULATED") == 0);
        CHECK(m.sensor_id == (enum gh_sensor)id);
        CHECK_EQ_INT(gh_msg_validate(&m), 0); /* obeys the field/NaN contract */
        CHECK(m.t_sample_ns == 12ull * 3600ull * 1000000000ull);
    }
}

/* ---- reproducibility ---- */

static void test_same_seed_identical(void)
{
    struct sim a, b;
    CHECK_EQ_INT(sim_init(&a, "normal", 42, NULL), 0);
    CHECK_EQ_INT(sim_init(&b, "normal", 42, NULL), 0);
    int all_same = 1;
    for (double t = 0.0; t <= 24.0 * HOUR; t += 60.0) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg ma = measure(&a, (enum gh_sensor)id, t);
            struct gh_msg mb = measure(&b, (enum gh_sensor)id, t);
            all_same &= same_msg(&ma, &mb);
        }
    }
    CHECK(all_same);
}

static void test_different_seeds_vary(void)
{
    struct sim a, b;
    CHECK_EQ_INT(sim_init(&a, "normal", 1, NULL), 0);
    CHECK_EQ_INT(sim_init(&b, "normal", 2, NULL), 0);
    int n = 0, temp_noise_differs = 0, soil_noise_differs = 0, truth_temp_differs = 0;
    int day = 0, lux_differs = 0;
    double max_truth_temp_gap = 0.0;
    for (double t = 0.0; t < 48.0 * HOUR; t += 600.0) {
        struct gh_msg ma = measure(&a, GH_SENSOR_CLIMATE, t);
        struct gh_msg mb = measure(&b, GH_SENSOR_CLIMATE, t);
        temp_noise_differs += !same_bits(ma.temp_c, mb.temp_c);
        ma = measure(&a, GH_SENSOR_SOIL, t);
        mb = measure(&b, GH_SENSOR_SOIL, t);
        soil_noise_differs += !same_bits(ma.soil_pct, mb.soil_pct);
        struct sim_env ea = truth(&a, t), eb = truth(&b, t);
        if (ea.lux > 100.0) { /* daytime: clouds differ between seeds */
            day++;
            lux_differs += fabs(ea.lux - eb.lux) > 1.0;
        }
        double gap = fabs(ea.temp_c - eb.temp_c);
        truth_temp_differs += gap > 1e-6;
        max_truth_temp_gap = gap > max_truth_temp_gap ? gap : max_truth_temp_gap;
        n++;
    }
    /* Measurement noise differs at every sample. */
    CHECK_EQ_INT(temp_noise_differs, n);
    CHECK_EQ_INT(soil_noise_differs, n);
    /* Weather differs almost everywhere, not just somewhere: clouds in at
     * least 90% of daytime samples, true temperature in at least 90% of all
     * samples (the two weather curves can cross, so not 100%). */
    CHECK(day > 20);
    CHECK(lux_differs * 10 >= day * 9);
    CHECK(truth_temp_differs * 10 >= n * 9);
    CHECK(max_truth_temp_gap > 0.5);
    CHECK(max_truth_temp_gap <= 2.0 * 1.5 + 1e-9); /* but only within +/- t_weather */
}

/* ---- valid ranges ---- */

/* 1 if a fault event on sensor id is active at t in this simulator. */
static int fault_active(const struct sim *s, enum gh_sensor id, double t)
{
    const struct sim_event *ev = NULL;
    size_t n = sim_events(s, &ev);
    for (size_t i = 0; i < n; i++)
        if (sim_event_is_fault(ev[i].type) && ev[i].target == id && sim_event_active(&ev[i], t))
            return 1;
    return 0;
}

static void test_ranges_all_scenarios_and_seeds(void)
{
    struct sim_params d;
    sim_params_default(&d);
    double tmin = d.t_base_c - d.t_amp_c - d.t_weather_c;
    int ok_truth = 1, ok_meas = 1;
    for (int scn = 0; scn < SIM_SCN_COUNT; scn++) {
        /* Upper bound: the normal range plus this scenario's heat events. */
        double tmax = d.t_base_c + d.t_amp_c + d.t_weather_c;
        const struct sim_event *ev = NULL;
        size_t n_ev = sim_scenario_events((enum sim_scenario)scn, &ev);
        for (size_t i = 0; i < n_ev; i++)
            if (ev[i].type == SIM_EV_HEAT)
                tmax += ev[i].mag;
        for (uint64_t seed = 1; seed <= 5; seed++) {
            struct sim s;
            CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)scn), seed, NULL), 0);
            for (double t = 0.0; t <= 72.0 * HOUR; t += 60.0) {
                struct sim_env e = truth(&s, t);
                ok_truth &= e.temp_c >= tmin && e.temp_c <= tmax;
                ok_truth &= e.rh_pct >= 5.0 && e.rh_pct <= 100.0;
                ok_truth &= e.lux >= 0.0 && e.lux <= d.lux_max;
                ok_truth &= e.soil_pct >= 0.0 && e.soil_pct <= 100.0;
                ok_truth &= e.vpd_kpa >= 0.0 && isfinite(e.vpd_kpa);
                for (int id = 0; id < GH_SENSOR_COUNT; id++) {
                    /* Inside a scheduled fault on this sensor the reading is
                     * deliberately abnormal (tested in test_sim_faults.c);
                     * here it must still be a valid, SIMULATED record, sent
                     * (1) or skipped (0). Everywhere else: the strict checks. */
                    if (fault_active(&s, (enum gh_sensor)id, t)) {
                        struct gh_msg f;
                        int rc = sim_measure(&s, (enum gh_sensor)id, t, &f);
                        ok_meas &= (rc == 0 || rc == 1) && gh_msg_validate(&f) == 0 &&
                                   f.backend == GH_BACKEND_SIM;
                        continue;
                    }
                    struct gh_msg m = measure(&s, (enum gh_sensor)id, t);
                    ok_meas &= gh_msg_validate(&m) == 0 && m.status == GH_STATUS_OK;
                    if (id == GH_SENSOR_SOIL)
                        ok_meas &= m.soil_pct >= 0.0 && m.soil_pct <= 100.0;
                    if (id == GH_SENSOR_CLIMATE)
                        ok_meas &= m.rh_pct >= 0.0 && m.rh_pct <= 100.0 &&
                                   fabs(m.temp_c - e.temp_c) < 2.0; /* 10 sigma */
                    if (id == GH_SENSOR_LIGHT)
                        ok_meas &= m.lux >= 0.0;
                }
            }
        }
    }
    CHECK(ok_truth);
    CHECK(ok_meas);
}

static void test_light_day_night(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 4, NULL), 0); /* start_hour 0 = midnight */
    CHECK(truth(&s, 2.0 * HOUR).lux == 0.0);               /* 02:00 */
    CHECK(truth(&s, 22.0 * HOUR).lux == 0.0);              /* 22:00 */
    CHECK(truth(&s, 12.0 * HOUR).lux > 0.25 * s.p.lux_max); /* noon, even under the thickest clouds */
}

static void test_humidity_falls_when_temperature_rises(void)
{
    /* Same air (same vapor content), hotter -> lower RH. Check over a day:
     * the hottest hour has lower RH than the coolest hour. */
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 6, NULL), 0);
    struct sim_env hot = {0}, cold = {0};
    hot.temp_c = -1e9;
    cold.temp_c = 1e9;
    for (double t = 0.0; t < 24.0 * HOUR; t += 600.0) {
        struct sim_env e = truth(&s, t);
        if (e.temp_c > hot.temp_c)
            hot = e;
        if (e.temp_c < cold.temp_c)
            cold = e;
    }
    CHECK(hot.rh_pct < cold.rh_pct);
    CHECK(hot.vpd_kpa > cold.vpd_kpa);
    CHECK(same_bits(hot.vpd_kpa, gh_vpd_kpa(hot.temp_c, hot.rh_pct)));
}

/* ---- soil physics ---- */

static void test_drying_rate_hot_bright_vs_cool_dark(void)
{
    struct sim_params p;
    sim_params_default(&p);
    double hot_bright = sim_soil_rate_pct_h(&p, 32.0, 40.0, p.lux_max, 50.0);
    double cool_dark = sim_soil_rate_pct_h(&p, 18.0, 75.0, 0.0, 50.0);
    CHECK(hot_bright > 2.0 * cool_dark);
    /* Each factor alone also matters. */
    CHECK(sim_soil_rate_pct_h(&p, 25.0, 50.0, p.lux_max, 50.0) >
          sim_soil_rate_pct_h(&p, 25.0, 50.0, 0.0, 50.0));
    CHECK(sim_soil_rate_pct_h(&p, 30.0, 50.0, 0.0, 50.0) >
          sim_soil_rate_pct_h(&p, 20.0, 50.0, 0.0, 50.0));
    /* Drier soil gives up water more slowly; bone-dry soil does not dry. */
    CHECK(sim_soil_rate_pct_h(&p, 25.0, 50.0, 0.0, 20.0) <
          sim_soil_rate_pct_h(&p, 25.0, 50.0, 0.0, 60.0));
    CHECK(sim_soil_rate_pct_h(&p, 25.0, 50.0, 0.0, 0.0) == 0.0);
    CHECK(sim_soil_rate_pct_h(&p, 25.0, 100.0, 0.0, 50.0) > 0.0); /* base rate */
}

static void test_drought_soil_only_decreases(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "drought", 7, NULL), 0);
    double start = soil_at(&s, 0.0);
    double prev = start;
    int never_rises = 1;
    for (double t = SIM_SOIL_STEP_S; t <= 72.0 * HOUR; t += SIM_SOIL_STEP_S) {
        double m = soil_at(&s, t);
        never_rises &= m <= prev;
        prev = m;
    }
    CHECK(start == s.p.soil_start_pct);
    CHECK(never_rises);
    CHECK(start - prev > 15.0); /* clearly dries over 3 days */
    CHECK(prev > 0.0);
}

static void test_drought_dries_faster_by_day_than_night(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "drought", 8, NULL), 0); /* t = 0 is midnight */
    double day = soil_at(&s, 10.0 * HOUR) - soil_at(&s, 16.0 * HOUR);   /* 10:00-16:00 */
    double night = soil_at(&s, 22.0 * HOUR) - soil_at(&s, 28.0 * HOUR); /* 22:00-04:00 */
    CHECK(day > 2.0 * night);
}

static void test_normal_owner_waters(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 9, NULL), 0);
    double prev = soil_at(&s, 0.0), lowest = prev;
    int rises = 0;
    for (double t = SIM_SOIL_STEP_S; t <= 72.0 * HOUR; t += SIM_SOIL_STEP_S) {
        double m = soil_at(&s, t);
        rises += m > prev;
        lowest = m < lowest ? m : lowest;
        prev = m;
    }
    CHECK(rises > 0);                                  /* watering happened      */
    CHECK(lowest > s.p.water_trigger_pct - 1.0);       /* never left to dry out  */
}

/* ---- time consistency ---- */

/* Real-time vs accelerated: one simulator is asked every second, another
 * every 37 s. At the common times they must agree bit for bit. */
static void test_equivalent_times_any_stride(void)
{
    struct sim fine, coarse;
    CHECK_EQ_INT(sim_init(&fine, "normal", 10, NULL), 0);
    CHECK_EQ_INT(sim_init(&coarse, "normal", 10, NULL), 0);
    int all_same = 1, compared = 0;
    for (long t = 0; t <= 6 * 3600; t++) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg mf = measure(&fine, (enum gh_sensor)id, (double)t);
            if (t % 37 == 0) {
                struct gh_msg mc = measure(&coarse, (enum gh_sensor)id, (double)t);
                all_same &= same_msg(&mf, &mc);
                compared++;
            }
        }
    }
    CHECK(all_same);
    CHECK(compared > 1000);
}

/* A process that restarts builds a fresh simulator. Jumping straight to
 * t = 36 h must give exactly what the long-running simulator has, and both
 * must stay in step afterwards. */
static void test_restart_consistency(void)
{
    struct sim running, restarted;
    CHECK_EQ_INT(sim_init(&running, "normal", 11, NULL), 0);
    for (double t = 0.0; t <= 36.0 * HOUR; t += SIM_SOIL_STEP_S)
        (void)measure(&running, GH_SENSOR_SOIL, t);
    CHECK_EQ_INT(sim_init(&restarted, "normal", 11, NULL), 0);
    int all_same = 1;
    for (double t = 36.0 * HOUR; t <= 48.0 * HOUR; t += 60.0) {
        struct sim_env ea = truth(&running, t), eb = truth(&restarted, t);
        all_same &= same_env(&ea, &eb);
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg ma = measure(&running, (enum gh_sensor)id, t);
            struct gh_msg mb = measure(&restarted, (enum gh_sensor)id, t);
            all_same &= same_msg(&ma, &mb);
        }
    }
    CHECK(all_same);
}

static void test_backwards_query_matches_fresh(void)
{
    struct sim a, b;
    CHECK_EQ_INT(sim_init(&a, "drought", 12, NULL), 0);
    CHECK_EQ_INT(sim_init(&b, "drought", 12, NULL), 0);
    (void)soil_at(&a, 20.0 * HOUR);
    CHECK(same_bits(soil_at(&a, 5.0 * HOUR), soil_at(&b, 5.0 * HOUR)));
}

/* ---- efficiency ---- */

static void test_incremental_cost(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 13, NULL), 0);

    /* Air sensors never touch the soil integration. */
    for (double t = 0.0; t <= 72.0 * HOUR; t += 60.0) {
        (void)measure(&s, GH_SENSOR_CLIMATE, t);
        (void)measure(&s, GH_SENSOR_LIGHT, t);
    }
    CHECK(s.steps_done == 0);

    /* A soil sensor sampling every 10 s for 72 h computes each step exactly
     * once: total work grows linearly, not quadratically. */
    for (double t = 0.0; t <= 72.0 * HOUR; t += SIM_SOIL_STEP_S)
        (void)measure(&s, GH_SENSOR_SOIL, t);
    CHECK(s.steps_done == 72u * SOIL_STEPS_PER_HOUR);

    /* Asking the same time again costs nothing. */
    uint64_t before = s.steps_done;
    (void)soil_at(&s, 72.0 * HOUR);
    CHECK(s.steps_done == before);
}

/* ---- coverage deferred from the B1.1 review ---- */

static void test_short_watering_duration(void)
{
    /* Start just below the trigger so the owner waters in the first step. */
    struct sim_params p;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, &p), 0);
    p.soil_start_pct = 34.0;
    struct sim slow, fast;
    CHECK_EQ_INT(sim_init(&slow, "normal", 1, &p), 0); /* 300 s: 40 % / 30 steps */
    p.water_duration_s = 5.0;                         /* shorter than a step  */
    CHECK_EQ_INT(sim_init(&fast, "normal", 1, &p), 0);
    double s1 = soil_at(&slow, SIM_SOIL_STEP_S), f1 = soil_at(&fast, SIM_SOIL_STEP_S);
    CHECK(f1 > 73.0 && f1 < 74.0); /* whole 40 % in one step   */
    CHECK(s1 > 35.0 && s1 < 35.5); /* only 40/30 = 1.33 % yet   */
    CHECK(fabs(soil_at(&slow, 300.0) - f1) < 0.1); /* same total after 5 min */
}

static void test_nonzero_start_hour(void)
{
    struct sim_params p;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, &p), 0);
    p.start_hour = 12.0; /* t = 0 is noon */
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 2, &p), 0);
    CHECK(truth(&s, 0.0).lux > 0.25 * p.lux_max); /* noon */
    CHECK(truth(&s, 12 * HOUR).lux == 0.0);       /* midnight */
    /* Daily temperature peak (15:00) is at t = 3 h, coolest (03:00) at 15 h;
     * the gap (2 * t_amp = 8 C) is larger than weather can undo (2 * 1.5). */
    CHECK(truth(&s, 3 * HOUR).temp_c > truth(&s, 15 * HOUR).temp_c + 4.0);
}

static void test_maximum_simulation_time(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 3, NULL), 0);
    struct sim_env e;
    CHECK_EQ_INT(sim_truth_at(&s, SIM_MAX_T_S, &e), 0);
    CHECK(isfinite(e.temp_c) && isfinite(e.rh_pct) && isfinite(e.lux) &&
          isfinite(e.soil_pct) && isfinite(e.vpd_kpa));
    CHECK(e.soil_pct >= 0.0 && e.soil_pct <= 100.0);
    struct gh_msg m = measure(&s, GH_SENSOR_SOIL, SIM_MAX_T_S);
    CHECK(m.t_sample_ns == (uint64_t)(SIM_MAX_T_S * 1e9));
    CHECK_EQ_INT(sim_truth_at(&s, SIM_MAX_T_S + 1.0, &e), -1);
    CHECK_EQ_INT(sim_measure(&s, GH_SENSOR_SOIL, SIM_MAX_T_S + 1.0, &m), -1);
}

int main(void)
{
    printf("test_sim_model\n");
    RUN(test_init_and_scenario_names);
    RUN(test_bad_arguments_rejected);
    RUN(test_measurements_labeled_simulated);
    RUN(test_same_seed_identical);
    RUN(test_different_seeds_vary);
    RUN(test_ranges_all_scenarios_and_seeds);
    RUN(test_light_day_night);
    RUN(test_humidity_falls_when_temperature_rises);
    RUN(test_drying_rate_hot_bright_vs_cool_dark);
    RUN(test_drought_soil_only_decreases);
    RUN(test_drought_dries_faster_by_day_than_night);
    RUN(test_normal_owner_waters);
    RUN(test_equivalent_times_any_stride);
    RUN(test_restart_consistency);
    RUN(test_backwards_query_matches_fresh);
    RUN(test_incremental_cost);
    RUN(test_short_watering_duration);
    RUN(test_nonzero_start_hour);
    RUN(test_maximum_simulation_time);
    return TEST_REPORT();
}
