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

int main(void)
{
    printf("test_vpd\n");
    RUN(test_es_known_values);
    RUN(test_vpd_known_values);
    RUN(test_vpd_monotonic);
    RUN(test_vpd_rh_clamped);
    RUN(test_invalid_inputs_give_nan);
    return TEST_REPORT();
}
