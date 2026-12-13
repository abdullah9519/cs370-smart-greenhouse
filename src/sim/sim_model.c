/* sim_model.c - the true greenhouse environment and SIMULATED measurements.
 *
 * Air (temperature, humidity, light) is a closed-form function of t.
 * Soil moisture is integrated with a fixed step and cached: see sim.h for why
 * this stays deterministic across restarts and sampling rates. */
#include "sim.h"

#include <math.h>
#include <string.h>

#include "vpd.h"

#define SIM_PI 3.14159265358979323846
#define VPD_REF_KPA 1.0   /* drying-rate reference: "normal" demand */
#define SOIL_REF_PCT 50.0 /* drying rate is quoted at 50% moisture  */

/* Random streams: one per independent random quantity. */
enum {
    STREAM_CLOUD = 1,
    STREAM_WEATHER = 2,
    STREAM_NOISE_SOIL = 10,
    STREAM_NOISE_TEMP = 11,
    STREAM_NOISE_RH = 12,
    STREAM_NOISE_LUX = 13,
    STREAM_MISSING = 20, /* + sensor id: is this sample lost?  */
    STREAM_SPIKE = 30,   /* + sensor id: is this sample a spike? */
};

static double clamp(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int valid_time(double t_s)
{
    return isfinite(t_s) && t_s >= 0.0 && t_s <= SIM_MAX_T_S;
}

static double hour_of_day(const struct sim_params *p, double t_s)
{
    double h = fmod(p->start_hour + t_s / 3600.0, 24.0);
    return h < 0.0 ? h + 24.0 : h;
}

/* Combined strength of the environment events active at t_s. With no active
 * event every value is neutral (0 or 1), and adding 0 / multiplying by 1
 * leaves the B1.1 results bit-for-bit unchanged. */
struct air_effects {
    double heat_c;  /* added to temperature           */
    double light_f; /* multiplies light               */
    double clear;   /* 0..1, pulls the cloud factor to 1 */
    double vapor_f; /* multiplies water vapor (e_a)   */
};

static struct air_effects effects_at(const struct sim *s, double t_s)
{
    struct air_effects fx = {0.0, 1.0, 0.0, 1.0};
    for (size_t i = 0; i < s->n_ev; i++) {
        const struct sim_event *e = &s->ev[i];
        double r = sim_event_ramp(e, t_s);
        if (r <= 0.0)
            continue;
        switch (e->type) {
        case SIM_EV_HEAT: fx.heat_c += e->mag * r; break;
        case SIM_EV_LOWLIGHT: fx.light_f *= 1.0 - (1.0 - e->mag) * r; break;
        case SIM_EV_CLEARSKY: fx.clear = r > fx.clear ? r : fx.clear; break;
        case SIM_EV_DRYAIR: fx.vapor_f *= 1.0 - (1.0 - e->mag) * r; break;
        default: break; /* SIM_EV_WATER acts on the soil, not the air */
        }
    }
    return fx;
}

/* True air conditions at t_s. Pure function of (seed, params, events, t_s). */
static void air_at(const struct sim *s, double t_s, double *temp_c, double *rh_pct, double *lux)
{
    const struct sim_params *p = &s->p;
    double h = hour_of_day(p, t_s);
    double hours = t_s / 3600.0;
    struct air_effects fx = effects_at(s, t_s);

    /* Light: half a sine wave from 06:00 to 18:00, scaled by clouds that
     * drift smoothly from hour to hour (cloud factor in cloud_min..1).
     * Clear sky pulls the cloud factor to 1; low light scales the result
     * (night stays 0 because 0 * factor = 0). */
    double sun = (h > 6.0 && h < 18.0) ? sin(SIM_PI * (h - 6.0) / 12.0) : 0.0;
    double cloud01 = 0.5 * (sim_value_noise(s->seed, STREAM_CLOUD, hours) + 1.0);
    double cloud = p->cloud_min + (1.0 - p->cloud_min) * cloud01;
    cloud += (1.0 - cloud) * fx.clear;
    *lux = p->lux_max * sun * cloud * fx.light_f;

    /* Temperature: daily cosine peaking at 15:00, plus slow weather that
     * changes over ~6 h, plus any heat wave. */
    *temp_c = p->t_base_c + p->t_amp_c * cos(2.0 * SIM_PI * (h - 15.0) / 24.0) +
              p->t_weather_c * sim_value_noise(s->seed, STREAM_WEATHER, hours / 6.0) +
              fx.heat_c;

    /* Humidity: the air holds a fixed amount of water vapor (vapor pressure
     * e_a). Warmer air can hold more, so the same vapor gives lower RH:
     *   RH = 100 * e_a / es(T). Dry air lowers e_a itself. */
    double e_a = p->rh_base_pct / 100.0 * gh_es_kpa(p->t_base_c) * fx.vapor_f;
    *rh_pct = clamp(100.0 * e_a / gh_es_kpa(*temp_c), 5.0, 100.0);
}

double sim_soil_rate_pct_h(const struct sim_params *p, double temp_c, double rh_pct,
                           double lux, double soil_pct)
{
    if (!p || !(soil_pct > 0.0))
        return 0.0;
    double vpd = gh_vpd_kpa(temp_c, rh_pct);
    if (!isfinite(vpd))
        vpd = 0.0;
    double light = p->lux_max > 0.0 ? clamp(lux / p->lux_max, 0.0, 1.0) : 0.0;
    /* rate = k0 * (air demand) * (sun demand) * (how much water is left) */
    return p->soil_k0_pct_h * (0.3 + 0.7 * vpd / VPD_REF_KPA) * (0.5 + 0.5 * light) *
           (soil_pct / SOIL_REF_PCT);
}

static void soil_reset(struct sim *s)
{
    s->soil_step = 0;
    s->soil_pct = s->p.soil_start_pct;
    s->water_left_pct = 0.0;
}

/* Advance the soil state by one fixed step: from step k to k + 1. Step k
 * uses the air at time k * SIM_SOIL_STEP_S (computed from k, never from an
 * accumulated sum), so every simulator replays exactly the same steps. */
static void soil_step_once(struct sim *s)
{
    const struct sim_params *p = &s->p;
    double t = (double)s->soil_step * SIM_SOIL_STEP_S;
    double temp_c, rh_pct, lux;
    air_at(s, t, &temp_c, &rh_pct, &lux);

    double m = s->soil_pct -
               sim_soil_rate_pct_h(p, temp_c, rh_pct, lux, s->soil_pct) * SIM_SOIL_STEP_S / 3600.0;

    /* The owner notices dry soil and pours water; it soaks in over
     * water_duration_s rather than appearing instantly. */
    if (p->watering && s->water_left_pct <= 0.0 && m < p->water_trigger_pct)
        s->water_left_pct = p->water_amount_pct;
    if (s->water_left_pct > 0.0) {
        double per_step = p->water_duration_s > SIM_SOIL_STEP_S
                              ? p->water_amount_pct * SIM_SOIL_STEP_S / p->water_duration_s
                              : p->water_amount_pct;
        double add = s->water_left_pct < per_step ? s->water_left_pct : per_step;
        m += add;
        s->water_left_pct -= add;
        if (s->water_left_pct < 1e-9) /* drop rounding dust */
            s->water_left_pct = 0.0;
    }

    /* Scheduled water events (e.g. overwatering): this step covers the time
     * interval [t, t + step). It receives the event's water in proportion to
     * how much of that interval overlaps the event window, so the total added
     * is exactly mag even for windows shorter than one step. */
    for (size_t i = 0; i < s->n_ev; i++) {
        const struct sim_event *e = &s->ev[i];
        if (e->type != SIM_EV_WATER)
            continue;
        double lo = t > e->start_s ? t : e->start_s;
        double hi = t + SIM_SOIL_STEP_S < e->end_s ? t + SIM_SOIL_STEP_S : e->end_s;
        if (hi > lo)
            m += e->mag * (hi - lo) / (e->end_s - e->start_s);
    }

    s->soil_pct = clamp(m, 0.0, 100.0); /* 100 = saturated; extra water drains */
    s->soil_step++;
    s->steps_done++;
}

/* Bring the cached soil state to the step that contains t_s. Forward moves
 * compute only the missing steps; a backward move restarts from t = 0. */
static void soil_advance_to(struct sim *s, double t_s)
{
    uint64_t target = (uint64_t)floor(t_s / SIM_SOIL_STEP_S);
    if (target < s->soil_step)
        soil_reset(s);
    while (s->soil_step < target)
        soil_step_once(s);
}

int sim_init(struct sim *s, const char *scenario, uint64_t seed, const struct sim_params *p)
{
    if (!s || !scenario)
        return -1;
    enum sim_scenario id;
    if (sim_scenario_lookup(scenario, &id) != 0)
        return -1;
    /* Caller's parameters are used exactly as given (never overwritten), so
     * they are validated as given, before anything else happens. */
    struct sim_params params;
    if (p)
        params = *p;
    else if (sim_params_for_scenario(id, &params) != 0)
        return -1;
    if (sim_params_check_scenario(id, &params) != NULL)
        return SIM_EPARAM;

    /* Build the whole simulator in a local copy and copy it out only at the
     * end, so *s is untouched on any failure. (sim_params_check_scenario
     * already checked the built-in events; the check here is defensive.) */
    struct sim tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.p = params;
    tmp.scenario = id;
    tmp.seed = seed;
    soil_reset(&tmp);
    const struct sim_event *ev = NULL;
    size_t n_ev = sim_scenario_events(id, &ev);
    for (size_t i = 0; i < n_ev; i++)
        if (sim_add_event(&tmp, &ev[i]) != 0)
            return SIM_EPARAM;
    tmp.steps_done = 0;
    *s = tmp;
    return 0;
}

int sim_add_event(struct sim *s, const struct sim_event *e)
{
    if (!s || !e)
        return -1;
    if (sim_event_check(s, e) != NULL)
        return SIM_EPARAM;
    s->ev[s->n_ev++] = *e;
    /* The cached soil state covers [0, soil_step * step). If a new
     * ENVIRONMENT event starts inside that range, the cache no longer matches
     * the new history, so start again from t = 0 on the next query (correct,
     * just slower). Faults only change readings, never the true soil, so
     * they keep the cache. */
    if (!sim_event_is_fault(e->type) && (double)s->soil_step * SIM_SOIL_STEP_S > e->start_s)
        soil_reset(s);
    /* Any environment event may change past soil, so frozen stuck-soil
     * values must be recomputed. */
    if (!sim_event_is_fault(e->type))
        memset(s->latch_ok, 0, sizeof s->latch_ok);
    return 0;
}

int sim_truth_at(struct sim *s, double t_s, struct sim_env *out)
{
    if (!s || !out || !valid_time(t_s))
        return -1;
    air_at(s, t_s, &out->temp_c, &out->rh_pct, &out->lux);
    soil_advance_to(s, t_s);
    out->t_s = t_s;
    out->soil_pct = s->soil_pct;
    out->vpd_kpa = gh_vpd_kpa(out->temp_c, out->rh_pct);
    return 0;
}

/* ---- measurements ---- */

/* Every per-sample random number is keyed by the sample time in ms, not by a
 * call counter, so the same simulated time always gets the same value. */
static uint64_t tick_of(double t_s)
{
    return (uint64_t)llround(t_s * 1000.0);
}

/* Soil sensor output for a given true soil value: noise, then clamp. */
static double soil_reading(const struct sim *s, double soil_true, uint64_t tick)
{
    return clamp(soil_true + s->p.noise_soil_pct * sim_gauss(s->seed, STREAM_NOISE_SOIL, tick),
                 0.0, 100.0);
}

/* Clean reading (no faults): true value + noise, clamped to the sensor's
 * range like a real sensor saturating. Fills the owned fields of *out. */
static void clean_fields(struct sim *s, enum gh_sensor id, double t_s, uint64_t tick,
                         struct gh_msg *out)
{
    const struct sim_params *p = &s->p;
    double temp_c, rh_pct, lux;
    switch (id) {
    case GH_SENSOR_SOIL:
        soil_advance_to(s, t_s);
        out->soil_pct = soil_reading(s, s->soil_pct, tick);
        break;
    case GH_SENSOR_CLIMATE:
        air_at(s, t_s, &temp_c, &rh_pct, &lux);
        out->temp_c = temp_c + p->noise_temp_c * sim_gauss(s->seed, STREAM_NOISE_TEMP, tick);
        out->rh_pct = clamp(rh_pct + p->noise_rh_pct * sim_gauss(s->seed, STREAM_NOISE_RH, tick),
                            0.0, 100.0);
        break;
    default: /* GH_SENSOR_LIGHT (id is checked by the caller) */
        air_at(s, t_s, &temp_c, &rh_pct, &lux);
        out->lux = fmax(0.0, lux + (p->noise_lux_frac * lux + p->noise_lux_abs) *
                                       sim_gauss(s->seed, STREAM_NOISE_LUX, tick));
        break;
    }
}

/* Index of the fault active on sensor id at t_s, or SIM_MAX_EVENTS if none.
 * Faults on one sensor never overlap (sim_event_check), so there is at most
 * one. */
static size_t active_fault(const struct sim *s, enum gh_sensor id, double t_s)
{
    for (size_t i = 0; i < s->n_ev; i++)
        if (sim_event_is_fault(s->ev[i].type) && s->ev[i].target == id &&
            sim_event_active(&s->ev[i], t_s))
            return i;
    return SIM_MAX_EVENTS;
}

/* The field spike and drift act on: soil %, climate temperature, light lux. */
static double *main_channel(struct gh_msg *m)
{
    switch (m->sensor_id) {
    case GH_SENSOR_SOIL: return &m->soil_pct;
    case GH_SENSOR_CLIMATE: return &m->temp_c;
    default: return &m->lux;
    }
}

/* "No reading": FAULT status and every value NaN (allowed by the contract
 * for FAULT records; fields not owned by the sensor are NaN anyway). */
static void set_no_reading(struct gh_msg *m)
{
    m->status = GH_STATUS_FAULT;
    m->soil_pct = m->temp_c = m->rh_pct = m->lux = NAN;
}

/* True soil at the start of stuck fault i, computed once and cached. It is
 * the soil state after floor(start / step) steps from t = 0, so every
 * process gets the same bits. If the real cache has not passed that time
 * yet, just move it forward; otherwise replay on a scratch copy so the real
 * cache (and its work) is kept. */
static double stuck_soil_truth(struct sim *s, size_t i)
{
    if (!s->latch_ok[i]) {
        double t0 = s->ev[i].start_s;
        if ((uint64_t)floor(t0 / SIM_SOIL_STEP_S) >= s->soil_step) {
            soil_advance_to(s, t0);
            s->latch_soil[i] = s->soil_pct;
        } else {
            struct sim scratch = *s;
            soil_reset(&scratch);
            soil_advance_to(&scratch, t0);
            s->latch_soil[i] = scratch.soil_pct;
        }
        s->latch_ok[i] = 1;
    }
    return s->latch_soil[i];
}

/* Stuck: every owned field is the clean reading of time start_s. */
static void apply_stuck(struct sim *s, size_t i, struct gh_msg *out)
{
    double t0 = s->ev[i].start_s;
    uint64_t tick0 = tick_of(t0);
    if (out->sensor_id == GH_SENSOR_SOIL) {
        out->soil_pct = soil_reading(s, stuck_soil_truth(s, i), tick0);
        return;
    }
    struct gh_msg frozen; /* air sensors: a closed-form formula, no cache */
    gh_msg_init(&frozen, out->sensor_id, GH_BACKEND_SIM);
    clean_fields(s, out->sensor_id, t0, tick0, &frozen);
    out->temp_c = frozen.temp_c;
    out->rh_pct = frozen.rh_pct;
    out->lux = frozen.lux;
}

int sim_measure(struct sim *s, enum gh_sensor id, double t_s, struct gh_msg *out)
{
    if (!s || !out || !valid_time(t_s) || (unsigned)id >= GH_SENSOR_COUNT)
        return -1;

    uint64_t tick = tick_of(t_s);
    gh_msg_init(out, id, GH_BACKEND_SIM);
    out->t_sample_ns = (uint64_t)llround(t_s * 1e9);
    clean_fields(s, id, t_s, tick, out);

    /* A fault changes only this reading, after the clamp, and is never
     * clamped itself, so it is not hidden. When its window ends, no fault is
     * found and the clean reading is returned: recovery needs no state. */
    size_t i = active_fault(s, id, t_s);
    if (i == SIM_MAX_EVENTS)
        return 1;
    const struct sim_event *f = &s->ev[i];
    switch (f->type) {
    case SIM_EV_UNPLUG:
        set_no_reading(out);
        return 1; /* the worker still sends it: "sensor has no value" */
    case SIM_EV_MISSING:
        if (sim_uniform(s->seed, STREAM_MISSING + (uint64_t)id, tick) < f->prob) {
            set_no_reading(out); /* defined content, but must not be sent */
            return 0;
        }
        return 1;
    case SIM_EV_STUCK:
        apply_stuck(s, i, out);
        return 1;
    case SIM_EV_SPIKE:
        if (sim_uniform(s->seed, STREAM_SPIKE + (uint64_t)id, tick) < f->prob)
            *main_channel(out) += f->mag;
        return 1;
    case SIM_EV_DRIFT:
        *main_channel(out) += f->mag * (t_s - f->start_s) / 3600.0;
        return 1;
    default:
        return 1;
    }
}
