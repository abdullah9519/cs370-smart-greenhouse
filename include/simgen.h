/* simgen.h - gh_simgen: offline generator of SIMULATED datasets with
 * independent ground truth. Owner: Abdullah (src/sim). Plan: B1.3.
 *
 * Why: there is no hardware, so analysis (B3) and evaluation (B5) need
 * labeled data. gh_simgen runs the same simulator as the live sensor workers
 * (B2), on the same sampling grid, as fast as the CPU allows, and writes:
 *   - what the workers would SEND (measurements), and
 *   - what was really TRUE (ground truth), in separate files.
 * Everything it writes is SYNTHESIZED and labeled SIMULATED.
 *
 * Usage:
 *   gh_simgen --scenario NAME --seed N --hours H --out DIR
 *             [--speed S] [--period-soil MS] [--period-climate MS]
 *             [--period-light MS] [--events FILE] [--truth-period-s S]
 *             [--epoch-real-ns NS]
 *   gh_simgen --run-dir RUN --hours H --out DIR [--truth-period-s S]
 *   gh_simgen --list
 *   --hours is SIMULATED hours. --run-dir takes scenario, seed, speed,
 *   periods and epoch_real_ns from RUN/sim.conf and the events from
 *   RUN/events.txt, so the dataset describes that live run.
 *   Exit: 0 ok, 1 runtime/I/O failure, 2 usage or configuration error.
 *
 * Sampling grid (the one the workers use, sensor.c): slot k of sensor i is
 * at simulated time t_ms = k * period_ms[i] * speed, an exact integer, for
 * every k with t_ms < duration. Each sensor has its own struct sim built like
 * a worker's (sim_init(scenario, seed, default parameters), then the extra
 * events in file order), so a measurement row is bit-identical to the record
 * a live worker sends for the same slot, at speed 1 or accelerated.
 *
 * Dataset directory DIR (written as DIR.tmp-<pid>, then renamed: a dataset
 * is complete or absent; DIR must not exist). Every file's first line is a
 * "# SIMULATED ..." comment. Numbers: integers in decimal, doubles with
 * %.17g (they read back bit for bit), "nan" for no value. Names, never enum
 * numbers: SOIL CLIMATE LIGHT, OK DEGRADED FAULT, SIMULATED, unplug ...
 *
 *   measurements.csv   THE ONLY FILE ANALYSIS MAY READ. One row per record a
 *       worker would send, in time order (ties: SOIL, CLIMATE, LIGHT):
 *       t_sim_ms,t_sample_ns,sensor,seq,status,backend,soil_pct,temp_c,rh_pct,lux
 *       seq: per sensor, +1 per record, from 0. A missing sample has NO row
 *       and uses no seq (as in the live system). t_sample_ns is the ideal
 *       wall-clock stamp, epoch_real_ns + t_sim_ms * 1e6 / speed (integer
 *       division). Faults show only as a real sensor would show them: unplug
 *       is status FAULT with nan values; stuck/spike/drift are status OK.
 *   truth_samples.csv  ground truth, one row per slot (missing ones too):
 *       t_sim_ms,sensor,slot,sent,fault,fault_event_id,
 *       true_soil_pct,true_temp_c,true_rh_pct,true_lux
 *       sent: 1 if a measurement row exists for this slot, 0 if the sample
 *       was missing. fault: the fault active on this sensor ([start, end)),
 *       or "none"; fault_event_id: its event_id, or -1.
 *   truth_events.csv   every event in effect:
 *       event_id,source,kind,type,target,start_s,end_s,mag,prob,ramp_s,in_dataset
 *       source: scenario | events; kind: env | fault; target: none or a
 *       sensor; ramp_s: ramp length for heat/lowlight/clearsky/dryair, else 0;
 *       in_dataset: 1 if the window starts before the end of the dataset.
 *   truth_env.csv      the true environment on a fixed grid:
 *       t_sim_ms,temp_c,rh_pct,lux,soil_pct,vpd_kpa,active_env
 *       active_env: environment events active at t, joined by ';', or none.
 *   events.txt         the extra events that were applied, canonical lines
 *       (evfile_format_line); pass it back with --events to regenerate.
 *   meta.txt           key=value: labels, every setting and model parameter,
 *       event and row counts, CRC-32 and size of every other file, platform,
 *       compiler, a reproduce= command; the last line is complete=1.
 *
 * Ground truth comes from a separate truth simulator (sim_truth_at) and the
 * event table, never from the measurements; truth options never change
 * measurements.csv. Events say what happened, not what to decide.
 *
 * Bounded memory: one streaming pass, fixed-size state, no heap in the
 * generator (stdio buffers only). Output is capped at SIMGEN_MAX_ROWS rows
 * in total, checked before anything is written. Bit-identical output needs
 * the same build and platform (recorded in meta.txt). */
#ifndef GH_SIMGEN_H
#define GH_SIMGEN_H

#include <stddef.h>
#include <stdint.h>

#include "gh_common.h"
#include "msg.h"
#include "simconf.h"

#define SIMGEN_PATH_MAX 256
#define SIMGEN_OUT_MAX 200                 /* room for ".tmp-<pid>/<file>"     */
#define SIMGEN_MAX_ROWS 20000000ull        /* all files together               */
#define SIMGEN_TRUTH_PERIOD_DEFAULT_MS 60000u
#define SIMGEN_TRUTH_PERIOD_MIN_MS 1000u
#define SIMGEN_TRUTH_PERIOD_MAX_MS 86400000u
#define SIMGEN_FORMAT "gh-simgen-dataset-v1"
#define SIMGEN_MEAS_HEADER \
    "t_sim_ms,t_sample_ns,sensor,seq,status,backend,soil_pct,temp_c,rh_pct,lux"
#define SIMGEN_ROW_MAX 512                 /* longest row, with '\n' and NUL   */

enum simgen_mode {
    SIMGEN_MODE_OFFLINE = 0, /* --scenario/--seed (+ optional --events)     */
    SIMGEN_MODE_RUN_DIR = 1  /* --run-dir: settings from sim.conf           */
};

enum simgen_exit {
    SIMGEN_EXIT_OK = 0,
    SIMGEN_EXIT_FAILURE = 1, /* runtime / I/O failure                        */
    SIMGEN_EXIT_USAGE = 2    /* usage or configuration error                 */
};

struct simgen_cfg {
    enum simgen_mode mode;
    char scenario[SIMCONF_SCENARIO_MAX + 1];
    uint64_t seed;
    uint32_t speed;                       /* simulated s per wall s, 1..3600 */
    uint32_t period_ms[GH_SENSOR_COUNT];  /* wall-clock sampling periods     */
    uint64_t duration_ms;                 /* simulated duration              */
    uint64_t truth_period_ms;             /* truth_env.csv grid              */
    uint64_t epoch_real_ns;               /* labels t_sample_ns only         */
    char events_path[SIMGEN_PATH_MAX];    /* "" = no extra events            */
    char run_dir[SIMGEN_PATH_MAX];        /* RUN_DIR mode only               */
    char out_dir[SIMGEN_PATH_MAX];
};

struct simgen_stats {
    uint64_t slots[GH_SENSOR_COUNT];   /* slots in the dataset per sensor     */
    uint64_t records[GH_SENSOR_COUNT]; /* measurement rows per sensor         */
    uint64_t missing[GH_SENSOR_COUNT]; /* missing samples per sensor          */
    uint64_t rows_meas, rows_missing, rows_truth_samples, rows_truth_env, rows_truth_events;
    uint64_t events_scenario, events_extra, events_invalid, events_rejected;
};

/* Defaults: offline, speed 1, periods 5000/1000/1000 ms, truth period 60 s,
 * epoch 0; scenario, seed, duration and out are unset (must be given). */
void simgen_defaults(struct simgen_cfg *c);

/* Parse argv (argv[0] is the program name). Returns 0 = run with *c,
 * 1 = --list or --help was asked for, -1 = usage error (reason in err).
 * Only syntax and single-value ranges here; simgen_check does the rest. */
int simgen_parse_args(int argc, char **argv, struct simgen_cfg *c, char *err, size_t errcap);

/* NULL if *c can be generated as given, else a short static reason. In
 * RUN_DIR mode only the run-dir-independent fields are checked; the rest is
 * checked again after sim.conf is loaded. Includes the SIMGEN_MAX_ROWS cap. */
const char *simgen_check(const struct simgen_cfg *c);

/* Total rows (all files) the dataset for *c would have, or UINT64_MAX if a
 * period is 0 (invalid). Used for the cap. */
uint64_t simgen_estimate_rows(const struct simgen_cfg *c);

/* Write the dataset. 0; -2 configuration error (reason in err, nothing
 * written); -1 runtime/I/O failure (logged; reason in err). After a -1 no
 * file or tmp directory is left behind, with one exception: if the dataset
 * was already renamed into place and only the final fsync of its parent
 * directory failed, the complete dataset stays (err says so). st may be
 * NULL. */
int simgen_generate(const struct simgen_cfg *c, struct simgen_stats *st, char *err, size_t errcap);

/* One measurements.csv row for a record (ending in '\n'). Returns the
 * length, or -1 if the record is not a valid SIMULATED record or buf is too
 * small. */
int simgen_format_meas_row(uint64_t t_sim_ms, const struct gh_msg *m, char *buf, size_t cap);

/* Strict reader for one measurements.csv row (without '\n'; a trailing '\r'
 * is refused): exactly 10 fields, plain decimal integers, a known sensor and
 * status, backend SIMULATED, finite numbers or "nan", and the record must
 * pass gh_msg_validate. 0, or -1 with *why set (*out untouched). For B3/B5. */
int simgen_parse_meas_row(const char *line, size_t len, uint64_t *t_sim_ms, struct gh_msg *out,
                          const char **why);

/* The whole process: logging labeled SIMULATED, arguments, --list, generate.
 * Returns an enum simgen_exit value. gh_simgen's main() only calls this. */
int simgen_main(int argc, char **argv);

#endif
