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

#include "gh_common.h"
#include "msg.h"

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

#endif
