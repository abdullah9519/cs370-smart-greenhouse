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

/* Run settings (agreed with Awwad, B3). The hub fills them from sim.conf.
 * backend: the run's data source. It labels the report before any record
 *   arrives; afterwards the least real backend seen wins (SIMULATED <
 *   REPLAY < REAL), so data is never labeled more real than it is.
 * speed: simulated seconds per wall second (1 = real time; 1..3600). The
 *   analysis converts elapsed sample time (t_sample_ns) to simulated time
 *   with it: every trend window and dwell time is in simulated time.
 * period_ms: each sensor's WALL-CLOCK sampling period (100..60000 ms), used
 *   for staleness ("no record for 10 periods") and for counting lost
 *   samples. Indexed by enum gh_sensor. */
struct gh_analysis_cfg {
    enum gh_backend backend;
    uint32_t speed;
    uint32_t period_ms[GH_SENSOR_COUNT];
};

/* Reset all state and start with cfg. cfg == NULL means backend SIMULATED,
 * speed 1, periods 5000 (SOIL) / 1000 (CLIMATE) / 1000 (LIGHT) ms. 0 on
 * success; -1 (logged) if a field is out of range, and the analysis is then
 * left uninitialised. Calling it again restarts from nothing. */
int analysis_init(const struct gh_analysis_cfg *cfg);

/* One decoded, validated record. Called once per message received. */
void analysis_feed(const struct gh_msg *m);

/* Process health as seen by hub/supervisor: process died -> FAULT. A
 * restart sends no OK call (CONTRACT section 2): the sensor's health comes
 * from its next records. OK and DEGRADED calls are accepted and ignored. */
void analysis_sensor_health(enum gh_sensor s, enum gh_status st);

/* Advance time-based logic (trends, timeouts, state machines). ~1 Hz. */
void analysis_tick(uint64_t now_ns);

/* Copy the current report into *out. 0 on success, -1 on error. */
int analysis_report(struct gh_report *out);

/* Release all state. Safe to call without a successful init. */
void analysis_free(void);

/* ---------------------------------------------------------------------------
 * B3 additions. All ADDITIVE and optional for the hub: a hub that only uses
 * the six functions above still works.
 * docs/CONTRACT.md section 2 marks them "Proposed (B3), pending Awwad".
 * The decision rules and thresholds are in docs/ANALYSIS.md.
 * Memory: all analysis state is one static struct of fixed size; nothing is
 * ever allocated, so memory use does not depend on how long the system runs.
 * ------------------------------------------------------------------------- */

/* What the analysis currently believes about one sensor's INPUT. */
enum gh_input_state {
    GH_INPUT_UNKNOWN = 0,    /* nothing received yet                          */
    GH_INPUT_OK = 1,
    GH_INPUT_SUSPECT = 2,    /* values arrive but look wrong (see issues)     */
    GH_INPUT_FAULT = 3,      /* the sensor reports FAULT (e.g. unplugged)     */
    GH_INPUT_STALE = 4,      /* no record for 10 periods (at least 10 s)      */
    GH_INPUT_DOWN = 5,       /* the supervisor says the process died          */
    GH_INPUT_RECOVERING = 6, /* problem gone; waiting for enough good samples */
    GH_INPUT_COUNT
};

/* Issue bits (struct gh_sensor_report.issues). ALERT-level issues make the
 * sensor unusable for the environment diagnoses; WATCH-level ones do not. */
enum gh_input_issue {
    GH_ISSUE_FAULT = 1u << 0,        /* ALERT: record status FAULT            */
    GH_ISSUE_DOWN = 1u << 1,         /* ALERT: process died                   */
    GH_ISSUE_STALE = 1u << 2,        /* ALERT: no data                        */
    GH_ISSUE_STUCK = 1u << 3,        /* ALERT: identical readings             */
    GH_ISSUE_DRIFT = 1u << 4,        /* ALERT: slow unphysical trend (90 min) */
    GH_ISSUE_RANGE = 1u << 5,        /* ALERT: 5+ readings out of range       */
    GH_ISSUE_LOSS = 1u << 6,         /* ALERT: >= 50 % of samples lost        */
    GH_ISSUE_DRIFT_WATCH = 1u << 7,  /* WATCH: the same trend, first 30 min   */
    GH_ISSUE_LOSS_WATCH = 1u << 8,   /* WATCH: >= 10 % of samples lost        */
    GH_ISSUE_SPIKES = 1u << 9,       /* WATCH: 2+ isolated spikes in 30 min   */
    GH_ISSUE_STEP = 1u << 10,        /* WATCH: soil fell too fast to be real  */
    GH_ISSUE_DEGRADED = 1u << 11,    /* WATCH: the sensor says DEGRADED       */
};
#define GH_ISSUE_ALERT_MASK 0x7Fu   /* bits 0..6 */

struct gh_sensor_report {
    enum gh_input_state state;
    enum gh_state level;        /* OK / WATCH / ALERT / RECOVERING, as SENSOR_SUSPECT sees it */
    uint32_t issues;            /* enum gh_input_issue bits                  */
    double age_s;               /* wall seconds since the last record (-1: never) */
    double loss;                /* estimated fraction of samples lost, 0..1  */
    uint64_t records;           /* records received                          */
    uint64_t rejected;          /* readings rejected (range or spike)        */
    uint64_t spikes;            /* isolated spikes                           */
    char reason[GH_REASON_MAX]; /* short text, NUL-terminated, no commas     */
};

/* Per-sensor view (for the status file and the CLI). 0, or -1 if out is
 * NULL, s is out of range, or the analysis is not initialised. */
int analysis_sensor_report(enum gh_sensor s, struct gh_sensor_report *out);

/* Cumulative counters since init (for the soak heartbeat). */
struct analysis_stats {
    uint64_t records;                       /* analysis_feed calls with a valid record */
    uint64_t ignored;                       /* NULL / invalid / before init          */
    uint64_t rejected_range;                /* readings out of the sensor's range    */
    uint64_t rejected_spike;                /* readings rejected by the Hampel test  */
    uint64_t spikes;                        /* isolated spikes counted               */
    uint64_t seq_gaps;                      /* records lost in transport (seq jumps) */
    uint64_t restarts;                      /* seq back to 0: new worker process     */
    uint64_t time_regressions;              /* a sensor's time went back > 1 s       */
    uint64_t waterings;                     /* watering events seen in the soil data */
    uint64_t ticks;
    uint64_t episodes[GH_SENSOR_COUNT];     /* times a sensor entered an ALERT-level problem */
    uint64_t recoveries[GH_SENSOR_COUNT];   /* times a sensor became OK again        */
    uint64_t transitions[GH_DIAG_COUNT];    /* diagnosis state changes               */
};

/* 0, or -1 if out is NULL or the analysis is not initialised. */
int analysis_get_stats(struct analysis_stats *out);

/* Stable names for logs, the status file and the CLI. Never NULL;
 * out-of-range values give "INVALID". */
const char *gh_diag_name(enum gh_diag d);           /* "SOIL_DRYING" ...        */
const char *gh_state_name(enum gh_state s);         /* "OK" "WATCH" ...          */
const char *gh_input_state_name(enum gh_input_state s); /* "UNKNOWN" "OK" ...   */

#endif
