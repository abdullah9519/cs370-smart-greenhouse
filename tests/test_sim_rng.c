/* test_sim_rng.c - counter-based random numbers: reproducible, seed-dependent,
 * and statistically sane. */
#include <math.h>

#include "runner.h"
#include "sim.h"

#define N 100000

static void test_same_inputs_same_output(void)
{
    for (uint64_t c = 0; c < 1000; c++) {
        CHECK(sim_hash(42, 7, c) == sim_hash(42, 7, c));
        CHECK(sim_uniform(42, 7, c) == sim_uniform(42, 7, c));
        CHECK(sim_gauss(42, 7, c) == sim_gauss(42, 7, c));
    }
}

static void test_seed_stream_counter_all_matter(void)
{
    int diff_seed = 0, diff_stream = 0, diff_counter = 0;
    for (uint64_t c = 0; c < 1000; c++) {
        diff_seed += sim_hash(1, 0, c) != sim_hash(2, 0, c);
        diff_stream += sim_hash(1, 0, c) != sim_hash(1, 1, c);
        diff_counter += sim_hash(1, 0, c) != sim_hash(1, 0, c + 1);
    }
    CHECK_EQ_INT(diff_seed, 1000);
    CHECK_EQ_INT(diff_stream, 1000);
    CHECK_EQ_INT(diff_counter, 1000);
}

static void test_uniform_range_and_mean(void)
{
    double sum = 0.0, lo = 1.0, hi = 0.0;
    for (uint64_t c = 0; c < N; c++) {
        double u = sim_uniform(99, 3, c);
        CHECK(u >= 0.0 && u < 1.0);
        sum += u;
        lo = u < lo ? u : lo;
        hi = u > hi ? u : hi;
    }
    double mean = sum / N;
    /* std error of the mean is 0.289/sqrt(N) ~= 0.0009; allow ~5 sigma. */
    CHECK(fabs(mean - 0.5) < 0.005);
    CHECK(lo < 0.001 && hi > 0.999); /* covers the whole interval */
}

static void test_gauss_mean_and_variance(void)
{
    double sum = 0.0, sumsq = 0.0;
    int finite = 1;
    for (uint64_t c = 0; c < N; c++) {
        double g = sim_gauss(5, 11, c);
        finite &= isfinite(g) != 0;
        sum += g;
        sumsq += g * g;
    }
    double mean = sum / N;
    double var = sumsq / N - mean * mean;
    CHECK(finite);
    CHECK(fabs(mean) < 0.02);       /* std error 0.003 */
    CHECK(fabs(var - 1.0) < 0.03);  /* std error ~0.0045 */
}

static void test_value_noise_range_knots_and_smoothness(void)
{
    for (int i = 0; i < 2000; i++) {
        double x = i * 0.0137;
        double v = sim_value_noise(8, 2, x);
        CHECK(v >= -1.0 && v <= 1.0);
        /* Smooth: a tiny step in x moves the value only a tiny amount. */
        CHECK(fabs(sim_value_noise(8, 2, x + 1e-6) - v) < 1e-5);
    }
    /* At an integer x the curve passes exactly through that knot's value. */
    for (uint64_t k = 0; k < 50; k++)
        CHECK(sim_value_noise(8, 2, (double)k) == 2.0 * sim_uniform(8, 2, k) - 1.0);
}

static void test_value_noise_depends_on_seed(void)
{
    int differ = 0;
    for (int i = 0; i < 100; i++)
        differ += sim_value_noise(1, 2, i + 0.5) != sim_value_noise(2, 2, i + 0.5);
    CHECK(differ > 95);
}

/* Out-of-range input is clamped (documented in sim.h), never converted to
 * uint64_t unchecked, which would be undefined behavior. */
static void test_value_noise_bad_inputs_clamped(void)
{
    double at0 = sim_value_noise(8, 2, 0.0);
    double atmax = sim_value_noise(8, 2, SIM_NOISE_X_MAX);
    CHECK(sim_value_noise(8, 2, NAN) == at0);
    CHECK(sim_value_noise(8, 2, -INFINITY) == at0);
    CHECK(sim_value_noise(8, 2, -5.0) == at0);
    CHECK(sim_value_noise(8, 2, -0.0) == at0);
    CHECK(sim_value_noise(8, 2, INFINITY) == atmax);
    CHECK(sim_value_noise(8, 2, 1e300) == atmax);
    CHECK(sim_value_noise(8, 2, 2.0 * SIM_NOISE_X_MAX) == atmax);
    /* The maximum is an integer, so it is exactly a knot value. */
    CHECK(atmax == 2.0 * sim_uniform(8, 2, (uint64_t)SIM_NOISE_X_MAX) - 1.0);
    /* Just below the maximum still interpolates and stays in range. */
    double below = sim_value_noise(8, 2, SIM_NOISE_X_MAX - 0.5);
    CHECK(below >= -1.0 && below <= 1.0);
    CHECK(at0 >= -1.0 && at0 <= 1.0 && atmax >= -1.0 && atmax <= 1.0);
}

int main(void)
{
    printf("test_sim_rng\n");
    RUN(test_same_inputs_same_output);
    RUN(test_seed_stream_counter_all_matter);
    RUN(test_uniform_range_and_mean);
    RUN(test_gauss_mean_and_variance);
    RUN(test_value_noise_range_knots_and_smoothness);
    RUN(test_value_noise_depends_on_seed);
    RUN(test_value_noise_bad_inputs_clamped);
    return TEST_REPORT();
}
