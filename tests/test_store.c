/* test_store.c - store round trip, batching, rotation, retention, errors. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "runner.h"
#include "store.h"
#include "store_testutil.h"
#include "tmpdir.h"

static char g_root[512]; /* per-run temp root */
static char g_log[600];  /* test log file      */
static int g_case;

/* Fresh store directory (not yet created: the store must mkdir it). */
static void new_dir(char *out, size_t cap)
{
    snprintf(out, cap, "%s/case%d/data", g_root, ++g_case);
    char parent[600];
    snprintf(parent, sizeof parent, "%s/case%d", g_root, g_case);
    if (mkdir(parent, 0755) != 0)
        perror("mkdir case");
}

static off_t file_size(const char *path)
{
    struct stat sb;
    return stat(path, &sb) == 0 ? sb.st_size : -1;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static int append_range(struct gh_store *st, uint64_t from, uint64_t to)
{
    for (uint64_t i = from; i < to; i++) {
        struct gh_msg m = tu_msg(i);
        if (gh_store_append(st, &m) != 0)
            return -1;
    }
    return 0;
}

/* All records contiguous from `first`, content matching tu_msg(rec_no). */
static int records_ok(const struct tu_vec *a, uint64_t first, size_t expect_n)
{
    if (a->n != expect_n)
        return 0;
    for (size_t k = 0; k < a->n; k++)
        if (a->v[k].rec_no != first + k || !tu_msg_ok(&a->v[k].msg, a->v[k].rec_no))
            return 0;
    return 1;
}

/* Every seg-*.log under dir ends on a record boundary and is <= cap. */
static int segments_tile(const char *dir, size_t cap, int *nseg)
{
    *nseg = 0;
    for (uint64_t s = 0; s < 100000; s++) {
        char p[700];
        tu_seg_path(p, sizeof p, dir, s);
        if (access(p, F_OK) != 0)
            continue;
        size_t sz = 0;
        if (tu_walk_segment(p, &sz) < 0 || sz > cap) {
            fprintf(stderr, "  segment %s: size %zu, does not tile or exceeds %zu\n", p, sz, cap);
            return 0;
        }
        (*nseg)++;
    }
    return 1;
}

/* ------------------------------------------------------------------ */

static void test_round_trip(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store *st = gh_store_open(dir, NULL);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 100), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 100));
    int flags_ok = 1, times_ok = 1, backend_ok = 1;
    for (size_t k = 0; k < a.n; k++) {
        flags_ok &= a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL;
        times_ok &= a.v[k].t_commit_ns >= a.v[k].t_append_ns && a.v[k].t_append_ns > 0;
        backend_ok &= a.v[k].msg.backend == ((k % 5 == 0) ? GH_BACKEND_REPLAY : GH_BACKEND_SIM);
    }
    CHECK(flags_ok);
    CHECK(times_ok);
    CHECK(backend_ok);
    CHECK_EQ_INT(ss.commit_unknown, 0);
    CHECK_EQ_INT(ss.corrupt_records + ss.tail_incomplete, 0);
    tu_vec_free(&a);

    /* Time range [10 ms, 20 ms) after T_BASE -> records 10..19. */
    struct gh_store_scan_opts o = {T_BASE_NS + 10000000ull, T_BASE_NS + 20000000ull, 0};
    memset(&a, 0, sizeof a);
    CHECK_EQ_INT(gh_store_scan(dir, &o, tu_collect, &a, &ss), 0);
    CHECK(records_ok(&a, 10, 10));
    CHECK_EQ_INT(ss.yielded, 10);
    tu_vec_free(&a);
}

static void test_batching_counts(void)
{
    char dir[600], seg0[700];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.batch_records = 8;
    c.batch_ms = 0; /* count-triggered only */
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    tu_seg_path(seg0, sizeof seg0, dir, 0);
    struct gh_store_stats s;

    CHECK_EQ_INT(append_range(st, 0, 7), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(file_size(seg0), 0);
    CHECK_EQ_INT(s.fsync_file, 0);
    CHECK_EQ_INT(s.fsync_dir, 1); /* seg-0 creation */
    CHECK_EQ_INT(s.records_committed, 0);

    CHECK_EQ_INT(append_range(st, 7, 8), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(file_size(seg0), 8 * GH_STORE_DATA_REC_SIZE);
    CHECK_EQ_INT(s.fsync_file, 1);
    CHECK_EQ_INT(s.batches, 1);
    CHECK_EQ_INT(s.records_committed, 8);
    CHECK_EQ_INT(s.bytes_written, 8 * GH_STORE_DATA_REC_SIZE);

    CHECK_EQ_INT(gh_store_flush(st), 0); /* nothing buffered: no-op */
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 1);

    CHECK_EQ_INT(append_range(st, 8, 9), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    /* [8 DATA] + [COMMIT, 1 DATA] + [final COMMIT] */
    CHECK_EQ_INT(file_size(seg0), 9 * GH_STORE_DATA_REC_SIZE + 2 * GH_STORE_COMMIT_REC_SIZE);

    /* Time-triggered flush through poll(). */
    new_dir(dir, sizeof dir);
    c.batch_records = 1000;
    c.batch_ms = 20;
    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    tu_seg_path(seg0, sizeof seg0, dir, 0);
    CHECK_EQ_INT(append_range(st, 0, 3), 0);
    CHECK_EQ_INT(gh_store_poll(st), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 0); /* not yet 20 ms */
    sleep_ms(30);
    CHECK_EQ_INT(gh_store_poll(st), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 1);
    CHECK_EQ_INT(s.records_committed, 3);
    CHECK_EQ_INT(file_size(seg0), 3 * GH_STORE_DATA_REC_SIZE);
    CHECK(s.last_commit_latency_ns >= 20000000ull); /* oldest waited >= T */
    CHECK_EQ_INT(gh_store_close(st), 0);
}

static void test_rotation_and_commit_join(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = 4096;
    c.batch_records = 7;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 300), 0);

    /* Mid-run scan: written batches only; the last written batch's COMMIT is
     * still queued in memory, records after it are still buffered. */
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(a.n > 0 && a.n <= 300 && a.n % 7 == 0);
    CHECK(records_ok(&a, 0, a.n));
    size_t unknown = 0, cross = 0, first_unknown = a.n;
    for (size_t k = 0; k < a.n; k++) {
        if (a.v[k].commit_flags == GH_STORE_COMMIT_UNKNOWN) {
            unknown++;
            if (first_unknown == a.n)
                first_unknown = k;
        } else {
            CHECK(a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL);
            if (a.v[k].commit_seg_no > a.v[k].seg_no)
                cross++;
        }
    }
    CHECK(unknown <= 7);                       /* only the final written batch */
    CHECK(unknown == 0 || first_unknown + unknown == a.n); /* and it is a suffix */
    CHECK(cross > 0); /* some COMMIT landed in the next segment and was joined */
    tu_vec_free(&a);

    CHECK_EQ_INT(gh_store_close(st), 0);

    int nseg = 0;
    CHECK(segments_tile(dir, c.seg_max_bytes, &nseg));
    CHECK(nseg >= 3);

    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 300));
    CHECK_EQ_INT(ss.commit_unknown, 0);
    int all_normal = 1;
    for (size_t k = 0; k < a.n; k++)
        all_normal &= a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL;
    CHECK(all_normal);
    tu_vec_free(&a);

    /* Reopen continues the sequence. */
    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.next_rec_no, 300);
    CHECK_EQ_INT(s.recovered_bytes_discarded, 0);
    CHECK_EQ_INT(append_range(st, 300, 305), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 305));
    CHECK_EQ_INT(ss.commit_unknown, 0);
    tu_vec_free(&a);
    CHECK(segments_tile(dir, c.seg_max_bytes, &nseg));

    /* Undersized pending FIFO: overflow is counted, nothing is lost. */
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 2), 0);
    CHECK(records_ok(&a, 0, 305));
    CHECK(ss.pending_overflow > 0);
    CHECK(ss.commit_unknown > 0);
    tu_vec_free(&a);
}

/* Segment fills to exactly seg_max_bytes: with N=1 each flush is
 * [COMMIT][DATA] = 136 bytes after a first bare DATA (96), so a cap of
 * 96 + 136*k is hit exactly and every queued COMMIT must move to the next
 * segment, including the final one written by close. */
static void test_rotation_exact_fit(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = GH_STORE_DATA_REC_SIZE +
                      30 * (GH_STORE_COMMIT_REC_SIZE + GH_STORE_DATA_REC_SIZE); /* 4176 */
    c.batch_records = 1;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 31), 0); /* exactly fills seg 0 */
    char p0[700];
    tu_seg_path(p0, sizeof p0, dir, 0);
    CHECK_EQ_INT(file_size(p0), (off_t)c.seg_max_bytes);
    CHECK_EQ_INT(gh_store_close(st), 0); /* final COMMIT must go to seg 1 */
    CHECK_EQ_INT(file_size(p0), (off_t)c.seg_max_bytes);

    int nseg = 0;
    CHECK(segments_tile(dir, c.seg_max_bytes, &nseg));
    CHECK_EQ_INT(nseg, 2);
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 31));
    CHECK_EQ_INT(ss.commit_unknown, 0);
    if (a.n == 31)
        CHECK(a.v[30].commit_seg_no == 1 && a.v[30].seg_no == 0);
    tu_vec_free(&a);
}

static void test_retention(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = 4096;
    c.max_segments = 3;
    c.batch_records = 7;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 1000), 0);
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK(s.segments_deleted > 0);
    CHECK(tu_count_segments(dir) <= 3);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK(tu_count_segments(dir) <= 3);

    int nseg = 0;
    CHECK(segments_tile(dir, c.seg_max_bytes, &nseg));
    CHECK(nseg >= 1 && nseg <= 3);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(a.n > 0 && a.n < 1000);
    if (a.n > 0) {
        uint64_t first = a.v[0].rec_no;
        CHECK(first > 0);
        CHECK(records_ok(&a, first, 1000 - first));
    }
    tu_vec_free(&a);
}

static void test_errors(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store *a = gh_store_open(dir, NULL);
    CHECK(a != NULL);
    CHECK(gh_store_open(dir, NULL) == NULL); /* second writer refused */

    /* Invalid record refused, store still usable. */
    struct gh_msg bad = tu_msg(0);
    bad.lux = 1.0; /* SOIL record with a LIGHT field */
    CHECK_EQ_INT(gh_store_append(a, &bad), -1);
    struct gh_store_stats s;
    gh_store_get_stats(a, &s);
    CHECK_EQ_INT(s.invalid_msgs, 1);
    CHECK(!s.failed);
    struct gh_msg ok = tu_msg(0);
    CHECK_EQ_INT(gh_store_append(a, &ok), 0);
    CHECK_EQ_INT(gh_store_close(a), 0);

    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = 100;
    CHECK(gh_store_open(dir, &c) == NULL);
    gh_store_cfg_default(&c);
    c.batch_records = 0;
    CHECK(gh_store_open(dir, &c) == NULL);
    c.batch_records = GH_STORE_BATCH_MAX + 1;
    CHECK(gh_store_open(dir, &c) == NULL);
    gh_store_cfg_default(&c);
    c.max_segments = 0;
    CHECK(gh_store_open(dir, &c) == NULL);

    char missing[700];
    snprintf(missing, sizeof missing, "%s/does-not-exist", g_root);
    CHECK_EQ_INT(gh_store_scan(missing, NULL, NULL, NULL, NULL), -1);
    CHECK_EQ_INT(gh_store_close(NULL), 0);
}

int main(void)
{
    printf("test_store\n");
    if (tmp_make(g_root, sizeof g_root, "store") != 0)
        return 1;
    snprintf(g_log, sizeof g_log, "%s/test.log", g_root);
    log_init("test_store", g_log);
    log_set_stderr(0);
    log_set_level(LOG_LVL_DEBUG);

    RUN(test_round_trip);
    RUN(test_batching_counts);
    RUN(test_rotation_and_commit_join);
    RUN(test_rotation_exact_fit);
    RUN(test_retention);
    RUN(test_errors);

    int rc = TEST_REPORT();
    log_close();
    if (rc == 0)
        tmp_rm_rf(g_root);
    else
        fprintf(stderr, "  kept %s for inspection (log: %s)\n", g_root, g_log);
    return rc;
}
