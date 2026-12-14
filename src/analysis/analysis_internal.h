/* analysis_internal.h - thresholds and state shared by the analysis files
 * (analysis.c, inputs.c, diagnose.c). Not part of the hub contract.
 * Owner: Abdullah. The reasons for every number are in docs/ANALYSIS.md.
 *
 * Time units: names ending in _S are SIMULATED seconds (they scale with the
 * run's speed); names ending in _WALL_S are wall-clock seconds. */
#ifndef GH_ANALYSIS_INTERNAL_H
#define GH_ANALYSIS_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "analysis.h"
#include "astats.h"

/* ======================= THRESHOLDS (one table) ========================= */

/* -- input checks (stage 1) -- */
#define TH_SOIL_MIN 0.0          /* soil moisture range, %                  */
#define TH_SOIL_MAX 100.0
#define TH_TEMP_MIN (-40.0)      /* BME280 operating range, C               */
#define TH_TEMP_MAX 85.0
#define TH_RH_MIN 0.0
#define TH_RH_MAX 100.0
#define TH_LUX_MIN 0.0
#define TH_LUX_MAX 200000.0      /* above full sunlight (~120 000 lux)      */
#define TH_RANGE_RUN 5           /* this many out-of-range in a row: ALERT  */

#define TH_HAMPEL_SOIL 5.0       /* spike floors: 5-10x the sensor noise    */
#define TH_HAMPEL_TEMP 2.0
#define TH_HAMPEL_RH 8.0
#define TH_HAMPEL_LUX_FRAC 0.3   /* lux floor = frac * |median| + abs       */
#define TH_HAMPEL_LUX_ABS 50.0
#define TH_SPIKE_WINDOW_S 1800.0 /* isolated spikes counted over 30 min     */
#define TH_SPIKE_WIN_READINGS 12.0 /* ... and at least 12 readings (speed > 60) */
#define TH_SPIKE_COUNT 2         /* this many in the window: WATCH          */
#define TH_DWELL_READINGS 2.0    /* every dwell spans >= 2 readings of the
                                  * input it is about (speed 200: soil every
                                  * 1000 simulated s)                       */
#define TH_SPIKE_RETURN_FRAC 0.5 /* a spike must come back: the next reading
                                  * within half the jump of the old median  */

#define TH_STUCK_SAMPLES 12      /* identical readings in a row ...         */
#define TH_STUCK_S 600.0         /* ... spanning at least 10 min: ALERT     */
#define TH_STUCK_EPS 1e-9        /* "identical" (relative); REAL hw needs the ADC step */
#define TH_STUCK_SOIL_LO 0.5     /* saturated values may legitimately repeat */
#define TH_STUCK_SOIL_HI 99.5
#define TH_STUCK_RH_HI 99.5
#define TH_STUCK_LUX_LO 5.0      /* night: light is ~0                      */

#define AN_SPEED_TESTED_MAX 200u /* speeds 1..200 are tested (docs/ANALYSIS.md
                                  * section 9); above: allowed, WARN at init */
#define TH_STALE_PERIODS 10      /* no record for 10 periods ...            */
#define TH_STALE_MIN_WALL_S 10.0 /* ... and at least 10 s: STALE (ALERT)    */
#define TH_STARTUP_GRACE_WALL_S 60.0 /* PROPOSED, pending Awwad: a sensor never
                                      * seen since init is UNKNOWN (not STALE)
                                      * for max(10 periods, 60 s + 1 period):
                                      * the sim epoch may lead by 60 s and the
                                      * workers' connect backoff reaches 5 s */

#define TH_LOSS_BETA (1.0 / 50.0)
#define TH_LOSS_WATCH 0.10       /* enter / exit (hysteresis)               */
#define TH_LOSS_WATCH_EXIT 0.05
#define TH_LOSS_ALERT 0.50
#define TH_LOSS_ALERT_EXIT 0.30

#define TH_SOIL_STEP_PCT 5.0     /* soil falls more than this ...           */
#define TH_SOIL_STEP_WIN_S 600.0 /* ... within 10 min: not physical: WATCH  */
#define TH_SOIL_STEP_HOLD_S 1800.0
#define TH_WATER_RISE_PCT 2.0    /* median soil rises more than this in 10 min:
                                  * watered (median noise ~0.3 %: > 6 SD) */
#define TH_WATER_WIN_S 600.0     /* (at least 2.5 soil readings, see below) */
#define TH_EVENT_WIN_READINGS 2.5
#define TH_WATER_REPEAT_S 900.0  /* one watering event per 15 min           */

#define TH_DRIFT_SOIL_PCT_H 0.2  /* soil rising this fast, steadily: drift  */
#define TH_DRIFT_SOIL_EXIT_PCT_H 0.1
#define TH_DRIFT_SOIL_WIN_S 10800.0  /* 3 h regression                      */
#define TH_DRIFT_SOIL_SPAN_S 3600.0  /* needs at least 1 h of data          */
#define TH_DRIFT_WIN_READINGS 30.0   /* window and span hold at least 30 and */
#define TH_DRIFT_SPAN_READINGS 10.0  /* 10 soil readings (speed > 72 only)   */
#define TH_DRIFT_SOIL_BLACKOUT_S 7200.0 /* not within 2 h of a watering     */
#define TH_DRIFT_SOIL_SAT_PCT 95.0   /* sensor clips at 100: no trend above */
#define TH_DRIFT_DEW_C_H 0.25    /* dew point rising this fast: T drift     */
#define TH_DRIFT_DEW_EXIT_C_H 0.10
#define TH_DRIFT_DEW_WIN_S 7200.0    /* 2 h regression                      */
#define TH_DRIFT_DEW_SPAN_S 3600.0
#define TH_DRIFT_MIN_POINTS 6
#define TH_DRIFT_SIG 4.0         /* and >= 4 standard errors of the slope:
                                  * with few readings (high speed) noise
                                  * alone fakes a slope. 4, not 3: the test
                                  * runs once per reading (~860 times in
                                  * 72 h at speed 60); one-sided 3 sigma
                                  * (0.13 %) still fired on flat soil      */
#define TH_DRIFT_HALF_FRAC 0.5   /* climate: each half of the window must rise
                                  * at least this share of the whole-window
                                  * rate (a ramp, not a step)               */
#define TH_DRIFT_WATCH_S 1800.0  /* condition held 30 min: WATCH            */
#define TH_DRIFT_ALERT_S 5400.0  /* held 90 min: ALERT                      */

#define TH_RECOVER_SAMPLES 10    /* after a problem: this many good samples */
#define TH_RECOVER_S 120.0       /* ... over at least 2 min before OK       */
#define TH_TIME_BACK_WALL_S 1.0  /* a sensor's time going back more: reset  */

/* -- features (stage 2) -- */
#define TH_BUCKET_S 60.0         /* series bucket: 1 simulated minute       */
#define TH_TAU_AIR_S 300.0       /* EWMA time constants                     */
#define TH_TAU_SOIL_S 600.0
#define TH_LEAF_C_PER_LUX (2.0 / 20000.0) /* sunlit leaf warmer than air    */
#define TH_LEAF_SUN_CAP 1.5      /* at most 1.5 * 20000 lux -> +3 C         */
#define TH_SOIL_SLOPE_WIN_S 7200.0 /* drying-rate regression: 2 h          */
#define TH_SOIL_SLOPE_SPAN_S 1800.0
#define TH_SOIL_SLOPE_POINTS 6
#define TH_SOIL_SLOPE_MAX_SE_H 0.35 /* and the rate is used only once it is
                                     * known to +-0.25 %/h (1 standard error):
                                     * 30 min of data at speed 10 is only 36
                                     * readings, SE ~0.9 %/h                */
#define TH_SOIL_SLOPE_READINGS 30.0 /* the 2 h window holds >= 30 readings:
                                     * at speed 200 7 readings doubled the
                                     * rate by noise (speed > 75 only)      */

/* -- HEAT_STRESS (stage 3) -- */
#define TH_HEAT_WATCH_LEAF_C 30.0
#define TH_HEAT_WATCH_VPD 2.6
#define TH_HEAT_WATCH_EXIT_LEAF_C 29.0
#define TH_HEAT_WATCH_EXIT_VPD 2.3
#define TH_HEAT_ALERT_LEAF_C 32.0    /* hot AND dry air ...                 */
#define TH_HEAT_ALERT_VPD 3.0
#define TH_HEAT_ALERT_EXIT_LEAF_C 31.0
#define TH_HEAT_ALERT_EXIT_VPD 2.7
#define TH_HEAT_EXTREME_C 35.0       /* ... or extreme heat on its own      */
#define TH_HEAT_EXTREME_EXIT_C 34.0
#define TH_HEAT_ENTER_S 600.0
#define TH_HEAT_EXIT_S 900.0
#define TH_HEAT_CLEAR_S 1800.0
#define TH_HOLD_DECAY_S 1800.0       /* confidence of a held state decays over 30 min */

/* -- SOIL_DRYING (stage 3) -- */
#define TH_SOIL_WATCH_PCT 40.0
#define TH_SOIL_WATCH_EXIT_PCT 42.0
#define TH_SOIL_WATCH_HOURS 12.0     /* projected time to critical          */
#define TH_SOIL_WATCH_EXIT_HOURS 18.0
#define TH_SOIL_CRIT_PCT 30.0
#define TH_SOIL_CRIT_EXIT_PCT 33.0
#define TH_SOIL_LOW_PCT 35.0         /* low soil + high demand: ALERT       */
#define TH_SOIL_LOW_EXIT_PCT 38.0
#define TH_DEMAND_VPD 2.0            /* high evaporative demand             */
#define TH_DEMAND_LUX 10000.0
#define TH_SOIL_FALLING_PCT_H (-0.05) /* slope below this counts as falling */
#define TH_SOIL_ENTER_S 600.0
#define TH_SOIL_EXIT_S 600.0
#define TH_SOIL_CLEAR_S 1800.0
#define TH_SOIL_EXTRAP_MAX_S 43200.0 /* dead reckoning for at most 12 h     */

/* -- quality factors for confidence -- */
#define Q_RECOVERING 0.8
#define Q_WATCH_ISSUE 0.8
#define Q_NO_LIGHT 0.7
#define Q_NO_DEMAND 0.85
#define Q_NO_SLOPE 0.8
#define Q_HOLD_MIN 0.1

/* ============================ STATE ===================================== */

#define AN_MAX_CH 2 /* SOIL: soil; CLIMATE: temp, rh; LIGHT: lux */

struct an_sensor {
    enum gh_sensor id;
    unsigned nch;
    uint32_t period_ms;

    /* arrival */
    bool seen;
    bool down;                 /* supervisor: process died             */
    uint64_t last_rx_ns;       /* t_sample_ns of the last record       */
    double last_rx_t;          /* the same in simulated seconds         */
    bool have_seq;
    uint64_t last_seq;
    enum gh_status last_status;
    uint64_t records;

    /* stage-1 checks */
    struct as_window win[AN_MAX_CH];
    bool prev_accepted;        /* the previous record was accepted      */
    bool spike_pending;        /* previous record rejected after an accepted one */
    double spike_pending_t;
    double spike_med[AN_MAX_CH]; /* median before that rejection          */
    double spike_dev[AN_MAX_CH]; /* how far the rejected reading jumped   */
    bool have_last_rej;        /* the previous reading was a rejected jump */
    double last_rej[AN_MAX_CH];
    bool in_doubt;             /* ... and is not confirmed or refuted yet   */
    bool have_shift_ref;       /* soil: median before a run of rejections */
    double shift_ref;
    double spike_t[8];         /* times of the last isolated spikes     */
    unsigned spike_n, spike_next;
    unsigned range_run;
    uint64_t rejected, spikes;
    double stuck_val[AN_MAX_CH];
    unsigned stuck_n;
    double stuck_t0;
    bool stuck;
    struct as_loss loss;
    bool loss_watch, loss_alert;
    double drift_since;        /* drift condition true since (NaN: false) */
    double drift_rate;         /* last measured rate (%/h or C/h)       */
    bool drift_watch, drift_alert;
    double step_until;         /* soil step WATCH until this time        */
    double step_size;
    double last_water_t;

    /* recovery */
    uint32_t issues;           /* current issue bits                     */
    bool in_episode;           /* an ALERT-level problem is active       */
    double episode_t0;
    uint32_t episode_issues;   /* what the problem was (for the log)     */
    bool recovering;
    unsigned good_n;
    double good_t0;
    enum gh_input_state state;
    enum gh_state level;

    /* stage-2 features (accepted samples only) */
    double val[AN_MAX_CH];     /* last accepted (filtered) value         */
    double val_t;              /* its simulated time                     */
    bool have_val;
    struct as_ewma ew[AN_MAX_CH];
    struct as_series series;   /* trend: SOIL raw soil %; CLIMATE dew point C */
    bool have_bucket;
    int64_t last_bucket;       /* series bucket of the last sample        */
    bool slope_ok;             /* SOIL drying rate (2 h regression),      */
    double slope_h;            /* recomputed once per bucket, in %/h      */
    unsigned warn_n;           /* WARNs logged for this sensor (rate limit) */
};

struct an_diag {
    struct as_fsm fsm;
    struct gh_diag_report rep;
};

struct an_state {
    bool ready;
    struct gh_analysis_cfg cfg;
    bool have_t0;
    uint64_t t0_ns;            /* first time seen (record or tick)       */
    uint64_t now_ns;           /* last tick                              */
    double now_t;              /* last tick in simulated seconds          */
    bool ticked;
    enum gh_backend backend;   /* least real of the configured and seen   */
    struct an_sensor sens[GH_SENSOR_COUNT];

    /* shared features for the diagnoses, recomputed every tick */
    bool climate_ok, light_ok, soil_ok;
    double air_c, rh, lux, leaf_c, leaf_vpd;

    /* soil events (watering, step): medians of the last 9 readings, which
     * hide the noise; the trend uses the raw readings (independent noise,
     * so the slope's standard error is valid) */
    struct as_series soil_med;

    /* soil dead reckoning */
    bool soil_have_last;
    double soil_last_level, soil_last_slope_h, soil_last_t;
    bool soil_last_slope_ok;

    struct an_diag diag[GH_DIAG_COUNT];
    struct analysis_stats stats;
};

/* The one global state (static storage, fixed size; analysis.c). */
extern struct an_state g_an;

/* Simulated seconds of a CLOCK_REALTIME stamp: (t_ns - t0) * speed / 1e9. */
double an_sim_t(uint64_t t_ns);

/* inputs.c */
void in_reset(struct an_sensor *s, enum gh_sensor id, uint32_t period_ms);
void in_feed(const struct gh_msg *m);
void in_health(enum gh_sensor id, enum gh_status st);
void in_tick(void);
const char *in_reason(const struct an_sensor *s, char *buf, size_t cap);
bool in_usable(const struct an_sensor *s);
double in_quality(const struct an_sensor *s);

/* diagnose.c */
void dg_tick(void);

/* analysis.c: bounded, comma-free text into a reason buffer. */
void an_reason(char *dst, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

#endif
