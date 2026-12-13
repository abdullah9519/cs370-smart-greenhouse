/* sim_scenario.c - default model parameters and the built-in scenarios.
 * B1.1 has two scenarios: normal and drought. Fault scenarios come in B1.2. */
#include "sim.h"

#include <math.h>
#include <string.h>

static const char *const k_names[SIM_SCN_COUNT] = {
    [SIM_SCN_NORMAL] = "normal",
    [SIM_SCN_DROUGHT] = "drought",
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
    if ((unsigned)s >= SIM_SCN_COUNT)
        return "invalid";
    return k_names[s];
}

int sim_scenario_lookup(const char *name, enum sim_scenario *out)
{
    if (!name || !out)
        return -1;
    for (int i = 0; i < SIM_SCN_COUNT; i++) {
        if (strcmp(name, k_names[i]) == 0) {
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
    switch (s) {
    case SIM_SCN_NORMAL:
        p->watering = 1;          /* careful owner: waters below the trigger */
        break;
    case SIM_SCN_DROUGHT:
        p->watering = 0;          /* owner away: nobody waters              */
        p->soil_start_pct = 60.0; /* starts well watered, then dries        */
        break;
    default:
        break;
    }
    return 0;
}

const char *sim_params_check_scenario(enum sim_scenario s, const struct sim_params *p)
{
    const char *why = sim_params_check(p);
    if (why)
        return why;
    switch (s) {
    case SIM_SCN_NORMAL:
        if (p->watering != 1)
            return "scenario normal requires watering = 1 (owner waters)";
        return NULL;
    case SIM_SCN_DROUGHT:
        if (p->watering != 0)
            return "scenario drought requires watering = 0 (nobody waters)";
        return NULL;
    default:
        return "invalid scenario";
    }
}
