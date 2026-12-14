/* areplay.h - gh_analyze: replay a SIMULATED dataset through the real
 * analysis pipeline. Owner: Abdullah (src/analysis/replay.c). Plan: B3.
 *
 * Usage:
 *   gh_analyze --dataset DIR [--out FILE] [--every-s N] [--verbose]
 *   DIR is a gh_simgen dataset (simgen.h). Output goes to FILE (which must
 *   not exist; written as FILE.tmp-<pid>, fsynced, then renamed) or to
 *   stdout. --every-s: a row every N simulated seconds (default 60) plus a
 *   row at every state change. --verbose: log every state change (INFO).
 *   Exit: 0 ok, 1 runtime/I/O failure, 2 usage or bad dataset.
 *
 * No ground truth: the replay opens exactly two files of the dataset,
 * measurements.csv and meta.txt, and from meta.txt it reads only these keys:
 *   format backend speed period_ms_soil period_ms_climate period_ms_light
 *   epoch_real_ns complete
 * (never scenario, events or any truth_* file). So the analysis cannot see
 * labels, and its output can be scored against the truth files fairly (B5).
 *
 * Same code path as the live system: the rows go through analysis_feed,
 * and analysis_tick is called once per wall-clock second of the records'
 * t_sample_ns, as the hub does (~1 Hz). The analysis gets the dataset's
 * backend, speed and periods through analysis_init.
 *
 * Output (CSV, deterministic: the same dataset gives the same bytes):
 *   line 1: "# SIMULATED analysis decisions from gh_analyze ..." comment
 *   line 2: AREPLAY_HEADER
 *   t_sim_ms is simulated time; states are names (OK WATCH ALERT
 *   RECOVERING; sensors UNKNOWN OK SUSPECT ...); conf has 3 decimals;
 *   reasons never contain a comma. */
#ifndef GH_AREPLAY_H
#define GH_AREPLAY_H

#include <stddef.h>
#include <stdint.h>

#define AREPLAY_PATH_MAX 256
#define AREPLAY_HEADER                                                                   \
    "t_sim_ms,t_ns,backend,degraded,"                                                    \
    "soil_drying,soil_drying_conf,soil_drying_degraded,"                                 \
    "heat_stress,heat_stress_conf,heat_stress_degraded,"                                 \
    "sensor_suspect,sensor_suspect_conf,sensor_suspect_degraded,"                        \
    "sensor_soil,sensor_climate,sensor_light,"                                           \
    "soil_drying_reason,heat_stress_reason,sensor_suspect_reason"

struct areplay_cfg {
    char dataset[AREPLAY_PATH_MAX];
    char out[AREPLAY_PATH_MAX]; /* "" = stdout */
    uint32_t every_s;           /* 1..86400, default 60 */
    int verbose;
};

struct areplay_stats {
    uint64_t rows;     /* measurement rows fed           */
    uint64_t ticks;    /* analysis_tick calls            */
    uint64_t out_rows; /* decision rows written          */
    uint32_t speed;    /* from meta.txt                  */
};

void areplay_defaults(struct areplay_cfg *c);

/* 0 = run with *c, 1 = --help, -1 = usage error (reason in err). */
int areplay_parse_args(int argc, char **argv, struct areplay_cfg *c, char *err, size_t errcap);

/* Run the replay. 0; -2 bad dataset or settings (reason in err, nothing
 * written); -1 runtime/I/O failure (logged, reason in err; no partial
 * output file is left behind). st may be NULL. */
int areplay_run(const struct areplay_cfg *c, struct areplay_stats *st, char *err, size_t errcap);

/* The whole process (logging labeled SIMULATED). Returns the exit code. */
int areplay_main(int argc, char **argv);

#endif
