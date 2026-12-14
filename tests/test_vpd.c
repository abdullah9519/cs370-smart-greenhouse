/* test_vpd.c - saturation vapor pressure and VPD against hand-computed values. */
#include <math.h>

#include "runner.h"
#include "vpd.h"

static int near(double got, double want, double tol)
{
    return fabs(got - want) <= tol;
}

static void test_es_known_values(void)
{
    /* es(0) = 0.6108 exactly (exp(0) = 1). */
    CHECK(near(gh_es_kpa(0.0), 0.6108, 1e-12));
    /* Reference values computed independently in Python with the same formula. */
    CHECK(near(gh_es_kpa(20.0), 2.33828, 1e-4));
    /* es(25) = 3.16778 */
    CHECK(near(gh_es_kpa(25.0), 3.16778, 1e-4));
    /* es(35) = 5.62268 */
    CHECK(near(gh_es_kpa(35.0), 5.62268, 1e-4));
}

static void test_vpd_known_values(void)
{
    CHECK(near(gh_vpd_kpa(25.0, 50.0), 1.58389, 1e-4)); /* half of es(25) */
    CHECK(near(gh_vpd_kpa(20.0, 0.0), gh_es_kpa(20.0), 1e-12));
    CHECK(gh_vpd_kpa(30.0, 100.0) == 0.0); /* saturated air: no deficit */
}

static void test_vpd_monotonic(void)
{
    /* Hotter air at the same RH dries more; wetter air at the same T dries less. */
    CHECK(gh_vpd_kpa(30.0, 50.0) > gh_vpd_kpa(20.0, 50.0));
    CHECK(gh_vpd_kpa(25.0, 30.0) > gh_vpd_kpa(25.0, 70.0));
}

static void test_vpd_rh_clamped(void)
{
    CHECK(gh_vpd_kpa(25.0, 140.0) == 0.0);              /* RH > 100 treated as 100 */
    CHECK(near(gh_vpd_kpa(25.0, -10.0), gh_es_kpa(25.0), 1e-12)); /* RH < 0 -> 0 */
}

static void test_invalid_inputs_give_nan(void)
{
    CHECK(isnan(gh_es_kpa(NAN)));
    CHECK(isnan(gh_es_kpa(INFINITY)));
    CHECK(isnan(gh_es_kpa(-300.0))); /* below the formula's pole */
    CHECK(isnan(gh_vpd_kpa(NAN, 50.0)));
    CHECK(isnan(gh_vpd_kpa(25.0, NAN)));
}

/* B3: dew point (inverse Tetens). Values agree with published dew point
 * tables (20 C / 50 % -> 9.3 C, 25 C / 60 % -> 16.7 C, 10 C / 80 % -> 6.7 C). */
static void test_dewpoint_known_values(void)
{
    CHECK(near(gh_dewpoint_c(20.0, 50.0), 9.269629, 1e-5));
    CHECK(near(gh_dewpoint_c(25.0, 60.0), 16.695622, 1e-5));
    CHECK(near(gh_dewpoint_c(10.0, 80.0), 6.714257, 1e-5));
    CHECK(near(gh_dewpoint_c(-5.0, 70.0), -9.603499, 1e-5));
    CHECK(near(gh_dewpoint_c(30.0, 100.0), 30.0, 1e-9)); /* saturated: Td = T */
    CHECK(near(gh_dewpoint_c(30.0, 140.0), 30.0, 1e-9)); /* RH clamped to 100 */
    /* round trip: es(Td) is the actual vapor pressure */
    for (double t = -10.0; t <= 45.0; t += 5.0)
        for (double rh = 10.0; rh <= 100.0; rh += 15.0)
            CHECK(near(gh_es_kpa(gh_dewpoint_c(t, rh)), gh_es_kpa(t) * rh / 100.0, 1e-9));
    /* drier air or cooler air -> lower dew point */
    CHECK(gh_dewpoint_c(25.0, 40.0) < gh_dewpoint_c(25.0, 60.0));
}

static void test_dewpoint_invalid(void)
{
    CHECK(isnan(gh_dewpoint_c(NAN, 50.0)));
    CHECK(isnan(gh_dewpoint_c(25.0, NAN)));
    CHECK(isnan(gh_dewpoint_c(INFINITY, 50.0)));
    CHECK(isnan(gh_dewpoint_c(-300.0, 50.0)));
    CHECK(isnan(gh_dewpoint_c(25.0, 0.0)));  /* no vapor: no dew point */
    CHECK(isnan(gh_dewpoint_c(25.0, -5.0)));
}

int main(void)
{
    printf("test_vpd\n");
    RUN(test_es_known_values);
    RUN(test_vpd_known_values);
    RUN(test_vpd_monotonic);
    RUN(test_vpd_rh_clamped);
    RUN(test_invalid_inputs_give_nan);
    RUN(test_dewpoint_known_values);
    RUN(test_dewpoint_invalid);
    return TEST_REPORT();
}
