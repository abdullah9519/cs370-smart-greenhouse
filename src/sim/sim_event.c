/* sim_event.c - scheduled events: names, time window, ramp, validation.
 * Pure functions only; adding an event to a simulator (which must also
 * invalidate the soil cache) is in sim_model.c. See sim.h for the rules. */
#include "sim.h"

#include <math.h>

static const char *const k_ev_names[SIM_EV_COUNT] = {
    [SIM_EV_HEAT] = "heat",
    [SIM_EV_LOWLIGHT] = "lowlight",
    [SIM_EV_CLEARSKY] = "clearsky",
    [SIM_EV_DRYAIR] = "dryair",
    [SIM_EV_WATER] = "water",
};

#define T_AIR_MAX_C 50.0 /* hottest air the model allows (VPD validity) */

const char *sim_event_name(enum sim_ev_type t)
{
    if ((unsigned)t >= SIM_EV_COUNT)
        return "invalid";
    return k_ev_names[t];
}

int sim_event_active(const struct sim_event *e, double t_s)
{
    return e && t_s >= e->start_s && t_s < e->end_s;
}

double sim_event_ramp(const struct sim_event *e, double t_s)
{
    if (!sim_event_active(e, t_s))
        return 0.0;
    /* Ramp length: 30 min, or half the window if the event is shorter, so
     * every event reaches full strength in its middle. */
    double r = SIM_EV_RAMP_S;
    if (e->end_s - e->start_s < 2.0 * r)
        r = 0.5 * (e->end_s - e->start_s);
    double up = (t_s - e->start_s) / r;
    double down = (e->end_s - t_s) / r;
    up = up < 1.0 ? up : 1.0;
    down = down < 1.0 ? down : 1.0;
    return up * down; /* both are >= 0 inside the window */
}

static int in_range(double v, double lo, double hi)
{
    return isfinite(v) && v >= lo && v <= hi;
}

const char *sim_event_check(const struct sim *s, const struct sim_event *e)
{
    if (!s || !e)
        return "NULL simulator or event";
    if ((unsigned)e->type >= SIM_EV_COUNT)
        return "unknown event type";
    if (e->target != SIM_TARGET_NONE)
        return "environment events must have target SIM_TARGET_NONE";
    if (!isfinite(e->start_s) || !isfinite(e->end_s))
        return "event start_s and end_s must be finite";
    if (!(e->start_s >= 0.0 && e->start_s < e->end_s && e->end_s <= SIM_MAX_T_S))
        return "event needs 0 <= start_s < end_s <= SIM_MAX_T_S";
    if (e->prob != 0.0)
        return "prob must be 0 for environment events";

    switch (e->type) {
    case SIM_EV_HEAT:
        if (!in_range(e->mag, 0.0, 20.0) || e->mag == 0.0)
            return "heat mag must be in (0, 20] degrees C";
        break;
    case SIM_EV_LOWLIGHT:
        if (!in_range(e->mag, 0.0, 1.0))
            return "lowlight mag (light factor) must be in [0, 1]";
        break;
    case SIM_EV_CLEARSKY:
        if (e->mag != 0.0)
            return "clearsky mag must be 0 (unused)";
        break;
    case SIM_EV_DRYAIR:
        if (!in_range(e->mag, 0.0, 1.0))
            return "dryair mag (vapor factor) must be in [0, 1]";
        break;
    case SIM_EV_WATER:
        if (!in_range(e->mag, 0.0, 100.0) || e->mag == 0.0)
            return "water mag must be in (0, 100] %";
        break;
    default:
        return "unknown event type";
    }

    if (s->n_ev >= SIM_MAX_EVENTS)
        return "event table full (SIM_MAX_EVENTS)";

    /* Heat headroom: even if every heat event overlapped, the air must stay
     * <= 50 C. Simple and safe: sum all heat magnitudes. */
    if (e->type == SIM_EV_HEAT) {
        double heat = e->mag;
        for (size_t i = 0; i < s->n_ev; i++)
            if (s->ev[i].type == SIM_EV_HEAT)
                heat += s->ev[i].mag;
        if (s->p.t_base_c + s->p.t_amp_c + s->p.t_weather_c + heat > T_AIR_MAX_C)
            return "heat events would push air above 50 C (t_base + t_amp + t_weather + heat)";
    }
    return NULL;
}

size_t sim_events(const struct sim *s, const struct sim_event **out)
{
    if (!s || !out)
        return 0;
    *out = s->ev;
    return s->n_ev;
}
