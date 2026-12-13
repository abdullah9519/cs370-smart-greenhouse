/* test_sim_events.c - B1.2a: event schedule (validation, boundaries, ramps,
 * overlap, capacity, late insertion) and the environmental scenarios
 * heat, lowlight, overwater, combined. */
#include <math.h>
#include <string.h>

#include "runner.h"
#include "sim.h"
#include "vpd.h"

#define HOUR 3600.0
#define SIM_PI 3.14159265358979323846

/* ---- helpers ---- */

struct snap {
    unsigned char b[sizeof(struct sim)];
};

static struct snap take_snap(const struct sim *s)
{
    struct snap x;
    memcpy(x.b, s, sizeof x.b);
    return x;
}

static int unchanged(const struct sim *s, const struct snap *x)
{
    return memcmp(s, x->b, sizeof x->b) == 0;
}

static int same_bits(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* Checked wrappers: never read uninitialized output after a failed call. */
static struct sim_env truth(struct sim *s, double t_s)
{
    struct sim_env e;
    int rc = sim_truth_at(s, t_s, &e);
    CHECK_EQ_INT(rc, 0);
    if (rc != 0)
        e = (struct sim_env){t_s, NAN, NAN, NAN, NAN, NAN};
    return e;
}

static struct gh_msg measure(struct sim *s, enum gh_sensor id, double t_s)
{
    struct gh_msg m;
    int rc = sim_measure(s, id, t_s, &m);
    CHECK_EQ_INT(rc, 1);
    if (rc != 1)
        gh_msg_init(&m, id, GH_BACKEND_SIM);
    return m;
}

static void init_scn(struct sim *s, enum sim_scenario sc, uint64_t seed, double soil_start)
{
    struct sim_params p;
    CHECK_EQ_INT(sim_params_for_scenario(sc, &p), 0);
    if (soil_start >= 0.0)
        p.soil_start_pct = soil_start;
    CHECK_EQ_INT(sim_init(s, sim_scenario_name(sc), seed, &p), 0);
}

static struct sim_event env_event(enum sim_ev_type type, double start_s, double end_s, double mag)
{
    struct sim_event e = {type, SIM_TARGET_NONE, start_s, end_s, mag, 0.0};
    return e;
}

/* ---- names, scenario rules, built-in events ---- */

static void test_names_and_scenario_rules(void)
{
    static const char *const names[SIM_SCN_COUNT] = {
        "normal", "drought", "heat", "lowlight", "overwater", "combined",
        "dropout", "missing", "stuck", "spike", "drift", "recovery"};
    static const int watering[SIM_SCN_COUNT] = {1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1};
    for (int i = 0; i < SIM_SCN_COUNT; i++) {
        enum sim_scenario id = SIM_SCN_COUNT;
        CHECK(strcmp(sim_scenario_name((enum sim_scenario)i), names[i]) == 0);
        CHECK_EQ_INT(sim_scenario_lookup(names[i], &id), 0);
        CHECK_EQ_INT(id, i);

        struct sim_params p;
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)i, &p), 0);
        CHECK_EQ_INT(p.watering, watering[i]);
        CHECK(sim_params_check_scenario((enum sim_scenario)i, &p) == NULL);
        p.watering = !p.watering; /* contradicts the scenario */
        const char *why = sim_params_check_scenario((enum sim_scenario)i, &p);
        CHECK(why != NULL && strstr(why, names[i]) != NULL);

        struct sim s;
        CHECK_EQ_INT(sim_init(&s, names[i], 1, NULL), 0); /* NULL -> defaults */
    }
    CHECK(strcmp(sim_event_name(SIM_EV_HEAT), "heat") == 0);
    CHECK(strcmp(sim_event_name(SIM_EV_LOWLIGHT), "lowlight") == 0);
    CHECK(strcmp(sim_event_name(SIM_EV_CLEARSKY), "clearsky") == 0);
    CHECK(strcmp(sim_event_name(SIM_EV_DRYAIR), "dryair") == 0);
    CHECK(strcmp(sim_event_name(SIM_EV_WATER), "water") == 0);
    CHECK(strcmp(sim_event_name((enum sim_ev_type)99), "invalid") == 0);
}

static void test_builtin_events_loaded(void)
{
    static const size_t want[SIM_SCN_COUNT] = {0, 0, 1, 1, 5, 3, 1, 1, 1, 1, 1, 3};
    for (int i = 0; i < SIM_SCN_COUNT; i++) {
        const struct sim_event *table = NULL, *loaded = NULL;
        size_t n = sim_scenario_events((enum sim_scenario)i, &table);
        CHECK_EQ_INT(n, want[i]);
        struct sim s;
        CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)i), 1, NULL), 0);
        CHECK_EQ_INT(sim_events(&s, &loaded), n);
        if (n > 0 && table && loaded)
            CHECK(memcmp(table, loaded, n * sizeof *table) == 0);
    }
    const struct sim_event *heat = NULL;
    CHECK_EQ_INT(sim_scenario_events(SIM_SCN_HEAT, &heat), 1);
    if (heat) {
        CHECK(heat[0].type == SIM_EV_HEAT && heat[0].target == SIM_TARGET_NONE);
        CHECK(heat[0].start_s == 33.0 * HOUR && heat[0].end_s == 43.0 * HOUR);
        CHECK(heat[0].mag == 10.0);
    }
    const struct sim_event *none = heat;
    CHECK_EQ_INT(sim_scenario_events((enum sim_scenario)99, &none), 0);
    CHECK(none == NULL);
}

/* ---- validation ---- */

static void expect_rejected(struct sim *s, struct sim_event e, const char *label)
{
    struct snap before = take_snap(s);
    const char *why = sim_event_check(s, &e);
    int rc = sim_add_event(s, &e);
    if (why == NULL || rc != SIM_EPARAM)
        fprintf(stderr, "  not rejected: %s\n", label);
    CHECK(why != NULL);
    CHECK_EQ_INT(rc, SIM_EPARAM);
    CHECK(unchanged(s, &before));
}

static void test_invalid_events_rejected(void)
{
    struct sim s;
    init_scn(&s, SIM_SCN_NORMAL, 1, -1.0);
    struct sim_event ok = env_event(SIM_EV_LOWLIGHT, HOUR, 2.0 * HOUR, 0.5);
    CHECK(sim_event_check(&s, &ok) == NULL);

    struct sim_event e;
    e = ok; e.type = (enum sim_ev_type)99;            expect_rejected(&s, e, "type 99");
    e = ok; e.type = (enum sim_ev_type)-1;            expect_rejected(&s, e, "type -1");
    e = ok; e.target = GH_SENSOR_SOIL;                expect_rejected(&s, e, "env with target");
    e = ok; e.start_s = NAN;                          expect_rejected(&s, e, "start NaN");
    e = ok; e.end_s = INFINITY;                       expect_rejected(&s, e, "end inf");
    e = ok; e.start_s = -1.0;                         expect_rejected(&s, e, "start < 0");
    e = ok; e.end_s = e.start_s;                      expect_rejected(&s, e, "end == start");
    e = ok; e.end_s = e.start_s - 1.0;                expect_rejected(&s, e, "end < start");
    e = ok; e.end_s = SIM_MAX_T_S + 1.0;              expect_rejected(&s, e, "end > max");
    e = ok; e.prob = 0.5;                             expect_rejected(&s, e, "prob on env");
    e = ok; e.mag = NAN;                              expect_rejected(&s, e, "mag NaN");
    e = env_event(SIM_EV_HEAT, HOUR, 2 * HOUR, 0.0);  expect_rejected(&s, e, "heat 0");
    e = env_event(SIM_EV_HEAT, HOUR, 2 * HOUR, 25.0); expect_rejected(&s, e, "heat 25");
    e = env_event(SIM_EV_HEAT, HOUR, 2 * HOUR, -5.0); expect_rejected(&s, e, "heat -5");
    e = env_event(SIM_EV_LOWLIGHT, HOUR, 2 * HOUR, 1.5);  expect_rejected(&s, e, "lowlight 1.5");
    e = env_event(SIM_EV_LOWLIGHT, HOUR, 2 * HOUR, -0.1); expect_rejected(&s, e, "lowlight -0.1");
    e = env_event(SIM_EV_CLEARSKY, HOUR, 2 * HOUR, 1.0);  expect_rejected(&s, e, "clearsky mag");
    e = env_event(SIM_EV_DRYAIR, HOUR, 2 * HOUR, 2.0);    expect_rejected(&s, e, "dryair 2");
    e = env_event(SIM_EV_WATER, HOUR, 2 * HOUR, 0.0);     expect_rejected(&s, e, "water 0");
    e = env_event(SIM_EV_WATER, HOUR, 2 * HOUR, 150.0);   expect_rejected(&s, e, "water 150");

    CHECK(sim_event_check(NULL, &ok) != NULL);
    CHECK(sim_event_check(&s, NULL) != NULL);
    CHECK_EQ_INT(sim_add_event(NULL, &ok), -1);
    CHECK_EQ_INT(sim_add_event(&s, NULL), -1);

    /* Valid edge values are accepted. */
    struct sim_event edge[] = {
        env_event(SIM_EV_LOWLIGHT, 0.0, 1.0, 0.0),           /* starts at t = 0 */
        env_event(SIM_EV_DRYAIR, 10.0, SIM_MAX_T_S, 1.0),    /* ends at the max */
        env_event(SIM_EV_CLEARSKY, 5.0, 6.0, 0.0),
        env_event(SIM_EV_WATER, 7.0, 8.0, 100.0),
        env_event(SIM_EV_HEAT, 9.0, 10.0, 20.0),
    };
    for (size_t i = 0; i < sizeof edge / sizeof edge[0]; i++)
        CHECK_EQ_INT(sim_add_event(&s, &edge[i]), 0);
}

static void test_heat_headroom(void)
{
    /* Defaults: 22 + 4 + 1.5 = 27.5 C; heat may add up to 50 C in total. */
    struct sim s;
    init_scn(&s, SIM_SCN_NORMAL, 1, -1.0);
    struct sim_event h20 = env_event(SIM_EV_HEAT, HOUR, 2 * HOUR, 20.0);
    CHECK_EQ_INT(sim_add_event(&s, &h20), 0);                 /* 47.5 */
    /* Review m1: only heat that is active AT THE SAME TIME adds up.
     * (B1.2a rejected this non-overlapping wave; that was too strict.) */
    struct sim_event h5_later = env_event(SIM_EV_HEAT, 5 * HOUR, 6 * HOUR, 5.0);
    CHECK_EQ_INT(sim_add_event(&s, &h5_later), 0);            /* peak stays 47.5 */
    struct sim_event h5_overlap = env_event(SIM_EV_HEAT, 1.5 * HOUR, 3 * HOUR, 5.0);
    expect_rejected(&s, h5_overlap, "overlapping heat 52.5"); /* 20 + 5 at 1.5 h */
    struct sim_event h5_inside_later = env_event(SIM_EV_HEAT, 5.5 * HOUR, 7 * HOUR, 20.0);
    expect_rejected(&s, h5_inside_later, "overlap with the later wave: 5 + 20");

    /* A custom configuration too hot for the built-in heat wave. */
    struct sim_params p;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_HEAT, &p), 0);
    p.t_base_c = 40.0; /* valid alone: 40 + 5.5 = 45.5 <= 50 */
    CHECK(sim_params_check(&p) == NULL);
    struct sim t;
    memset(&t, 0x5A, sizeof t);
    struct snap before = take_snap(&t);
    CHECK_EQ_INT(sim_init(&t, "heat", 1, &p), SIM_EPARAM); /* + 10 = 55.5 */
    CHECK(unchanged(&t, &before));
}

/* Review m1: separate heat waves on different days are fine; adjacent
 * half-open windows [a, b) and [b, c) are never active together. */
static void test_heat_peak_overlap_only(void)
{
    struct sim s;
    init_scn(&s, SIM_SCN_NORMAL, 1, -1.0);
    struct sim_event day1 = env_event(SIM_EV_HEAT, 10 * HOUR, 18 * HOUR, 20.0);
    struct sim_event day2 = env_event(SIM_EV_HEAT, 34 * HOUR, 42 * HOUR, 20.0);
    struct sim_event day3 = env_event(SIM_EV_HEAT, 58 * HOUR, 66 * HOUR, 20.0);
    CHECK_EQ_INT(sim_add_event(&s, &day1), 0);
    CHECK_EQ_INT(sim_add_event(&s, &day2), 0);
    CHECK_EQ_INT(sim_add_event(&s, &day3), 0); /* sum 60, but peak 20 */

    struct sim_event adj = env_event(SIM_EV_HEAT, 18 * HOUR, 20 * HOUR, 20.0);
    CHECK_EQ_INT(sim_add_event(&s, &adj), 0);  /* starts exactly where day1 ends */
    struct sim_event adj_before = env_event(SIM_EV_HEAT, 8 * HOUR, 10 * HOUR, 20.0);
    CHECK_EQ_INT(sim_add_event(&s, &adj_before), 0); /* ends exactly where day1 starts */

    /* A wave that overlaps two others at different times: the peak is only
     * over one of them at a time (20 + 2), so it is allowed... */
    struct sim_event bridge = env_event(SIM_EV_HEAT, 17 * HOUR, 19 * HOUR, 2.0);
    CHECK_EQ_INT(sim_add_event(&s, &bridge), 0); /* 20 + 2 = 22 at most */
    /* ...but a 1 s overlap of two 20 C waves is not (47.5 + 20). */
    struct sim_event touch = env_event(SIM_EV_HEAT, 42 * HOUR - 1.0, 44 * HOUR, 20.0);
    expect_rejected(&s, touch, "1 s overlap with day2");
    /* A wave that starts BEFORE day2 and covers it: at its own start only
     * 20 C is active; the peak (40 C) is at day2's start, 34 h. */
    struct sim_event cover = env_event(SIM_EV_HEAT, 32 * HOUR, 44 * HOUR, 20.0);
    expect_rejected(&s, cover, "wave covering day2");

    /* The air temperature never exceeds 50 C anywhere. */
    double hottest = -1e9;
    for (double t = 0.0; t <= 72 * HOUR; t += 300.0) {
        double tc = truth(&s, t).temp_c;
        hottest = tc > hottest ? tc : hottest;
    }
    CHECK(hottest <= 50.0);
    CHECK(hottest > 40.0); /* the waves really happened */
}

/* Review m5c: how overlapping environment events combine. */
static void test_overlap_combination_rules(void)
{
    double t = 36 * HOUR; /* noon on day 2; every window below is at full ramp */
    struct sim base, two_low, two_dry, one_dry, clear_mix, clear_one;
    init_scn(&base, SIM_SCN_NORMAL, 12, -1.0);
    init_scn(&two_low, SIM_SCN_NORMAL, 12, -1.0);
    init_scn(&two_dry, SIM_SCN_NORMAL, 12, -1.0);
    init_scn(&one_dry, SIM_SCN_NORMAL, 12, -1.0);
    init_scn(&clear_mix, SIM_SCN_NORMAL, 12, -1.0);
    init_scn(&clear_one, SIM_SCN_NORMAL, 12, -1.0);

    /* Light factors multiply: 0.5 * 0.5 = 0.25. */
    struct sim_event low = env_event(SIM_EV_LOWLIGHT, 30 * HOUR, 40 * HOUR, 0.5);
    CHECK_EQ_INT(sim_add_event(&two_low, &low), 0);
    CHECK_EQ_INT(sim_add_event(&two_low, &low), 0);
    double lb = truth(&base, t).lux, ll = truth(&two_low, t).lux;
    CHECK(lb > 1000.0);
    CHECK(fabs(ll - 0.25 * lb) <= 1e-12 * lb);

    /* Vapor factors multiply: 0.8 * 0.8 = 0.64. */
    struct sim_event dry8 = env_event(SIM_EV_DRYAIR, 30 * HOUR, 40 * HOUR, 0.8);
    struct sim_event dry64 = env_event(SIM_EV_DRYAIR, 30 * HOUR, 40 * HOUR, 0.64);
    CHECK_EQ_INT(sim_add_event(&two_dry, &dry8), 0);
    CHECK_EQ_INT(sim_add_event(&two_dry, &dry8), 0);
    CHECK_EQ_INT(sim_add_event(&one_dry, &dry64), 0);
    double r2 = truth(&two_dry, t).rh_pct, r1 = truth(&one_dry, t).rh_pct;
    CHECK(r2 < truth(&base, t).rh_pct);
    CHECK(fabs(r2 - r1) <= 1e-12 * r1);

    /* Clear sky takes the strongest: a half-ramped clear sky adds nothing
     * on top of a fully ramped one. At t the short window [t - 900 s,
     * t + 3 h) is at ramp 0.5, the long one at ramp 1. */
    struct sim_event clear_full = env_event(SIM_EV_CLEARSKY, 30 * HOUR, 40 * HOUR, 0.0);
    struct sim_event clear_half = env_event(SIM_EV_CLEARSKY, t - 900.0, t + 3 * HOUR, 0.0);
    CHECK(sim_event_ramp(&clear_half, t) == 0.5);
    CHECK_EQ_INT(sim_add_event(&clear_mix, &clear_half), 0);
    CHECK_EQ_INT(sim_add_event(&clear_mix, &clear_full), 0);
    CHECK_EQ_INT(sim_add_event(&clear_one, &clear_full), 0);
    CHECK(same_bits(truth(&clear_mix, t).lux, truth(&clear_one, t).lux));

    /* Water adds up: two 10 % events act like one 20 % event (compare with
     * that, because wetter soil also dries a little faster, so "start + 20"
     * would be the wrong physics). And the soil saturates at exactly 100 %. */
    struct sim w0, w2, w20, wbig;
    init_scn(&w0, SIM_SCN_NORMAL, 12, 50.0);
    init_scn(&w2, SIM_SCN_NORMAL, 12, 50.0);
    init_scn(&w20, SIM_SCN_NORMAL, 12, 50.0);
    init_scn(&wbig, SIM_SCN_NORMAL, 12, 50.0);
    struct sim_event w10 = env_event(SIM_EV_WATER, 100.0, 400.0, 10.0);
    struct sim_event w20e = env_event(SIM_EV_WATER, 100.0, 400.0, 20.0);
    struct sim_event w40 = env_event(SIM_EV_WATER, 100.0, 400.0, 40.0);
    CHECK_EQ_INT(sim_add_event(&w2, &w10), 0);
    CHECK_EQ_INT(sim_add_event(&w2, &w10), 0);
    CHECK_EQ_INT(sim_add_event(&w20, &w20e), 0);
    CHECK_EQ_INT(sim_add_event(&wbig, &w40), 0);
    CHECK_EQ_INT(sim_add_event(&wbig, &w40), 0);
    double s0 = truth(&w0, 400.0).soil_pct, s2 = truth(&w2, 400.0).soil_pct;
    CHECK(fabs(s2 - truth(&w20, 400.0).soil_pct) <= 1e-12 * s2);
    CHECK(s2 > s0 + 19.9 && s2 < s0 + 20.0); /* +20 minus a little extra drying */
    CHECK(truth(&wbig, 400.0).soil_pct == 100.0); /* 50 + 80 -> clamped */
}

/* Optional review items: WATER is not ramped (the API says so too), and a
 * very short window is still valid and well behaved. */
static void test_ramp_types_and_short_windows(void)
{
    struct sim_event w = env_event(SIM_EV_WATER, 100.0, 400.0, 10.0);
    CHECK(sim_event_ramp(&w, 99.0) == 0.0);
    CHECK(sim_event_ramp(&w, 100.0) == 1.0); /* full strength from the start */
    CHECK(sim_event_ramp(&w, 250.0) == 1.0);
    CHECK(sim_event_ramp(&w, 400.0) == 0.0);

    struct sim s;
    init_scn(&s, SIM_SCN_NORMAL, 13, -1.0);
    struct sim_event blip = env_event(SIM_EV_HEAT, 10 * HOUR, 10 * HOUR + 0.001, 5.0);
    CHECK_EQ_INT(sim_add_event(&s, &blip), 0);
    for (double dt = 0.0; dt < 0.001; dt += 0.0001) {
        double r = sim_event_ramp(&blip, 10 * HOUR + dt);
        CHECK(r >= 0.0 && r <= 1.0);
    }
    /* Middle of the window: full strength. 36000.0005 is not exactly
     * representable, so allow rounding instead of demanding exactly 1. */
    CHECK(sim_event_ramp(&blip, 10 * HOUR + 0.0005) > 1.0 - 1e-6);
    struct sim ref;
    init_scn(&ref, SIM_SCN_NORMAL, 13, -1.0);
    CHECK(same_bits(truth(&s, 10 * HOUR + 1.0).temp_c, truth(&ref, 10 * HOUR + 1.0).temp_c));
}

/* Optional review item: watering behaves the same whether soil is read
 * every second (real time) or every 37 s (accelerated). */
static void test_overwater_any_stride(void)
{
    struct sim fine, coarse;
    init_scn(&fine, SIM_SCN_OVERWATER, 14, -1.0);
    init_scn(&coarse, SIM_SCN_OVERWATER, 14, -1.0);
    int same = 1, compared = 0;
    for (long t = 0; t <= 30 * 3600; t++) {
        struct gh_msg mf = measure(&fine, GH_SENSOR_SOIL, (double)t);
        if (t % 37 == 0) {
            struct gh_msg mc = measure(&coarse, GH_SENSOR_SOIL, (double)t);
            same &= same_bits(mf.soil_pct, mc.soil_pct);
            compared++;
        }
    }
    CHECK(same);
    CHECK(compared > 2900);
}

/* Review m2: when sim_init rejects a configuration because a built-in event
 * does not fit, sim_params_check_scenario must say why (it used to say NULL). */
static void test_reg_check_scenario_reports_event_misfit(void)
{
    struct sim_params p;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_HEAT, &p), 0);
    p.t_base_c = 40.0; /* valid alone, too hot once the +10 C wave is added */
    const char *why = sim_params_check_scenario(SIM_SCN_HEAT, &p);
    if (why == NULL)
        fprintf(stderr, "  check_scenario returned NULL for heat with t_base_c = 40\n");
    CHECK(why != NULL && strstr(why, "50 C") != NULL);
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "heat", 1, &p), SIM_EPARAM);
    /* The same parameters are fine for a scenario without heat events. */
    p.watering = 1;
    CHECK(sim_params_check_scenario(SIM_SCN_NORMAL, &p) == NULL);
    CHECK_EQ_INT(sim_init(&s, "normal", 1, &p), 0);
    /* Combined (+12 C): t_base 37 -> 37 + 5.5 + 12 = 54.5 > 50. */
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_COMBINED, &p), 0);
    p.t_base_c = 37.0;
    CHECK(sim_params_check_scenario(SIM_SCN_COMBINED, &p) != NULL);
    /* Every scenario's own defaults still pass. */
    for (int i = 0; i < SIM_SCN_COUNT; i++) {
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)i, &p), 0);
        CHECK(sim_params_check_scenario((enum sim_scenario)i, &p) == NULL);
    }
}

static void test_capacity(void)
{
    struct sim s;
    init_scn(&s, SIM_SCN_NORMAL, 1, -1.0);
    for (int i = 0; i < SIM_MAX_EVENTS; i++) {
        struct sim_event e = env_event(SIM_EV_LOWLIGHT, i * HOUR, (i + 1) * HOUR, 0.5);
        CHECK_EQ_INT(sim_add_event(&s, &e), 0);
    }
    const struct sim_event *v;
    CHECK_EQ_INT(sim_events(&s, &v), SIM_MAX_EVENTS);
    struct sim_event extra = env_event(SIM_EV_LOWLIGHT, 50 * HOUR, 51 * HOUR, 0.5);
    expect_rejected(&s, extra, "17th event");
}

/* ---- boundaries and ramps ---- */

static void test_boundaries_and_ramp(void)
{
    struct sim_event e = env_event(SIM_EV_HEAT, 100.0, 100.0 + 7200.0, 10.0);
    CHECK(!sim_event_active(&e, 99.999));
    CHECK(sim_event_active(&e, 100.0));          /* active exactly at start */
    CHECK(sim_event_active(&e, 7299.999));
    CHECK(!sim_event_active(&e, 7300.0));        /* inactive exactly at end */
    CHECK(sim_event_ramp(&e, 50.0) == 0.0);
    CHECK(sim_event_ramp(&e, 100.0) == 0.0);     /* ramp starts at 0        */
    CHECK(sim_event_ramp(&e, 100.0 + 900.0) == 0.5);
    CHECK(sim_event_ramp(&e, 100.0 + 1800.0) == 1.0);
    CHECK(sim_event_ramp(&e, 3700.0) == 1.0);
    CHECK(sim_event_ramp(&e, 7300.0 - 900.0) == 0.5);
    CHECK(sim_event_ramp(&e, 7300.0) == 0.0);

    /* A short event ramps over half its window, so it still reaches 1. */
    struct sim_event s = env_event(SIM_EV_LOWLIGHT, 0.0, 600.0, 0.5);
    CHECK(sim_event_active(&s, 0.0));
    CHECK(sim_event_ramp(&s, 150.0) == 0.5);
    CHECK(sim_event_ramp(&s, 300.0) == 1.0);
    CHECK(sim_event_ramp(&s, 450.0) == 0.5);

    for (double t = 0.0; t < 8000.0; t += 13.0) {
        double r = sim_event_ramp(&e, t);
        CHECK(r >= 0.0 && r <= 1.0);
    }
    CHECK(!sim_event_active(NULL, 1.0));
    CHECK(sim_event_ramp(NULL, 1.0) == 0.0);
}

/* ---- overlap and late insertion ---- */

static void test_overlapping_heat_adds(void)
{
    struct sim one, two;
    init_scn(&one, SIM_SCN_NORMAL, 3, -1.0);
    init_scn(&two, SIM_SCN_NORMAL, 3, -1.0);
    struct sim_event h10 = env_event(SIM_EV_HEAT, 10 * HOUR, 14 * HOUR, 10.0);
    struct sim_event h5 = env_event(SIM_EV_HEAT, 10 * HOUR, 14 * HOUR, 5.0);
    CHECK_EQ_INT(sim_add_event(&one, &h10), 0);
    CHECK_EQ_INT(sim_add_event(&two, &h5), 0);
    CHECK_EQ_INT(sim_add_event(&two, &h5), 0);
    int all_close = 1;
    for (double t = 9 * HOUR; t <= 15 * HOUR; t += 60.0)
        all_close &= fabs(truth(&one, t).temp_c - truth(&two, t).temp_c) < 1e-9;
    CHECK(all_close);
}

/* An event added after the soil cache has moved past its start must give
 * the same results as a simulator that had the event from the beginning. */
static void test_late_event_matches_initial(void)
{
    struct sim early, late;
    init_scn(&early, SIM_SCN_NORMAL, 4, -1.0);
    init_scn(&late, SIM_SCN_NORMAL, 4, -1.0);
    struct sim_event h = env_event(SIM_EV_HEAT, 33 * HOUR, 43 * HOUR, 10.0);
    CHECK_EQ_INT(sim_add_event(&early, &h), 0);
    (void)truth(&late, 40 * HOUR);              /* soil cache now at 40 h */
    CHECK_EQ_INT(sim_add_event(&late, &h), 0);  /* heat started at 33 h   */
    int all_same = 1;
    for (double t = 40 * HOUR; t <= 50 * HOUR; t += 60.0) {
        struct sim_env a = truth(&early, t), b = truth(&late, t);
        all_same &= same_bits(a.soil_pct, b.soil_pct) && same_bits(a.temp_c, b.temp_c);
        struct gh_msg ma = measure(&early, GH_SENSOR_SOIL, t);
        struct gh_msg mb = measure(&late, GH_SENSOR_SOIL, t);
        all_same &= same_bits(ma.soil_pct, mb.soil_pct);
    }
    CHECK(all_same);
}

/* Review m5b: sim_add_event resets the soil cache only when needed.
 * The cache covers [0, soil_step * 10 s). */
static void test_add_event_cache_branches(void)
{
    /* No reset: the event starts exactly at the cached boundary (10 h). */
    struct sim s, ref;
    init_scn(&s, SIM_SCN_NORMAL, 10, -1.0);
    (void)truth(&s, 10 * HOUR);
    CHECK(s.soil_step == 3600 && s.steps_done == 3600);
    struct sim_event at = env_event(SIM_EV_HEAT, 10 * HOUR, 14 * HOUR, 8.0);
    CHECK_EQ_INT(sim_add_event(&s, &at), 0);
    CHECK(s.soil_step == 3600);                 /* cache kept */
    (void)truth(&s, 12 * HOUR);
    CHECK(s.steps_done == 3600 + 720);          /* only the 2 new hours */
    /* ...and the kept cache is still correct. */
    init_scn(&ref, SIM_SCN_NORMAL, 10, -1.0);
    CHECK_EQ_INT(sim_add_event(&ref, &at), 0);
    CHECK(same_bits(truth(&s, 12 * HOUR).soil_pct, truth(&ref, 12 * HOUR).soil_pct));

    /* No reset: an event entirely in the future. */
    struct sim_event later = env_event(SIM_EV_WATER, 20 * HOUR, 20 * HOUR + 300.0, 10.0);
    CHECK_EQ_INT(sim_add_event(&s, &later), 0);
    CHECK(s.soil_step == 4320 && s.steps_done == 4320);

    /* Reset: the event starts 1 s before the boundary, so the last cached
     * step [12 h - 10 s, 12 h) is affected and must be recomputed. */
    struct sim_event before = env_event(SIM_EV_WATER, 12 * HOUR - 1.0, 12 * HOUR + 60.0, 5.0);
    CHECK_EQ_INT(sim_add_event(&s, &before), 0);
    CHECK(s.soil_step == 0);                    /* cache dropped */
    (void)truth(&s, 12 * HOUR);
    CHECK(s.steps_done == 4320 + 4320);         /* recomputed from t = 0 */
    CHECK_EQ_INT(sim_add_event(&ref, &later), 0);
    CHECK_EQ_INT(sim_add_event(&ref, &before), 0);
    struct sim fresh = ref;
    fresh.soil_step = 0;
    fresh.soil_pct = fresh.p.soil_start_pct;
    fresh.water_left_pct = 0.0;
    int same = 1;
    for (double t = 12 * HOUR; t <= 22 * HOUR; t += 600.0)
        same &= same_bits(truth(&s, t).soil_pct, truth(&fresh, t).soil_pct);
    CHECK(same);
}

/* Review m5a: overwater (state-heavy soil history) gives the same results
 * after a restart mid-scenario and after a backward query. */
static void test_overwater_restart_and_backward(void)
{
    struct sim running, restarted, fresh;
    init_scn(&running, SIM_SCN_OVERWATER, 11, -1.0);
    for (double t = 0.0; t <= 12 * HOUR + 150.0; t += 10.0) /* stop mid-pulse */
        (void)measure(&running, GH_SENSOR_SOIL, t);
    init_scn(&restarted, SIM_SCN_OVERWATER, 11, -1.0);
    int same = 1;
    for (double t = 12 * HOUR + 150.0; t <= 30 * HOUR; t += 30.0) {
        struct sim_env a = truth(&running, t), b = truth(&restarted, t);
        same &= same_bits(a.soil_pct, b.soil_pct) && same_bits(a.temp_c, b.temp_c);
        struct gh_msg ma = measure(&running, GH_SENSOR_SOIL, t);
        struct gh_msg mb = measure(&restarted, GH_SENSOR_SOIL, t);
        same &= same_bits(ma.soil_pct, mb.soil_pct);
    }
    CHECK(same);

    /* Backward: after reaching 30 h, ask about 8 h + 150 s (mid first pulse)
     * and 16 h; compare with a fresh simulator. */
    init_scn(&fresh, SIM_SCN_OVERWATER, 11, -1.0);
    double back[] = {8 * HOUR + 150.0, 16 * HOUR, 24 * HOUR + 300.0};
    for (size_t i = 0; i < sizeof back / sizeof back[0]; i++)
        CHECK(same_bits(truth(&running, back[i]).soil_pct, truth(&fresh, back[i]).soil_pct));
}

/* Water from a window shorter than one 10 s step, or not aligned to the
 * steps, must still be added in full. */
static void test_water_window_any_alignment(void)
{
    struct sim base, tiny, odd;
    init_scn(&base, SIM_SCN_NORMAL, 9, 50.0);
    init_scn(&tiny, SIM_SCN_NORMAL, 9, 50.0);
    init_scn(&odd, SIM_SCN_NORMAL, 9, 50.0);
    struct sim_event w_tiny = env_event(SIM_EV_WATER, 5.0, 8.0, 10.0);    /* inside one step */
    struct sim_event w_odd = env_event(SIM_EV_WATER, 15.0, 327.0, 10.0);  /* crosses steps   */
    CHECK_EQ_INT(sim_add_event(&tiny, &w_tiny), 0);
    CHECK_EQ_INT(sim_add_event(&odd, &w_odd), 0);
    double b = truth(&base, 400.0).soil_pct;
    CHECK(fabs(truth(&tiny, 400.0).soil_pct - b - 10.0) < 0.01);
    CHECK(fabs(truth(&odd, 400.0).soil_pct - b - 10.0) < 0.01);
}

/* ---- environmental scenarios (compared with normal, same seed) ---- */

static void test_heat_scenario(void)
{
    /* Start wet (90 %) so no automatic watering happens before 43 h and
     * the soil comparison is fair. */
    struct sim n, h;
    init_scn(&n, SIM_SCN_NORMAL, 5, 90.0);
    init_scn(&h, SIM_SCN_HEAT, 5, 90.0);

    /* Before the event: identical air. */
    struct sim_env a = truth(&n, 30 * HOUR), b = truth(&h, 30 * HOUR);
    CHECK(same_bits(a.temp_c, b.temp_c) && same_bits(a.rh_pct, b.rh_pct));

    /* Middle of the event (full ramp): +10 C, lower RH, higher VPD. */
    a = truth(&n, 38 * HOUR);
    b = truth(&h, 38 * HOUR);
    CHECK(fabs((b.temp_c - a.temp_c) - 10.0) < 1e-9);
    CHECK(b.rh_pct < a.rh_pct);
    CHECK(b.vpd_kpa > a.vpd_kpa + 1.0);
    CHECK(same_bits(a.lux, b.lux)); /* heat does not change light */
    struct gh_msg m = measure(&h, GH_SENSOR_CLIMATE, 38 * HOUR);
    CHECK(m.temp_c > a.temp_c + 8.0); /* the sensor sees it too */

    /* More soil lost during the heat wave. */
    double loss_n = truth(&n, 33 * HOUR).soil_pct - truth(&n, 43 * HOUR).soil_pct;
    double loss_h = truth(&h, 33 * HOUR).soil_pct - truth(&h, 43 * HOUR).soil_pct;
    CHECK(loss_h > 1.3 * loss_n);

    /* After the event: air back to normal. */
    a = truth(&n, 44 * HOUR);
    b = truth(&h, 44 * HOUR);
    CHECK(same_bits(a.temp_c, b.temp_c) && same_bits(a.rh_pct, b.rh_pct));
}

static void test_lowlight_scenario(void)
{
    struct sim n, l;
    init_scn(&n, SIM_SCN_NORMAL, 6, 90.0);
    init_scn(&l, SIM_SCN_LOWLIGHT, 6, 90.0);

    CHECK(same_bits(truth(&n, 12 * HOUR).lux, truth(&l, 12 * HOUR).lux)); /* day 1 noon */
    for (double t = 25 * HOUR; t < 71 * HOUR; t += 1800.0) {
        double ln = truth(&n, t).lux, ll = truth(&l, t).lux;
        CHECK(fabs(ll - 0.15 * ln) <= 1e-9 * (1.0 + ln)); /* 15 % of normal */
        if (ln == 0.0)
            CHECK(ll == 0.0); /* nights unchanged */
    }
    CHECK(truth(&l, 46 * HOUR).lux == 0.0); /* 22:00 */
    CHECK(truth(&l, 36 * HOUR).lux > 0.0);  /* noon: dim, not dark */

    /* Less light -> slower drying (24 h - 48 h, before any watering). */
    double loss_n = truth(&n, 24 * HOUR).soil_pct - truth(&n, 48 * HOUR).soil_pct;
    double loss_l = truth(&l, 24 * HOUR).soil_pct - truth(&l, 48 * HOUR).soil_pct;
    CHECK(loss_l < loss_n);
    CHECK(loss_l > 0.0);
}

static void test_overwater_scenario(void)
{
    struct sim o, n;
    init_scn(&o, SIM_SCN_OVERWATER, 7, -1.0);
    init_scn(&n, SIM_SCN_NORMAL, 7, -1.0);

    double before = truth(&o, 8 * HOUR).soil_pct;
    double after = truth(&o, 8 * HOUR + 300.0).soil_pct; /* 5 min pulse done */
    CHECK(after > before + 30.0);

    double hi = 0.0, lo_wet = 100.0;
    for (double t = 0.0; t <= 30 * HOUR; t += 10.0) {
        double m = truth(&o, t).soil_pct;
        hi = m > hi ? m : hi;
        if (t >= 8 * HOUR + 300.0 && t <= 24 * HOUR + 300.0)
            lo_wet = m < lo_wet ? m : lo_wet;
    }
    CHECK(hi <= 100.0);
    CHECK(hi >= 99.0);      /* repeated pulses saturate the soil */
    CHECK(lo_wet >= 75.0);  /* stays wet through day 1           */
    /* After the last pulse it dries back gradually. */
    double end = truth(&o, 24 * HOUR + 300.0).soil_pct;
    double later = truth(&o, 48 * HOUR).soil_pct;
    CHECK(later < end - 5.0);
    /* Water never changes the air. */
    CHECK(same_bits(truth(&o, 10 * HOUR).temp_c, truth(&n, 10 * HOUR).temp_c));
}

static void test_combined_scenario(void)
{
    struct sim c, h;
    init_scn(&c, SIM_SCN_COMBINED, 8, -1.0);
    init_scn(&h, SIM_SCN_HEAT, 8, -1.0);
    double t = 38 * HOUR; /* 14:00 on day 2, full ramp */
    struct sim_env ec = truth(&c, t), eh = truth(&h, t);
    CHECK(fabs((ec.temp_c - eh.temp_c) - 2.0) < 1e-9); /* +12 vs +10 */
    CHECK(ec.rh_pct < eh.rh_pct);                       /* dry air    */
    CHECK(ec.vpd_kpa > eh.vpd_kpa);
    double clear = c.p.lux_max * sin(SIM_PI * (14.0 - 6.0) / 12.0);
    CHECK(fabs(ec.lux - clear) < 1e-6 * clear);         /* full sun   */
    CHECK(ec.lux >= eh.lux);
    /* Same soil, these conditions dry it faster than heat alone. */
    CHECK(sim_soil_rate_pct_h(&c.p, ec.temp_c, ec.rh_pct, ec.lux, 50.0) >
          sim_soil_rate_pct_h(&h.p, eh.temp_c, eh.rh_pct, eh.lux, 50.0));
    /* Nobody waters in this scenario. */
    CHECK(c.p.watering == 0);
}

int main(void)
{
    printf("test_sim_events\n");
    RUN(test_names_and_scenario_rules);
    RUN(test_builtin_events_loaded);
    RUN(test_invalid_events_rejected);
    RUN(test_heat_headroom);
    RUN(test_heat_peak_overlap_only);
    RUN(test_overlap_combination_rules);
    RUN(test_ramp_types_and_short_windows);
    RUN(test_overwater_any_stride);
    RUN(test_reg_check_scenario_reports_event_misfit);
    RUN(test_capacity);
    RUN(test_boundaries_and_ramp);
    RUN(test_overlapping_heat_adds);
    RUN(test_late_event_matches_initial);
    RUN(test_water_window_any_alignment);
    RUN(test_add_event_cache_branches);
    RUN(test_overwater_restart_and_backward);
    RUN(test_heat_scenario);
    RUN(test_lowlight_scenario);
    RUN(test_overwater_scenario);
    RUN(test_combined_scenario);
    return TEST_REPORT();
}
