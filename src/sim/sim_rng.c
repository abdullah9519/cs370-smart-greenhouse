/* sim_rng.c - counter-based random numbers. Every value is a pure function of
 * (seed, stream, counter): no state, so results never depend on call order,
 * sampling rate, or process restarts. See sim.h. */
#include "sim.h"

#include <math.h>

#define SIM_PI 3.14159265358979323846

uint64_t sim_mix64(uint64_t x)
{
    /* splitmix64 (Steele, Lea, Flood 2014): add a constant, then three
     * xor-shift/multiply rounds that spread every input bit over the output. */
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint64_t sim_hash(uint64_t seed, uint64_t stream, uint64_t counter)
{
    /* Mix after each input so (seed, stream, counter) combinations that share
     * an xor value still hash differently. */
    return sim_mix64(sim_mix64(sim_mix64(seed) ^ stream) ^ counter);
}

double sim_uniform(uint64_t seed, uint64_t stream, uint64_t counter)
{
    /* Top 53 bits -> exact double in [0, 1). */
    return (double)(sim_hash(seed, stream, counter) >> 11) * 0x1.0p-53;
}

double sim_gauss(uint64_t seed, uint64_t stream, uint64_t counter)
{
    /* Box-Muller: two independent uniforms -> one standard normal.
     * u1 is in (0, 1] so log(u1) is finite. Unsigned overflow of 2*counter
     * wraps (well defined) and only matters after 2^63 samples. */
    double u1 = 1.0 - sim_uniform(seed, stream, 2u * counter);
    double u2 = sim_uniform(seed, stream, 2u * counter + 1u);
    return sqrt(-2.0 * log(u1)) * cos(2.0 * SIM_PI * u2);
}

double sim_value_noise(uint64_t seed, uint64_t stream, double x)
{
    /* Clamp before converting to uint64_t: converting NaN, inf, or a value
     * outside uint64_t's range is undefined behavior in C. */
    if (!(x >= 0.0)) /* NaN, -inf, negative */
        x = 0.0;
    if (x > SIM_NOISE_X_MAX) /* +inf, huge */
        x = SIM_NOISE_X_MAX;
    double k = floor(x);
    double f = x - k;
    uint64_t i = (uint64_t)k;
    double a = 2.0 * sim_uniform(seed, stream, i) - 1.0;
    double b = 2.0 * sim_uniform(seed, stream, i + 1u) - 1.0;
    double w = 0.5 * (1.0 - cos(SIM_PI * f)); /* 0 at f=0, 1 at f=1, smooth */
    return a + (b - a) * w;
}
