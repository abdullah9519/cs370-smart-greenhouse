/* analysis.c - STUB. Compiles and satisfies include/analysis.h so the hub can
 * be built and tested; contains no decision logic. Owner: Abdullah, who
 * replaces this with the real pipeline. Written by Awwad's session on
 * explicit request (skeleton task). */
#include "analysis.h"

#include <stdio.h>
#include <string.h>

int analysis_init(void)
{
    return 0;
}

void analysis_feed(const struct gh_msg *m)
{
    (void)m;
}

void analysis_sensor_health(enum gh_sensor s, enum gh_status st)
{
    (void)s;
    (void)st;
}

void analysis_tick(uint64_t now_ns)
{
    (void)now_ns;
}

int analysis_report(struct gh_report *out)
{
    if (!out)
        return -1;
    memset(out, 0, sizeof *out);
    for (int i = 0; i < GH_DIAG_COUNT; i++) {
        out->diag[i].state = GH_STATE_OK;
        out->diag[i].confidence = 0.0;
        out->diag[i].degraded = false;
        snprintf(out->diag[i].reason, sizeof out->diag[i].reason,
                 "stub: analysis not implemented");
    }
    out->degraded = false;
    out->backend = GH_BACKEND_SIM;
    return 0;
}

void analysis_free(void)
{
}
