/* analysis.h - API between the hub (caller) and the analysis pipeline.
 * Owner: Abdullah (src/analysis). Contract: docs/CONTRACT.md section 2.
 *
 * Threading: all functions are called from the hub's single thread. The
 * implementation keeps its own state; no function blocks or does I/O other
 * than logging. */
#ifndef GH_ANALYSIS_H
#define GH_ANALYSIS_H

#include <stdbool.h>
#include <stdint.h>

#include "gh_common.h"
#include "msg.h"

/* Conditions the analysis can diagnose. Exact list agreed with Abdullah's
 * analysis plan; changing it is a contract change. */
enum gh_diag {
    GH_DIAG_SOIL_DRYING = 0,   /* soil losing moisture, weighted by heat/light  */
    GH_DIAG_HEAT_STRESS = 1,   /* high temp / low humidity under strong light   */
    GH_DIAG_SENSOR_SUSPECT = 2,/* readings implausible or inconsistent          */
    GH_DIAG_COUNT
};

/* Per-diagnosis state machine state. */
enum gh_state {
    GH_STATE_OK = 0,
    GH_STATE_WATCH = 1,      /* trending toward a problem             */
    GH_STATE_ALERT = 2,      /* user should act                       */
    GH_STATE_RECOVERING = 3, /* was ALERT, conditions improving       */
    GH_STATE_COUNT
};

#define GH_REASON_MAX 96

struct gh_diag_report {
    enum gh_state state;
    double confidence;          /* 0.0 .. 1.0                                   */
    bool degraded;              /* computed from missing/suspect inputs         */
    char reason[GH_REASON_MAX]; /* short NUL-terminated human-readable text     */
};

struct gh_report {
    uint64_t generated_ns;                     /* CLOCK_REALTIME of last tick */
    struct gh_diag_report diag[GH_DIAG_COUNT]; /* indexed by enum gh_diag     */
    bool degraded;            /* any input sensor not OK / any diag degraded  */
    enum gh_backend backend;  /* data source; anything but REAL is labeled    */
};

/* Allocate/reset state. 0 on success, -1 on failure (logged). */
int analysis_init(void);

/* One decoded, validated record. Called once per message received. */
void analysis_feed(const struct gh_msg *m);

/* Sensor health as seen by hub/supervisor (e.g. process died -> FAULT,
 * restarted -> OK). Called on change. */
void analysis_sensor_health(enum gh_sensor s, enum gh_status st);

/* Advance time-based logic (trends, timeouts, state machines). ~1 Hz. */
void analysis_tick(uint64_t now_ns);

/* Copy the current report into *out. 0 on success, -1 on error. */
int analysis_report(struct gh_report *out);

/* Release all state. Safe to call without a successful init. */
void analysis_free(void);

#endif
