/* test_sim_params.c - simulation parameter validation: defaults pass, every
 * non-finite value, out-of-range value, and inconsistent combination fails
 * with a reason, and sim_init refuses invalid configurations. */
#include <math.h>
#include <stddef.h>
#include <string.h>

#include "runner.h"
#include "sim.h"

/* Every double field of struct sim_params, so NaN/inf can be tried on each. */
static const struct {
    const char *name;
    size_t off;
} k_fields[] = {
    {"start_hour", offsetof(struct sim_params, start_hour)},
    {"t_base_c", offsetof(struct sim_params, t_base_c)},
    {"t_amp_c", offsetof(struct sim_params, t_amp_c)},
    {"t_weather_c", offsetof(struct sim_params, t_weather_c)},
    {"rh_base_pct", offsetof(struct sim_params, rh_base_pct)},
    {"lux_max", offsetof(struct sim_params, lux_max)},
    {"cloud_min", offsetof(struct sim_params, cloud_min)},
    {"soil_start_pct", offsetof(struct sim_params, soil_start_pct)},
    {"soil_k0_pct_h", offsetof(struct sim_params, soil_k0_pct_h)},
    {"water_trigger_pct", offsetof(struct sim_params, water_trigger_pct)},
    {"water_amount_pct", offsetof(struct sim_params, water_amount_pct)},
    {"water_duration_s", offsetof(struct sim_params, water_duration_s)},
    {"noise_temp_c", offsetof(struct sim_params, noise_temp_c)},
    {"noise_rh_pct", offsetof(struct sim_params, noise_rh_pct)},
    {"noise_lux_frac", offsetof(struct sim_params, noise_lux_frac)},
    {"noise_lux_abs", offsetof(struct sim_params, noise_lux_abs)},
    {"noise_soil_pct", offsetof(struct sim_params, noise_soil_pct)},
};
#define N_FIELDS (sizeof k_fields / sizeof k_fields[0])

static double *field(struct sim_params *p, size_t i)
{
    return (double *)((char *)p + k_fields[i].off);
}

/* Take a copy of the defaults, apply one change through pointer p, and
 * check that validation rejects it. Standard C (no statement expressions). */
#define CHECK_REJECTS(change)                                                  \
    do {                                                                       \
        struct sim_params q_;                                                  \
        sim_params_default(&q_);                                               \
        struct sim_params *p = &q_;                                            \
        change;                                                                \
        CHECK(sim_params_check(p) != NULL);                                    \
    } while (0)

static int rejects_value(size_t i, double v)
{
    struct sim_params p;
    sim_params_default(&p);
    *field(&p, i) = v;
    const char *why = sim_params_check(&p);
    /* The reason names the offending field, so the user knows what to fix. */
    return why != NULL && strstr(why, k_fields[i].name) != NULL;
}

static int accepts(struct sim_params *p)
{
    return sim_params_check(p) == NULL;
}

static void test_defaults_and_scenarios_valid(void)
{
    struct sim_params p;
    sim_params_default(&p);
    CHECK(sim_params_check(&p) == NULL);
    for (int s = 0; s < SIM_SCN_COUNT; s++) {
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)s, &p), 0);
        CHECK(sim_params_check(&p) == NULL);
        CHECK(sim_params_check_scenario((enum sim_scenario)s, &p) == NULL);
    }
}

static void test_null_rejected(void)
{
    CHECK(sim_params_check(NULL) != NULL);
}

static void test_every_field_rejects_nan_and_inf(void)
{
    for (size_t i = 0; i < N_FIELDS; i++) {
        int nan_bad = rejects_value(i, NAN);
        int inf_bad = rejects_value(i, INFINITY);
        int ninf_bad = rejects_value(i, -INFINITY);
        if (!nan_bad || !inf_bad || !ninf_bad)
            fprintf(stderr, "  field %s not rejected for non-finite value\n", k_fields[i].name);
        CHECK(nan_bad && inf_bad && ninf_bad);
    }
}

static void test_every_field_rejects_negative_huge(void)
{
    /* -1e9 is outside the allowed range of every field (all have lower
     * bounds >= -20); +1e9 is above every upper bound. */
    for (size_t i = 0; i < N_FIELDS; i++) {
        int lo = rejects_value(i, -1e9), hi = rejects_value(i, 1e9);
        if (!lo || !hi)
            fprintf(stderr, "  field %s accepts an absurd value\n", k_fields[i].name);
        CHECK(lo && hi);
    }
}

static void test_physical_ranges(void)
{
    CHECK(rejects_value(0, 24.0));                      /* start_hour must be < 24 */
    CHECK(rejects_value(0, -0.5));
    CHECK_REJECTS(p->rh_base_pct = 0.0);               /* no vapor at all          */
    CHECK_REJECTS(p->rh_base_pct = 100.5);
    CHECK_REJECTS(p->cloud_min = 1.2);
    CHECK_REJECTS(p->cloud_min = -0.1);
    CHECK_REJECTS(p->soil_start_pct = 101.0);
    CHECK_REJECTS(p->soil_start_pct = -1.0);
    CHECK_REJECTS(p->soil_k0_pct_h = -0.1);            /* soil cannot get wetter by drying */
    CHECK_REJECTS(p->t_amp_c = -1.0);
    CHECK_REJECTS(p->noise_temp_c = -0.1);
    CHECK_REJECTS(p->noise_lux_frac = 1.5);
    CHECK_REJECTS(p->watering = 2);                    /* flag is 0 or 1 */
    CHECK_REJECTS(p->watering = -1);
}

static void test_division_by_zero_prevented(void)
{
    CHECK_REJECTS(p->lux_max = 0.0);          /* light / lux_max            */
    CHECK_REJECTS(p->water_duration_s = 0.0); /* amount * step / duration   */
    CHECK_REJECTS(p->water_amount_pct = 0.0); /* watering that adds nothing */
}

static void test_inconsistent_combinations(void)
{
    /* Temperature swing must stay inside the range where the Tetens
     * formula is used (-20..50 C here). */
    CHECK_REJECTS(p->t_base_c = 45.0);                      /* 45 + 4 + 1.5 > 50 */
    CHECK_REJECTS(p->t_base_c = -15.0);                     /* -15 - 5.5 < -20   */
    CHECK_REJECTS((p->t_amp_c = 20.0, p->t_weather_c = 10.0));
    /* Watering must leave room below saturation. */
    CHECK_REJECTS((p->water_trigger_pct = 70.0, p->water_amount_pct = 40.0));
    /* Watering settings only matter when watering is on. */
    {
        struct sim_params q;
        sim_params_default(&q);
        q.watering = 0;
        q.water_trigger_pct = 70.0;
        q.water_amount_pct = 40.0;
        CHECK(accepts(&q));
    }
}

static void test_valid_custom_values_accepted(void)
{
    struct sim_params p;
    sim_params_default(&p);
    p.start_hour = 23.5;
    p.t_base_c = 30.0;
    p.t_amp_c = 8.0;
    p.t_weather_c = 2.0;   /* max 40 C, inside the range */
    p.rh_base_pct = 100.0;
    p.cloud_min = 1.0;    /* no clouds ever */
    p.soil_start_pct = 0.0;
    p.soil_k0_pct_h = 0.0; /* soil that never dries is allowed */
    p.noise_temp_c = 0.0;  /* noise-free measurements are allowed */
    p.water_duration_s = 1.0; /* shorter than one step: added at once */
    CHECK(accepts(&p));
}

/* Byte snapshot of a struct sim. memcpy copies every byte, padding included,
 * so comparing snapshots is reliable (struct assignment may skip padding). */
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

/* Field-by-field equality (no padding involved). */
static int same_params(const struct sim_params *a, const struct sim_params *b)
{
    if (a->watering != b->watering)
        return 0;
    for (size_t i = 0; i < N_FIELDS; i++) {
        double x = *(const double *)((const char *)a + k_fields[i].off);
        double y = *(const double *)((const char *)b + k_fields[i].off);
        if (memcmp(&x, &y, sizeof x) != 0) {
            fprintf(stderr, "  params differ in %s: %g vs %g\n", k_fields[i].name, x, y);
            return 0;
        }
    }
    return 1;
}

static void test_sim_init_rejects_invalid_params(void)
{
    struct sim s;
    memset(&s, 0x5A, sizeof s);
    struct snap before = take_snap(&s);
    struct sim_params p;
    sim_params_default(&p);
    p.lux_max = NAN;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, &p), SIM_EPARAM);
    CHECK(unchanged(&s, &before)); /* untouched on failure */
    CHECK_EQ_INT(sim_init(&s, "nope", 1, &p), -1); /* unknown scenario first */
    CHECK(unchanged(&s, &before));

    /* A valid custom configuration is used as given. */
    sim_params_default(&p);
    p.soil_start_pct = 42.0;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, &p), 0);
    CHECK(s.soil_pct == 42.0);
    CHECK_EQ_INT(sim_init(&s, "normal", 1, NULL), 0); /* defaults still work */
}

/* ---- regression tests for the adversarial review (MAJ-1, MAJ-2) ---- */

/* MAJ-1: a valid custom value must never be silently replaced. */
static void test_reg_drought_keeps_custom_soil_start(void)
{
    struct sim s;
    struct sim_params p;
    sim_params_default(&p);
    p.watering = 0; /* consistent with drought */
    p.soil_start_pct = 42.0;
    CHECK_EQ_INT(sim_init(&s, "drought", 1, &p), 0);
    CHECK(s.p.soil_start_pct == 42.0);
    CHECK(s.soil_pct == 42.0);
}

/* MAJ-2: watering = 2 is invalid in every scenario. */
static void test_reg_invalid_watering_rejected_both(void)
{
    for (int scn = 0; scn < SIM_SCN_COUNT; scn++) {
        struct sim s;
        memset(&s, 0x5A, sizeof s);
        struct snap before = take_snap(&s);
        struct sim_params p;
        sim_params_default(&p);
        p.watering = 2;
        int rc = sim_init(&s, sim_scenario_name((enum sim_scenario)scn), 1, &p);
        if (rc != SIM_EPARAM)
            fprintf(stderr, "  watering=2 under %s returned %d\n",
                    sim_scenario_name((enum sim_scenario)scn), rc);
        CHECK_EQ_INT(rc, SIM_EPARAM);
        CHECK(unchanged(&s, &before));
    }
}

/* MAJ-2: NaN soil_start_pct is invalid in every scenario. */
static void test_reg_nan_soil_start_rejected_both(void)
{
    for (int scn = 0; scn < SIM_SCN_COUNT; scn++) {
        struct sim s;
        struct sim_params p;
        /* Start from the scenario's own (consistent) defaults, so NaN is the
         * only thing wrong. */
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)scn, &p), 0);
        p.soil_start_pct = NAN;
        int rc = sim_init(&s, sim_scenario_name((enum sim_scenario)scn), 1, &p);
        if (rc != SIM_EPARAM)
            fprintf(stderr, "  NaN soil_start under %s returned %d\n",
                    sim_scenario_name((enum sim_scenario)scn), rc);
        CHECK_EQ_INT(rc, SIM_EPARAM);
        const char *why = sim_params_check_scenario((enum sim_scenario)scn, &p);
        CHECK(why != NULL && strstr(why, "soil_start_pct") != NULL); /* right reason */
    }
}

/* MAJ-1: a parameter that contradicts the scenario is an error, not a
 * value to overwrite. Drought means nobody waters; normal means the owner
 * does. */
static void test_reg_scenario_contradiction_rejected(void)
{
    struct sim s;
    memset(&s, 0x5A, sizeof s);
    struct snap before = take_snap(&s);
    struct sim_params p;
    sim_params_default(&p);
    p.watering = 1;
    CHECK_EQ_INT(sim_init(&s, "drought", 1, &p), SIM_EPARAM);
    CHECK(unchanged(&s, &before));
    p.watering = 0;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, &p), SIM_EPARAM);
    CHECK(unchanged(&s, &before));
}

static void test_reg_null_params_give_scenario_defaults(void)
{
    struct sim s;
    CHECK_EQ_INT(sim_init(&s, "normal", 1, NULL), 0);
    CHECK(s.p.watering == 1 && s.p.soil_start_pct == 55.0 && s.soil_pct == 55.0);
    CHECK_EQ_INT(sim_init(&s, "drought", 1, NULL), 0);
    CHECK(s.p.watering == 0 && s.p.soil_start_pct == 60.0 && s.soil_pct == 60.0);
}

/* MAJ-1: every field of a valid custom configuration arrives unchanged. */
static void test_reg_valid_custom_params_unchanged(void)
{
    for (int scn = 0; scn < SIM_SCN_COUNT; scn++) {
        struct sim_params p;
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)scn, &p), 0);
        p.start_hour = 6.0;
        p.t_base_c = 25.0;
        p.lux_max = 15000.0;
        p.cloud_min = 0.5;
        p.soil_start_pct = 42.0;
        p.soil_k0_pct_h = 1.2;
        p.water_trigger_pct = 30.0;
        p.noise_soil_pct = 0.5;
        struct sim s;
        CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)scn), 1, &p), 0);
        CHECK(same_params(&s.p, &p));
    }
}

/* ---- scenario defaults and scenario rules (new API) ---- */

static void test_params_for_scenario(void)
{
    struct sim_params d, n, dr;
    sim_params_default(&d);
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, &n), 0);
    CHECK(same_params(&n, &d));
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_DROUGHT, &dr), 0);
    CHECK(dr.watering == 0 && dr.soil_start_pct == 60.0);
    dr.watering = d.watering; /* everything else equals the generic defaults */
    dr.soil_start_pct = d.soil_start_pct;
    CHECK(same_params(&dr, &d));

    struct sim_params untouched = n;
    CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)99, &n), -1);
    CHECK(same_params(&n, &untouched));
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, NULL), -1);

    /* sim_init with NULL params uses exactly these defaults. */
    for (int scn = 0; scn < SIM_SCN_COUNT; scn++) {
        struct sim s;
        struct sim_params want;
        CHECK_EQ_INT(sim_params_for_scenario((enum sim_scenario)scn, &want), 0);
        CHECK_EQ_INT(sim_init(&s, sim_scenario_name((enum sim_scenario)scn), 1, NULL), 0);
        CHECK(same_params(&s.p, &want));
    }
}

static void test_check_scenario_reasons(void)
{
    struct sim_params p;
    const char *why;
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_DROUGHT, &p), 0);
    p.watering = 1;
    why = sim_params_check_scenario(SIM_SCN_DROUGHT, &p);
    CHECK(why != NULL && strstr(why, "drought") && strstr(why, "watering"));

    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_NORMAL, &p), 0);
    p.watering = 0;
    why = sim_params_check_scenario(SIM_SCN_NORMAL, &p);
    CHECK(why != NULL && strstr(why, "normal") && strstr(why, "watering"));

    /* Generic problems are reported first, with the field name. */
    CHECK_EQ_INT(sim_params_for_scenario(SIM_SCN_DROUGHT, &p), 0);
    p.soil_start_pct = NAN;
    why = sim_params_check_scenario(SIM_SCN_DROUGHT, &p);
    CHECK(why != NULL && strstr(why, "soil_start_pct"));

    CHECK(sim_params_check_scenario((enum sim_scenario)99, &p) != NULL);
    CHECK(sim_params_check_scenario(SIM_SCN_NORMAL, NULL) != NULL);
}

int main(void)
{
    printf("test_sim_params\n");
    RUN(test_defaults_and_scenarios_valid);
    RUN(test_null_rejected);
    RUN(test_every_field_rejects_nan_and_inf);
    RUN(test_every_field_rejects_negative_huge);
    RUN(test_physical_ranges);
    RUN(test_division_by_zero_prevented);
    RUN(test_inconsistent_combinations);
    RUN(test_valid_custom_values_accepted);
    RUN(test_sim_init_rejects_invalid_params);
    RUN(test_reg_drought_keeps_custom_soil_start);
    RUN(test_reg_invalid_watering_rejected_both);
    RUN(test_reg_nan_soil_start_rejected_both);
    RUN(test_reg_scenario_contradiction_rejected);
    RUN(test_reg_null_params_give_scenario_defaults);
    RUN(test_reg_valid_custom_params_unchanged);
    RUN(test_params_for_scenario);
    RUN(test_check_scenario_reasons);
    return TEST_REPORT();
}
