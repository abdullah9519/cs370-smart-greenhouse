/* analysis.c - the analysis API (include/analysis.h, CONTRACT section 2):
 * argument checks, the time base, the report, names and counters. The work
 * is done in inputs.c (stage 1: can each reading be trusted?) and
 * diagnose.c (stages 2-3: features and the three diagnoses).
 * Owner: Abdullah. Design and thresholds: docs/ANALYSIS.md.
 *
 * Memory: all state is the one static struct below (fixed size, about
 * 26 KB, logged at init). Nothing is allocated, so a 48-hour run uses the
 * same memory as a 1-minute one. */
#include "analysis.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "analysis_internal.h"
#include "log.h"

struct an_state g_an;

double an_sim_t(uint64_t t_ns)
{
    int64_t d = (int64_t)(t_ns - g_an.t0_ns);
    return (double)d * (double)g_an.cfg.speed / 1e9;
}

void an_reason(char *dst, size_t cap, const char *fmt, ...)
{
    if (!dst || cap == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    if (n < 0)
        dst[0] = '\0';
    for (char *p = dst; *p; p++)
        if (*p == ',') /* reasons go into CSV and key=value files */
            *p = ';';
}

/* ------------------------------------------------------------ lifecycle */

static const struct gh_analysis_cfg k_default_cfg = {
    GH_BACKEND_SIM, 1, {5000, 1000, 1000} /* the sim.conf defaults */
};

int analysis_init(const struct gh_analysis_cfg *cfg)
{
    const struct gh_analysis_cfg *c = cfg ? cfg : &k_default_cfg;
    g_an.ready = false; /* a refused config leaves the analysis unusable */
    if ((unsigned)c->backend >= GH_BACKEND_COUNT) {
        LOG_ERROR("analysis: init: bad backend %d", (int)c->backend);
        return -1;
    }
    if (c->speed < 1 || c->speed > 3600) {
        LOG_ERROR("analysis: init: bad speed %u (1..3600)", c->speed);
        return -1;
    }
    for (int k = 0; k < GH_SENSOR_COUNT; k++) {
        if (c->period_ms[k] < 100 || c->period_ms[k] > 60000) {
            LOG_ERROR("analysis: init: bad period_ms for %s: %u (100..60000)",
                      gh_sensor_name((enum gh_sensor)k), c->period_ms[k]);
            return -1;
        }
    }
    memset(&g_an, 0, sizeof g_an);
    g_an.cfg = *c;
    g_an.backend = c->backend; /* until records say otherwise (never more real) */
    for (int k = 0; k < GH_SENSOR_COUNT; k++)
        in_reset(&g_an.sens[k], (enum gh_sensor)k, c->period_ms[k]);
    as_series_init(&g_an.soil_med, TH_BUCKET_S);
    for (int d = 0; d < GH_DIAG_COUNT; d++) {
        as_fsm_reset(&g_an.diag[d].fsm);
        struct gh_diag_report *r = &g_an.diag[d].rep;
        r->state = GH_STATE_OK;
        r->confidence = 0.0;
        r->degraded = true;
        snprintf(r->reason, sizeof r->reason, "waiting for data");
    }
    g_an.ready = true;
    LOG_INFO("analysis: init %s speed %u periods soil %u climate %u light %u ms "
             "(%zu bytes static state)",
             gh_backend_name(c->backend), c->speed, c->period_ms[GH_SENSOR_SOIL],
             c->period_ms[GH_SENSOR_CLIMATE], c->period_ms[GH_SENSOR_LIGHT], sizeof g_an);
    if (c->speed > AN_SPEED_TESTED_MAX)
        LOG_WARN("analysis: speed %u is above the tested range 1..%u: soil decisions "
                 "rest on few readings (%s data)",
                 c->speed, AN_SPEED_TESTED_MAX, gh_backend_name(c->backend));
    return 0;
}

void analysis_free(void)
{
    if (g_an.ready)
        LOG_INFO("analysis: stop after %llu records %llu ticks (%s data)",
                 (unsigned long long)g_an.stats.records, (unsigned long long)g_an.stats.ticks,
                 gh_backend_name(g_an.backend));
    memset(&g_an, 0, sizeof g_an);
}

/* ------------------------------------------------------------- the calls */

void analysis_feed(const struct gh_msg *m)
{
    if (!g_an.ready)
        return;
    if (!m || gh_msg_validate(m) != GH_MSG_OK) {
        g_an.stats.ignored++;
        return;
    }
    /* the least real source seen labels everything: SIM < REPLAY < REAL */
    if (m->backend < g_an.backend)
        g_an.backend = m->backend;
    if (!g_an.have_t0) {
        g_an.t0_ns = m->t_sample_ns;
        g_an.have_t0 = true;
    }
    g_an.stats.records++;
    in_feed(m);
}

void analysis_sensor_health(enum gh_sensor s, enum gh_status st)
{
    if (!g_an.ready || (unsigned)s >= GH_SENSOR_COUNT || (unsigned)st >= GH_STATUS_COUNT)
        return;
    in_health(s, st);
}

void analysis_tick(uint64_t now_ns)
{
    if (!g_an.ready)
        return;
    if (!g_an.have_t0) {
        g_an.t0_ns = now_ns;
        g_an.have_t0 = true;
    }
    g_an.now_ns = now_ns;
    g_an.now_t = an_sim_t(now_ns);
    g_an.ticked = true;
    g_an.stats.ticks++;
    in_tick();
    dg_tick();
}

int analysis_report(struct gh_report *out)
{
    if (!out || !g_an.ready)
        return -1;
    memset(out, 0, sizeof *out);
    out->generated_ns = g_an.now_ns;
    out->backend = g_an.backend;
    bool degraded = false;
    for (int d = 0; d < GH_DIAG_COUNT; d++) {
        out->diag[d] = g_an.diag[d].rep;
        degraded |= out->diag[d].degraded;
    }
    for (int k = 0; k < GH_SENSOR_COUNT; k++)
        degraded |= g_an.sens[k].state != GH_INPUT_OK;
    out->degraded = degraded;
    return 0;
}

int analysis_sensor_report(enum gh_sensor s, struct gh_sensor_report *out)
{
    if (!out || !g_an.ready || (unsigned)s >= GH_SENSOR_COUNT)
        return -1;
    const struct an_sensor *x = &g_an.sens[s];
    memset(out, 0, sizeof *out);
    out->state = x->state;
    out->level = x->level;
    out->issues = x->issues;
    out->age_s = !x->seen ? -1.0
                 : g_an.now_ns > x->last_rx_ns ? (double)(g_an.now_ns - x->last_rx_ns) / 1e9
                                               : 0.0;
    out->loss = x->loss.rate;
    out->records = x->records;
    out->rejected = x->rejected;
    out->spikes = x->spikes;
    in_reason(x, out->reason, sizeof out->reason);
    return 0;
}

int analysis_get_stats(struct analysis_stats *out)
{
    if (!out || !g_an.ready)
        return -1;
    *out = g_an.stats;
    return 0;
}

/* ----------------------------------------------------------------- names */

const char *gh_diag_name(enum gh_diag d)
{
    static const char *const n[GH_DIAG_COUNT] = {"SOIL_DRYING", "HEAT_STRESS", "SENSOR_SUSPECT"};
    return (unsigned)d < GH_DIAG_COUNT ? n[d] : "INVALID";
}

const char *gh_state_name(enum gh_state s)
{
    static const char *const n[GH_STATE_COUNT] = {"OK", "WATCH", "ALERT", "RECOVERING"};
    return (unsigned)s < GH_STATE_COUNT ? n[s] : "INVALID";
}

const char *gh_input_state_name(enum gh_input_state s)
{
    static const char *const n[GH_INPUT_COUNT] = {"UNKNOWN", "OK",   "SUSPECT",   "FAULT",
                                                  "STALE",   "DOWN", "RECOVERING"};
    return (unsigned)s < GH_INPUT_COUNT ? n[s] : "INVALID";
}
