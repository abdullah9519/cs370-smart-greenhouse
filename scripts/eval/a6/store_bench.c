/* store_bench.c - A6 evaluation harness for the Mechanism D store.
 * Owner: Awwad (scripts/eval/a6). Not part of the product: it is built by the
 * A6 drivers into a /tmp directory and linked against build/libgh.a, so it
 * exercises the real store code (docs/CONTRACT.md section 5).
 *
 *   store_bench write  <dir> <batch_records> <batch_ms> <rate_hz> <seconds>
 *                      [seg_max_bytes max_segments]
 *       Append valid SIMULATED CLIMATE records at rate_hz on absolute
 *       deadlines (seconds 0 = forever, until killed). t_sample_ns is
 *       CLOCK_REALTIME just before gh_store_append. gh_store_poll runs while
 *       waiting. Prints "start ..." (flushed) once the store is open, and
 *       "stats ..." after gh_store_close.
 *   store_bench reopen <dir>
 *       gh_store_open (recovery) then gh_store_close; prints "recovery ...".
 *   store_bench scan   <dir> <out.csv>
 *       gh_store_scan of everything into a CSV (one row per record); prints
 *       "scan ..." with the scan stats.
 * Every line is labeled SIMULATED: the records are synthesized.
 * Exit: 0 ok, 1 runtime failure, 2 usage. */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "msg.h"
#include "store.h"

static int now_ns(clockid_t c, uint64_t *out)
{
    struct timespec ts;
    if (clock_gettime(c, &ts) != 0) {
        log_errno("clock_gettime");
        return -1;
    }
    *out = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return 0;
}

static int parse_u64(const char *s, uint64_t lo, uint64_t hi, uint64_t *out)
{
    if (!s || !*s)
        return -1;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = (uint64_t)v;
    return 0;
}

static void print_stats(const char *tag, const struct gh_store_stats *s)
{
    printf("%s records_appended=%" PRIu64 " records_committed=%" PRIu64 " batches=%" PRIu64
           " fsync_file=%" PRIu64 " fsync_dir=%" PRIu64 " bytes_written=%" PRIu64
           " segments_created=%" PRIu64 " segments_deleted=%" PRIu64 " write_errors=%" PRIu64
           " max_commit_latency_ns=%" PRIu64 " recovered_bytes_discarded=%" PRIu64
           " recovery_corrupt_regions=%" PRIu64 " recovery_have_last=%d recovery_last_rec_no=%" PRIu64
           " next_rec_no=%" PRIu64 " cur_seg_no=%" PRIu64 " failed=%d",
           tag, s->records_appended, s->records_committed, s->batches, s->fsync_file, s->fsync_dir,
           s->bytes_written, s->segments_created, s->segments_deleted, s->write_errors,
           s->max_commit_latency_ns, s->recovered_bytes_discarded, s->recovery_corrupt_regions,
           s->recovery_have_last ? 1 : 0, s->recovery_last_rec_no, s->next_rec_no, s->cur_seg_no,
           s->failed ? 1 : 0);
}

static int cmd_write(int argc, char **argv)
{
    uint64_t batch, bms, rate, secs, segmax = 0, maxseg = 0;
    if ((argc != 7 && argc != 9) || parse_u64(argv[3], 1, GH_STORE_BATCH_MAX, &batch) ||
        parse_u64(argv[4], 0, 600000, &bms) || parse_u64(argv[5], 1, 1000000, &rate) ||
        parse_u64(argv[6], 0, 86400, &secs) ||
        (argc == 9 && (parse_u64(argv[7], GH_STORE_SEG_MIN, 1ull << 30, &segmax) ||
                       parse_u64(argv[8], 2, 100000, &maxseg)))) {
        fprintf(stderr, "usage: store_bench write <dir> <batch 1..%u> <batch_ms> <rate_hz> "
                        "<seconds> [seg_max_bytes max_segments]\n",
                GH_STORE_BATCH_MAX);
        return 2;
    }
    struct gh_store_cfg cfg;
    gh_store_cfg_default(&cfg);
    cfg.batch_records = (unsigned)batch;
    cfg.batch_ms = (unsigned)bms;
    if (argc == 9) {
        cfg.seg_max_bytes = (size_t)segmax;
        cfg.max_segments = (unsigned)maxseg;
    }
    struct gh_store *st = gh_store_open(argv[2], &cfg);
    if (!st)
        return 1; /* logged */
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    printf("start first_rec_no=%" PRIu64 " batch_records=%u batch_ms=%u rate_hz=%" PRIu64
           " seconds=%" PRIu64 " seg_max_bytes=%zu max_segments=%u\n",
           s.next_rec_no, cfg.batch_records, cfg.batch_ms, rate, secs, cfg.seg_max_bytes,
           cfg.max_segments);
    print_stats("open", &s);
    printf("\n");
    if (fflush(stdout) != 0)
        log_errno("fflush(stdout)");

    uint64_t period = 1000000000ull / rate, t0, n = 0, behind = 0;
    if (now_ns(CLOCK_MONOTONIC, &t0) != 0) {
        gh_store_close(st);
        return 1;
    }
    int rc = 0;
    for (;;) {
        uint64_t due = t0 + n * period, mono;
        if (secs && n * period >= secs * 1000000000ull)
            break;
        for (;;) { /* wait for the deadline, polling the store's T timer */
            if (now_ns(CLOCK_MONOTONIC, &mono) != 0) {
                rc = 1;
                goto out;
            }
            if (mono >= due)
                break;
            if (gh_store_poll(st) != 0) {
                rc = 1;
                goto out;
            }
            uint64_t left = due - mono;
            if (left > 1000000ull)
                left = 1000000ull; /* wake at least every 1 ms to poll */
            struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)left};
            if (nanosleep(&ts, NULL) != 0 && errno != EINTR) {
                log_errno("nanosleep");
                rc = 1;
                goto out;
            }
        }
        if (mono - due > period)
            behind++; /* more than one period late */
        struct gh_msg m;
        gh_msg_init(&m, GH_SENSOR_CLIMATE, GH_BACKEND_SIM);
        m.seq = n;
        m.temp_c = 20.0 + (double)(n % 100) / 10.0;
        m.rh_pct = 50.0;
        if (now_ns(CLOCK_REALTIME, &m.t_sample_ns) != 0) {
            rc = 1;
            break;
        }
        int a = gh_store_append(st, &m);
        if (a != 0) {
            LOG_ERROR("gh_store_append returned %d at n=%" PRIu64, a, n);
            rc = 1;
            break;
        }
        n++;
    }
out:
    gh_store_get_stats(st, &s);
    if (gh_store_close(st) != 0)
        rc = 1;
    /* close flushed the tail batch: committed now equals appended */
    print_stats("stats", &s);
    printf(" generated=%" PRIu64 " behind=%" PRIu64 " rc=%d\n", n, behind, rc);
    return rc;
}

static int cmd_reopen(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: store_bench reopen <dir>\n");
        return 2;
    }
    struct gh_store *st = gh_store_open(argv[2], NULL);
    if (!st)
        return 1;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    int rc = gh_store_close(st) == 0 ? 0 : 1;
    print_stats("recovery", &s);
    printf(" rc=%d\n", rc);
    return rc;
}

struct scan_ctx {
    FILE *f;
    int err;
};

static int scan_cb(const struct gh_store_rec *r, void *vctx)
{
    struct scan_ctx *c = vctx;
    if (fprintf(c->f, "%" PRIu64 ",%" PRIu64 ",%s,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                      ",%d\n",
                r->rec_no, r->seg_no, gh_sensor_name(r->msg.sensor_id),
                gh_backend_name(r->msg.backend), r->msg.seq, r->msg.t_sample_ns, r->t_append_ns,
                r->t_commit_ns, r->commit_flags) < 0) {
        log_errno("fprintf(scan csv)");
        c->err = 1;
        return 1;
    }
    return 0;
}

static int cmd_scan(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: store_bench scan <dir> <out.csv>\n");
        return 2;
    }
    struct scan_ctx c = {.f = fopen(argv[3], "w"), .err = 0};
    if (!c.f) {
        log_errno("fopen(scan csv)");
        return 1;
    }
    if (fprintf(c.f, "rec_no,seg_no,sensor,backend,seq,t_sample_ns,t_append_ns,t_commit_ns,"
                     "commit_flags\n") < 0) {
        log_errno("fprintf(scan csv)");
        c.err = 1;
    }
    struct gh_store_scan_stats ss = {0};
    int r = c.err ? 0 : gh_store_scan(argv[2], NULL, scan_cb, &c, &ss);
    if (fclose(c.f) != 0) {
        log_errno("fclose(scan csv)");
        c.err = 1;
    }
    int rc = (r != 0 || c.err) ? 1 : 0;
    printf("scan yielded=%" PRIu64 " commit_unknown=%" PRIu64 " pending_overflow=%" PRIu64
           " tail_incomplete=%" PRIu64 " corrupt_records=%" PRIu64 " segments_vanished=%" PRIu64
           " rec_no_out_of_order=%" PRIu64 " rc=%d\n",
           ss.yielded, ss.commit_unknown, ss.pending_overflow, ss.tail_incomplete,
           ss.corrupt_records, ss.segments_vanished, ss.rec_no_out_of_order, rc);
    return rc;
}

int main(int argc, char **argv)
{
    const char *logp = getenv("A6_LOG");
    log_init("store_bench", logp && *logp ? logp : NULL);
    log_set_label(gh_backend_name(GH_BACKEND_SIM));
    log_set_stderr(0);
    if (argc >= 2 && strcmp(argv[1], "write") == 0)
        return cmd_write(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "reopen") == 0)
        return cmd_reopen(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "scan") == 0)
        return cmd_scan(argc, argv);
    fprintf(stderr, "usage: store_bench write|reopen|scan ...\n");
    return 2;
}
