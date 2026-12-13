/* test_store.c - store round trip, batching, rotation, retention, errors. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "crc32.h"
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


/* 1 if the test log file contains needle. */
static int log_contains(const char *needle)
{
    unsigned char *b;
    size_t n;
    if (tmp_slurp(g_log, &b, &n) != 0)
        return 0;
    unsigned char *z = realloc(b, n + 1);
    if (!z) {
        free(b);
        return 0;
    }
    z[n] = '\0';
    int found = strstr((char *)z, needle) != NULL;
    free(z);
    return found;
}


/* Number of lines in the test log containing needle. */
static int log_count(const char *needle)
{
    FILE *f = fopen(g_log, "r");
    if (!f)
        return -1;
    char line[2048];
    int n = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, needle))
            n++;
    fclose(f);
    return n;
}

/* Build a store record by hand (test-side encoder, independent of the
 * store's): DATA with the given gh_msg wire bytes and a correct outer CRC. */
static void hand_data_record(unsigned char out[GH_STORE_DATA_REC_SIZE], uint64_t rec_no,
                             const uint8_t wire[GH_MSG_WIRE_SIZE])
{
    unsigned char *p = out + GH_STORE_REC_HDR;
    memset(out, 0, GH_STORE_DATA_REC_SIZE);
    p[0] = 1; /* DATA */
    for (int i = 0; i < 8; i++)
        p[8 + i] = (unsigned char)(rec_no >> (8 * i));
    memcpy(p + 24, wire, GH_MSG_WIRE_SIZE);
    uint32_t len = GH_STORE_DATA_PAYLOAD;
    for (int i = 0; i < 4; i++)
        out[i] = (unsigned char)(len >> (8 * i));
    uint32_t crc = gh_crc32_update(0, out, 4);
    crc = gh_crc32_update(crc, p, GH_STORE_DATA_PAYLOAD);
    for (int i = 0; i < 4; i++)
        out[4 + i] = (unsigned char)(crc >> (8 * i));
}

/* Store of 21 records with N=8 in seg 0. If do_close, the last record on
 * disk is the final COMMIT; else the store is flushed (last record DATA),
 * the bytes are snapshotted, and then it is closed. */
static int build_21(const char *dir, int snapshot_before_close, unsigned char **snap,
                    size_t *snap_len)
{
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.batch_records = 8;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    if (!st)
        return -1;
    char p0[700];
    tu_seg_path(p0, sizeof p0, dir, 0);
    int rc = append_range(st, 0, 21);
    if (snapshot_before_close) {
        rc |= gh_store_flush(st);
        rc |= tmp_slurp(p0, snap, snap_len);
        rc |= gh_store_close(st);
    } else {
        rc |= gh_store_close(st);
        rc |= tmp_slurp(p0, snap, snap_len);
    }
    return rc ? -1 : 0;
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

    /* t_to_ns == 0 means no upper bound (zero-initialized opts work). */
    struct gh_store_scan_opts open_end = {T_BASE_NS + 10000000ull, 0, 0};
    memset(&a, 0, sizeof a);
    CHECK_EQ_INT(gh_store_scan(dir, &open_end, tu_collect, &a, &ss), 0);
    CHECK(records_ok(&a, 10, 90));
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
    CHECK_EQ_INT(s.fsync_dir, 2); /* parent (new store dir) + seg-0 creation */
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

    /* Idle writer: the queued COMMIT alone is flushed by poll after T too,
     * so a live reader sees the batch as NORMAL without waiting for close. */
    CHECK_EQ_INT(gh_store_poll(st), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 1); /* not yet T since the COMMIT was queued */
    sleep_ms(30);
    CHECK_EQ_INT(gh_store_poll(st), 0);
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 2);
    CHECK_EQ_INT(file_size(seg0), 3 * GH_STORE_DATA_REC_SIZE + GH_STORE_COMMIT_REC_SIZE);
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 3));
    CHECK_EQ_INT(ss.commit_unknown, 0);
    int all_normal = 1;
    for (size_t k = 0; k < a.n; k++)
        all_normal &= a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL;
    CHECK(all_normal);
    tu_vec_free(&a);
    CHECK_EQ_INT(gh_store_poll(st), 0); /* nothing buffered: no-op */
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_file, 2);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK_EQ_INT(file_size(seg0), 3 * GH_STORE_DATA_REC_SIZE + GH_STORE_COMMIT_REC_SIZE);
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

/* Crash with a full last segment whose last DATA has no COMMIT: recovery
 * must rotate to fit the RECOVERY COMMIT, and must fsync the old segment
 * before leaving it (a dead writer may have left it unsynced), or a power
 * loss could tear a segment that is no longer the last one. */
static void test_recovery_rotates(void)
{
    char dir[600], p0[700], p1[700];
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
    CHECK_EQ_INT(append_range(st, 0, 31), 0); /* seg 0 full; rec 30 uncovered */
    tu_seg_path(p0, sizeof p0, dir, 0);
    tu_seg_path(p1, sizeof p1, dir, 1);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(tmp_slurp(p0, &snap, &len), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    if (!snap)
        return;
    /* Simulate the crash: no final COMMIT anywhere. */
    CHECK_EQ_INT(unlink(p1), 0);
    CHECK_EQ_INT(tmp_write_file(p0, snap, len), 0);
    free(snap);

    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.recovered_bytes_discarded, 0);
    CHECK_EQ_INT(s.cur_seg_no, 1);
    CHECK_EQ_INT(s.next_rec_no, 31);
    CHECK_EQ_INT(s.fsync_file, 2); /* seal seg 0 before rotating + RECOVERY COMMIT */
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK_EQ_INT(file_size(p0), (off_t)c.seg_max_bytes);

    int nseg = 0;
    CHECK(segments_tile(dir, c.seg_max_bytes, &nseg));
    CHECK_EQ_INT(nseg, 2);
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 31));
    CHECK_EQ_INT(ss.corrupt_records + ss.tail_incomplete, 0);
    int flags_ok = 1;
    for (size_t k = 0; k < a.n; k++)
        flags_ok &= a.v[k].commit_flags ==
                    (k < 30 ? GH_STORE_COMMIT_NORMAL : GH_STORE_COMMIT_RECOVERY);
    CHECK(flags_ok);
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

/* Lowering max_segments between runs: the disk bound must hold right after
 * open, not only after the next rotation. */
static void test_retention_at_open(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = 4096;
    c.max_segments = 10;
    c.batch_records = 7;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 300), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK(tu_count_segments(dir) >= 5);

    c.max_segments = 2;
    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK(tu_count_segments(dir) <= 2);
    CHECK(s.segments_deleted > 0);
    CHECK_EQ_INT(s.next_rec_no, 300);
    CHECK_EQ_INT(gh_store_close(st), 0);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(a.n > 0);
    if (a.n > 0) {
        uint64_t first = a.v[0].rec_no;
        CHECK(first > 0);
        CHECK(records_ok(&a, first, 300 - first));
    }
    tu_vec_free(&a);
}

/* Truncate inside the last DATA record at every offset: recovery must keep
 * every earlier record, discard exactly the torn bytes, and cover the
 * uncommitted batch with a RECOVERY COMMIT. */
static void test_torn_every_offset_data(void)
{
    char dir[600], p0[700];
    new_dir(dir, sizeof dir);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(build_21(dir, 1, &snap, &len), 0);
    if (!snap)
        return;
    /* [8 DATA][COMMIT, 8 DATA][COMMIT, 5 DATA] */
    CHECK_EQ_INT(len, 21 * GH_STORE_DATA_REC_SIZE + 2 * GH_STORE_COMMIT_REC_SIZE);
    size_t start = len - GH_STORE_DATA_REC_SIZE; /* rec 20 */
    tu_seg_path(p0, sizeof p0, dir, 0);
    int bad = 0;
    for (size_t o = start; o < len; o++) {
        char seg1[700];
        tu_seg_path(seg1, sizeof seg1, dir, 1);
        unlink(seg1); /* a recovery commit may have rotated last time; never here */
        if (tmp_write_file(p0, snap, o) != 0) {
            bad++;
            continue;
        }
        struct gh_store *st = gh_store_open(dir, NULL);
        if (!st) {
            bad++;
            continue;
        }
        struct gh_store_stats s;
        gh_store_get_stats(st, &s);
        int ok = s.recovered_bytes_discarded == o - start && s.recovery_have_last &&
                 s.recovery_last_rec_no == 19 && s.recovery_last_seq == 19 &&
                 s.next_rec_no == 20;
        ok &= gh_store_close(st) == 0;
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        ok &= tu_scan_all(dir, &a, &ss, 0) == 0;
        ok &= records_ok(&a, 0, 20);
        for (size_t k = 0; ok && k < a.n; k++)
            ok &= a.v[k].commit_flags ==
                  (k < 16 ? GH_STORE_COMMIT_NORMAL : GH_STORE_COMMIT_RECOVERY);
        ok &= ss.tail_incomplete == 0 && ss.corrupt_records == 0;
        tu_vec_free(&a);
        if (!ok) {
            fprintf(stderr, "  torn DATA at offset %zu (start %zu) failed\n", o, start);
            bad++;
        }
    }
    CHECK_EQ_INT(bad, 0);
    free(snap);
}

/* Torn tail in a segment other than seg 0, after rotations: same guarantees
 * as the seg-0 case, and the earlier segments are untouched. */
static void test_torn_every_offset_rotated(void)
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
    CHECK_EQ_INT(gh_store_flush(st), 0); /* last record on disk: DATA 299 */
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    uint64_t last = s.cur_seg_no;
    CHECK(last > 0);

    /* F = first record of the last written batch (its COMMIT is queued). */
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 300));
    size_t F = a.n;
    for (size_t k = 0; k < a.n; k++)
        if (a.v[k].commit_flags == GH_STORE_COMMIT_UNKNOWN) {
            F = k;
            break;
        }
    tu_vec_free(&a);
    CHECK(F < 300);

    char pl[700];
    tu_seg_path(pl, sizeof pl, dir, last);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(tmp_slurp(pl, &snap, &len), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    if (!snap)
        return;
    CHECK(len >= GH_STORE_DATA_REC_SIZE);
    size_t start = len - GH_STORE_DATA_REC_SIZE; /* rec 299 */
    int bad = 0;
    for (size_t o = start; o < len; o++) {
        for (uint64_t later = last + 1; later <= last + 2; later++) {
            char pn[700];
            tu_seg_path(pn, sizeof pn, dir, later);
            unlink(pn); /* close's or a previous recovery's COMMIT segment */
        }
        if (tmp_write_file(pl, snap, o) != 0) {
            bad++;
            continue;
        }
        st = gh_store_open(dir, &c);
        if (!st) {
            bad++;
            continue;
        }
        gh_store_get_stats(st, &s);
        int ok = s.recovered_bytes_discarded == o - start && s.recovery_last_rec_no == 298 &&
                 s.next_rec_no == 299;
        ok &= gh_store_close(st) == 0;
        int nseg = 0;
        ok &= segments_tile(dir, c.seg_max_bytes, &nseg);
        ok &= tu_scan_all(dir, &a, &ss, 0) == 0;
        ok &= records_ok(&a, 0, 299);
        for (size_t k = 0; ok && k < a.n; k++)
            ok &= a.v[k].commit_flags ==
                  (k < F ? GH_STORE_COMMIT_NORMAL : GH_STORE_COMMIT_RECOVERY);
        ok &= ss.tail_incomplete == 0 && ss.corrupt_records == 0;
        tu_vec_free(&a);
        if (!ok) {
            fprintf(stderr, "  torn DATA in seg %" PRIu64 " at offset %zu (start %zu) failed\n",
                    last, o, start);
            bad++;
        }
    }
    CHECK_EQ_INT(bad, 0);
    free(snap);
}

/* Truncate inside the final COMMIT at every offset: all 21 DATA records
 * survive; the last batch loses its commit time and gets RECOVERY. */
static void test_torn_every_offset_commit(void)
{
    char dir[600], p0[700];
    new_dir(dir, sizeof dir);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(build_21(dir, 0, &snap, &len), 0);
    if (!snap)
        return;
    CHECK_EQ_INT(len, 21 * GH_STORE_DATA_REC_SIZE + 3 * GH_STORE_COMMIT_REC_SIZE);
    size_t start = len - GH_STORE_COMMIT_REC_SIZE;
    tu_seg_path(p0, sizeof p0, dir, 0);
    int bad = 0;
    for (size_t o = start; o < len; o++) {
        if (tmp_write_file(p0, snap, o) != 0) {
            bad++;
            continue;
        }
        struct gh_store *st = gh_store_open(dir, NULL);
        if (!st) {
            bad++;
            continue;
        }
        struct gh_store_stats s;
        gh_store_get_stats(st, &s);
        int ok = s.recovered_bytes_discarded == o - start && s.recovery_last_rec_no == 20 &&
                 s.next_rec_no == 21;
        ok &= gh_store_close(st) == 0;
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        ok &= tu_scan_all(dir, &a, &ss, 0) == 0;
        ok &= records_ok(&a, 0, 21);
        for (size_t k = 0; ok && k < a.n; k++)
            ok &= a.v[k].commit_flags ==
                  (k < 16 ? GH_STORE_COMMIT_NORMAL : GH_STORE_COMMIT_RECOVERY);
        tu_vec_free(&a);
        if (!ok) {
            fprintf(stderr, "  torn COMMIT at offset %zu (start %zu) failed\n", o, start);
            bad++;
        }
    }
    CHECK_EQ_INT(bad, 0);
    free(snap);
}

/* Garbage after a clean close: three kinds, each fully discarded. */
static void test_garbage_appended(void)
{
    char dir[600], p0[700];
    new_dir(dir, sizeof dir);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(build_21(dir, 0, &snap, &len), 0);
    if (!snap)
        return;
    tu_seg_path(p0, sizeof p0, dir, 0);

    unsigned char junk[3][GH_STORE_DATA_REC_SIZE];
    size_t junk_len[3];
    /* 1: pseudo-random bytes */
    unsigned x = 12345u;
    for (size_t i = 0; i < 37; i++) {
        x = x * 1103515245u + 12345u;
        junk[0][i] = (unsigned char)(x >> 16);
    }
    junk_len[0] = 37;
    /* 2: valid length, wrong CRC */
    struct gh_msg m = tu_msg(21);
    uint8_t wire[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, wire), 0);
    hand_data_record(junk[1], 21, wire);
    junk[1][4] ^= 0xFF;
    junk_len[1] = GH_STORE_DATA_REC_SIZE;
    /* 3: correct outer framing + CRC, embedded gh_msg with a bad inner CRC */
    wire[30] ^= 0x01; /* inside soil_pct; inner CRC now wrong */
    hand_data_record(junk[2], 21, wire);
    junk_len[2] = GH_STORE_DATA_REC_SIZE;

    for (int k = 0; k < 3; k++) {
        CHECK_EQ_INT(tmp_write_file(p0, snap, len), 0);
        CHECK_EQ_INT(tmp_append_file(p0, junk[k], junk_len[k]), 0);

        /* Reader before recovery: garbage is the last segment's tail, which
         * a reader must treat as a write in progress: DEBUG, not WARN. */
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        int warn_before = log_count(" WARN ");
        int dbg_before = log_count("in-progress or torn data");
        CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
        CHECK_EQ_INT(log_count(" WARN "), warn_before);
        CHECK_EQ_INT(log_count("in-progress or torn data"), dbg_before + 1);
        CHECK(log_count("DEBUG test_store[") > 0);
        CHECK(records_ok(&a, 0, 21));
        CHECK_EQ_INT(ss.tail_incomplete, 1);
        CHECK_EQ_INT(ss.corrupt_records, 0);
        tu_vec_free(&a);

        struct gh_store *st = gh_store_open(dir, NULL);
        CHECK(st != NULL);
        if (!st)
            continue;
        struct gh_store_stats s;
        gh_store_get_stats(st, &s);
        CHECK_EQ_INT(s.recovered_bytes_discarded, junk_len[k]);
        CHECK_EQ_INT(s.next_rec_no, 21);
        CHECK_EQ_INT(gh_store_close(st), 0);
        CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
        CHECK(records_ok(&a, 0, 21));
        CHECK_EQ_INT(ss.commit_unknown, 0);
        CHECK_EQ_INT(ss.tail_incomplete, 0);
        tu_vec_free(&a);
    }
    free(snap);
}

/* A bad record in an older segment is real corruption: WARN, counted,
 * rest of that segment skipped, every yielded record still valid. */
static void test_corrupt_older_segment(void)
{
    char dir[600], p0[700];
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
    CHECK_EQ_INT(append_range(st, 0, 200), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    tu_seg_path(p0, sizeof p0, dir, 0);
    unsigned char *b;
    size_t n;
    CHECK_EQ_INT(tmp_slurp(p0, &b, &n), 0);
    if (n < 1000) {
        free(b);
        return;
    }
    b[5 * GH_STORE_DATA_REC_SIZE + 40] ^= 0x10; /* inside rec 5's payload */
    CHECK_EQ_INT(tmp_write_file(p0, b, n), 0);
    free(b);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK_EQ_INT(ss.corrupt_records, 1);
    CHECK(a.n > 0 && a.n < 200);
    int valid = 1, increasing = 1;
    for (size_t k = 0; k < a.n; k++) {
        valid &= tu_msg_ok(&a.v[k].msg, a.v[k].rec_no);
        if (k)
            increasing &= a.v[k].rec_no > a.v[k - 1].rec_no;
    }
    CHECK(valid);
    CHECK(increasing);
    CHECK(a.n >= 5 && a.v[4].rec_no == 4 && a.v[5].rec_no > 5); /* gap after rec 4 */
    CHECK_EQ_INT(a.n, 199); /* resync: only rec 5 is lost */
    CHECK(a.v[a.n - 1].rec_no == 199);
    tu_vec_free(&a);
    CHECK(log_contains("WARN  test_store["));
    CHECK(log_contains("corrupt record at offset 480"));
}

/* A bad record in the middle of the LAST segment, with valid records after
 * it, is corruption, not a torn tail: readers WARN and resync; recovery
 * must not truncate (that would destroy fsynced records and reuse their
 * rec_nos), but seal the segment and continue in a new one. */
static void test_corrupt_mid_last_segment(void)
{
    char dir[600], p0[700];
    new_dir(dir, sizeof dir);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(build_21(dir, 0, &snap, &len), 0); /* closed: all committed */
    if (!snap)
        return;
    tu_seg_path(p0, sizeof p0, dir, 0);
    snap[3 * GH_STORE_DATA_REC_SIZE + 40] ^= 0x10; /* inside rec 3's payload */
    CHECK_EQ_INT(tmp_write_file(p0, snap, len), 0);
    free(snap);

    /* Reader before recovery: WARN (not DEBUG), everything after rec 3. */
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    int warn_before = log_count(" WARN ");
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK_EQ_INT(log_count(" WARN "), warn_before + 1);
    CHECK_EQ_INT(ss.corrupt_records, 1);
    CHECK_EQ_INT(ss.tail_incomplete, 0);
    CHECK_EQ_INT(a.n, 20);
    int ok = 1;
    for (size_t k = 0; k < a.n; k++)
        ok &= a.v[k].rec_no == (k < 3 ? k : k + 1) && tu_msg_ok(&a.v[k].msg, a.v[k].rec_no);
    CHECK(ok);
    tu_vec_free(&a);

    /* Recovery: no truncation, segment sealed, rec_no continues at 21. */
    struct gh_store *st = gh_store_open(dir, NULL);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.recovered_bytes_discarded, 0);
    CHECK_EQ_INT(s.recovery_corrupt_regions, 1);
    CHECK_EQ_INT(s.cur_seg_no, 1);
    CHECK_EQ_INT(s.next_rec_no, 21);
    CHECK(log_contains("mid-segment corruption at offset 288"));
    CHECK_EQ_INT(file_size(p0), (off_t)len);
    CHECK_EQ_INT(append_range(st, 21, 26), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK_EQ_INT(a.n, 25); /* 0..2, 4..25 */
    CHECK_EQ_INT(ss.corrupt_records, 1);
    CHECK_EQ_INT(ss.tail_incomplete, 0);
    CHECK_EQ_INT(ss.commit_unknown, 0);
    ok = 1;
    for (size_t k = 0; k < a.n; k++) {
        ok &= tu_msg_ok(&a.v[k].msg, a.v[k].rec_no);
        ok &= a.v[k].rec_no == (k < 3 ? k : k + 1); /* strictly increasing, no reuse */
    }
    CHECK(ok);
    tu_vec_free(&a);
}

/* A valid-CRC DATA record whose rec_no does not increase (e.g. a rec_no
 * reused after an unrecoverable older-segment corruption) is skipped with a
 * WARN and counted, so the COMMIT join never pairs it with the wrong batch. */
static void test_rec_no_out_of_order(void)
{
    char dir[600], p0[700];
    new_dir(dir, sizeof dir);
    unsigned char *snap = NULL;
    size_t len = 0;
    CHECK_EQ_INT(build_21(dir, 0, &snap, &len), 0);
    free(snap);
    tu_seg_path(p0, sizeof p0, dir, 0);
    struct gh_msg m = tu_msg(5);
    uint8_t wire[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, wire), 0);
    unsigned char rec[GH_STORE_DATA_REC_SIZE];
    hand_data_record(rec, 5, wire); /* duplicate of rec 5, after rec 20 */
    CHECK_EQ_INT(tmp_append_file(p0, rec, sizeof rec), 0);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    int warn_before = log_count(" WARN ");
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 21));
    CHECK_EQ_INT(ss.rec_no_out_of_order, 1);
    CHECK_EQ_INT(ss.commit_unknown, 0);
    CHECK_EQ_INT(log_count(" WARN "), warn_before + 1);
    CHECK(log_contains("out-of-order rec_no 5"));
    tu_vec_free(&a);
}

/* Last segment holds only a COMMIT (close moved the final COMMIT into a new
 * segment): recovery must walk back to find the last rec_no and continue. */
static void test_reopen_commit_only_last(void)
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
    CHECK_EQ_INT(append_range(st, 0, 31), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    char p1[700];
    tu_seg_path(p1, sizeof p1, dir, 1);
    CHECK_EQ_INT(file_size(p1), GH_STORE_COMMIT_REC_SIZE); /* COMMIT only */

    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.next_rec_no, 31);
    CHECK_EQ_INT(s.recovered_bytes_discarded, 0);
    CHECK(s.recovery_have_last && s.recovery_last_rec_no == 30);
    CHECK_EQ_INT(s.cur_seg_no, 1);
    CHECK_EQ_INT(append_range(st, 31, 41), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 0, 41));
    int all_normal = 1;
    for (size_t k = 0; k < a.n; k++)
        all_normal &= a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL;
    CHECK(all_normal); /* no RECOVERY COMMIT was needed */
    CHECK_EQ_INT(ss.commit_unknown + ss.rec_no_out_of_order + ss.corrupt_records, 0);
    tu_vec_free(&a);
}

/* Segments vanishing mid-scan. The callback deletes victims (in order) on
 * the first record, i.e. while the scan is still in segment 0 (already read
 * into memory). Retention deletes oldest-first, so a vanished segment with
 * an older one still present is not retention: WARN. Deleting 0, 1, 2 in
 * order is exactly what retention does: silent. */
struct vanish_ctx {
    char victim[3][700];
    int nvictims;
    int deleted;
    struct tu_vec v;
};

static int vanish_cb(const struct gh_store_rec *r, void *ctx)
{
    struct vanish_ctx *vc = ctx;
    if (!vc->deleted) {
        vc->deleted = 1;
        for (int i = 0; i < vc->nvictims; i++)
            if (unlink(vc->victim[i]) != 0)
                perror("unlink victim");
    }
    return tu_collect(r, &vc->v);
}

static void test_scan_retention_order_silent(void)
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
    CHECK_EQ_INT(append_range(st, 0, 200), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK(tu_count_segments(dir) >= 4);

    struct vanish_ctx vc;
    memset(&vc, 0, sizeof vc);
    vc.nvictims = 3;
    for (int i = 0; i < 3; i++)
        tu_seg_path(vc.victim[i], sizeof vc.victim[i], dir, (uint64_t)i);
    int warn_before = log_count(" WARN ");
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(gh_store_scan(dir, NULL, vanish_cb, &vc, &ss), 0);
    CHECK_EQ_INT(ss.segments_vanished, 2); /* segs 1 and 2; seg 0 was already read */
    CHECK_EQ_INT(log_count(" WARN "), warn_before);
    CHECK(vc.v.n > 0 && vc.v.v[vc.v.n - 1].rec_no == 199);
    tu_vec_free(&vc.v);
}

static void test_scan_segment_vanishes(void)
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
    CHECK_EQ_INT(append_range(st, 0, 200), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);
    CHECK(tu_count_segments(dir) >= 4);

    struct vanish_ctx vc;
    memset(&vc, 0, sizeof vc);
    vc.nvictims = 1;
    tu_seg_path(vc.victim[0], sizeof vc.victim[0], dir, 2);
    int warn_before = log_count(" WARN ");
    int err_before = log_count(" ERROR ");
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(gh_store_scan(dir, NULL, vanish_cb, &vc, &ss), 0);
    CHECK(vc.deleted);
    CHECK_EQ_INT(ss.segments_vanished, 1);
    CHECK_EQ_INT(ss.corrupt_records, 0);
    /* seg 2 gone while segs 0 and 1 remain: not retention, so WARN. */
    CHECK_EQ_INT(log_count(" WARN "), warn_before + 1);
    CHECK(log_contains("not retention"));
    CHECK_EQ_INT(log_count(" ERROR "), err_before);
    int valid = 1;
    size_t gaps = 0;
    for (size_t k = 0; k < vc.v.n; k++) {
        valid &= tu_msg_ok(&vc.v.v[k].msg, vc.v.v[k].rec_no);
        valid &= vc.v.v[k].seg_no != 2;
        if (k && vc.v.v[k].rec_no != vc.v.v[k - 1].rec_no + 1)
            gaps++;
    }
    CHECK(valid);
    CHECK_EQ_INT(gaps, 1); /* exactly the deleted segment's records missing */
    CHECK(vc.v.n > 0 && vc.v.v[vc.v.n - 1].rec_no == 199);
    tu_vec_free(&vc.v);
}

/* Injected write/fsync failure: FAILED state, everything refused, error
 * logged, and close + reopen recovers every committed record. */
static void failed_case(enum gh_store_fault kind, const char *expect_log)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.batch_records = 4;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 12), 0);
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.records_committed, 12);

    gh_store_test_fault(kind, 0, EIO);
    int failed_at = -1, failed_rc = 0;
    for (uint64_t i = 12; i < 40; i++) {
        struct gh_msg m = tu_msg(i);
        int r = gh_store_append(st, &m);
        if (r != 0) {
            failed_at = (int)i;
            failed_rc = r;
            break;
        }
    }
    CHECK_EQ_INT(failed_at, 15); /* the 4th append of the batch flushes */
    /* -2: rec 15 was accepted into the batch, then the flush failed, so it
     * may or may not be on disk (FSYNC case: it is, see below). */
    CHECK_EQ_INT(failed_rc, -2);
    gh_store_get_stats(st, &s);
    CHECK(s.failed);
    CHECK(s.write_errors >= 1);
    CHECK_EQ_INT(s.records_committed, 12);

    struct gh_msg m = tu_msg(16);
    CHECK_EQ_INT(gh_store_append(st, &m), -1);
    CHECK_EQ_INT(gh_store_flush(st), -1);
    CHECK_EQ_INT(gh_store_poll(st), -1);
    CHECK(log_contains(expect_log));
    CHECK(log_contains("entering FAILED state"));
    CHECK_EQ_INT(gh_store_close(st), -1);
    gh_store_test_fault(GH_STORE_FAULT_NONE, 0, 0);

    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.recovered_bytes_discarded, kind == GH_STORE_FAULT_WRITE ? 76 : 0);
    CHECK(s.next_rec_no >= 12);
    CHECK_EQ_INT(gh_store_close(st), 0);

    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    /* WRITE fault wrote half of [COMMIT(8..11)][DATA 12..15] = 212 bytes:
     * the COMMIT, rec 12, and 76 torn bytes -> 13 records survive.
     * FSYNC fault: the whole batch was written, only fsync failed -> 16. */
    CHECK_EQ_INT(a.n, kind == GH_STORE_FAULT_WRITE ? 13 : 16);
    CHECK(records_ok(&a, 0, a.n)); /* contiguous, content intact */
    int flags_ok = 1;
    for (size_t k = 0; k < a.n; k++)
        flags_ok &= k < 12 ? a.v[k].commit_flags == GH_STORE_COMMIT_NORMAL
                           : a.v[k].commit_flags == GH_STORE_COMMIT_RECOVERY;
    CHECK(flags_ok);
    CHECK_EQ_INT(ss.corrupt_records + ss.tail_incomplete, 0);
    tu_vec_free(&a);
}

static void test_failed_state_write_fault(void)
{
    failed_case(GH_STORE_FAULT_WRITE, "write(segment): Input/output error (errno=5)");
}

static void test_failed_state_fsync_fault(void)
{
    failed_case(GH_STORE_FAULT_FSYNC, "fsync(segment): Input/output error (errno=5)");
}

/* Creating the store dir fsyncs its parent (else a power loss can drop the
 * whole dir entry); reopening an existing dir does not; a failing parent
 * fsync fails the open. */
static void test_parent_dir_fsync(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store *st = gh_store_open(dir, NULL);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(gh_store_close(st), 0);

    st = gh_store_open(dir, NULL); /* exists: no parent fsync, no new segment */
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.fsync_dir, 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    new_dir(dir, sizeof dir);
    gh_store_test_fault(GH_STORE_FAULT_FSYNC, 0, EIO); /* first fsync = parent */
    st = gh_store_open(dir, NULL);
    gh_store_test_fault(GH_STORE_FAULT_NONE, 0, 0);
    CHECK(st == NULL);
    if (st)
        gh_store_close(st);
    CHECK(log_contains("fsync(parent of"));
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
    c.max_segments = 1;
    CHECK(gh_store_open(dir, &c) == NULL);

    char missing[700];
    snprintf(missing, sizeof missing, "%s/does-not-exist", g_root);
    CHECK_EQ_INT(gh_store_scan(missing, NULL, NULL, NULL, NULL), -1);
    CHECK_EQ_INT(gh_store_close(NULL), 0);
}

/* Regression: closing right when the segment is full leaves the final COMMIT
 * alone in a fresh segment. Reopening must continue numbering, never restart
 * at 0. Every count is tried, so the rotation lands on each possible spot. */
static void test_reopen_keeps_rec_no_at_minimum_retention(void)
{
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = 4096;
    c.max_segments = 2;
    c.batch_records = 1;
    c.batch_ms = 0;
    int wrong = 0;
    for (uint64_t k = 1; k <= 200; k++) {
        char dir[600];
        new_dir(dir, sizeof dir);
        struct gh_store *st = gh_store_open(dir, &c);
        CHECK(st != NULL);
        if (!st)
            return;
        CHECK_EQ_INT(append_range(st, 0, k), 0);
        CHECK_EQ_INT(gh_store_close(st), 0);
        st = gh_store_open(dir, &c);
        CHECK(st != NULL);
        if (!st)
            return;
        struct gh_store_stats s;
        gh_store_get_stats(st, &s);
        if (s.next_rec_no != k)
            wrong++;
        CHECK_EQ_INT(gh_store_close(st), 0);
    }
    CHECK_EQ_INT(wrong, 0);
}

/* Regression for the reopen bug: the newest segment holds only a COMMIT and
 * every older segment is gone (what max_segments = 1 used to allow). There
 * is no DATA on disk, so recovery must take the next rec_no from the COMMIT
 * instead of restarting at 0. Same layout as test_reopen_commit_only_last;
 * seg 0 is deleted by hand. */
static void test_reopen_commit_only_no_older_segment(void)
{
    char dir[600];
    new_dir(dir, sizeof dir);
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = GH_STORE_DATA_REC_SIZE +
                      30 * (GH_STORE_COMMIT_REC_SIZE + GH_STORE_DATA_REC_SIZE); /* 4176 */
    c.max_segments = 2;
    c.batch_records = 1;
    c.batch_ms = 0;
    struct gh_store *st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    CHECK_EQ_INT(append_range(st, 0, 31), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    char p0[700], p1[700];
    tu_seg_path(p0, sizeof p0, dir, 0);
    tu_seg_path(p1, sizeof p1, dir, 1);
    CHECK_EQ_INT(file_size(p1), GH_STORE_COMMIT_REC_SIZE); /* COMMIT only */
    CHECK_EQ_INT(unlink(p0), 0);                           /* no DATA left */

    st = gh_store_open(dir, &c);
    CHECK(st != NULL);
    if (!st)
        return;
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    CHECK_EQ_INT(s.next_rec_no, 31);
    CHECK_EQ_INT(s.cur_seg_no, 1);
    CHECK_EQ_INT(append_range(st, 31, 41), 0);
    CHECK_EQ_INT(gh_store_close(st), 0);

    /* The new DATA continues at 31: no rec_no restarts at 0. */
    struct tu_vec a;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
    CHECK(records_ok(&a, 31, 10));
    CHECK_EQ_INT(ss.rec_no_out_of_order + ss.corrupt_records, 0);
    tu_vec_free(&a);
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
    RUN(test_recovery_rotates);
    RUN(test_retention);
    RUN(test_retention_at_open);
    RUN(test_reopen_keeps_rec_no_at_minimum_retention);
    RUN(test_torn_every_offset_data);
    RUN(test_torn_every_offset_commit);
    RUN(test_torn_every_offset_rotated);
    RUN(test_garbage_appended);
    RUN(test_corrupt_older_segment);
    RUN(test_corrupt_mid_last_segment);
    RUN(test_rec_no_out_of_order);
    RUN(test_reopen_commit_only_last);
    RUN(test_reopen_commit_only_no_older_segment);
    RUN(test_scan_segment_vanishes);
    RUN(test_scan_retention_order_silent);
    RUN(test_failed_state_write_fault);
    RUN(test_failed_state_fsync_fault);
    RUN(test_parent_dir_fsync);
    RUN(test_errors);

    int rc = TEST_REPORT();
    log_close();
    if (rc == 0)
        tmp_rm_rf(g_root);
    else
        fprintf(stderr, "  kept %s for inspection (log: %s)\n", g_root, g_log);
    return rc;
}
