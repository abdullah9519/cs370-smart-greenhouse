/* sensor.h - one simulated sensor worker process (SOIL, CLIMATE or LIGHT).
 * Owner: Abdullah (src/sensors). Plan: B2. Contract: docs/CONTRACT.md §1, §3.
 *
 * Every reading this worker produces is SYNTHESIZED by the simulator: the
 * records carry backend = GH_BACKEND_SIM and every log line is labeled
 * [SIMULATED]. Nothing here talks to hardware.
 *
 * Process:  gh_sensor <SOIL|CLIMATE|LIGHT>   (exact upper case, as everywhere)
 *   env GH_RUN_DIR       run directory (default ./run)
 *   env GH_HEARTBEAT_FD  optional: write end of a pipe from the supervisor
 *   reads  $GH_RUN_DIR/sim.conf (once), $GH_RUN_DIR/events.txt (polled)
 *   sends  64-byte gh_msg records to $GH_RUN_DIR/hub.sock
 *   logs   $GH_RUN_DIR/logs/sensor-<soil|climate|light>.log
 *   exit   0 clean (SIGTERM/SIGINT, or supervisor gone), 1 runtime failure,
 *          2 configuration error, 3 simulated timeline exhausted
 *
 * Time. Three clocks are kept apart:
 *   - CLOCK_MONOTONIC schedules. Slot k of this sensor is due at
 *     epoch_mono_ns + k * period. A worker samples the latest due slot and
 *     never bursts to catch up; a restarted worker continues on the same grid
 *     (a restart exactly on a deadline samples that slot; slots that fell
 *     due while no worker ran are lost, and show as time gaps). The epoch
 *     may lie up to SENSOR_EPOCH_FUTURE_MAX_NS in the future (synchronised
 *     start): until then the worker only heartbeats.
 *   - Simulated time is k * period_ms * speed milliseconds, an exact integer,
 *     so the same simulated instant gives the same reading in every worker,
 *     at any period and after any restart.
 *   - CLOCK_REALTIME only labels the record (t_sample_ns, as the contract
 *     says). It never drives scheduling or the simulation.
 *
 * Liveness is separate from measurement. At every loop wake, and at least
 * once a second, the worker writes one byte to the heartbeat pipe, whatever
 * the sensor reports: an unplugged sensor still sends FAULT records, and a
 * "missing" sample sends nothing, but the heartbeat goes on. So a supervisor
 * that watches the heartbeat restarts only a worker whose loop is stuck;
 * whether the SENSOR is healthy is in the records' status, not in liveness.
 *
 * Supervisor gone. A supervised worker (GH_HEARTBEAT_FD set) stops (exit 0)
 * when either (a) the heartbeat write fails with EPIPE, which needs every
 * copy of the pipe's read end other than the supervisor's to be closed
 * (pipe2(O_CLOEXEC) in the supervisor, only the write end kept across exec
 * in the worker), or (b) its parent process changes (getppid() differs from
 * the one seen at startup), which also catches a supervisor that leaked the
 * read end. (b) requires the supervisor to fork+exec the worker directly.
 * Manual runs (no GH_HEARTBEAT_FD) are not supervised and check neither.
 *
 * seq: +1 per record produced; a reconnect to the hub keeps it, a worker
 * restart resets it to 0. Records queued in a worker that is killed are lost
 * and leave no gap in seq (see uplink.h for what a send guarantees).
 *
 * The core (sensor_open/tick/close) never blocks and takes the clock values
 * as arguments, so tests can drive it with a fake clock. sensor_run is the
 * real loop around it; sensor_main is the whole process. */
#ifndef GH_SENSOR_H
#define GH_SENSOR_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "evfile.h"
#include "gh_common.h"
#include "sim.h"
#include "simconf.h"
#include "uplink.h"

#define SENSOR_PATH_MAX 200
#define SENSOR_HB_INTERVAL_NS 1000000000ull          /* heartbeat at least every 1 s */
#define SENSOR_STATS_INTERVAL_NS 600000000000ull     /* stats line every 10 min      */
#define SENSOR_SKIP_LOG_NS 60000000000ull            /* skipped-slot WARN at most 1/min */
#define SENSOR_ERR_LOG_NS 60000000000ull             /* repeated ERRORs at most 1/min   */
#define SENSOR_EPOCH_FUTURE_MAX_NS 60000000000ull    /* epoch may be <= 60 s ahead      */
#define SENSOR_EPOCH_SKEW_WARN_NS 300000000000ull    /* epochs disagree > 5 min: WARN   */

enum sensor_exit {
    SENSOR_EXIT_OK = 0,       /* clean shutdown                              */
    SENSOR_EXIT_FAILURE = 1,  /* unexpected runtime failure: restart          */
    SENSOR_EXIT_CONFIG = 2,   /* bad argv/env/sim.conf: do not restart in a loop */
    SENSOR_EXIT_SIM_DONE = 3  /* simulated time passed SIM_MAX_T_S           */
};

/* sensor_tick results below zero */
#define SENSOR_TICK_DONE (-1) /* simulated timeline exhausted                */
#define SENSOR_TICK_STOP (-2) /* supervisor is gone (EPIPE or parent changed) */
#define SENSOR_TICK_CONFIG (-3) /* events.txt header refused: exit 2      */

struct sensor_cfg {
    enum gh_sensor sensor;
    char run_dir[SENSOR_PATH_MAX];
    struct simconf conf;
    int hb_fd;                  /* heartbeat pipe write end, or -1 (none)  */
    pid_t parent_pid;           /* stop if getppid() changes; 0 = no check */
    uint64_t stats_interval_ns; /* 0 = SENSOR_STATS_INTERVAL_NS            */
};

struct sensor_stats {
    uint64_t slots;          /* slots sampled                                 */
    uint64_t records;        /* records produced (== next seq)                */
    uint64_t missing;        /* samples the simulator marked missing          */
    uint64_t slots_skipped;  /* slots passed over because the worker was late */
    uint64_t measure_errors; /* sim_measure < 0 (programming error)           */
    uint64_t encode_errors;  /* gh_msg_encode refused a record                */
    uint64_t heartbeats;     /* heartbeat bytes written                       */
    uint64_t heartbeat_busy; /* heartbeat pipe full (EAGAIN)                  */
    uint64_t rebuilds;       /* simulator rebuilt after events.txt rewrite    */
    uint64_t stats_lines;    /* periodic stats lines logged                   */
};

struct sensor {
    struct sensor_cfg cfg;
    struct sim sim;
    struct evfile ev;
    struct uplink up;
    uint64_t period_ns;      /* wall-clock period                            */
    uint64_t step_ms;        /* simulated ms per slot = period_ms * speed    */
    int started;             /* first tick at or after the epoch done        */
    int have_first;          /* first_mono_ns recorded                       */
    uint64_t first_mono_ns;  /* first tick: the moment this worker came up   */
    uint64_t next_slot;      /* next slot to sample                          */
    uint64_t seq;            /* next record's seq                            */
    uint64_t next_hb_ns, next_stats_ns;
    int have_status;         /* a record was produced since start            */
    enum gh_status last_status;
    uint64_t missing_run;    /* consecutive missing samples right now        */
    double missing_from_s, missing_to_s;
    int has_fault;           /* an injected fault is active on this sensor   */
    struct sim_event fault;  /* ... this one                                 */
    int skip_logged;
    uint64_t skip_log_ns, skips_unlogged;
    int hb_err_logged;
    int err_logged;          /* rate limit for repeated measure/encode ERRORs */
    uint64_t err_log_ns, errs_suppressed;
    struct sensor_stats st;
};

/* Build the worker: simulator from sim.conf's scenario and seed plus every
 * line of events.txt, uplink to hub.sock (not connected yet). No clock is
 * read. 0, or -1 with a reason in err (configuration problem). */
int sensor_open(struct sensor *s, const struct sensor_cfg *cfg, char *err, size_t errcap);

/* Do everything that is due at (mono_ns, real_ns): heartbeat, read new
 * events, sample the latest due slot, send, stats. Never blocks. Returns the
 * CLOCK_MONOTONIC time to call again, or SENSOR_TICK_DONE / SENSOR_TICK_STOP. */
int64_t sensor_tick(struct sensor *s, uint64_t mono_ns, uint64_t real_ns);

/* Flush and close the uplink, close the heartbeat pipe, log final stats. */
void sensor_close(struct sensor *s, const char *why);

/* The real loop: tick, then sleep in pselect() until the next wake or a
 * signal sets *stop. Signals that set *stop must be blocked by the caller
 * outside this call (pselect unblocks them only while waiting, so none is
 * missed). Returns an enum sensor_exit value. */
int sensor_run(struct sensor *s, volatile sig_atomic_t *stop);

/* The whole process (argv, env, logging, sim.conf, signals, loop). Returns
 * the exit code. gh_sensor's main() only calls this. */
int sensor_main(int argc, char **argv);

#endif
