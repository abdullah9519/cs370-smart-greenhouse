/* store.h - append-only, segmented record log for gh_msg (Mechanism D).
 * Owner: Awwad (src/store). Format, invariants and crash story:
 * docs/CONTRACT.md section 5.
 *
 * One writer process (enforced with flock on <dir>/LOCK); any number of
 * readers via gh_store_scan(), which takes no lock and never modifies files.
 * Not thread-safe: one gh_store per thread. */
#ifndef GH_STORE_H
#define GH_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "msg.h"

/* On-disk record framing: [len u32 LE][crc u32 LE][payload len bytes]. */
#define GH_STORE_REC_HDR 8u
#define GH_STORE_DATA_PAYLOAD 88u
#define GH_STORE_COMMIT_PAYLOAD 32u
#define GH_STORE_DATA_REC_SIZE (GH_STORE_REC_HDR + GH_STORE_DATA_PAYLOAD)     /* 96 */
#define GH_STORE_COMMIT_REC_SIZE (GH_STORE_REC_HDR + GH_STORE_COMMIT_PAYLOAD) /* 40 */

#define GH_STORE_SEG_MIN 4096u
#define GH_STORE_BATCH_MAX 1023u
#define GH_STORE_PENDING_DEFAULT 1024u /* >= GH_STORE_BATCH_MAX + 1 */

enum gh_store_commit_flag {
    GH_STORE_COMMIT_UNKNOWN = -1, /* no COMMIT record seen for this record  */
    GH_STORE_COMMIT_NORMAL = 0,   /* t_commit_ns measured right after fsync */
    GH_STORE_COMMIT_RECOVERY = 1, /* covered at recovery; exclude from latency */
};

struct gh_store_cfg {
    size_t seg_max_bytes;   /* rotate before exceeding; >= GH_STORE_SEG_MIN  */
    unsigned max_segments;  /* retention cap, >= 1; disk <= seg_max * this    */
    unsigned batch_records; /* N: flush+fsync after N records, 1..BATCH_MAX   */
    unsigned batch_ms;      /* T: flush+fsync when oldest buffered record is
                             * this old (checked in append/poll); 0 = off     */
};

struct gh_store_stats {
    uint64_t records_appended;  /* accepted into the batch buffer            */
    uint64_t records_committed; /* covered by a successful fsync             */
    uint64_t batches;           /* successful flushes carrying DATA          */
    uint64_t fsync_file;
    uint64_t fsync_dir;
    uint64_t bytes_written;
    uint64_t segments_created;
    uint64_t segments_deleted;
    uint64_t write_errors;      /* failed write/fsync/rotation syscalls      */
    uint64_t invalid_msgs;      /* append() refused: gh_msg failed validation */
    uint64_t last_commit_latency_ns; /* t_commit - t_append of oldest in batch */
    uint64_t max_commit_latency_ns;
    /* recovery performed by gh_store_open */
    uint64_t recovered_bytes_discarded;
    uint64_t recovery_corrupt_regions; /* mid-segment corruption found in the
                                        * last segment (sealed, not truncated) */
    bool recovery_have_last;
    uint64_t recovery_last_rec_no;
    uint64_t recovery_last_seq;
    enum gh_sensor recovery_last_sensor;
    /* current state */
    uint64_t cur_seg_no;
    uint64_t next_rec_no;
    bool failed;
};

struct gh_store;

void gh_store_cfg_default(struct gh_store_cfg *cfg);

/* Open <dir> for writing (created if missing), take the writer lock, run
 * recovery on the newest segment. cfg NULL = defaults. NULL on error (logged). */
struct gh_store *gh_store_open(const char *dir, const struct gh_store_cfg *cfg);

/* Buffer one record. May flush (N reached or T elapsed) and rotate.
 *  0 = buffered (not yet durable).
 * -1 = refused, not buffered: invalid record, store already FAILED, or the
 *      flush/rotation needed to make room failed (logged).
 * -2 = accepted into the batch, but the flush it triggered failed and the
 *      store is now FAILED (logged). The record may or may not be on disk;
 *      reopen (recovery) decides. Do not count it as dropped. */
int gh_store_append(struct gh_store *st, const struct gh_msg *m);

/* Flush if the oldest buffered record is older than batch_ms. Also writes
 * the queued COMMIT of the last batch once it is batch_ms old, so an idle
 * writer's last batch gets its commit time on disk. 0 or -1. */
int gh_store_poll(struct gh_store *st);

/* Write + fsync all buffered DATA now. No-op if none buffered. 0 or -1. */
int gh_store_flush(struct gh_store *st);

/* Flush, write the final COMMIT, fsync, release everything. Always frees st.
 * Returns -1 if anything failed or the store was FAILED. NULL is a no-op. */
int gh_store_close(struct gh_store *st);

void gh_store_get_stats(const struct gh_store *st, struct gh_store_stats *out);

/* ---- reading ---- */

struct gh_store_rec {
    uint64_t rec_no;        /* store-wide, contiguous                      */
    uint64_t seg_no;        /* segment holding this DATA record            */
    uint64_t t_append_ns;   /* CLOCK_REALTIME when the store buffered it   */
    uint64_t t_commit_ns;   /* CLOCK_REALTIME after its fsync; 0 if unknown */
    uint64_t commit_seg_no; /* segment holding its COMMIT (if known)       */
    int commit_flags;       /* enum gh_store_commit_flag                   */
    struct gh_msg msg;      /* decoded and validated                       */
};

struct gh_store_scan_opts {
    uint64_t t_from_ns;   /* inclusive, on msg.t_sample_ns */
    uint64_t t_to_ns;     /* exclusive                     */
    unsigned pending_cap; /* 0 = GH_STORE_PENDING_DEFAULT  */
};

struct gh_store_scan_stats {
    uint64_t yielded;           /* records passed to the callback            */
    uint64_t commit_unknown;    /* yielded without a COMMIT                  */
    uint64_t pending_overflow;  /* evicted from a full pending FIFO          */
    uint64_t tail_incomplete;   /* last segment ended mid-record (DEBUG)     */
    uint64_t corrupt_records;   /* bad record in a non-last segment (WARN)   */
    uint64_t segments_vanished; /* listed, then ENOENT (retention)           */
    uint64_t rec_no_out_of_order; /* DATA with rec_no <= previous; skipped (WARN) */
};

/* Return nonzero to stop the scan early. */
typedef int (*gh_store_cb)(const struct gh_store_rec *r, void *ctx);

/* Yield every valid DATA record with t_from <= t_sample < t_to in rec_no
 * order. opts NULL = everything. Read-only; safe while a writer appends.
 * 0 on success (including early stop), -1 on error (logged). */
int gh_store_scan(const char *dir, const struct gh_store_scan_opts *opts, gh_store_cb cb,
                  void *ctx, struct gh_store_scan_stats *out);

#ifdef GH_STORE_TEST_HOOKS
/* TEST BUILDS ONLY (compiled with -DGH_STORE_TEST_HOOKS; absent from the
 * product library). After `after_ok_calls` more successful calls of the
 * given kind, the next one fails with errno = err; one-shot. A WRITE fault
 * first writes half the requested bytes, leaving a genuinely torn tail.
 * GH_STORE_FAULT_NONE disarms. */
enum gh_store_fault { GH_STORE_FAULT_NONE, GH_STORE_FAULT_WRITE, GH_STORE_FAULT_FSYNC };
void gh_store_test_fault(enum gh_store_fault f, unsigned after_ok_calls, int err);
#endif

#endif
