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
 * No heap allocation: struct sim is a plain value the caller owns.
 *
 * The model is SYNTHETIC: it is not calibrated against physical sensors and
 * must never be presented as real measurements.
 *
 * How a sensor worker (B2) is expected to use this API:
 *   1. sim_init(&s, scenario, seed, NULL): the SAME scenario and seed in all
 *      three workers (given by the supervisor), so they share one greenhouse.
 *   2. sim_add_event() for each extra (e.g. CLI-injected) event, in the SAME
 *      order in every worker and after every restart. Results depend on the
 *      insertion order (last-bit floating point). Done in B2 by the shared,
 *      append-only $GH_RUN_DIR/events.txt, read top to bottom, events named
 *      with sim_event_name()/sim_event_lookup(), never by enum number:
 *      see evfile.h and docs/CONTRACT.md §3.
 *   3. Each period: t = simulated seconds since the shared epoch, never going
 *      backwards; rc = sim_measure(&s, my_sensor, t, &m).
 *        rc == 1: set m.seq (counter, +1 per record SENT) and OVERWRITE
 *                 m.t_sample_ns with CLOCK_REALTIME (see the note below),
 *                 then send. m.backend stays SIM, so every consumer labels
 *                 it SIMULATED.
 *        rc == 0: missing sample: send nothing, do not advance seq.
 *        rc <  0: programming error: log it.
 *   A restarted worker repeats steps 1-2 and continues; it gets exactly the
 *   readings the old worker would have produced (including stuck values).
 *
 * Note on timestamps (done in B2): sim_measure() fills m.t_sample_ns with
 *   SIMULATED elapsed time (ns since t = 0), NOT the CLOCK_REALTIME ns that
 *   docs/CONTRACT.md section 1 requires. gh_msg_validate does not check
 *   times, so a record sent without the overwrite would pass but be dated
 *   near 1970. The worker overwrites it before sending
 *   (src/sensors/sensor.c:308), and tests/test_sensor.c:907 checks that the
 *   sent t_sample_ns is CLOCK_REALTIME. */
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
    SIM_SCN_NORMAL = 0,   /* careful owner waters when soil gets low          */
    SIM_SCN_DROUGHT = 1,  /* nobody waters; soil dries for days               */
    SIM_SCN_HEAT = 2,     /* +10 C heat wave on day 2, 09:00-19:00            */
    SIM_SCN_LOWLIGHT = 3, /* light cut to 15 % from day 2 on                  */
    SIM_SCN_OVERWATER = 4,/* extra 40 % waterings every 4 h on day 1          */
    SIM_SCN_COMBINED = 5, /* heat + clear sky + dry air, nobody waters        */
    /* Sensor-fault scenarios: the normal greenhouse (owner waters), plus
     * scheduled faults that change only what a sensor reports. */
    SIM_SCN_DROPOUT = 6,  /* soil sensor unplugged 10 min (20:00 day 1)       */
    SIM_SCN_MISSING = 7,  /* climate samples lost 30 % of the time, 14-16 h   */
    SIM_SCN_STUCK = 8,    /* climate sensor frozen 26-32 h                     */
    SIM_SCN_SPIKE = 9,    /* soil +40 % spikes on ~5 % of samples, 12-36 h    */
    SIM_SCN_DRIFT = 10,   /* soil reading creeps up 1 %/h, 30-54 h            */
    SIM_SCN_RECOVERY = 11,/* light unplugged, soil stuck, climate drifting, one
                           * after another; each recovers                       */
    SIM_SCN_COUNT
};

/* ---- scheduled events (sim_event.c) ----
 * An event changes the simulation during the half-open window
 * [start_s, end_s): active when start_s <= t < end_s, inactive at exactly
 * end_s.
 *
 * Time: start_s/end_s are ELAPSED simulated seconds since t = 0, not clock
 * times. The clock time of t is (start_hour + t / 3600) mod 24, so the
 * built-in scenario windows assume the default start_hour = 0 (t = 0 is
 * midnight, 33 h = 09:00 on day 2). With start_hour = 6 the same windows
 * fall six clock hours later (33 h = 15:00).
 *
 * Ramps: environment events change the TRUE environment smoothly. Their
 * strength ramps 0 -> 1 over the first 30 min (SIM_EV_RAMP_S) and back to 0
 * over the last 30 min; a window shorter than 1 h ramps over half its length
 * so it still reaches full strength in the middle. WATER is not ramped.
 *
 * Overlap: environment events may overlap. Heat offsets add, light/vapor
 * factors multiply, clear sky takes the strongest, water amounts add (soil
 * is clamped to 0..100 = saturated).
 *
 * Order: effects are combined in event-table order (scenario events first,
 * then sim_add_event calls in call order). Floating-point sums can differ in
 * the last bit if that order changes, so bit-identical reproducibility needs
 * the same seed, parameters, events in the same insertion order, platform
 * and build. (Several processes' event lists are kept in step by the shared
 * events file, evfile.h; see also the worker steps at the top.)
 *
 * Sensor-fault events (unplug, missing, stuck, spike, drift) target ONE
 * sensor and change only what that sensor REPORTS, never the true
 * environment. Two faults on the same sensor may not overlap in time, so at
 * most one fault per sensor is active at any moment (no priority rules).
 * Faults on different sensors, and faults during environment events, are
 * allowed. sim_measure applies them (see its comment for what each fault
 * reports); when the window ends the reading is clean again.
 *
 * Events say WHAT happens, never what the analysis should decide. */

enum sim_ev_type {
    /* environment events: change the TRUE environment, target SIM_TARGET_NONE */
    SIM_EV_HEAT = 0,  /* mag = degrees C added to air temperature, (0, 20]     */
    SIM_EV_LOWLIGHT,  /* mag = light factor, [0, 1] (0.15 = 15 % of normal)    */
    SIM_EV_CLEARSKY,  /* clouds removed (cloud factor -> 1); mag must be 0     */
    SIM_EV_DRYAIR,    /* mag = water-vapor factor, [0, 1] (lower RH, more VPD) */
    SIM_EV_WATER,     /* mag = % soil moisture added evenly over the window,
                       * (0, 100]; not ramped                                   */
    /* sensor faults: change only the target sensor's READINGS.
     * Units of mag per target: soil %, climate degrees C (temperature
     * channel), light lux; DRIFT mag is that unit per hour. */
    SIM_EV_UNPLUG,    /* disconnected: no value; mag = 0, prob = 0             */
    SIM_EV_MISSING,   /* sample lost with chance prob in (0, 1]; mag = 0       */
    SIM_EV_STUCK,     /* value frozen at the reading at start_s; mag = prob = 0 */
    SIM_EV_SPIKE,     /* reading + mag with chance prob in (0, 1] per sample;
                       * 0 < |mag| <= 1e6 (the sign is kept)                   */
    SIM_EV_DRIFT,     /* reading + mag * hours since start_s;
                       * 0 < |mag| <= 1e4 per hour; prob = 0                   */
    SIM_EV_COUNT
};

#define SIM_TARGET_NONE GH_SENSOR_COUNT /* environment events have no target */
#define SIM_MAX_EVENTS 16               /* fixed capacity: bounded memory     */
#define SIM_EV_RAMP_S 1800.0            /* 30 min ramp in and out             */

struct sim_event {
    enum sim_ev_type type;
    enum gh_sensor target; /* faults: the sensor; environment: SIM_TARGET_NONE */
    double start_s;        /* window start: elapsed simulated s since t = 0  */
    double end_s;          /* window end (exclusive), same time base         */
    double mag;            /* meaning depends on type (see enum)             */
    double prob;           /* MISSING/SPIKE: chance per sample; otherwise 0  */
};

struct sim; /* defined below */

/* "heat", "lowlight", ..., "unplug", "missing", "stuck", "spike", "drift";
 * "invalid" for an unknown type. These names are stable: files and logs use
 * them instead of the enum numbers, which may change. */
const char *sim_event_name(enum sim_ev_type t);

/* Name -> type (exact, lower case). 0, or -1 if unknown (*out untouched). */
int sim_event_lookup(const char *name, enum sim_ev_type *out);

/* 1 for the sensor-fault types (unplug .. drift), else 0. */
int sim_event_is_fault(enum sim_ev_type t);

/* 1 if t_s is inside [start_s, end_s), else 0. */
int sim_event_active(const struct sim_event *e, double t_s);

/* Strength 0..1 of an event at t_s: 0 outside the window; inside, the 30 min
 * ramp for heat/lowlight/clearsky/dryair, and exactly 1 for WATER (its water
 * is spread evenly over the whole window) and for every fault type (faults
 * switch on and off; they are not ramped). */
double sim_event_ramp(const struct sim_event *e, double t_s);

/* Would e be accepted by sim_add_event(s, e)? NULL if yes, else a reason.
 * Checks, in order:
 *   - known type;
 *   - target: SIM_TARGET_NONE for environment events, a real sensor
 *     (soil/climate/light) for faults;
 *   - finite times with 0 <= start < end <= SIM_MAX_T_S;
 *   - mag and prob in the type's range (see enum sim_ev_type);
 *   - free capacity (SIM_MAX_EVENTS);
 *   - heat headroom: t_base + t_amp + t_weather + the largest total heat
 *     ACTIVE AT THE SAME TIME must stay <= 50 C (the range where VPD is
 *     computed); separate heat waves on different days do not add up;
 *   - faults: no other fault on the same sensor overlaps [start, end)
 *     (windows that only touch, [a, b) and [b, c), do not overlap). */
const char *sim_event_check(const struct sim *s, const struct sim_event *e);

/* Read-only view of the events in effect (for B1.3 ground truth). */
size_t sim_events(const struct sim *s, const struct sim_event **out);

/* Built-in events of a scenario (none for normal/drought). Returns the count
 * and sets *out (NULL and 0 for an invalid scenario). */
size_t sim_scenario_events(enum sim_scenario sc, const struct sim_event **out);

/* Model parameters. Units in names. Get a valid starting point with
 * sim_params_for_scenario(), change what you need, pass it to sim_init(). */
struct sim_params {
    double start_hour;        /* hour of day at t = 0, in [0, 24); 24 is
                               * rejected (use 0 for midnight)              */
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
 * scenario's own values (watering rule; drought starts at 60 % soil).
 * Returns 0, or -1 for an invalid scenario or NULL p (*p untouched). */
int sim_params_for_scenario(enum sim_scenario s, struct sim_params *p);

/* Everything sim_init() checks about the parameters, with a reason:
 *   1. sim_params_check();
 *   2. the rule that defines the scenario: drought and combined need
 *      watering = 0 (nobody waters), all others watering = 1;
 *   3. the scenario's built-in events fit these parameters (sim_event_check,
 *      e.g. heat headroom: a custom t_base_c of 40 is too hot for "heat").
 * NULL if valid (sim_init will accept them), else a reason. */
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
    struct sim_params p;    /* parameters exactly as used                  */
    struct sim_event ev[SIM_MAX_EVENTS]; /* scenario events, then added ones */
    size_t n_ev;
    /* cached soil state: value after soil_step completed steps */
    uint64_t soil_step;
    double soil_pct;
    double water_left_pct;  /* water still to be absorbed (watering active) */
    uint64_t steps_done;    /* total steps ever computed (efficiency check) */
    /* Stuck-soil cache: the TRUE soil at the start of fault event i, computed
     * once when first needed (it is a pure function of the configuration, so
     * any process computes the same value). Cleared when an environment event
     * is added, because that can change past soil. */
    double latch_soil[SIM_MAX_EVENTS];
    unsigned char latch_ok[SIM_MAX_EVENTS];
};

#define SIM_EPARAM (-2) /* parameters or an event failed validation */

/* Set up a simulator and load the scenario's built-in events. Precedence:
 *   p == NULL  -> sim_params_for_scenario(scenario) is used.
 *   p != NULL  -> *p is used EXACTLY as given; nothing is overwritten. It must
 *                 pass sim_params_check_scenario(), else SIM_EPARAM.
 * Returns 0; -1 if s/scenario is NULL or the scenario name is unknown;
 * SIM_EPARAM if the parameters are invalid or a built-in event does not fit
 * them (e.g. a custom t_base_c too hot for the heat wave); in both cases
 * sim_params_check_scenario() gives the reason. *s is untouched on any
 * failure. */
int sim_init(struct sim *s, const char *scenario, uint64_t seed, const struct sim_params *p);

/* Add an event (e.g. a live injection). 0; -1 for NULL arguments;
 * SIM_EPARAM if sim_event_check() rejects it (*s untouched). If an
 * ENVIRONMENT event starts before the cached soil time, the soil cache
 * recomputes from t = 0 on the next query, so results equal a simulator that
 * had the event from the start. A FAULT event never touches the soil cache,
 * because faults do not change the true environment. */
int sim_add_event(struct sim *s, const struct sim_event *e);

/* Soil drying rate in %/h for the given conditions (>= 0). Exposed so tests
 * and the design doc can show its behavior directly. */
double sim_soil_rate_pct_h(const struct sim_params *p, double temp_c, double rh_pct,
                           double lux, double soil_pct);

/* True environment at t_s seconds of simulated time. 0, or -1 for NULL args
 * or t_s not finite / negative / > SIM_MAX_T_S. Going backwards in time
 * resets the soil cache and recomputes from t = 0 (correct, just slower). */
int sim_truth_at(struct sim *s, double t_s, struct sim_env *out);

/* One SIMULATED measurement of sensor id at t_s, packed with
 * gh_msg_init(out, id, GH_BACKEND_SIM). seq is left 0 and t_sample_ns is set
 * to SIMULATED ns since t = 0, NOT CLOCK_REALTIME, so the record does not
 * yet meet docs/CONTRACT.md section 1. The sensor process MUST overwrite
 * both (seq counter, CLOCK_REALTIME) before sending: see the note on
 * timestamps at the top of this file.
 *
 * Clean reading: true value + noise, clamped to the sensor's range (soil and
 * RH 0..100, lux >= 0), like a real sensor saturating. Noise and every random
 * fault decision depend only on (seed, sensor, t_s rounded to the ms), never
 * on how often or in what order sim_measure is called.
 *
 * If a fault on this sensor is active, it is applied AFTER the clamp and is
 * never clamped, so injected faults are not hidden ("main channel" = soil_pct,
 * temp_c for climate, lux):
 *   unplug  -> returns 1, status FAULT, owned fields NaN (sensor says
 *              "no reading"; the worker is alive and still sends it)
 *   missing -> for a hit sample (chance prob): returns 0 = DO NOT SEND;
 *              *out is still a valid FAULT record with NaN fields, never
 *              uninitialized. Other samples: clean, returns 1.
 *   stuck   -> returns 1, status OK, every owned field frozen at the clean
 *              reading of time start_s (climate: T and RH)
 *   spike   -> for a hit sample (chance prob): main channel + mag; may leave
 *              the physical range (soil > 100, lux < 0); status OK
 *   drift   -> main channel + mag * (t_s - start_s) / 3600; status OK
 *
 * Climate faults, per field (current behavior, B1.2b):
 *   unplug           -> temp_c AND rh_pct are both NaN (FAULT record, sent)
 *   missing          -> nothing is sent for a lost sample (rc == 0)
 *   stuck            -> temp_c AND rh_pct are both frozen at start_s
 *   spike / drift    -> temp_c ONLY; rh_pct stays the clean reading
 * So a climate spike or drift makes T and RH inconsistent: in the true model
 * a warmer air mass with the same water vapor has a LOWER RH, but here RH does
 * not react to the faulty T. Implications:
 *   - VPD computed from a faulted record (gh_vpd_kpa(temp_c, rh_pct)) is
 *     wrong: e.g. a +5 C spike at constant RH raises the computed VPD.
 *     Analysis should not trust VPD from a climate reading it suspects.
 *   - The T/RH mismatch is a property of this simulator's fault model, not a
 *     measured property of a real BME280; detection results that rely on it
 *     must say so (EVALUATION limitations).
 *   - There is no humidity-only spike or drift fault yet (postponed in the
 *     B1.2b plan); adding one would be a new feature, not a fix.
 * Every record passes gh_msg_validate (all values stay finite). Faults never
 * change the true environment (sim_truth_at).
 *
 * Returns 1 if a record should be sent, 0 if the sample is missing, -1 on
 * bad arguments (*out untouched). */
int sim_measure(struct sim *s, enum gh_sensor id, double t_s, struct gh_msg *out);

#endif
