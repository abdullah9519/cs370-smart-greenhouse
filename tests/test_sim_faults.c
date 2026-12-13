/* test_sim_faults.c - B1.2b sensor faults.
 * Step 2: fault definitions, names, validation, overlap rules, and the
 * guarantee that fault events never change the true environment.
 * (How faults change readings is tested from step 3 on.) */
#include <math.h>
#include <string.h>

#include "runner.h"
#include "sim.h"

#define HOUR 3600.0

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

static struct sim_env truth(struct sim *s, double t_s)
{
    struct sim_env e;
    int rc = sim_truth_at(s, t_s, &e);
    CHECK_EQ_INT(rc, 0);
    if (rc != 0)
        e = (struct sim_env){t_s, NAN, NAN, NAN, NAN, NAN};
    return e;
}

static void init_normal(struct sim *s, uint64_t seed)
{
    CHECK_EQ_INT(sim_init(s, "normal", seed, NULL), 0);
}

static struct sim_event fault(enum sim_ev_type type, enum gh_sensor target, double start_s,
                              double end_s, double mag, double prob)
{
    struct sim_event e = {type, target, start_s, end_s, mag, prob};
    return e;
}

/* A valid example of each fault type on sensor `target`, in [start, end). */
static struct sim_event valid_fault(enum sim_ev_type type, enum gh_sensor target, double start_s,
                                    double end_s)
{
    switch (type) {
    case SIM_EV_MISSING: return fault(type, target, start_s, end_s, 0.0, 0.3);
    case SIM_EV_SPIKE: return fault(type, target, start_s, end_s, 25.0, 0.05);
    case SIM_EV_DRIFT: return fault(type, target, start_s, end_s, 1.5, 0.0);
    default: return fault(type, target, start_s, end_s, 0.0, 0.0); /* unplug, stuck */
    }
}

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

static const enum sim_ev_type k_faults[] = {SIM_EV_UNPLUG, SIM_EV_MISSING, SIM_EV_STUCK,
                                            SIM_EV_SPIKE, SIM_EV_DRIFT};
#define N_FAULTS (sizeof k_faults / sizeof k_faults[0])

/* ---- names and classification ---- */

static void test_names_lookup_and_is_fault(void)
{
    static const char *const names[SIM_EV_COUNT] = {
        "heat", "lowlight", "clearsky", "dryair", "water",
        "unplug", "missing", "stuck", "spike", "drift"};
    for (int i = 0; i < SIM_EV_COUNT; i++) {
        CHECK(names[i] != NULL && strcmp(sim_event_name((enum sim_ev_type)i), names[i]) == 0);
        enum sim_ev_type t = SIM_EV_COUNT;
        CHECK_EQ_INT(sim_event_lookup(names[i], &t), 0);
        CHECK_EQ_INT(t, i);
        CHECK_EQ_INT(sim_event_is_fault((enum sim_ev_type)i), i >= SIM_EV_UNPLUG);
    }
    enum sim_ev_type keep = SIM_EV_HEAT;
    CHECK_EQ_INT(sim_event_lookup("Stuck", &keep), -1); /* exact names only */
    CHECK_EQ_INT(sim_event_lookup("", &keep), -1);
    CHECK_EQ_INT(sim_event_lookup(NULL, &keep), -1);
    CHECK_EQ_INT(sim_event_lookup("stuck", NULL), -1);
    CHECK(keep == SIM_EV_HEAT); /* untouched on failure */
    CHECK_EQ_INT(sim_event_is_fault((enum sim_ev_type)99), 0);
    CHECK_EQ_INT(sim_event_is_fault((enum sim_ev_type)-1), 0);
}

/* ---- valid faults ---- */

static void test_every_fault_on_every_sensor_accepted(void)
{
    struct sim s;
    init_normal(&s, 1);
    /* 5 types x 3 sensors = 15 events; each sensor's faults follow each
     * other in time (no overlap on one sensor). */
    for (int id = 0; id < GH_SENSOR_COUNT; id++) {
        for (size_t k = 0; k < N_FAULTS; k++) {
            double start = (double)k * 2.0 * HOUR;
            struct sim_event e = valid_fault(k_faults[k], (enum gh_sensor)id, start, start + HOUR);
            const char *why = sim_event_check(&s, &e);
            if (why)
                fprintf(stderr, "  rejected %s on %d: %s\n", sim_event_name(k_faults[k]), id, why);
            CHECK(why == NULL);
            CHECK_EQ_INT(sim_add_event(&s, &e), 0);
        }
    }
    const struct sim_event *v;
    CHECK_EQ_INT(sim_events(&s, &v), 15);
}

static void test_fault_edge_values_accepted(void)
{
    struct sim s;
    init_normal(&s, 2);
    struct sim_event ok[] = {
        fault(SIM_EV_UNPLUG, GH_SENSOR_SOIL, 0.0, 600.0, 0.0, 0.0),       /* at t = 0 */
        fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 600.0, 600.001, 0.0, 0.0),    /* 1 ms     */
        fault(SIM_EV_MISSING, GH_SENSOR_CLIMATE, 0.0, HOUR, 0.0, 1.0),    /* prob 1   */
        fault(SIM_EV_SPIKE, GH_SENSOR_LIGHT, 0.0, HOUR, -30000.0, 1.0),   /* negative */
        fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, HOUR, 2 * HOUR, 1e6, 1e-9),   /* limits   */
        fault(SIM_EV_DRIFT, GH_SENSOR_CLIMATE, HOUR, SIM_MAX_T_S, -1e4, 0.0),
        fault(SIM_EV_DRIFT, GH_SENSOR_LIGHT, HOUR, 2 * HOUR, 1e-6, 0.0),
    };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        const char *why = sim_event_check(&s, &ok[i]);
        if (why)
            fprintf(stderr, "  edge case %zu rejected: %s\n", i, why);
        CHECK_EQ_INT(sim_add_event(&s, &ok[i]), 0);
    }
}

/* ---- invalid faults ---- */

static void test_invalid_faults_rejected(void)
{
    struct sim s;
    init_normal(&s, 3);
    const double a = HOUR, b = 2 * HOUR;

    /* targets */
    expect_rejected(&s, fault(SIM_EV_UNPLUG, SIM_TARGET_NONE, a, b, 0, 0), "fault without target");
    expect_rejected(&s, fault(SIM_EV_UNPLUG, (enum gh_sensor)99, a, b, 0, 0), "target 99");
    expect_rejected(&s, fault(SIM_EV_UNPLUG, (enum gh_sensor)-1, a, b, 0, 0), "target -1");
    expect_rejected(&s, fault(SIM_EV_HEAT, GH_SENSOR_CLIMATE, a, b, 5, 0), "env with target");
    expect_rejected(&s, fault((enum sim_ev_type)99, GH_SENSOR_SOIL, a, b, 0, 0), "type 99");

    /* times */
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, NAN, b, 0, 0), "start NaN");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, a, INFINITY, 0, 0), "end inf");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, -1.0, b, 0, 0), "negative start");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, b, b, 0, 0), "zero duration");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, b, a, 0, 0), "negative duration");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, a, SIM_MAX_T_S + 1, 0, 0), "end > max");

    /* unplug / stuck: no mag, no prob */
    expect_rejected(&s, fault(SIM_EV_UNPLUG, GH_SENSOR_SOIL, a, b, 1.0, 0), "unplug mag");
    expect_rejected(&s, fault(SIM_EV_UNPLUG, GH_SENSOR_SOIL, a, b, 0, 0.5), "unplug prob");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, a, b, NAN, 0), "stuck mag NaN");
    expect_rejected(&s, fault(SIM_EV_STUCK, GH_SENSOR_SOIL, a, b, 0, 1.0), "stuck prob");

    /* missing: prob in (0, 1], no mag */
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 0, 0.0), "missing prob 0");
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 0, -0.1), "missing prob < 0");
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 0, 1.5), "missing prob > 1");
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 0, NAN), "missing prob NaN");
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 0, INFINITY), "missing prob inf");
    expect_rejected(&s, fault(SIM_EV_MISSING, GH_SENSOR_SOIL, a, b, 1.0, 0.5), "missing mag");

    /* spike: 0 < |mag| <= 1e6, prob in (0, 1] */
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, 0.0, 0.5), "spike mag 0");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, NAN, 0.5), "spike mag NaN");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, INFINITY, 0.5), "spike mag inf");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, 2e6, 0.5), "spike mag 2e6");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, -2e6, 0.5), "spike mag -2e6");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, 10, 0.0), "spike prob 0");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, 10, NAN), "spike prob NaN");
    expect_rejected(&s, fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, a, b, 10, 1.01), "spike prob > 1");

    /* drift: 0 < |mag| <= 1e4 per hour, no prob */
    expect_rejected(&s, fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, a, b, 0.0, 0), "drift mag 0");
    expect_rejected(&s, fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, a, b, NAN, 0), "drift mag NaN");
    expect_rejected(&s, fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, a, b, -INFINITY, 0), "drift mag -inf");
    expect_rejected(&s, fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, a, b, 2e4, 0), "drift mag 2e4");
    expect_rejected(&s, fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, a, b, 1.0, 0.5), "drift prob");

    const struct sim_event *v;
    CHECK_EQ_INT(sim_events(&s, &v), 0); /* nothing slipped in */
}

/* ---- overlap rules ---- */

static void test_fault_overlap_rules(void)
{
    struct sim s;
    init_normal(&s, 4);
    struct sim_event stuck_soil = valid_fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 10 * HOUR, 20 * HOUR);
    CHECK_EQ_INT(sim_add_event(&s, &stuck_soil), 0);

    /* Same sensor, overlapping: rejected, whatever the type. */
    for (size_t k = 0; k < N_FAULTS; k++) {
        expect_rejected(&s, valid_fault(k_faults[k], GH_SENSOR_SOIL, 15 * HOUR, 25 * HOUR),
                        "overlap: starts inside");
        expect_rejected(&s, valid_fault(k_faults[k], GH_SENSOR_SOIL, 5 * HOUR, 11 * HOUR),
                        "overlap: ends inside");
        expect_rejected(&s, valid_fault(k_faults[k], GH_SENSOR_SOIL, 5 * HOUR, 30 * HOUR),
                        "overlap: covers");
        expect_rejected(&s, valid_fault(k_faults[k], GH_SENSOR_SOIL, 12 * HOUR, 13 * HOUR),
                        "overlap: inside");
        expect_rejected(&s, valid_fault(k_faults[k], GH_SENSOR_SOIL, 20 * HOUR - 0.001, 21 * HOUR),
                        "overlap: 1 ms");
    }
    /* Same sensor, touching windows [a, b) + [b, c): allowed. */
    struct sim_event after = valid_fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, 20 * HOUR, 22 * HOUR);
    struct sim_event before = valid_fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, 8 * HOUR, 10 * HOUR);
    CHECK_EQ_INT(sim_add_event(&s, &after), 0);
    CHECK_EQ_INT(sim_add_event(&s, &before), 0);

    /* Other sensors, same window: allowed. */
    struct sim_event c = valid_fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 10 * HOUR, 20 * HOUR);
    struct sim_event l = valid_fault(SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 10 * HOUR, 20 * HOUR);
    CHECK_EQ_INT(sim_add_event(&s, &c), 0);
    CHECK_EQ_INT(sim_add_event(&s, &l), 0);

    /* Faults during environment events: allowed (heat + stuck climate is a
     * key case for the analysis: the air heats, the sensor does not show it). */
    struct sim_event heat = {SIM_EV_HEAT, SIM_TARGET_NONE, 10 * HOUR, 20 * HOUR, 10.0, 0.0};
    CHECK_EQ_INT(sim_add_event(&s, &heat), 0);

    /* Faults inside a built-in environmental scenario. */
    struct sim h;
    CHECK_EQ_INT(sim_init(&h, "heat", 4, NULL), 0);
    struct sim_event during = valid_fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 34 * HOUR, 40 * HOUR);
    CHECK_EQ_INT(sim_add_event(&h, &during), 0);
}

static void test_capacity_with_faults(void)
{
    struct sim s;
    init_normal(&s, 5);
    for (int i = 0; i < SIM_MAX_EVENTS; i++) {
        struct sim_event e = valid_fault(SIM_EV_UNPLUG, (enum gh_sensor)(i % GH_SENSOR_COUNT),
                                         i * HOUR, i * HOUR + 600.0);
        CHECK_EQ_INT(sim_add_event(&s, &e), 0);
    }
    expect_rejected(&s, valid_fault(SIM_EV_UNPLUG, GH_SENSOR_SOIL, 50 * HOUR, 51 * HOUR),
                    "17th event");
}

/* ---- faults never change the true environment ---- */

static void test_faults_do_not_change_truth(void)
{
    struct sim clean, faulty;
    CHECK_EQ_INT(sim_init(&clean, "overwater", 6, NULL), 0);
    CHECK_EQ_INT(sim_init(&faulty, "overwater", 6, NULL), 0);
    /* overwater already has 5 events; 11 faults fill the table (16). Every
     * fault type and every sensor appears; faults on one sensor are 9 h apart
     * and last 2 h, so they never overlap. */
    for (int i = 0; i < SIM_MAX_EVENTS - 5; i++) {
        double start = (double)(i * 3 + 1) * HOUR;
        struct sim_event e = valid_fault(k_faults[i % N_FAULTS], (enum gh_sensor)(i % GH_SENSOR_COUNT),
                                         start, start + 2 * HOUR);
        CHECK_EQ_INT(sim_add_event(&faulty, &e), 0);
    }
    const struct sim_event *v;
    CHECK_EQ_INT(sim_events(&faulty, &v), SIM_MAX_EVENTS);
    int same = 1;
    for (double t = 0.0; t <= 30 * HOUR; t += 60.0) {
        struct sim_env a = truth(&clean, t), b = truth(&faulty, t);
        same &= same_bits(a.temp_c, b.temp_c) && same_bits(a.rh_pct, b.rh_pct) &&
                same_bits(a.lux, b.lux) && same_bits(a.soil_pct, b.soil_pct) &&
                same_bits(a.vpd_kpa, b.vpd_kpa);
    }
    CHECK(same);
    CHECK(clean.steps_done == faulty.steps_done); /* same soil work */
}

/* A fault that starts in the past must NOT reset the soil cache (an
 * environment event would, see test_add_event_cache_branches). */
static void test_past_fault_keeps_soil_cache(void)
{
    struct sim s;
    init_normal(&s, 7);
    (void)truth(&s, 10 * HOUR);
    CHECK(s.soil_step == 3600 && s.steps_done == 3600);
    struct sim_event past = valid_fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 2 * HOUR, 12 * HOUR);
    CHECK_EQ_INT(sim_add_event(&s, &past), 0);
    CHECK(s.soil_step == 3600);           /* cache kept */
    (void)truth(&s, 11 * HOUR);
    CHECK(s.steps_done == 3600 + 360);    /* only the new hour computed */
}

/* ---- determinism of the event list ---- */

static void test_same_events_same_order_identical(void)
{
    struct sim a, b;
    init_normal(&a, 8);
    init_normal(&b, 8);
    struct sim_event list[] = {
        valid_fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, HOUR, 3 * HOUR),
        {SIM_EV_HEAT, SIM_TARGET_NONE, 2 * HOUR, 6 * HOUR, 8.0, 0.0},
        valid_fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 2 * HOUR, 5 * HOUR),
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        CHECK_EQ_INT(sim_add_event(&a, &list[i]), 0);
        CHECK_EQ_INT(sim_add_event(&b, &list[i]), 0);
    }
    const struct sim_event *va, *vb;
    size_t na = sim_events(&a, &va), nb = sim_events(&b, &vb);
    CHECK_EQ_INT(na, 3);
    CHECK_EQ_INT(nb, 3);
    /* Insertion order is kept exactly (it matters for reproducibility). */
    for (size_t i = 0; i < na && i < 3; i++)
        CHECK(memcmp(&va[i], &list[i], sizeof list[i]) == 0);
    int same = 1;
    for (double t = 0.0; t <= 8 * HOUR; t += 60.0) {
        struct sim_env ea = truth(&a, t), eb = truth(&b, t);
        same &= same_bits(ea.temp_c, eb.temp_c) && same_bits(ea.soil_pct, eb.soil_pct);
    }
    CHECK(same);
}

/* Built-in environmental scenarios contain no faults, and still load. */
static void test_environment_scenarios_have_no_faults(void)
{
    for (int sc = 0; sc < SIM_SCN_COUNT; sc++) {
        const struct sim_event *ev = NULL;
        size_t n = sim_scenario_events((enum sim_scenario)sc, &ev);
        for (size_t i = 0; i < n; i++)
            CHECK(!sim_event_is_fault(ev[i].type));
        struct sim s;
        CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)sc), 1, NULL), 0);
    }
}

int main(void)
{
    printf("test_sim_faults\n");
    RUN(test_names_lookup_and_is_fault);
    RUN(test_every_fault_on_every_sensor_accepted);
    RUN(test_fault_edge_values_accepted);
    RUN(test_invalid_faults_rejected);
    RUN(test_fault_overlap_rules);
    RUN(test_capacity_with_faults);
    RUN(test_faults_do_not_change_truth);
    RUN(test_past_fault_keeps_soil_cache);
    RUN(test_same_events_same_order_identical);
    RUN(test_environment_scenarios_have_no_faults);
    return TEST_REPORT();
}
