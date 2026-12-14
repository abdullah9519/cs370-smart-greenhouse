/* sup_policy.c - the supervisor's restart policy. Pure: no system calls,
 * time is passed in, so tests drive it with a fake clock. See supervisor.h.
 *
 * Rules (docs/CONTRACT.md, "Supervisor process"):
 *   - shutdown requested by the supervisor          -> STOPPED, never restarted
 *   - exit 2 (configuration error)                  -> FAILED-CONFIG, retry in 300 s
 *   - exit 3 from a sensor (sim timeline exhausted) -> DONE, never restarted
 *   - anything else (exit 0/1/127, any signal, a hung kill) is a death:
 *       more than 5 deaths within 120 s             -> FAILED-BACKOFF, retry every 60 s
 *       otherwise                                   -> BACKOFF 1, 2, 4 ... 60 s
 *   - up 60 s: the backoff resets and the death history is cleared; a run that
 *     started from FAILED-* reports that it recovered. */
#include "supervisor.h"

void sup_policy_init(struct sup_policy *p)
{
    *p = (struct sup_policy){.state = SUP_ST_IDLE,
                             .recovering_from = SUP_ST_IDLE,
                             .backoff_ms = SUP_BACKOFF_MIN_MS};
}

enum sup_outcome sup_classify(enum sup_kind kind, int exited, int code, int requested)
{
    if (requested)
        return SUP_OUT_STOPPED;
    if (exited && code == 2)
        return SUP_OUT_CONFIG;
    if (exited && code == 3 && kind == SUP_KIND_SENSOR)
        return SUP_OUT_DONE;
    return SUP_OUT_DEATH;
}

void sup_policy_started(struct sup_policy *p, uint64_t now_ns)
{
    (void)now_ns;
    if (p->state == SUP_ST_FAILED_BACKOFF || p->state == SUP_ST_FAILED_CONFIG)
        p->recovering_from = p->state;
    p->state = SUP_ST_RUNNING;
    p->stable_done = 0;
}

/* Record a death; return the span (ns) from the oldest death in the ring to
 * this one, and fill the log fields of *d. */
static uint64_t record_death(struct sup_policy *p, uint64_t now_ns, struct sup_decision *d)
{
    const unsigned cap = SUP_STORM_DEATHS + 1;
    p->deaths[p->head] = now_ns;
    p->head = (p->head + 1) % cap;
    if (p->ndeaths < cap)
        p->ndeaths++;
    /* oldest entry: slot 0 until the ring is full, then the one about to be
     * overwritten next */
    uint64_t oldest = p->ndeaths < cap ? p->deaths[0] : p->deaths[p->head];
    d->window_deaths = p->ndeaths;
    d->window_ms = (now_ns - oldest) / 1000000ull;
    return now_ns - oldest;
}

struct sup_decision sup_policy_end(struct sup_policy *p, enum sup_outcome o, uint64_t now_ns)
{
    struct sup_decision d = {0};
    enum sup_state from = p->recovering_from;
    switch (o) {
    case SUP_OUT_STOPPED:
        p->state = SUP_ST_STOPPED;
        break;
    case SUP_OUT_DONE:
        p->state = SUP_ST_DONE;
        break;
    case SUP_OUT_CONFIG:
        p->state = SUP_ST_FAILED_CONFIG;
        d.delay_ms = SUP_FAILED_CONFIG_RETRY_NS / 1000000ull;
        d.entered = from != SUP_ST_FAILED_CONFIG;
        break;
    case SUP_OUT_DEATH:
    default: {
        uint64_t span_ns = record_death(p, now_ns, &d);
        int storm = d.window_deaths > SUP_STORM_DEATHS && span_ns <= SUP_STORM_WINDOW_NS;
        if (storm || from == SUP_ST_FAILED_BACKOFF) {
            p->state = SUP_ST_FAILED_BACKOFF;
            d.delay_ms = SUP_FAILED_BACKOFF_RETRY_NS / 1000000ull;
            d.entered = from != SUP_ST_FAILED_BACKOFF;
        } else {
            p->state = SUP_ST_BACKOFF;
            d.delay_ms = p->backoff_ms;
            p->backoff_ms *= 2;
            if (p->backoff_ms > SUP_BACKOFF_MAX_MS)
                p->backoff_ms = SUP_BACKOFF_MAX_MS;
        }
        break;
    }
    }
    d.state = p->state;
    p->next_start_ns = d.delay_ms ? now_ns + d.delay_ms * 1000000ull : 0;
    return d;
}

enum sup_state sup_policy_stable(struct sup_policy *p, uint64_t started_ns, uint64_t now_ns)
{
    if (p->state != SUP_ST_RUNNING || p->stable_done || now_ns - started_ns < SUP_STABLE_NS)
        return SUP_ST_IDLE;
    p->stable_done = 1;
    p->backoff_ms = SUP_BACKOFF_MIN_MS;
    p->ndeaths = 0;
    p->head = 0;
    enum sup_state from = p->recovering_from;
    p->recovering_from = SUP_ST_IDLE;
    return from;
}

int sup_speed_margin_ok(uint32_t speed, uint64_t hours, uint64_t elapsed_s)
{
    const uint64_t limit_s = SUP_SIM_MARGIN_DAYS * 86400ull;
    if (speed == 0)
        return 0;
    if (hours > SUP_HOURS_MAX || elapsed_s > limit_s) /* also keeps the product small */
        return 0;
    uint64_t wall_s = elapsed_s + hours * 3600ull;
    return (uint64_t)speed * wall_s < limit_s;
}

const char *sup_state_name(enum sup_state s)
{
    switch (s) {
    case SUP_ST_IDLE: return "IDLE";
    case SUP_ST_RUNNING: return "RUNNING";
    case SUP_ST_BACKOFF: return "BACKOFF";
    case SUP_ST_FAILED_BACKOFF: return "FAILED-BACKOFF";
    case SUP_ST_FAILED_CONFIG: return "FAILED-CONFIG";
    case SUP_ST_DONE: return "DONE";
    case SUP_ST_STOPPED: return "STOPPED";
    }
    return "INVALID";
}
