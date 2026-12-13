/* sim_event.c - scheduled events: names, time window, ramp, validation.
 * Pure functions only; adding an event to a simulator (which must also
 * invalidate the soil cache) is in sim_model.c. See sim.h for the rules. */
#include "sim.h"

#include <math.h>
#include <string.h>

/* Stable names: files and logs use these, not the enum numbers. */
static const char *const k_ev_names[SIM_EV_COUNT] = {
    [SIM_EV_HEAT] = "heat",
    [SIM_EV_LOWLIGHT] = "lowlight",
    [SIM_EV_CLEARSKY] = "clearsky",
    [SIM_EV_DRYAIR] = "dryair",
    [SIM_EV_WATER] = "water",
    [SIM_EV_UNPLUG] = "unplug",
    [SIM_EV_MISSING] = "missing",
    [SIM_EV_STUCK] = "stuck",
    [SIM_EV_SPIKE] = "spike",
    [SIM_EV_DRIFT] = "drift",
};

#define T_AIR_MAX_C 50.0   /* hottest air the model allows (VPD validity) */
#define SPIKE_MAX_ABS 1e6  /* largest spike offset: keeps readings finite */
#define DRIFT_MAX_ABS 1e4  /* largest drift per hour: 1e4 * 9600 h ~ 1e8  */

const char *sim_event_name(enum sim_ev_type t)
{
    /* An enum value added without a name reads as "invalid" instead of
     * crashing; the name tests then fail clearly. */
    if ((unsigned)t >= SIM_EV_COUNT || !k_ev_names[t])
        return "invalid";
    return k_ev_names[t];
}

int sim_event_lookup(const char *name, enum sim_ev_type *out)
{
    if (!name || !out)
        return -1;
    for (int i = 0; i < SIM_EV_COUNT; i++) {
        if (k_ev_names[i] && strcmp(name, k_ev_names[i]) == 0) {
            *out = (enum sim_ev_type)i;
            return 0;
        }
    }
    return -1;
}

int sim_event_is_fault(enum sim_ev_type t)
{
    return (unsigned)t < SIM_EV_COUNT && t >= SIM_EV_UNPLUG;
}

int sim_event_active(const struct sim_event *e, double t_s)
{
    return e && t_s >= e->start_s && t_s < e->end_s;
}

/* Only these change the air gradually; everything else is on/off. */
static int is_ramped(enum sim_ev_type t)
{
    return t == SIM_EV_HEAT || t == SIM_EV_LOWLIGHT || t == SIM_EV_CLEARSKY ||
           t == SIM_EV_DRYAIR;
}

double sim_event_ramp(const struct sim_event *e, double t_s)
{
    if (!sim_event_active(e, t_s))
        return 0.0;
    if (!is_ramped(e->type))
        return 1.0; /* e.g. WATER: full strength for the whole window */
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

/* Total heat magnitude active at t: the simulator's heat events plus e. */
static double heat_active_at(const struct sim *s, const struct sim_event *e, double t)
{
    double sum = sim_event_active(e, t) ? e->mag : 0.0;
    for (size_t i = 0; i < s->n_ev; i++)
        if (s->ev[i].type == SIM_EV_HEAT && sim_event_active(&s->ev[i], t))
            sum += s->ev[i].mag;
    return sum;
}

/* Largest total heat active at one time, if e (a heat event) were added.
 * At most 17 x 17 comparisons. */
static double peak_heat(const struct sim *s, const struct sim_event *e)
{
    double peak = heat_active_at(s, e, e->start_s);
    for (size_t i = 0; i < s->n_ev; i++) {
        if (s->ev[i].type != SIM_EV_HEAT)
            continue;
        double h = heat_active_at(s, e, s->ev[i].start_s);
        peak = h > peak ? h : peak;
    }
    return peak;
}

/* 1 if a fault on the same sensor as e overlaps e's window in time.
 * Half-open windows overlap when each starts before the other ends, so
 * [a, b) and [b, c) only touch and do not overlap. */
static int fault_overlaps(const struct sim *s, const struct sim_event *e)
{
    for (size_t i = 0; i < s->n_ev; i++) {
        const struct sim_event *o = &s->ev[i];
        if (sim_event_is_fault(o->type) && o->target == e->target && o->start_s < e->end_s &&
            e->start_s < o->end_s)
            return 1;
    }
    return 0;
}

/* Probability of a per-sample fault: must be in (0, 1]. */
static int valid_prob(double p)
{
    return in_range(p, 0.0, 1.0) && p > 0.0;
}

const char *sim_event_check(const struct sim *s, const struct sim_event *e)
{
    if (!s || !e)
        return "NULL simulator or event";
    if ((unsigned)e->type >= SIM_EV_COUNT)
        return "unknown event type";
    int is_fault = sim_event_is_fault(e->type);
    if (is_fault && (unsigned)e->target >= GH_SENSOR_COUNT)
        return "sensor faults need a target sensor (soil, climate or light)";
    if (!is_fault && e->target != SIM_TARGET_NONE)
        return "environment events must have target SIM_TARGET_NONE";
    if (!isfinite(e->start_s) || !isfinite(e->end_s))
        return "event start_s and end_s must be finite";
    if (!(e->start_s >= 0.0 && e->start_s < e->end_s && e->end_s <= SIM_MAX_T_S))
        return "event needs 0 <= start_s < end_s <= SIM_MAX_T_S";
    if (!is_fault && e->prob != 0.0)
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
    case SIM_EV_UNPLUG:
        if (e->mag != 0.0 || e->prob != 0.0) /* NaN != 0 is true: rejected */
            return "unplug needs mag = 0 and prob = 0";
        break;
    case SIM_EV_STUCK:
        if (e->mag != 0.0 || e->prob != 0.0)
            return "stuck needs mag = 0 and prob = 0";
        break;
    case SIM_EV_MISSING:
        if (e->mag != 0.0)
            return "missing needs mag = 0";
        if (!valid_prob(e->prob))
            return "missing prob (chance a sample is lost) must be in (0, 1]";
        break;
    case SIM_EV_SPIKE:
        if (!in_range(fabs(e->mag), 0.0, SPIKE_MAX_ABS) || e->mag == 0.0)
            return "spike mag must satisfy 0 < |mag| <= 1e6";
        if (!valid_prob(e->prob))
            return "spike prob (chance per sample) must be in (0, 1]";
        break;
    case SIM_EV_DRIFT:
        if (!in_range(fabs(e->mag), 0.0, DRIFT_MAX_ABS) || e->mag == 0.0)
            return "drift mag (rate per hour) must satisfy 0 < |mag| <= 1e4";
        if (e->prob != 0.0)
            return "drift needs prob = 0";
        break;
    default:
        return "unknown event type";
    }

    if (s->n_ev >= SIM_MAX_EVENTS)
        return "event table full (SIM_MAX_EVENTS)";

    /* At most one fault per sensor at any moment, so no priority rules. */
    if (is_fault && fault_overlaps(s, e))
        return "another fault on the same sensor overlaps this window";

    /* Heat headroom: the air must stay <= 50 C at the moment when the most
     * heat is active at once. Each heat event is a block [start, end), so the
     * total only goes UP at some event's start; checking the total at every
     * heat start (including the new event's) finds the peak. Full magnitudes
     * are used (ignoring the ramps), which is the safe side. */
    if (e->type == SIM_EV_HEAT &&
        s->p.t_base_c + s->p.t_amp_c + s->p.t_weather_c + peak_heat(s, e) > T_AIR_MAX_C)
        return "heat events active at the same time would push air above 50 C "
               "(t_base + t_amp + t_weather + heat)";
    return NULL;
}

size_t sim_events(const struct sim *s, const struct sim_event **out)
{
    if (!s || !out)
        return 0;
    *out = s->ev;
    return s->n_ev;
}
