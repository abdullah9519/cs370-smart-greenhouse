/* hub_health.c - per-sensor health and staleness (CONTRACT §2). Pure: the
 * time is an argument, nothing is logged here. See hub.h. */
#include "hub.h"

#include <string.h>

uint64_t hub_stale_ms(uint32_t period_ms, uint32_t stale_min_ms)
{
    uint64_t three = (uint64_t)HUB_STALE_FACTOR * period_ms;
    return three > stale_min_ms ? three : stale_min_ms;
}

void hub_health_init(struct hub_health *h, uint32_t period_ms, uint32_t stale_min_ms,
                     uint64_t now_mono_ns)
{
    memset(h, 0, sizeof *h);
    h->stale_ms = hub_stale_ms(period_ms, stale_min_ms);
    h->ref_ns = now_mono_ns; /* a sensor that never sends also goes stale */
    h->last_status = HUB_HEALTH_UNKNOWN;
    h->eff = HUB_HEALTH_UNKNOWN;
}

/* Worst of the newest record's status and staleness (stale = at least
 * DEGRADED). UNKNOWN only while neither has happened. */
static int effective(const struct hub_health *h)
{
    if (h->last_status == HUB_HEALTH_UNKNOWN)
        return h->stale ? (int)GH_STATUS_DEGRADED : HUB_HEALTH_UNKNOWN;
    int e = h->last_status;
    if (h->stale && e < (int)GH_STATUS_DEGRADED)
        e = (int)GH_STATUS_DEGRADED;
    return e;
}

static void settle(struct hub_health *h, struct hub_hev *ev)
{
    ev->prev = h->eff;
    int e = effective(h);
    ev->changed = e != h->eff;
    h->eff = e;
}

struct hub_hev hub_health_record(struct hub_health *h, enum gh_status st, uint64_t now_mono_ns)
{
    struct hub_hev ev;
    memset(&ev, 0, sizeof ev);
    if (h->stale) {
        ev.recovered = 1;
        ev.silent_ms = now_mono_ns > h->ref_ns ? (now_mono_ns - h->ref_ns) / 1000000ull : 0;
        h->stale = 0;
    }
    h->have_data = 1;
    h->ref_ns = now_mono_ns;
    h->last_status = (int)st;
    settle(h, &ev);
    return ev;
}

struct hub_hev hub_health_check(struct hub_health *h, uint64_t now_mono_ns)
{
    struct hub_hev ev;
    memset(&ev, 0, sizeof ev);
    uint64_t silent = now_mono_ns > h->ref_ns ? (now_mono_ns - h->ref_ns) / 1000000ull : 0;
    if (!h->stale && silent > h->stale_ms) {
        h->stale = 1;
        h->stale_events++;
        ev.went_stale = 1;
        ev.silent_ms = silent;
    }
    settle(h, &ev);
    return ev;
}

const char *hub_health_name(int eff)
{
    switch (eff) {
    case GH_STATUS_OK: return "OK";
    case GH_STATUS_DEGRADED: return "DEGRADED";
    case GH_STATUS_FAULT: return "FAULT";
    default: return "UNKNOWN";
    }
}
