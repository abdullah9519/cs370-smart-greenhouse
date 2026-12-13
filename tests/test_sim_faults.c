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

/* Built-in environmental scenarios (normal .. combined) contain no faults,
 * and still load. (The fault scenarios are checked further below.) */
static void test_environment_scenarios_have_no_faults(void)
{
    for (int sc = SIM_SCN_NORMAL; sc <= SIM_SCN_COMBINED; sc++) {
        const struct sim_event *ev = NULL;
        size_t n = sim_scenario_events((enum sim_scenario)sc, &ev);
        for (size_t i = 0; i < n; i++)
            CHECK(!sim_event_is_fault(ev[i].type));
        struct sim s;
        CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)sc), 1, NULL), 0);
    }
}

/* ==== step 3: how faults change readings ==== */

/* Measure, CHECK that rc is 0 or 1, and never hand back uninitialized data. */
static int meas(struct sim *s, enum gh_sensor id, double t, struct gh_msg *m)
{
    int rc = sim_measure(s, id, t, m);
    CHECK(rc == 0 || rc == 1);
    if (rc < 0)
        gh_msg_init(m, id, GH_BACKEND_SIM);
    return rc;
}

/* All fields bit-for-bit (NaN payloads included). */
static int same_msg(const struct gh_msg *a, const struct gh_msg *b)
{
    return a->version == b->version && a->sensor_id == b->sensor_id &&
           a->status == b->status && a->backend == b->backend && a->seq == b->seq &&
           a->t_sample_ns == b->t_sample_ns && same_bits(a->soil_pct, b->soil_pct) &&
           same_bits(a->temp_c, b->temp_c) && same_bits(a->rh_pct, b->rh_pct) &&
           same_bits(a->lux, b->lux);
}

/* The channel spike/drift act on: soil %, climate temperature, light lux. */
static double main_ch(const struct gh_msg *m)
{
    switch (m->sensor_id) {
    case GH_SENSOR_SOIL: return m->soil_pct;
    case GH_SENSOR_CLIMATE: return m->temp_c;
    default: return m->lux;
    }
}

static int owned_all_nan(const struct gh_msg *m)
{
    switch (m->sensor_id) {
    case GH_SENSOR_SOIL: return isnan(m->soil_pct);
    case GH_SENSOR_CLIMATE: return isnan(m->temp_c) && isnan(m->rh_pct);
    default: return isnan(m->lux);
    }
}

/* Shared-contract check: valid, labeled SIMULATED, and survives the wire. */
static int contract_ok(const struct gh_msg *m)
{
    uint8_t buf[GH_MSG_WIRE_SIZE];
    struct gh_msg back;
    return gh_msg_validate(m) == 0 && m->backend == GH_BACKEND_SIM &&
           gh_msg_encode(m, buf) == 0 && gh_msg_decode(buf, sizeof buf, &back) == 0 &&
           same_msg(m, &back);
}

/* Each fault on each sensor: clean just before start, faulty at start and
 * in the middle, clean again at end and after; other sensors and the truth
 * untouched throughout. prob = 1 so the effect is certain. */
static void test_each_fault_before_during_after(void)
{
    const double a = 10 * HOUR, b = 12 * HOUR;
    const double times[] = {a - 0.001, a, a + 1800.0, 11 * HOUR, b - 0.001, b, 13 * HOUR};
    for (size_t k = 0; k < N_FAULTS; k++) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            enum sim_ev_type type = k_faults[k];
            double mag = type == SIM_EV_SPIKE ? 7.5 : type == SIM_EV_DRIFT ? 2.0 : 0.0;
            double prob = (type == SIM_EV_SPIKE || type == SIM_EV_MISSING) ? 1.0 : 0.0;
            struct sim clean, faulty;
            init_normal(&clean, 20);
            init_normal(&faulty, 20);
            struct sim_event e = fault(type, (enum gh_sensor)id, a, b, mag, prob);
            CHECK_EQ_INT(sim_add_event(&faulty, &e), 0);
            struct gh_msg at_start;
            (void)meas(&clean, (enum gh_sensor)id, a, &at_start);

            int ok = 1;
            for (size_t ti = 0; ti < sizeof times / sizeof times[0]; ti++) {
                double t = times[ti];
                int in = t >= a && t < b;
                struct gh_msg mc, mf;
                int rc_c = meas(&clean, (enum gh_sensor)id, t, &mc);
                int rc_f = meas(&faulty, (enum gh_sensor)id, t, &mf);
                ok &= rc_c == 1 && contract_ok(&mf);
                ok &= mf.t_sample_ns == mc.t_sample_ns;
                if (!in) {
                    ok &= rc_f == 1 && same_msg(&mf, &mc); /* before / recovered */
                } else {
                    switch (type) {
                    case SIM_EV_UNPLUG:
                        ok &= rc_f == 1 && mf.status == GH_STATUS_FAULT && owned_all_nan(&mf);
                        break;
                    case SIM_EV_MISSING:
                        ok &= rc_f == 0 && mf.status == GH_STATUS_FAULT && owned_all_nan(&mf);
                        break;
                    case SIM_EV_STUCK: /* frozen at the clean reading of time a */
                        ok &= rc_f == 1 && mf.status == GH_STATUS_OK &&
                              same_bits(mf.soil_pct, at_start.soil_pct) &&
                              same_bits(mf.temp_c, at_start.temp_c) &&
                              same_bits(mf.rh_pct, at_start.rh_pct) &&
                              same_bits(mf.lux, at_start.lux);
                        break;
                    case SIM_EV_SPIKE:
                        ok &= rc_f == 1 && mf.status == GH_STATUS_OK &&
                              same_bits(main_ch(&mf), main_ch(&mc) + mag);
                        if (id == GH_SENSOR_CLIMATE) /* RH untouched */
                            ok &= same_bits(mf.rh_pct, mc.rh_pct);
                        break;
                    case SIM_EV_DRIFT: {
                        double want = mag * (t - a) / 3600.0;
                        double got = main_ch(&mf) - main_ch(&mc);
                        ok &= rc_f == 1 && mf.status == GH_STATUS_OK &&
                              fabs(got - want) <= 1e-9 * (1.0 + fabs(main_ch(&mc)));
                        if (id == GH_SENSOR_CLIMATE)
                            ok &= same_bits(mf.rh_pct, mc.rh_pct);
                        break;
                    }
                    default: ok = 0;
                    }
                }
                /* The other sensors and the truth never change. */
                for (int o = 0; o < GH_SENSOR_COUNT; o++) {
                    if (o == id)
                        continue;
                    struct gh_msg oc, of;
                    (void)meas(&clean, (enum gh_sensor)o, t, &oc);
                    (void)meas(&faulty, (enum gh_sensor)o, t, &of);
                    ok &= same_msg(&oc, &of);
                }
                struct sim_env ec = truth(&clean, t), ef = truth(&faulty, t);
                ok &= same_bits(ec.temp_c, ef.temp_c) && same_bits(ec.rh_pct, ef.rh_pct) &&
                      same_bits(ec.lux, ef.lux) && same_bits(ec.soil_pct, ef.soil_pct);
            }
            if (!ok)
                fprintf(stderr, "  fault %s on sensor %d misbehaves\n", sim_event_name(type), id);
            CHECK(ok);
        }
    }
}

static void test_fault_at_time_zero(void)
{
    struct sim s;
    init_normal(&s, 21);
    struct sim_event e = fault(SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 0.0, 60.0, 0, 0);
    CHECK_EQ_INT(sim_add_event(&s, &e), 0);
    /* Faults switch on and off: full strength from the first instant. */
    for (size_t k = 0; k < N_FAULTS; k++) {
        struct sim_event f = valid_fault(k_faults[k], GH_SENSOR_SOIL, 0.0, 60.0);
        CHECK(sim_event_ramp(&f, 0.0) == 1.0 && sim_event_ramp(&f, 59.9) == 1.0);
        CHECK(sim_event_ramp(&f, 60.0) == 0.0);
    }
    struct gh_msg m;
    CHECK_EQ_INT(meas(&s, GH_SENSOR_LIGHT, 0.0, &m), 1);
    CHECK(m.status == GH_STATUS_FAULT && isnan(m.lux));
    CHECK_EQ_INT(meas(&s, GH_SENSOR_LIGHT, 60.0, &m), 1);
    CHECK(m.status == GH_STATUS_OK && isfinite(m.lux));
}

static void test_drift_grows_linearly(void)
{
    struct sim clean, d;
    init_normal(&clean, 22);
    init_normal(&d, 22);
    struct sim_event e = fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, 30 * HOUR, 54 * HOUR, 1.0, 0);
    CHECK_EQ_INT(sim_add_event(&d, &e), 0);
    for (int h = 0; h <= 23; h++) {
        double t = 30 * HOUR + h * HOUR;
        struct gh_msg mc, md;
        (void)meas(&clean, GH_SENSOR_SOIL, t, &mc);
        (void)meas(&d, GH_SENSOR_SOIL, t, &md);
        CHECK(fabs((md.soil_pct - mc.soil_pct) - (double)h) < 1e-9);
    }
    /* Negative drift and the climate (temperature) channel. */
    struct sim c2, d2;
    init_normal(&c2, 22);
    init_normal(&d2, 22);
    struct sim_event e2 = fault(SIM_EV_DRIFT, GH_SENSOR_CLIMATE, HOUR, 5 * HOUR, -0.5, 0);
    CHECK_EQ_INT(sim_add_event(&d2, &e2), 0);
    struct gh_msg mc, md;
    (void)meas(&c2, GH_SENSOR_CLIMATE, 4 * HOUR, &mc);
    (void)meas(&d2, GH_SENSOR_CLIMATE, 4 * HOUR, &md);
    CHECK(fabs((md.temp_c - mc.temp_c) + 1.5) < 1e-9);
}

/* Spikes and drift are NOT clamped: they may leave the physical range and
 * still pass the shared validator (the analysis judges plausibility). */
static void test_faults_not_hidden_by_clamping(void)
{
    struct sim s;
    init_normal(&s, 23);
    struct sim_event big = fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, HOUR, 2 * HOUR, 150.0, 1.0);
    struct sim_event neg = fault(SIM_EV_SPIKE, GH_SENSOR_LIGHT, HOUR, 2 * HOUR, -30000.0, 1.0);
    struct sim_event cold = fault(SIM_EV_SPIKE, GH_SENSOR_CLIMATE, HOUR, 2 * HOUR, -100.0, 1.0);
    struct sim_event wet = fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, 3 * HOUR, 300 * HOUR, 1.0, 0);
    CHECK_EQ_INT(sim_add_event(&s, &big), 0);
    CHECK_EQ_INT(sim_add_event(&s, &neg), 0);
    CHECK_EQ_INT(sim_add_event(&s, &cold), 0);
    CHECK_EQ_INT(sim_add_event(&s, &wet), 0);
    struct gh_msg m;
    (void)meas(&s, GH_SENSOR_SOIL, 1.5 * HOUR, &m);
    CHECK(m.soil_pct > 100.0 && contract_ok(&m));
    (void)meas(&s, GH_SENSOR_LIGHT, 1.5 * HOUR, &m);
    CHECK(m.lux < 0.0 && contract_ok(&m));
    (void)meas(&s, GH_SENSOR_CLIMATE, 1.5 * HOUR, &m);
    CHECK(m.temp_c < -70.0 && contract_ok(&m));
    (void)meas(&s, GH_SENSOR_SOIL, 250 * HOUR, &m); /* +247 % of drift */
    CHECK(m.soil_pct > 200.0 && contract_ok(&m));
}

/* Missing and spike with prob < 1: the hit rate is right, the hits are the
 * same on every run and at any stride, and a different seed moves them. */
static void test_random_faults_reproducible(void)
{
    struct sim a, b, other;
    init_normal(&a, 24);
    init_normal(&b, 24);
    init_normal(&other, 25);
    struct sim_event miss = fault(SIM_EV_MISSING, GH_SENSOR_CLIMATE, 14 * HOUR, 16 * HOUR, 0, 0.3);
    struct sim_event spk = fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, 12 * HOUR, 14 * HOUR, 40.0, 0.05);
    struct sim *all[] = {&a, &b, &other};
    for (int i = 0; i < 3; i++) {
        CHECK_EQ_INT(sim_add_event(all[i], &miss), 0);
        CHECK_EQ_INT(sim_add_event(all[i], &spk), 0);
    }
    struct sim clean;
    init_normal(&clean, 24);

    int n = 0, missing = 0, differs = 0, same_run = 1;
    for (double t = 14 * HOUR; t < 16 * HOUR; t += 1.0) {
        struct gh_msg ma, mb, mo;
        int ra = meas(&a, GH_SENSOR_CLIMATE, t, &ma);
        int rb = meas(&b, GH_SENSOR_CLIMATE, t, &mb);
        int ro = meas(&other, GH_SENSOR_CLIMATE, t, &mo);
        n++;
        missing += ra == 0;
        same_run &= ra == rb && same_msg(&ma, &mb);
        differs += ra != ro;
    }
    CHECK(same_run);
    CHECK(missing * 100 >= n * 25 && missing * 100 <= n * 35); /* 30 % +/- 5 */
    CHECK(differs > 100);                                      /* seed matters */

    /* Spikes only inside their window, about 5 % of samples. */
    int spikes = 0, samples = 0, outside = 0;
    for (double t = 11 * HOUR; t < 15 * HOUR; t += 10.0) {
        struct gh_msg ms, mc;
        (void)meas(&a, GH_SENSOR_SOIL, t, &ms);
        (void)meas(&clean, GH_SENSOR_SOIL, t, &mc);
        int hit = !same_bits(ms.soil_pct, mc.soil_pct);
        if (t >= 12 * HOUR && t < 14 * HOUR) {
            samples++;
            spikes += hit;
            if (hit)
                CHECK(same_bits(ms.soil_pct, mc.soil_pct + 40.0));
        } else {
            outside += hit;
        }
    }
    CHECK_EQ_INT(outside, 0);
    CHECK(spikes > 0 && spikes * 100 <= samples * 10); /* 0 < rate <= 10 % */

    /* Any stride: 1 s vs 37 s agree at common times. */
    struct sim fine, coarse;
    init_normal(&fine, 24);
    init_normal(&coarse, 24);
    CHECK_EQ_INT(sim_add_event(&fine, &miss), 0);
    CHECK_EQ_INT(sim_add_event(&coarse, &miss), 0);
    CHECK_EQ_INT(sim_add_event(&fine, &spk), 0);
    CHECK_EQ_INT(sim_add_event(&coarse, &spk), 0);
    int agree = 1;
    for (long t = 11 * 3600; t <= 17 * 3600; t++) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg mf, mc;
            int rf = meas(&fine, (enum gh_sensor)id, (double)t, &mf);
            if (t % 37 == 0) {
                int rc = meas(&coarse, (enum gh_sensor)id, (double)t, &mc);
                agree &= rf == rc && same_msg(&mf, &mc);
            }
        }
    }
    CHECK(agree);
}

/* Stuck: frozen while the truth keeps moving (here: during a heat wave). */
static void test_stuck_during_heat(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "heat", 26, NULL), 0);
    struct sim_event e = fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 32 * HOUR, 40 * HOUR, 0, 0);
    CHECK_EQ_INT(sim_add_event(&s, &e), 0);
    struct gh_msg m0, m1;
    (void)meas(&s, GH_SENSOR_CLIMATE, 32 * HOUR, &m0);
    (void)meas(&s, GH_SENSOR_CLIMATE, 38 * HOUR, &m1);
    CHECK(same_bits(m0.temp_c, m1.temp_c) && same_bits(m0.rh_pct, m1.rh_pct));
    CHECK(truth(&s, 38 * HOUR).temp_c > truth(&s, 32 * HOUR).temp_c + 8.0); /* air heated */
    struct gh_msg after;
    (void)meas(&s, GH_SENSOR_CLIMATE, 40 * HOUR, &after);
    CHECK(after.temp_c > m0.temp_c + 5.0); /* the hot air shows again */
}

/* Restart in the middle of a stuck fault, and after recovery: a fresh
 * simulator gives exactly the same readings as the long-running one. */
static void test_restart_mid_fault_and_after(void)
{
    struct sim_event faults[] = {
        fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 20 * HOUR, 26 * HOUR, 0, 0),
        fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 21 * HOUR, 25 * HOUR, 0, 0),
        fault(SIM_EV_DRIFT, GH_SENSOR_LIGHT, 19 * HOUR, 27 * HOUR, 300.0, 0),
    };
    struct sim running;
    CHECK_EQ_INT(sim_init(&running, "overwater", 27, NULL), 0);
    for (size_t i = 0; i < 3; i++)
        CHECK_EQ_INT(sim_add_event(&running, &faults[i]), 0);
    for (double t = 0.0; t <= 23 * HOUR; t += 10.0) /* runs through the fault start */
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg m;
            (void)meas(&running, (enum gh_sensor)id, t, &m);
        }
    double restart_at[] = {23 * HOUR, 30 * HOUR}; /* mid-fault, after recovery */
    for (size_t r = 0; r < 2; r++) {
        struct sim fresh;
        CHECK_EQ_INT(sim_init(&fresh, "overwater", 27, NULL), 0);
        for (size_t i = 0; i < 3; i++)
            CHECK_EQ_INT(sim_add_event(&fresh, &faults[i]), 0);
        int same = 1;
        for (double t = restart_at[r]; t <= restart_at[r] + 4 * HOUR; t += 30.0)
            for (int id = 0; id < GH_SENSOR_COUNT; id++) {
                struct gh_msg ma, mb;
                int ra = meas(&running, (enum gh_sensor)id, t, &ma);
                int rb = meas(&fresh, (enum gh_sensor)id, t, &mb);
                same &= ra == rb && same_msg(&ma, &mb);
            }
        if (!same)
            fprintf(stderr, "  restart at %.0f h differs\n", restart_at[r] / HOUR);
        CHECK(same);
    }
}

/* Stuck soil added AFTER the soil cache passed its start: the frozen value
 * is computed on a scratch copy, so the real cache is not thrown away, and
 * the value equals a simulator that had the fault from the start. */
static void test_stuck_soil_added_late(void)
{
    struct sim late, early;
    init_normal(&late, 28);
    init_normal(&early, 28);
    struct sim_event e = fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 20 * HOUR, 28 * HOUR, 0, 0);
    CHECK_EQ_INT(sim_add_event(&early, &e), 0);
    (void)truth(&late, 25 * HOUR);
    uint64_t before = late.steps_done;
    CHECK(before == 9000);
    CHECK_EQ_INT(sim_add_event(&late, &e), 0);
    struct gh_msg ml, me;
    (void)meas(&late, GH_SENSOR_SOIL, 26 * HOUR, &ml);
    (void)meas(&early, GH_SENSOR_SOIL, 26 * HOUR, &me);
    CHECK(same_msg(&ml, &me));
    CHECK(late.steps_done == before + 360); /* only 25 h -> 26 h on the real cache */
    CHECK(late.soil_step == 9360);
}

/* Adding an environment event that changes the soil BEFORE a stuck fault
 * starts must change the frozen value (the cached one is stale). */
static void test_stuck_soil_cache_cleared_by_env_event(void)
{
    struct sim s, ref;
    init_normal(&s, 29);
    init_normal(&ref, 29);
    struct sim_event stuck = fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 20 * HOUR, 26 * HOUR, 0, 0);
    struct sim_event water = {SIM_EV_WATER, SIM_TARGET_NONE, 10 * HOUR, 10 * HOUR + 300.0, 20.0, 0.0};
    CHECK_EQ_INT(sim_add_event(&s, &stuck), 0);
    struct gh_msg old_val;
    (void)meas(&s, GH_SENSOR_SOIL, 22 * HOUR, &old_val); /* frozen value now cached */
    CHECK_EQ_INT(sim_add_event(&s, &water), 0);           /* wetter soil at 20 h */
    CHECK_EQ_INT(sim_add_event(&ref, &stuck), 0);
    CHECK_EQ_INT(sim_add_event(&ref, &water), 0);
    struct gh_msg ms, mr;
    (void)meas(&s, GH_SENSOR_SOIL, 22 * HOUR, &ms);
    (void)meas(&ref, GH_SENSOR_SOIL, 22 * HOUR, &mr);
    CHECK(same_msg(&ms, &mr));
    CHECK(ms.soil_pct > old_val.soil_pct + 5.0); /* really recomputed */
}

static void test_backward_query_with_faults(void)
{
    struct sim_event faults[] = {
        fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 5 * HOUR, 9 * HOUR, 0, 0),
        fault(SIM_EV_SPIKE, GH_SENSOR_CLIMATE, 6 * HOUR, 8 * HOUR, 3.0, 0.5),
        fault(SIM_EV_MISSING, GH_SENSOR_LIGHT, 6 * HOUR, 8 * HOUR, 0, 0.5),
    };
    struct sim s, fresh;
    init_normal(&s, 30);
    init_normal(&fresh, 30);
    for (size_t i = 0; i < 3; i++) {
        CHECK_EQ_INT(sim_add_event(&s, &faults[i]), 0);
        CHECK_EQ_INT(sim_add_event(&fresh, &faults[i]), 0);
    }
    (void)truth(&s, 30 * HOUR);
    int same = 1;
    for (double t = 7 * HOUR; t >= 4 * HOUR; t -= 600.0) /* walk backwards */
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg a, b;
            int ra = meas(&s, (enum gh_sensor)id, t, &a);
            int rb = meas(&fresh, (enum gh_sensor)id, t, &b);
            same &= ra == rb && same_msg(&a, &b);
        }
    CHECK(same);
}

/* Every record produced under every fault type passes the shared validator
 * and survives encode/decode bit for bit, including the "missing" record. */
static void test_all_fault_records_meet_contract(void)
{
    struct sim s;
    init_normal(&s, 31);
    for (int i = 0; i < 15; i++) {
        struct sim_event e = valid_fault(k_faults[i % N_FAULTS], (enum gh_sensor)(i / N_FAULTS),
                                         (i % N_FAULTS) * 2 * HOUR, (i % N_FAULTS) * 2 * HOUR + HOUR);
        if (e.type == SIM_EV_SPIKE || e.type == SIM_EV_MISSING)
            e.prob = 0.5;
        CHECK_EQ_INT(sim_add_event(&s, &e), 0);
    }
    int all_ok = 1, sent = 0, skipped = 0;
    for (double t = 0.0; t < 10 * HOUR; t += 7.0)
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            struct gh_msg m;
            int rc = meas(&s, (enum gh_sensor)id, t, &m);
            all_ok &= contract_ok(&m);
            sent += rc == 1;
            skipped += rc == 0;
        }
    CHECK(all_ok);
    CHECK(sent > 0 && skipped > 0);
}

/* ==== step 5: built-in fault scenarios ==== */

static const enum sim_scenario k_fault_scn[] = {SIM_SCN_DROPOUT, SIM_SCN_MISSING, SIM_SCN_STUCK,
                                                SIM_SCN_SPIKE, SIM_SCN_DRIFT, SIM_SCN_RECOVERY};
#define N_FAULT_SCN (sizeof k_fault_scn / sizeof k_fault_scn[0])

static int same_event(const struct sim_event *a, const struct sim_event *b)
{
    return a->type == b->type && a->target == b->target && a->start_s == b->start_s &&
           a->end_s == b->end_s && a->mag == b->mag && a->prob == b->prob;
}

/* Names, the watering rule (the owner still waters), defaults, and that the
 * scenarios contain only fault events (environment = normal greenhouse). */
static void test_fault_scenarios_registered(void)
{
    static const char *const names[N_FAULT_SCN] = {"dropout", "missing", "stuck",
                                                   "spike", "drift", "recovery"};
    struct sim_params normal;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, &normal), 0);
    for (size_t i = 0; i < N_FAULT_SCN; i++) {
        enum sim_scenario sc = k_fault_scn[i], found = SIM_SCN_NORMAL;
        CHECK(strcmp(sim_scenario_name(sc), names[i]) == 0);
        CHECK_EQ_INT(sim_scenario_lookup(names[i], &found), 0);
        CHECK(found == sc);

        struct sim_params p;
        CHECK_EQ_INT(sim_params_for_scenario(sc, &p), 0);
        CHECK(p.watering == 1 && p.soil_start_pct == normal.soil_start_pct);
        CHECK(sim_params_check_scenario(sc, &p) == NULL);
        p.watering = 0;
        const char *why = sim_params_check_scenario(sc, &p);
        CHECK(why != NULL && strstr(why, names[i]) != NULL);

        const struct sim_event *ev = NULL;
        size_t n = sim_scenario_events(sc, &ev);
        CHECK(n >= 1);
        for (size_t k = 0; k < n; k++)
            CHECK(sim_event_is_fault(ev[k].type));

        struct sim s;
        int rc = sim_init(&s, names[i], 1, NULL);
        CHECK_EQ_INT(rc, 0);
        if (rc != 0)
            continue; /* never read a simulator that failed to initialize */
        const struct sim_event *loaded = NULL;
        CHECK_EQ_INT(sim_events(&s, &loaded), n);
    }
}

/* 1 if scenario sc has exactly these n events. Compares event data only
 * when the count is right, so a missing table row fails cleanly instead of
 * reading through a NULL pointer. */
static int schedule_is(enum sim_scenario sc, const struct sim_event *want, size_t n)
{
    const struct sim_event *ev = NULL;
    if (sim_scenario_events(sc, &ev) != n || ev == NULL) {
        fprintf(stderr, "  scenario %s: wrong number of events\n", sim_scenario_name(sc));
        return 0;
    }
    for (size_t k = 0; k < n; k++)
        if (!same_event(&ev[k], &want[k]))
            return 0;
    return 1;
}

/* The exact schedule of each scenario (t = 0 is midnight). */
static void test_fault_scenario_definitions(void)
{
    const struct sim_event want_dropout = fault(SIM_EV_UNPLUG, GH_SENSOR_SOIL, 20 * HOUR, 20 * HOUR + 600.0, 0, 0);
    const struct sim_event want_missing = fault(SIM_EV_MISSING, GH_SENSOR_CLIMATE, 14 * HOUR, 16 * HOUR, 0, 0.3);
    const struct sim_event want_stuck = fault(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 26 * HOUR, 32 * HOUR, 0, 0);
    const struct sim_event want_spike = fault(SIM_EV_SPIKE, GH_SENSOR_SOIL, 12 * HOUR, 36 * HOUR, 40.0, 0.05);
    const struct sim_event want_drift = fault(SIM_EV_DRIFT, GH_SENSOR_SOIL, 30 * HOUR, 54 * HOUR, 1.0, 0);
    const struct sim_event want_recovery[] = {
        fault(SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 10 * HOUR, 10.5 * HOUR, 0, 0),
        fault(SIM_EV_STUCK, GH_SENSOR_SOIL, 20 * HOUR, 26 * HOUR, 0, 0),
        fault(SIM_EV_DRIFT, GH_SENSOR_CLIMATE, 40 * HOUR, 46 * HOUR, 0.5, 0),
    };
    CHECK(schedule_is(SIM_SCN_DROPOUT, &want_dropout, 1));
    CHECK(schedule_is(SIM_SCN_MISSING, &want_missing, 1));
    CHECK(schedule_is(SIM_SCN_STUCK, &want_stuck, 1));
    CHECK(schedule_is(SIM_SCN_SPIKE, &want_spike, 1));
    CHECK(schedule_is(SIM_SCN_DRIFT, &want_drift, 1));
    CHECK(schedule_is(SIM_SCN_RECOVERY, want_recovery, 3));
}

/* Measure the scenario sim and the normal sim at t and compare. */
static int readings_equal(struct sim *a, struct sim *b, enum gh_sensor id, double t)
{
    struct gh_msg ma, mb;
    int ra = meas(a, id, t, &ma), rb = meas(b, id, t, &mb);
    return ra == rb && same_msg(&ma, &mb);
}

/* Each fault scenario behaves as its schedule says, next to the normal
 * scenario with the same seed: same true environment always, same readings
 * outside the fault windows, the planned effect inside. */
static void test_fault_scenarios_behave(void)
{
    const uint64_t seed = 40;
    struct sim n;
    init_normal(&n, seed);

    /* Truth is the normal greenhouse in every fault scenario; every record
     * meets the shared contract. */
    for (size_t i = 0; i < N_FAULT_SCN; i++) {
        struct sim f;
        int rc = sim_init(&f, sim_scenario_name(k_fault_scn[i]), seed, NULL);
        CHECK_EQ_INT(rc, 0);
        if (rc != 0)
            continue;
        int same_truth = 1, contract = 1;
        for (double t = 0.0; t <= 72 * HOUR; t += 300.0) {
            struct sim_env a = truth(&n, t), b = truth(&f, t);
            same_truth &= same_bits(a.temp_c, b.temp_c) && same_bits(a.rh_pct, b.rh_pct) &&
                          same_bits(a.lux, b.lux) && same_bits(a.soil_pct, b.soil_pct);
            for (int id = 0; id < GH_SENSOR_COUNT; id++) {
                struct gh_msg m;
                (void)meas(&f, (enum gh_sensor)id, t, &m);
                contract &= contract_ok(&m);
            }
        }
        if (!same_truth || !contract)
            fprintf(stderr, "  scenario %s: truth %d contract %d\n",
                    sim_scenario_name(k_fault_scn[i]), same_truth, contract);
        CHECK(same_truth && contract);
    }

    /* s always holds a valid simulator: if a scenario fails to initialize,
     * sim_init leaves s as it was, the CHECK fails, and nothing reads
     * uninitialized memory. */
    struct sim s;
    init_normal(&s, seed);
    struct gh_msg m, mn;

    /* dropout: soil unplugged 20:00-20:10, nothing else touched. */
    CHECK_EQ_INT(sim_init(&s, "dropout", seed, NULL), 0);
    CHECK(readings_equal(&s, &n, GH_SENSOR_SOIL, 20 * HOUR - 10.0));
    CHECK_EQ_INT(meas(&s, GH_SENSOR_SOIL, 20 * HOUR + 300.0, &m), 1);
    CHECK(m.status == GH_STATUS_FAULT && isnan(m.soil_pct));
    CHECK(readings_equal(&s, &n, GH_SENSOR_SOIL, 20 * HOUR + 600.0)); /* recovered */
    CHECK(readings_equal(&s, &n, GH_SENSOR_CLIMATE, 20 * HOUR + 300.0));
    CHECK(readings_equal(&s, &n, GH_SENSOR_LIGHT, 20 * HOUR + 300.0));

    /* missing: about 30 % of climate samples lost 14-16 h, none outside. */
    CHECK_EQ_INT(sim_init(&s, "missing", seed, NULL), 0);
    int lost = 0, total = 0, lost_outside = 0;
    for (double t = 13 * HOUR; t < 17 * HOUR; t += 1.0) {
        int rc = meas(&s, GH_SENSOR_CLIMATE, t, &m);
        if (t >= 14 * HOUR && t < 16 * HOUR) {
            total++;
            lost += rc == 0;
        } else {
            lost_outside += rc == 0;
        }
    }
    CHECK(lost * 100 >= total * 25 && lost * 100 <= total * 35);
    CHECK_EQ_INT(lost_outside, 0);

    /* stuck: climate frozen at its 26 h reading until 32 h. */
    CHECK_EQ_INT(sim_init(&s, "stuck", seed, NULL), 0);
    (void)meas(&n, GH_SENSOR_CLIMATE, 26 * HOUR, &mn);
    for (double t = 26 * HOUR; t < 32 * HOUR; t += 900.0) {
        (void)meas(&s, GH_SENSOR_CLIMATE, t, &m);
        CHECK(same_bits(m.temp_c, mn.temp_c) && same_bits(m.rh_pct, mn.rh_pct));
    }
    CHECK(readings_equal(&s, &n, GH_SENSOR_CLIMATE, 32 * HOUR));

    /* spike: +40 % on some soil samples 12-36 h, only there. */
    CHECK_EQ_INT(sim_init(&s, "spike", seed, NULL), 0);
    int hits = 0, samples = 0, bad = 0;
    for (double t = 10 * HOUR; t < 38 * HOUR; t += 10.0) {
        (void)meas(&s, GH_SENSOR_SOIL, t, &m);
        (void)meas(&n, GH_SENSOR_SOIL, t, &mn);
        int hit = !same_bits(m.soil_pct, mn.soil_pct);
        if (t >= 12 * HOUR && t < 36 * HOUR) {
            samples++;
            hits += hit;
            bad += hit && !same_bits(m.soil_pct, mn.soil_pct + 40.0);
        } else {
            bad += hit;
        }
    }
    CHECK_EQ_INT(bad, 0);
    CHECK(hits * 100 >= samples * 3 && hits * 100 <= samples * 7); /* ~5 % */

    /* drift: soil reads 12 % high at 42 h, exact again at 54 h. */
    CHECK_EQ_INT(sim_init(&s, "drift", seed, NULL), 0);
    (void)meas(&s, GH_SENSOR_SOIL, 42 * HOUR, &m);
    (void)meas(&n, GH_SENSOR_SOIL, 42 * HOUR, &mn);
    CHECK(fabs((m.soil_pct - mn.soil_pct) - 12.0) < 1e-9);
    CHECK(readings_equal(&s, &n, GH_SENSOR_SOIL, 54 * HOUR));
}

/* recovery: three faults, one after another; each sensor returns to the
 * normal reading as soon as its fault ends, and nothing else differs. */
static void test_recovery_scenario(void)
{
    const uint64_t seed = 41;
    struct sim r, n;
    CHECK_EQ_INT(sim_init(&r, "recovery", seed, NULL), 0);
    init_normal(&n, seed);
    struct gh_msg m, mn;

    CHECK_EQ_INT(meas(&r, GH_SENSOR_LIGHT, 10.25 * HOUR, &m), 1);
    CHECK(m.status == GH_STATUS_FAULT && isnan(m.lux));
    CHECK(readings_equal(&r, &n, GH_SENSOR_LIGHT, 10.5 * HOUR));

    (void)meas(&n, GH_SENSOR_SOIL, 20 * HOUR, &mn);
    (void)meas(&r, GH_SENSOR_SOIL, 23 * HOUR, &m);
    CHECK(same_bits(m.soil_pct, mn.soil_pct));
    CHECK(readings_equal(&r, &n, GH_SENSOR_SOIL, 26 * HOUR));

    (void)meas(&r, GH_SENSOR_CLIMATE, 43 * HOUR, &m);
    (void)meas(&n, GH_SENSOR_CLIMATE, 43 * HOUR, &mn);
    CHECK(fabs((m.temp_c - mn.temp_c) - 1.5) < 1e-9);
    CHECK(same_bits(m.rh_pct, mn.rh_pct));
    CHECK(readings_equal(&r, &n, GH_SENSOR_CLIMATE, 46 * HOUR));

    /* Outside every fault window, all three sensors match the normal run. */
    const struct sim_event *ev;
    size_t nev = sim_events(&r, &ev);
    int outside_same = 1;
    for (double t = 0.0; t <= 72 * HOUR; t += 120.0)
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            int in_fault = 0;
            for (size_t k = 0; k < nev; k++)
                in_fault |= ev[k].target == (enum gh_sensor)id && sim_event_active(&ev[k], t);
            if (!in_fault)
                outside_same &= readings_equal(&r, &n, (enum gh_sensor)id, t);
        }
    CHECK(outside_same);

    /* A worker restarted in the middle of the stuck-soil window reports the
     * same frozen value as one that has been running all along. */
    struct sim running, fresh;
    CHECK_EQ_INT(sim_init(&running, "recovery", seed, NULL), 0);
    for (double t = 0.0; t <= 22 * HOUR; t += 10.0)
        (void)meas(&running, GH_SENSOR_SOIL, t, &m);
    CHECK_EQ_INT(sim_init(&fresh, "recovery", seed, NULL), 0);
    int same = 1;
    for (double t = 22 * HOUR; t <= 28 * HOUR; t += 60.0)
        for (int id = 0; id < GH_SENSOR_COUNT; id++)
            same &= readings_equal(&running, &fresh, (enum gh_sensor)id, t);
    CHECK(same);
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
    RUN(test_each_fault_before_during_after);
    RUN(test_fault_at_time_zero);
    RUN(test_drift_grows_linearly);
    RUN(test_faults_not_hidden_by_clamping);
    RUN(test_random_faults_reproducible);
    RUN(test_stuck_during_heat);
    RUN(test_restart_mid_fault_and_after);
    RUN(test_stuck_soil_added_late);
    RUN(test_stuck_soil_cache_cleared_by_env_event);
    RUN(test_backward_query_with_faults);
    RUN(test_all_fault_records_meet_contract);
    RUN(test_fault_scenarios_registered);
    RUN(test_fault_scenario_definitions);
    RUN(test_fault_scenarios_behave);
    RUN(test_recovery_scenario);
    return TEST_REPORT();
}
