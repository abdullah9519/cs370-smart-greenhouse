/* hub.h - the hub process (gh_hub): receives sensor records, stores them,
 * feeds the analysis, tracks sensor health, writes the status file.
 * Owner: Awwad (src/hub). Contract: docs/CONTRACT.md §1, §2, §3, §5.
 *
 * The parts declared here are split so that the protocol and health logic
 * are pure (no system calls, time passed in) and unit-testable:
 *   hub_conn.c    per-connection packet checks: decode, sensor binding, seq
 *   hub_health.c  per-sensor health/staleness state machine
 * The process itself (sockets, store, status file, loop) builds on them. */
#ifndef GH_HUB_H
#define GH_HUB_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "analysis.h"
#include "gh_common.h"
#include "msg.h"
#include "simconf.h"
#include "store.h"

#define HUB_MAX_CONNS 32               /* connection table size                  */
#define HUB_DRAIN_MAX 64               /* packets read per connection per wake   */
#define HUB_STALE_FACTOR 3u            /* stale after 3 periods without data ... */
#define HUB_STALE_MIN_MS_DEFAULT 10000u /* ... but never sooner than this         */
#define HUB_STALE_MIN_MS_MAX 3600000u   /* GH_HUB_STALE_MIN_MS upper bound        */

/* ------------------------------------------------------------ connections */

/* Counters for one sensor, summed over all its connections. */
struct hub_sensor_counters {
    uint64_t connections;     /* connections bound to this sensor           */
    uint64_t records;         /* valid records received                     */
    uint64_t seq_gaps;        /* gaps in seq within one connection          */
    uint64_t records_lost;    /* records missing in those gaps              */
    uint64_t seq_regress;     /* seq went backwards within one connection   */
    uint64_t protocol_errors; /* a record for another sensor (conn closed)  */
    uint64_t decode_errors;   /* sum of decode_err[]                        */
    uint64_t decode_err[GH_MSG_E_COUNT]; /* by -gh_msg_decode() code        */
};

struct hub_counters {
    struct hub_sensor_counters s[GH_SENSOR_COUNT];
    /* decode failures on a connection that has not sent a valid record yet */
    uint64_t unidentified_decode_errors;
    uint64_t unidentified_decode_err[GH_MSG_E_COUNT];
};

/* One accepted connection. Every piece of seq state is kept HERE, never per
 * sensor: during a worker restart the old worker's connection may still be
 * draining while the new one starts, and both carry the same sensor_id. */
struct hub_conn {
    int fd;              /* -1 = free slot                                  */
    pid_t pid;           /* SO_PEERCRED; 0 if unknown                       */
    int sensor;          /* -1 until the first valid record binds it        */
    int have_seq;
    uint64_t next_seq;   /* expected seq of the next record                 */
    uint64_t records, gaps, lost, regress, decode_errors;
    uint64_t opened_mono_ns;
};

enum hub_pkt_result {
    HUB_PKT_VALID = 0, /* decoded and accepted: *out is the record           */
    HUB_PKT_BAD = 1,   /* failed gh_msg_decode: counted, dropped             */
    HUB_PKT_PROTO = 2  /* valid record for another sensor: counted, dropped;
                        * the caller must close the connection              */
};

struct hub_pkt_info {
    int decode_rc;       /* gh_msg_decode result (HUB_PKT_BAD)              */
    int first;           /* this record bound the connection to its sensor  */
    int wrong_sensor;    /* sensor_id of the offending record (HUB_PKT_PROTO) */
    uint64_t gap;        /* records missing before this one (0 = none)      */
    int regress;         /* seq went backwards                              */
};

/* Reset a slot to "free". */
void hub_conn_reset(struct hub_conn *c);

/* Start using a slot for a newly accepted connection. */
void hub_conn_open(struct hub_conn *c, int fd, pid_t pid, uint64_t now_mono_ns);

/* Check one received packet (len = its real length) on connection c and
 * update c and k. Returns enum hub_pkt_result; *out is valid only for
 * HUB_PKT_VALID (and holds the offending record for HUB_PKT_PROTO). */
int hub_conn_packet(struct hub_conn *c, struct hub_counters *k, const uint8_t *buf, size_t len,
                    struct gh_msg *out, struct hub_pkt_info *pi);

/* ----------------------------------------------------------------- health */

/* Health of one sensor as the hub sees it (CONTRACT §2): the status of its
 * newest record, made at least DEGRADED while its data is stale. A new
 * connection or worker never changes it by itself; only records and time
 * do. The hub cannot see worker heartbeats, so silence is reported as
 * staleness only; whether a worker is hung is the supervisor's decision. */
#define HUB_HEALTH_UNKNOWN (-1)

struct hub_health {
    uint64_t stale_ms;    /* max(3 x period, floor)                          */
    uint64_t ref_ns;      /* last record received, or hub start if none yet  */
    int have_data;
    int last_status;      /* status of the newest record, or -1              */
    int stale;
    int eff;              /* effective state: enum gh_status or UNKNOWN      */
    uint64_t stale_events;
};

/* What one update changed. */
struct hub_hev {
    int changed;          /* eff changed: report it to the analysis          */
    int prev;             /* eff before                                      */
    int went_stale;       /* staleness began now                             */
    int recovered;        /* data arrived while stale                        */
    uint64_t silent_ms;   /* went_stale/recovered: time since ref_ns         */
};

uint64_t hub_stale_ms(uint32_t period_ms, uint32_t stale_min_ms);

void hub_health_init(struct hub_health *h, uint32_t period_ms, uint32_t stale_min_ms,
                     uint64_t now_mono_ns);

/* A valid record with this status arrived at now. */
struct hub_hev hub_health_record(struct hub_health *h, enum gh_status st, uint64_t now_mono_ns);

/* Time passes (called each tick): staleness begins when no record came for
 * more than stale_ms. */
struct hub_hev hub_health_check(struct hub_health *h, uint64_t now_mono_ns);

/* "OK", "DEGRADED", "FAULT" or "UNKNOWN". */
const char *hub_health_name(int eff);

/* ------------------------------------------------------------------ store */

/* The hub's use of the store (CONTRACT §5, invariant 6): a FAILED store is
 * closed and reopened with backoff 1, 2, 4 ... 30 s while the hub keeps
 * running without storage and counts what it drops. One "STORE DEGRADED"
 * line per outage, one "STORE RECOVERED" line when it ends. Time is passed
 * in (CLOCK_MONOTONIC ns). */
#define HUB_PATH_MAX 200
#define HUB_STORE_BACKOFF_MIN_MS 1000u
#define HUB_STORE_BACKOFF_MAX_MS 30000u
#define HUB_STORE_SUMMARY_NS 60000000000ull /* "still down" WARN at most 1/min */

struct hub_store {
    char dir[HUB_PATH_MAX + 16];
    struct gh_store_cfg cfg;
    struct gh_store *st;        /* NULL while down                          */
    int down;                   /* DEGRADED: waiting to reopen              */
    uint64_t down_since_ns, next_reopen_ns, backoff_ms, last_summary_ns;
    uint64_t dropped_down;      /* valid records not stored: store down     */
    uint64_t dropped_refused;   /* append returned -1                       */
    uint64_t uncertain;         /* append returned -2: may be on disk       */
    uint64_t reopens;           /* successful reopens after an outage       */
    uint64_t reopen_failures;
    uint64_t degraded_events;   /* outages                                  */
    uint64_t dropped_at_down;   /* dropped_down when this outage began      */
    uint64_t attempts_this_outage;
    struct gh_store_stats prev; /* counters of store instances already closed */
};

/* First open. 0 = open; 1 = open failed, store DEGRADED (reopens later);
 * -1 = dir too long (configuration error). cfg NULL = defaults. */
int hub_store_start(struct hub_store *hs, const char *dir, const struct gh_store_cfg *cfg,
                    uint64_t now_mono_ns);

/* Store one valid record, or count it as dropped. */
void hub_store_append(struct hub_store *hs, const struct gh_msg *m, uint64_t now_mono_ns);

/* Call every loop iteration: gh_store_poll while up, reopen when due while
 * down. */
void hub_store_poll(struct hub_store *hs, uint64_t now_mono_ns);

/* Close (flush + final COMMIT). 0, or -1 if the close reported a failure. */
int hub_store_stop(struct hub_store *hs);

/* Counters over every store instance of this hub (closed ones + current). */
void hub_store_totals(const struct hub_store *hs, struct gh_store_stats *out);

/* ---------------------------------------------------------------- sockets */

/* hub_net.c. Listen on path (AF_UNIX SOCK_SEQPACKET, close-on-exec,
 * non-blocking). An existing file at path is removed only after connect()
 * to it fails (nobody listening). Returns the fd and the socket file's
 * identity; -2 if another hub is listening there; -1 on error (logged). */
int hub_net_listen(const char *path, dev_t *dev, ino_t *ino);

/* accept4 (close-on-exec, non-blocking) + SO_PEERCRED pid (0 if unknown,
 * logged). fd, or -1 with errno (EINTR is retried inside). */
int hub_net_accept(int lfd, pid_t *pid);

/* recv one packet without blocking; returns its REAL length (MSG_TRUNC),
 * which may exceed cap, 0 on EOF, or -1 with errno (EINTR retried). */
ssize_t hub_net_recv(int fd, uint8_t *buf, size_t cap);

/* Remove path only if it is still the socket file we created. */
void hub_net_unlink_if_ours(const char *path, dev_t dev, ino_t ino);

/* ---------------------------------------------------------------- process */

#define HUB_VERSION "0.3.0 (M3)"
#define HUB_TICK_NS 1000000000ull             /* status, heartbeat, analysis tick */
#define HUB_STATS_INTERVAL_NS 600000000000ull /* stats line every 10 min          */
#define HUB_LOG_RL_NS 60000000000ull          /* repeated WARNs at most 1/min      */
#define HUB_STATUS_MAX 16384
#define HUB_SOCK_PATH_MAX 108                 /* Linux sun_path                    */

enum hub_exit {
    HUB_EXIT_OK = 0,      /* clean stop (signal, or supervisor gone)         */
    HUB_EXIT_FAILURE = 1, /* runtime failure: restart with backoff           */
    HUB_EXIT_CONFIG = 2   /* configuration error: do not restart in a loop   */
};

/* What the analysis will need once analysis_init takes a configuration
 * (Abdullah's change). Filled from sim.conf and logged at startup. */
struct hub_analysis_cfg {
    uint32_t speed;
    uint32_t period_ms[GH_SENSOR_COUNT];
};

/* Log rate limiter: first line, then at most one per HUB_LOG_RL_NS. */
struct hub_rl {
    int used;
    uint64_t last_ns;
    uint64_t suppressed;
};

struct hub_sensor {
    struct hub_health health;
    int have_msg;
    struct gh_msg last;        /* newest valid record                         */
    uint64_t last_rx_mono_ns;
    pid_t peer_pid;            /* pid of the connection that sent `last`      */
    pid_t bound_pid;           /* pid of the newest connection bound to it    */
    uint64_t backend_mismatch; /* records whose backend differs from sim.conf */
};

struct hub {
    char run_dir[HUB_PATH_MAX];
    char sock_path[HUB_SOCK_PATH_MAX];
    char status_path[HUB_PATH_MAX + 16], status_tmp[HUB_PATH_MAX + 16];
    struct simconf conf;
    int have_conf;             /* sim.conf was read (else defaults)           */
    struct hub_analysis_cfg acfg;
    uint32_t stale_min_ms;
    pid_t pid;
    uint64_t start_mono_ns;
    uint64_t loop_iterations;
    int lfd, listen_enabled;
    dev_t sock_dev;
    ino_t sock_ino;
    int sfd;                   /* signalfd: SIGTERM, SIGINT                    */
    int hb_fd;                 /* heartbeat pipe write end, or -1              */
    pid_t parent_pid;          /* supervised: stop if getppid() changes        */
    uint64_t heartbeats, heartbeat_busy;
    int hb_err_logged;
    struct hub_conn conns[HUB_MAX_CONNS];
    struct hub_counters ctr;
    struct hub_sensor sensors[GH_SENSOR_COUNT];
    uint64_t conns_accepted, conns_rejected, accept_fd_exhausted, accept_errors;
    struct hub_rl rl_fd, rl_reject, rl_accept, rl_decode, rl_gap, rl_backend;
    struct hub_store store;
    int store_closed;          /* shutdown: store closed for good              */
    struct gh_report report;
    int have_report, report_err_logged;
    uint64_t next_stats_ns;
    int status_errno;          /* errno of the last logged status write error  */
};

/* hub_status.c. Format the status file (key=value lines, backend= first).
 * Length, or -1 if cap is too small. */
int hub_status_format(const struct hub *h, uint64_t real_ns, uint64_t mono_ns, long rss_kb,
                      char *buf, size_t cap);

/* Write buf to status.tmp and rename() it over status (no fsync: rename is
 * atomic for readers, and the file is rewritten every second). 0, or -1
 * with errno set and *what naming the failed call; not logged here. */
int hub_status_write(const struct hub *h, const char *buf, size_t len, const char **what);

/* The whole gh_hub process (argv, env, signals, loop). Returns the exit
 * code (enum hub_exit). gh_hub's main() only calls this, so tests can run
 * the same code in a forked child built with the store test hooks. */
int hub_main(int argc, char **argv);

#endif
