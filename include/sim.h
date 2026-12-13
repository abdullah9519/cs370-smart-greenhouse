/* sim.h - deterministic greenhouse simulator (SIMULATED sensor data).
 * Owner: Abdullah (src/sim). Plan: B1.
 *
 * Two layers, kept separate:
 *   1. TRUE environment: temperature, humidity, light, soil moisture as a
 *      function of (scenario, seed, simulated time t). No noise, no faults.
 *   2. MEASUREMENT: true value + Gaussian noise, packed into a gh_msg with
 *      backend = GH_BACKEND_SIM (labeled "SIMULATED" everywhere downstream).
 *
 * Randomness is counter-based: every random number is a hash of
 * (seed, stream, counter). There is no hidden RNG state, so any process, at
 * any sampling rate, before or after a restart, gets the same value for the
 * same simulated time. This is how three separate sensor processes agree on
 * one environment without talking to each other.
 *
 * Temperature, humidity and light are closed-form functions of t. Soil
 * moisture depends on its history (it integrates drying), so it is stepped
 * forward with a FIXED step of SIM_SOIL_STEP_S seconds and the latest state
 * is cached in struct sim. Moving forward in time only computes the new
 * steps. Because step k always uses time k * SIM_SOIL_STEP_S, a fresh
 * simulator (e.g. after a process restart) reaches bit-identical values.
 *
 * Reproducibility scope: results are bit-identical for the same build on the
 * same platform (same compiler, flags and math library). Different platforms
 * (e.g. macOS libm vs glibc) may differ in the last bits of exp/sin/cos, so
 * datasets record the platform they were generated on.
 *
 * No heap allocation: struct sim is a plain value the caller owns. */
#ifndef GH_SIM_H
#define GH_SIM_H

#include <stdint.h>

#include "gh_common.h"
#include "msg.h"

#define SIM_SOIL_STEP_S 10.0               /* soil integration step, seconds */
#define SIM_MAX_T_S (400.0 * 24.0 * 3600.0) /* refuse absurd times (400 days) */

/* ---- counter-based random numbers (sim_rng.c) ---- */

/* splitmix64 finalizer: a fast 64-bit -> 64-bit scrambling function. */
uint64_t sim_mix64(uint64_t x);

/* Hash of (seed, stream, counter). Same inputs -> same output, always. */
uint64_t sim_hash(uint64_t seed, uint64_t stream, uint64_t counter);

/* Uniform double in [0, 1). */
double sim_uniform(uint64_t seed, uint64_t stream, uint64_t counter);

/* Standard normal (mean 0, std dev 1) via Box-Muller. */
double sim_gauss(uint64_t seed, uint64_t stream, uint64_t counter);

/* Largest x accepted by sim_value_noise: 2^52. Up to here every double has a
 * fractional part that floor() can separate, and the knot index fits in
 * uint64_t, so the conversion is always defined. */
#define SIM_NOISE_X_MAX 4503599627370496.0

/* Smooth random curve in [-1, 1]: random values at integer x ("knots"),
 * cosine-interpolated between them. Valid input is 0 <= x <= SIM_NOISE_X_MAX.
 * Out-of-range input is clamped, never undefined behavior:
 *   NaN, -inf, negative  -> treated as 0
 *   +inf, > max          -> treated as SIM_NOISE_X_MAX */
double sim_value_noise(uint64_t seed, uint64_t stream, double x);

/* ---- scenarios (sim_scenario.c) ---- */

enum sim_scenario {
    SIM_SCN_NORMAL = 0, /* careful owner waters when soil gets low */
    SIM_SCN_DROUGHT = 1,/* nobody waters; soil dries for days     */
    SIM_SCN_COUNT
};

/* Model parameters. Units in names. Get a valid starting point with
 * sim_params_for_scenario(), change what you need, pass it to sim_init(). */
struct sim_params {
    double start_hour;        /* hour of day at t = 0 (0..24)               */
    double t_base_c;          /* daily mean air temperature                 */
    double t_amp_c;           /* day/night swing (peak at 15:00)            */
    double t_weather_c;       /* slow random weather wander, +/-            */
    double rh_base_pct;       /* relative humidity at t_base_c              */
    double lux_max;           /* clear-sky noon light                       */
    double cloud_min;         /* darkest cloud factor (0..1)                */
    double soil_start_pct;    /* soil moisture at t = 0                     */
    double soil_k0_pct_h;     /* base drying rate, %/h                      */
    int watering;             /* 1 = owner waters when soil < trigger       */
    double water_trigger_pct; /* start watering below this                  */
    double water_amount_pct;  /* moisture added by one watering             */
    double water_duration_s;  /* watering spreads over this many seconds    */
    double noise_temp_c;      /* measurement noise std devs                 */
    double noise_rh_pct;
    double noise_lux_frac;    /* lux noise = frac * lux + abs               */
    double noise_lux_abs;
    double noise_soil_pct;
};

/* Generic defaults (these are also the normal scenario's values). */
void sim_params_default(struct sim_params *p);

/* Check that a parameter set is usable. Returns NULL if valid, otherwise a
 * short static message naming the first bad field, e.g.
 * "lux_max must be finite and in [1, 200000]". Rules:
 *   - every value finite (no NaN / inf) and inside a physical range;
 *   - no divisor can be zero (lux_max, water_duration_s > 0);
 *   - air temperature t_base +/- (t_amp + t_weather) stays in -20..50 C;
 *   - with watering on, water_trigger + water_amount <= 100 %. */
const char *sim_params_check(const struct sim_params *p);

/* Name <-> id. Name of an invalid id is "invalid". Lookup returns 0, or -1
 * for an unknown name (*out untouched). */
const char *sim_scenario_name(enum sim_scenario s);
int sim_scenario_lookup(const char *name, enum sim_scenario *out);

/* Fill *p with the defaults for scenario s: sim_params_default() plus the
 * scenario's own values (drought: watering = 0, soil_start_pct = 60).
 * Returns 0, or -1 for an invalid scenario or NULL p (*p untouched). */
int sim_params_for_scenario(enum sim_scenario s, struct sim_params *p);

/* sim_params_check() plus the rules that define the scenario: normal needs
 * watering = 1, drought needs watering = 0. NULL if valid, else a reason. */
const char *sim_params_check_scenario(enum sim_scenario s, const struct sim_params *p);

/* ---- environment model (sim_model.c) ---- */

/* The true (noise-free) environment at one simulated time. */
struct sim_env {
    double t_s;
    double temp_c;
    double rh_pct;
    double lux;
    double soil_pct;
    double vpd_kpa;
};

struct sim {
    enum sim_scenario scenario;
    uint64_t seed;
    struct sim_params p;    /* after scenario overrides                    */
    /* cached soil state: value after soil_step completed steps */
    uint64_t soil_step;
    double soil_pct;
    double water_left_pct;  /* water still to be absorbed (watering active) */
    uint64_t steps_done;    /* total steps ever computed (efficiency check) */
};

#define SIM_EPARAM (-2) /* sim_init: parameters failed sim_params_check() */

/* Set up a simulator. Parameter precedence:
 *   p == NULL  -> sim_params_for_scenario(scenario) is used.
 *   p != NULL  -> *p is used EXACTLY as given; nothing is overwritten. It must
 *                 pass sim_params_check_scenario(), else SIM_EPARAM.
 * Returns 0; -1 if s/scenario is NULL or the scenario name is unknown;
 * SIM_EPARAM if the parameters are invalid (sim_params_check_scenario() gives
 * the reason). *s is untouched on any failure. */
int sim_init(struct sim *s, const char *scenario, uint64_t seed, const struct sim_params *p);

/* Soil drying rate in %/h for the given conditions (>= 0). Exposed so tests
 * and the design doc can show its behavior directly. */
double sim_soil_rate_pct_h(const struct sim_params *p, double temp_c, double rh_pct,
                           double lux, double soil_pct);

/* True environment at t_s seconds of simulated time. 0, or -1 for NULL args
 * or t_s not finite / negative / > SIM_MAX_T_S. Going backwards in time
 * resets the soil cache and recomputes from t = 0 (correct, just slower). */
int sim_truth_at(struct sim *s, double t_s, struct sim_env *out);

/* One SIMULATED measurement of sensor id at t_s: true value + noise, packed
 * with gh_msg_init(out, id, GH_BACKEND_SIM). seq is left 0 and t_sample_ns
 * is set to simulated ns since t = 0; a sensor process overwrites both
 * (seq counter, CLOCK_REALTIME). Noise depends only on (seed, sensor, t_s
 * rounded to the millisecond), never on how often sim_measure is called.
 * Returns 1 if a record was produced, 0 if there is no reading (reserved for
 * the MISSING fault, B1.2), -1 on bad arguments. */
int sim_measure(struct sim *s, enum gh_sensor id, double t_s, struct gh_msg *out);

#endif
