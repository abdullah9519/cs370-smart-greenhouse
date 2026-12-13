/* sim_scenario.c - default model parameters and the built-in scenarios.
 * Each scenario is one row of k_scn: its name, the watering rule that defines
 * it, its starting soil moisture, and its scheduled environment events.
 * Event times are ELAPSED simulated seconds since t = 0. The clock times in
 * the comments below assume the default start_hour = 0 (t = 0 is midnight,
 * so 33 h = 09:00 on day 2); a different start_hour shifts the clock time,
 * not the elapsed time. Heat/lowlight/clearsky/dryair ramp in and out over
 * 30 min (SIM_EV_RAMP_S); water is spread evenly over its window.
 * Sensor-fault scenarios use the normal greenhouse (the owner waters) plus
 * scheduled faults; faults change only what one sensor reports. */
#include "sim.h"

#include <math.h>
#include <string.h>

#define H 3600.0
#define ENV(type, start_s, end_s, mag) {(type), SIM_TARGET_NONE, (start_s), (end_s), (mag), 0.0}
#define FAULT(type, target, start_s, end_s, mag, prob) \
    {(type), (target), (start_s), (end_s), (mag), (prob)}

/* Heat wave: +10 C on day 2, 09:00-19:00. */
static const struct sim_event k_ev_heat[] = {
    ENV(SIM_EV_HEAT, 33 * H, 43 * H, 10.0),
};
/* Light cut to 15 % from day 2 on (e.g. a shade cloth left over the plant). */
static const struct sim_event k_ev_lowlight[] = {
    ENV(SIM_EV_LOWLIGHT, 24 * H, 72 * H, 0.15),
};
/* Over-eager owner: an extra 40 % watering every 4 h on day 1 (5 min each). */
static const struct sim_event k_ev_overwater[] = {
    ENV(SIM_EV_WATER, 8 * H, 8 * H + 300.0, 40.0),
    ENV(SIM_EV_WATER, 12 * H, 12 * H + 300.0, 40.0),
    ENV(SIM_EV_WATER, 16 * H, 16 * H + 300.0, 40.0),
    ENV(SIM_EV_WATER, 20 * H, 20 * H + 300.0, 40.0),
    ENV(SIM_EV_WATER, 24 * H, 24 * H + 300.0, 40.0),
};
/* Combined stress: hot, clear and dry at the same time, day 2 09:00-19:00. */
static const struct sim_event k_ev_combined[] = {
    ENV(SIM_EV_HEAT, 33 * H, 43 * H, 12.0),
    ENV(SIM_EV_CLEARSKY, 33 * H, 43 * H, 0.0),
    ENV(SIM_EV_DRYAIR, 33 * H, 43 * H, 0.6),
};

/* Soil sensor unplugged for ten minutes at 20:00 on day 1 (the assignment's
 * "unplug a sensor for ten minutes", simulated). */
static const struct sim_event k_ev_dropout[] = {
    FAULT(SIM_EV_UNPLUG, GH_SENSOR_SOIL, 20 * H, 20 * H + 600.0, 0.0, 0.0),
};
/* Flaky climate link: 30 % of samples lost, 14:00-16:00 on day 1. */
static const struct sim_event k_ev_missing[] = {
    FAULT(SIM_EV_MISSING, GH_SENSOR_CLIMATE, 14 * H, 16 * H, 0.0, 0.3),
};
/* Climate sensor frozen for six hours, 02:00-08:00 on day 2. */
static const struct sim_event k_ev_stuck[] = {
    FAULT(SIM_EV_STUCK, GH_SENSOR_CLIMATE, 26 * H, 32 * H, 0.0, 0.0),
};
/* Soil sensor glitches: +40 % on about 5 % of samples, 12:00 day 1 to
 * 12:00 day 2 (a jump far larger than the 0.8 % noise). */
static const struct sim_event k_ev_spike[] = {
    FAULT(SIM_EV_SPIKE, GH_SENSOR_SOIL, 12 * H, 36 * H, 40.0, 0.05),
};
/* Soil reading creeps up 1 % per hour for a day (06:00 day 2 to 06:00
 * day 3), so it looks wetter than it is; it is recalibrated at the end. */
static const struct sim_event k_ev_drift[] = {
    FAULT(SIM_EV_DRIFT, GH_SENSOR_SOIL, 30 * H, 54 * H, 1.0, 0.0),
};
/* Three faults, one after another, on three different sensors; each one
 * ends and the sensor recovers. Good for demos and recovery tests. */
static const struct sim_event k_ev_recovery[] = {
    FAULT(SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 10 * H, 10.5 * H, 0.0, 0.0),
    FAULT(SIM_EV_STUCK, GH_SENSOR_SOIL, 20 * H, 26 * H, 0.0, 0.0),
    FAULT(SIM_EV_DRIFT, GH_SENSOR_CLIMATE, 40 * H, 46 * H, 0.5, 0.0),
};

#define N_OF(a) (sizeof(a) / sizeof((a)[0]))

static const struct {
    const char *name;
    int watering;           /* the rule that defines the scenario     */
    const char *rule;       /* message when a caller breaks that rule */
    double soil_start_pct;
    const struct sim_event *ev;
    size_t n_ev;
} k_scn[SIM_SCN_COUNT] = {
    [SIM_SCN_NORMAL] = {"normal", 1, "scenario normal requires watering = 1 (owner waters)", 55.0, NULL, 0},
    [SIM_SCN_DROUGHT] = {"drought", 0, "scenario drought requires watering = 0 (nobody waters)", 60.0, NULL, 0},
    [SIM_SCN_HEAT] = {"heat", 1, "scenario heat requires watering = 1 (owner waters)", 55.0, k_ev_heat, N_OF(k_ev_heat)},
    [SIM_SCN_LOWLIGHT] = {"lowlight", 1, "scenario lowlight requires watering = 1 (owner waters)", 55.0, k_ev_lowlight, N_OF(k_ev_lowlight)},
    [SIM_SCN_OVERWATER] = {"overwater", 1, "scenario overwater requires watering = 1 (owner waters)", 55.0, k_ev_overwater, N_OF(k_ev_overwater)},
    [SIM_SCN_COMBINED] = {"combined", 0, "scenario combined requires watering = 0 (nobody waters)", 55.0, k_ev_combined, N_OF(k_ev_combined)},
    [SIM_SCN_DROPOUT] = {"dropout", 1, "scenario dropout requires watering = 1 (owner waters)", 55.0, k_ev_dropout, N_OF(k_ev_dropout)},
    [SIM_SCN_MISSING] = {"missing", 1, "scenario missing requires watering = 1 (owner waters)", 55.0, k_ev_missing, N_OF(k_ev_missing)},
    [SIM_SCN_STUCK] = {"stuck", 1, "scenario stuck requires watering = 1 (owner waters)", 55.0, k_ev_stuck, N_OF(k_ev_stuck)},
    [SIM_SCN_SPIKE] = {"spike", 1, "scenario spike requires watering = 1 (owner waters)", 55.0, k_ev_spike, N_OF(k_ev_spike)},
    [SIM_SCN_DRIFT] = {"drift", 1, "scenario drift requires watering = 1 (owner waters)", 55.0, k_ev_drift, N_OF(k_ev_drift)},
    [SIM_SCN_RECOVERY] = {"recovery", 1, "scenario recovery requires watering = 1 (owner waters)", 55.0, k_ev_recovery, N_OF(k_ev_recovery)},
};

void sim_params_default(struct sim_params *p)
{
    if (!p)
        return;
    memset(p, 0, sizeof *p);
    p->start_hour = 0.0;         /* t = 0 is midnight                       */
    p->t_base_c = 22.0;
    p->t_amp_c = 4.0;            /* 18 C before dawn, 26 C mid-afternoon    */
    p->t_weather_c = 1.5;
    p->rh_base_pct = 60.0;
    p->lux_max = 20000.0;        /* bright greenhouse / sunny window        */
    p->cloud_min = 0.3;
    p->soil_start_pct = 55.0;
    p->soil_k0_pct_h = 0.8;
    p->watering = 1;
    p->water_trigger_pct = 35.0;
    p->water_amount_pct = 40.0;
    p->water_duration_s = 300.0; /* water soaks in over 5 minutes           */
    p->noise_temp_c = 0.2;
    p->noise_rh_pct = 1.5;
    p->noise_lux_frac = 0.03;
    p->noise_lux_abs = 2.0;
    p->noise_soil_pct = 0.8;
}

static int in_range(double v, double lo, double hi)
{
    return isfinite(v) && v >= lo && v <= hi; /* NaN fails every comparison */
}

/* Return a message naming the field if it is not finite or out of range. */
#define RANGE(field, lo, hi)                                                   \
    do {                                                                       \
        if (!in_range(p->field, lo, hi))                                       \
            return #field " must be finite and in [" #lo ", " #hi "]";         \
    } while (0)

const char *sim_params_check(const struct sim_params *p)
{
    if (!p)
        return "params is NULL";

    /* Each value on its own: finite and physically sensible. */
    RANGE(start_hour, 0, 24);
    if (p->start_hour >= 24.0)
        return "start_hour must be finite and in [0, 24)";
    RANGE(t_base_c, -20, 50);
    RANGE(t_amp_c, 0, 30);
    RANGE(t_weather_c, 0, 20);
    RANGE(rh_base_pct, 1, 100);       /* 0 % would mean no water vapor at all */
    RANGE(lux_max, 1, 200000);        /* > 0: light is divided by lux_max      */
    RANGE(cloud_min, 0, 1);
    RANGE(soil_start_pct, 0, 100);
    RANGE(soil_k0_pct_h, 0, 20);
    if (p->watering != 0 && p->watering != 1)
        return "watering must be 0 or 1";
    RANGE(water_trigger_pct, 0, 100);
    RANGE(water_amount_pct, 0.1, 100);
    RANGE(water_duration_s, 1, 86400); /* > 0: amount is divided by duration */
    RANGE(noise_temp_c, 0, 5);
    RANGE(noise_rh_pct, 0, 20);
    RANGE(noise_lux_frac, 0, 1);
    RANGE(noise_lux_abs, 0, 1000);
    RANGE(noise_soil_pct, 0, 20);

    /* Combinations. */
    double swing = p->t_amp_c + p->t_weather_c;
    if (p->t_base_c - swing < -20.0 || p->t_base_c + swing > 50.0)
        return "t_base_c +/- (t_amp_c + t_weather_c) must stay in [-20, 50]";
    if (p->watering && p->water_trigger_pct + p->water_amount_pct > 100.0)
        return "water_trigger_pct + water_amount_pct must be <= 100 when watering";
    return NULL;
}

const char *sim_scenario_name(enum sim_scenario s)
{
    /* A row left empty (an enum value added without a table entry) reads as
     * "invalid" instead of crashing; the name tests then fail clearly. */
    if ((unsigned)s >= SIM_SCN_COUNT || !k_scn[s].name)
        return "invalid";
    return k_scn[s].name;
}

int sim_scenario_lookup(const char *name, enum sim_scenario *out)
{
    if (!name || !out)
        return -1;
    for (int i = 0; i < SIM_SCN_COUNT; i++) {
        if (k_scn[i].name && strcmp(name, k_scn[i].name) == 0) {
            *out = (enum sim_scenario)i;
            return 0;
        }
    }
    return -1;
}

int sim_params_for_scenario(enum sim_scenario s, struct sim_params *p)
{
    if (!p || (unsigned)s >= SIM_SCN_COUNT)
        return -1;
    sim_params_default(p);
    p->watering = k_scn[s].watering;
    p->soil_start_pct = k_scn[s].soil_start_pct;
    return 0;
}

const char *sim_params_check_scenario(enum sim_scenario s, const struct sim_params *p)
{
    const char *why = sim_params_check(p);
    if (why)
        return why;
    if ((unsigned)s >= SIM_SCN_COUNT)
        return "invalid scenario";
    if (p->watering != k_scn[s].watering)
        return k_scn[s].rule;

    /* The scenario's built-in events must fit these parameters (e.g. the
     * heat wave must not push the air above 50 C). Reuse the exact check
     * sim_add_event() uses, on a scratch simulator that only holds the
     * parameters and the events accepted so far. sim_event_check() never
     * calls back into this function, so there is no recursion. */
    struct sim scratch;
    memset(&scratch, 0, sizeof scratch);
    scratch.p = *p;
    for (size_t i = 0; i < k_scn[s].n_ev; i++) {
        why = sim_event_check(&scratch, &k_scn[s].ev[i]);
        if (why)
            return why;
        scratch.ev[scratch.n_ev++] = k_scn[s].ev[i];
    }
    return NULL;
}

size_t sim_scenario_events(enum sim_scenario sc, const struct sim_event **out)
{
    if (!out)
        return 0;
    if ((unsigned)sc >= SIM_SCN_COUNT) {
        *out = NULL;
        return 0;
    }
    *out = k_scn[sc].ev;
    return k_scn[sc].n_ev;
}
