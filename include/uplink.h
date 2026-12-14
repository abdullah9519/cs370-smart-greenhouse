/* uplink.h - a sensor worker's connection to the hub.
 * Owner: Abdullah (src/sensors). Plan: B2. Contract: docs/CONTRACT.md §1, §3.
 *
 * Transport: AF_UNIX SOCK_SEQPACKET to $GH_RUN_DIR/hub.sock, one 64-byte
 * encoded gh_msg per packet. The worker only sends; the hub never replies.
 *
 * Never blocks: the socket is non-blocking and every send uses MSG_DONTWAIT,
 * so a slow or hung hub can never stop the worker's loop (or its heartbeat).
 *
 * Records always go into a fixed queue first, then the queue is flushed
 * oldest first. A record leaves the queue only when send() accepted all 64
 * bytes, so order is kept and nothing is half-sent. Bounded memory: if the
 * queue is full, the OLDEST record is dropped and counted; the hub sees the
 * gap in seq.
 *
 * Reconnect: after a failed connect the next attempt waits a backoff that
 * starts at 100 ms and doubles up to 5 s. A connect() that succeeds is not
 * proof that the hub works: a hub that accepts and drops connections
 * (crash loop, or rejecting the worker) would otherwise be hammered once per
 * record. So a connection that dies within UPLINK_STABLE_NS of being made is
 * SHORT-LIVED and counts as a failure: the backoff keeps growing. Only a
 * connection that stayed up UPLINK_STABLE_NS resets the backoff; when such a
 * stable connection drops, the reconnect is tried at once (the hub may
 * already be back). The worker never gives up: restarting it would not
 * bring the hub back.
 * Logging is rate-limited: the first failure of an outage is logged with
 * log_errno, then one summary line per minute, then "connected to hub".
 * While connections keep being short-lived, the first UPLINK_FLAP_LOG_FREE
 * are logged in full, then at most one line per minute with the count of
 * suppressed lines, and "connection to hub stable again" ends the episode.
 *
 * Delivery: send() accepting a record means only that the kernel queued it
 * in the socket. Records the hub has not read when its end closes are lost
 * (they still count in `sent`); the hub sees that as a gap in seq. Nothing
 * here confirms storage. A reconnect keeps seq; only a worker restart
 * resets it to 0, and records still queued in a killed worker are lost
 * without a trace in seq.
 *
 * Time comes from the caller (CLOCK_MONOTONIC ns), so tests can drive it. */
#ifndef GH_UPLINK_H
#define GH_UPLINK_H

#include <stddef.h>
#include <stdint.h>

#include "msg.h"

#define UPLINK_SOCK_NAME "hub.sock"
#define UPLINK_PATH_MAX 108                    /* Linux sun_path size           */
#define UPLINK_QUEUE_CAP 256u                  /* 256 x 64 B = 16 KiB           */
#define UPLINK_BACKOFF_MIN_NS 100000000ull     /* 100 ms                         */
#define UPLINK_BACKOFF_MAX_NS 5000000000ull    /* 5 s                            */
#define UPLINK_RETRY_BUSY_NS 100000000ull      /* retry a full socket after 100 ms */
#define UPLINK_SUMMARY_NS 60000000000ull       /* one outage/drop summary a minute */
#define UPLINK_STABLE_NS 10000000000ull        /* a connection up 10 s is stable */
#define UPLINK_FLAP_LOG_FREE 3u                /* short-lived ones logged in full */

struct uplink_stats {
    uint64_t connects;         /* successful connects                     */
    uint64_t connect_failures; /* failed connect attempts                 */
    uint64_t disconnects;      /* connections lost (send error)           */
    uint64_t short_lived;      /* ... of them within UPLINK_STABLE_NS      */
    uint64_t sent;             /* records accepted by send()              */
    uint64_t dropped_overflow; /* oldest records dropped, queue full      */
    size_t queue_hwm;          /* largest queue length seen               */
};

struct uplink {
    char path[UPLINK_PATH_MAX];
    int fd;                      /* -1 while disconnected                 */
    uint8_t q[UPLINK_QUEUE_CAP][GH_MSG_WIRE_SIZE];
    size_t q_head, q_len;        /* ring buffer of encoded records         */
    uint64_t next_attempt_ns;    /* no connect attempt before this         */
    uint64_t backoff_ns;         /* wait after the next failure            */
    int in_outage;               /* disconnected since outage_start_ns     */
    uint64_t outage_start_ns, outage_failures, last_summary_ns;
    int drop_logged;             /* a drop summary was logged at drop_log_ns */
    uint64_t drop_log_ns, drops_unlogged;
    uint64_t connected_ns;       /* when the current connection was made    */
    uint64_t flaps;              /* consecutive short-lived connections     */
    int flap_logged;             /* a rate-limited flap line at flap_log_ns  */
    uint64_t flap_log_ns, flap_suppressed;
    struct uplink_stats st;
};

/* Set up (no connect yet; the first uplink_pump connects). 0, or -1 if
 * "$run_dir/hub.sock" does not fit in sun_path (reason in err). */
int uplink_init(struct uplink *u, const char *run_dir, char *err, size_t errcap);

/* Queue one encoded record, then pump. Never blocks. */
void uplink_submit(struct uplink *u, const uint8_t rec[GH_MSG_WIRE_SIZE], uint64_t now_ns);

/* Connect if disconnected and the backoff has passed, then send queued
 * records until the queue is empty or the socket is full. Never blocks. */
void uplink_pump(struct uplink *u, uint64_t now_ns);

/* When the caller should pump again: the next connect attempt while
 * disconnected, now + UPLINK_RETRY_BUSY_NS while records wait for a full
 * socket, else UINT64_MAX (nothing to do). */
uint64_t uplink_next_wake(const struct uplink *u, uint64_t now_ns);

int uplink_connected(const struct uplink *u);
size_t uplink_queued(const struct uplink *u);

/* One last non-blocking flush, then close the socket (the hub sees EOF).
 * Records that still could not be sent are counted in the log line. */
void uplink_close(struct uplink *u);

#endif
