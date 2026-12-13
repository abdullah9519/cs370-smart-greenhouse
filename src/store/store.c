/* store.c - writer side: open + recovery, batching, flush/fsync, rotation,
 * retention, close. See docs/CONTRACT.md section 5 for the invariants.
 *
 * Batch buffer layout: [queued COMMIT of the previous batch, if any][DATA...].
 * Segment cap: every byte added to buf, and the final COMMIT at close, goes
 * through ensure_room(), which guarantees seg_bytes + buf_len <= seg_max_bytes
 * before buf is written (flushing and/or rotating first). So a write never
 * makes a segment exceed its cap and no record is ever split across segments. A batch's DATA records always land in one segment; only
 * its COMMIT record can land in the next one (after a rotation). */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "store_internal.h"

struct gh_store {
    char *dir;
    int dirfd;
    int lockfd;
    int segfd;
    uint64_t seg_no;
    size_t seg_bytes;
    bool seg_unsynced;        /* segfd may hold bytes not yet fsynced */
    struct gh_store_cfg cfg;

    uint8_t *buf;
    size_t buf_len, buf_cap;
    unsigned buf_records;     /* DATA records in buf                */
    uint64_t buf_first_rec;   /* rec_no of first DATA in buf        */
    uint64_t buf_first_t_append;
    uint64_t buf_first_mono;  /* CLOCK_MONOTONIC when batch started */

    uint64_t next_rec;
    struct gh_store_stats stats;
};

/* ---- syscall wrappers (single place for write/fsync, see test hooks) ---- */

static int write_all(int fd, const uint8_t *p, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

#ifdef GH_STORE_TEST_HOOKS
/* Test-only fault injection; see store.h. Not compiled into the product. */
static enum gh_store_fault g_fault = GH_STORE_FAULT_NONE;
static unsigned g_fault_after;
static int g_fault_err;

void gh_store_test_fault(enum gh_store_fault f, unsigned after_ok_calls, int err)
{
    g_fault = f;
    g_fault_after = after_ok_calls;
    g_fault_err = err;
}

static int fault_fires(enum gh_store_fault kind)
{
    if (g_fault != kind)
        return 0;
    if (g_fault_after > 0) {
        g_fault_after--;
        return 0;
    }
    g_fault = GH_STORE_FAULT_NONE; /* one-shot */
    return 1;
}
#endif

static int st_write(int fd, const uint8_t *p, size_t len)
{
#ifdef GH_STORE_TEST_HOOKS
    if (fault_fires(GH_STORE_FAULT_WRITE)) {
        (void)write_all(fd, p, len / 2); /* leave a real torn tail */
        errno = g_fault_err;
        return -1;
    }
#endif
    return write_all(fd, p, len);
}

static int st_fsync(int fd)
{
#ifdef GH_STORE_TEST_HOOKS
    if (fault_fires(GH_STORE_FAULT_FSYNC)) {
        errno = g_fault_err;
        return -1;
    }
#endif
    return fsync(fd);
}

/* ---- helpers ---- */

static void set_failed(struct gh_store *st, const char *what)
{
    st->stats.write_errors++;
    log_errno(what);
    if (!st->stats.failed)
        LOG_ERROR("store %s: entering FAILED state; close and reopen to recover", st->dir);
    st->stats.failed = true;
}

static int fsync_dir(struct gh_store *st)
{
    if (st_fsync(st->dirfd) != 0) {
        set_failed(st, "fsync(store dir)");
        return -1;
    }
    st->stats.fsync_dir++;
    return 0;
}

/* After mkdir created `dir`, fsync its parent so the new entry survives a
 * power loss (create_segment only fsyncs `dir` itself). 0 or -1 (logged). */
static int fsync_parent(struct gh_store *st, const char *dir)
{
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/')
        len--;
    size_t cut = len;
    while (cut > 0 && dir[cut - 1] != '/')
        cut--;
    char *parent;
    if (cut == 0)
        parent = strdup(".");
    else if (cut == 1)
        parent = strdup("/");
    else
        parent = strndup(dir, cut - 1);
    if (!parent) {
        LOG_ERROR("store %s: out of memory (parent path)", dir);
        return -1;
    }
    int rc = -1;
    char what[64];
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        snprintf(what, sizeof what, "open(parent of %s)", st->dir);
        errno = e;
        log_errno(what);
    } else if (st_fsync(fd) != 0) {
        int e = errno;
        snprintf(what, sizeof what, "fsync(parent of %s)", st->dir);
        errno = e;
        log_errno(what);
    } else {
        st->stats.fsync_dir++;
        rc = 0;
    }
    if (fd >= 0 && close(fd) != 0)
        log_errno("close(store parent dir)");
    free(parent);
    return rc;
}

static int cfg_valid(const struct gh_store_cfg *c)
{
    if (c->seg_max_bytes < GH_STORE_SEG_MIN || c->seg_max_bytes > ((size_t)1 << 30)) {
        LOG_ERROR("store cfg: seg_max_bytes %zu out of range [%u, 2^30]", c->seg_max_bytes,
                  GH_STORE_SEG_MIN);
        return 0;
    }
    /* >= 2: right after a rotation the newest segment can hold no DATA (only
     * the queued COMMIT, or nothing). Keeping the previous segment means
     * recovery can always find the last durable rec_no on disk. */
    if (c->max_segments < 2) {
        LOG_ERROR("store cfg: max_segments must be >= 2");
        return 0;
    }
    if (c->batch_records < 1 || c->batch_records > GH_STORE_BATCH_MAX) {
        LOG_ERROR("store cfg: batch_records %u out of range [1, %u]", c->batch_records,
                  GH_STORE_BATCH_MAX);
        return 0;
    }
    return 1;
}

void gh_store_cfg_default(struct gh_store_cfg *cfg)
{
    if (!cfg)
        return;
    cfg->seg_max_bytes = 1u << 20;
    cfg->max_segments = 64;
    cfg->batch_records = 32;
    cfg->batch_ms = 1000;
}

/* Create segment seg_no as the new current segment. */
static int create_segment(struct gh_store *st, uint64_t seg_no)
{
    char name[32];
    st_seg_name(name, sizeof name, seg_no);
    int fd = openat(st->dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        int e = errno; /* snprintf may change errno */
        char what[64];
        snprintf(what, sizeof what, "openat(%s, O_CREAT|O_EXCL)", name);
        errno = e;
        set_failed(st, what);
        return -1;
    }
    st->segfd = fd;
    st->seg_no = seg_no;
    st->seg_bytes = 0;
    st->stats.segments_created++;
    st->stats.cur_seg_no = seg_no;
    return fsync_dir(st); /* make the new name durable */
}

/* Delete oldest segments while there are more than max_segments. */
static int apply_retention(struct gh_store *st)
{
    uint64_t *segs = NULL;
    size_t n = 0;
    if (st_list_segments(st->dirfd, st->dir, &segs, &n) != 0) {
        st->stats.write_errors++;
        return -1;
    }
    size_t deleted = 0;
    int rc = 0;
    for (size_t i = 0; n - i > st->cfg.max_segments; i++) {
        if (segs[i] == st->seg_no)
            break; /* never delete the current segment */
        char name[32];
        st_seg_name(name, sizeof name, segs[i]);
        if (unlinkat(st->dirfd, name, 0) != 0 && errno != ENOENT) {
            st->stats.write_errors++;
            LOG_ERROR("unlinkat(%s): %s", name, strerror(errno));
            rc = -1;
            break;
        }
        deleted++;
        st->stats.segments_deleted++;
        LOG_INFO("store retention: deleted %s", name);
    }
    free(segs);
    if (deleted && fsync_dir(st) != 0)
        rc = -1;
    return rc;
}

/* Seal the current segment (fsync it if it may hold unsynced bytes), start
 * the next, retention. Invariant 3 needs the fsync before the successor
 * exists. Normal rotations follow flush_raw and are already synced; the
 * recovery path is not (the dead writer may never have fsynced). */
static int rotate(struct gh_store *st)
{
    if (st->segfd >= 0 && st->seg_unsynced) {
        if (st_fsync(st->segfd) != 0) {
            set_failed(st, "fsync(segment) before rotate");
            return -1;
        }
        st->stats.fsync_file++;
        st->seg_unsynced = false;
    }
    if (st->segfd >= 0 && close(st->segfd) != 0) {
        set_failed(st, "close(segment)");
        st->segfd = -1;
        return -1;
    }
    st->segfd = -1;
    if (create_segment(st, st->seg_no + 1) != 0)
        return -1;
    /* A failed unlink is logged and counted but does not stop writing; the
     * next rotation retries. A failed directory fsync sets FAILED. */
    (void)apply_retention(st);
    return st->stats.failed ? -1 : 0;
}

/* Write buf, fsync, and queue the COMMIT for the DATA just made durable. */
static int flush_raw(struct gh_store *st)
{
    if (st->buf_len == 0)
        return 0;
    if (st_write(st->segfd, st->buf, st->buf_len) != 0) {
        set_failed(st, "write(segment)");
        return -1;
    }
    st->seg_bytes += st->buf_len;
    st->stats.bytes_written += st->buf_len;
    st->seg_unsynced = true;
    if (st_fsync(st->segfd) != 0) {
        set_failed(st, "fsync(segment)");
        return -1;
    }
    st->stats.fsync_file++;
    st->seg_unsynced = false;
    uint64_t t_commit = st_now_real_ns();

    unsigned nrec = st->buf_records;
    st->buf_len = 0;
    st->buf_records = 0;
    if (nrec == 0)
        return 0;

    st->stats.batches++;
    st->stats.records_committed += nrec;
    uint64_t lat = t_commit > st->buf_first_t_append ? t_commit - st->buf_first_t_append : 0;
    st->stats.last_commit_latency_ns = lat;
    if (lat > st->stats.max_commit_latency_ns)
        st->stats.max_commit_latency_ns = lat;

    struct st_commit c = {
        .first_rec = st->buf_first_rec,
        .last_rec = st->buf_first_rec + nrec - 1,
        .t_commit_ns = t_commit,
        .flags = GH_STORE_COMMIT_NORMAL,
    };
    /* The queued COMMIT may not fit in this segment; that is fine because
     * every write is preceded by ensure_room(), which rotates first. */
    st->buf_len = st_encode_commit(st->buf, &c);
    st->buf_first_mono = st_now_mono_ns(); /* age of the COMMIT-only buffer (poll) */
    return 0;
}

/* Make room for `need` more bytes in buf without breaking the segment cap. */
static int ensure_room(struct gh_store *st, size_t need)
{
    if (st->seg_bytes + st->buf_len + need <= st->cfg.seg_max_bytes)
        return 0;
    if (st->buf_records > 0 && flush_raw(st) != 0)
        return -1;
    if (st->seg_bytes + st->buf_len + need > st->cfg.seg_max_bytes)
        return rotate(st);
    return 0;
}

/* ---- recovery ---- */

/* log_errno("store recovery: <op>(<name>)"), preserving errno. */
static void log_errno_seg(const char *op, const char *name)
{
    int e = errno;
    char what[96];
    snprintf(what, sizeof what, "store recovery: %s(%s)", op, name);
    errno = e;
    log_errno(what);
}

struct rscan {
    bool have_data;
    uint64_t first_data_rec, last_data_rec, last_seq;
    enum gh_sensor last_sensor;
    bool have_commit;
    uint64_t max_commit_last;
};

static int rscan_cb(const struct st_rec *r, size_t off, void *ctx)
{
    (void)off;
    struct rscan *s = ctx;
    if (r->kind == ST_KIND_DATA) {
        if (!s->have_data)
            s->first_data_rec = r->rec_no;
        s->have_data = true;
        s->last_data_rec = r->rec_no;
        s->last_seq = r->msg.seq;
        s->last_sensor = r->msg.sensor_id;
    } else {
        if (!s->have_commit || r->c.last_rec > s->max_commit_last)
            s->max_commit_last = r->c.last_rec;
        s->have_commit = true;
    }
    return 0;
}

/* Scan + repair the last segment, find the last durable rec_no (walking back
 * through older segments if needed), cover any uncommitted tail with a
 * RECOVERY COMMIT, and open the last segment for append. */
static int recover(struct gh_store *st, const uint64_t *segs, size_t n)
{
    uint64_t last = segs[n - 1];
    char name[32];
    st_seg_name(name, sizeof name, last);

    uint8_t *buf;
    size_t len;
    int rr = st_read_segment(st->dirfd, last, &buf, &len);
    if (rr != 0) {
        if (rr == 1)
            LOG_ERROR("store recovery: segment %s vanished during open", name);
        return -1;
    }
    struct rscan s = {0};
    struct st_seg_result res;
    st_scan_buf(buf, len, rscan_cb, &s, &res);
    free(buf);

    int fd = openat(st->dirfd, name, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) {
        log_errno_seg("openat O_WRONLY", name);
        return -1;
    }
    st->segfd = fd;
    st->seg_no = last;
    st->stats.cur_seg_no = last;
    /* A killed writer may have written without fsyncing: until we fsync
     * this segment ourselves, treat its contents as not durable. */
    st->seg_unsynced = true;

    if (res.corrupt_regions > 0) {
        /* Valid records follow a bad one: this is corruption, not a torn
         * write. Truncating would destroy fsynced records (and let their
         * rec_nos be reused), so keep the file as it is, seal it, and
         * continue in a new segment. Readers report it as corrupt. */
        st->stats.recovery_corrupt_regions = res.corrupt_regions;
        st->seg_bytes = len;
        LOG_ERROR("store recovery: %s: mid-segment corruption at offset %zu (%u region%s); "
                  "sealing segment, not truncating",
                  name, res.first_bad_off, res.corrupt_regions,
                  res.corrupt_regions == 1 ? "" : "s");
        if (rotate(st) != 0)
            return -1;
    } else if (res.good_off < len) {
        size_t discard = len - res.good_off;
        if (ftruncate(fd, (off_t)res.good_off) != 0) {
            log_errno_seg("ftruncate", name);
            return -1;
        }
        if (st_fsync(fd) != 0) {
            log_errno_seg("fsync after truncate", name);
            return -1;
        }
        st->stats.fsync_file++;
        st->seg_unsynced = false;
        st->stats.recovered_bytes_discarded = discard;
        st->seg_bytes = res.good_off;
    } else {
        st->seg_bytes = res.good_off;
    }

    /* The last segment may hold only COMMITs (or nothing): walk back. */
    for (size_t i = n - 1; !s.have_data && i > 0; i--) {
        uint8_t *b;
        size_t l;
        int r = st_read_segment(st->dirfd, segs[i - 1], &b, &l);
        if (r != 0) {
            if (r == 1) { /* ENOENT is not logged by st_read_segment */
                char older[32];
                st_seg_name(older, sizeof older, segs[i - 1]);
                LOG_ERROR("store recovery: segment %s vanished during open", older);
            }
            return -1;
        }
        struct st_seg_result r2;
        st_scan_buf(b, l, rscan_cb, &s, &r2);
        free(b);
        if (r2.corrupt_regions > 0)
            LOG_WARN("store recovery: older segment %" PRIu64 " has %u corrupt region%s, first at "
                     "offset %zu (resynced; left untouched)", segs[i - 1], r2.corrupt_regions,
                     r2.corrupt_regions == 1 ? "" : "s", r2.first_bad_off);
        if (r2.good_off < l)
            LOG_WARN("store recovery: older segment %" PRIu64 " has %zu bad bytes at offset %zu "
                     "(left untouched)", segs[i - 1], l - r2.good_off, r2.good_off);
    }

    /* Resume after the highest rec_no seen in a DATA record OR covered by a
     * COMMIT. A COMMIT can outlive its DATA (it may be the only record in the
     * newest segment), so DATA alone could restart numbering at 0. */
    uint64_t next = s.have_data ? s.last_data_rec + 1 : 0;
    if (s.have_commit && s.max_commit_last + 1 > next)
        next = s.max_commit_last + 1;
    st->next_rec = next;
    st->stats.next_rec_no = st->next_rec;
    st->stats.recovery_have_last = s.have_data;
    if (s.have_data) {
        st->stats.recovery_last_rec_no = s.last_data_rec;
        st->stats.recovery_last_seq = s.last_seq;
        st->stats.recovery_last_sensor = s.last_sensor;
    }

    if (st->stats.recovered_bytes_discarded) {
        if (s.have_data)
            LOG_WARN("store recovery: %s: discarded %" PRIu64 " bytes of torn tail; last good "
                     "rec_no=%" PRIu64 " seq=%" PRIu64 " sensor=%s",
                     name, st->stats.recovered_bytes_discarded, s.last_data_rec, s.last_seq,
                     gh_sensor_name(s.last_sensor));
        else
            LOG_WARN("store recovery: %s: discarded %" PRIu64 " bytes of torn tail; no records",
                     name, st->stats.recovered_bytes_discarded);
    } else if (res.corrupt_regions == 0) {
        LOG_INFO("store open: %s clean (%zu bytes), next rec_no=%" PRIu64, name, st->seg_bytes,
                 st->next_rec);
    } else {
        LOG_INFO("store open: %s sealed, continuing in seg %" PRIu64 ", next rec_no=%" PRIu64,
                 name, st->seg_no, st->next_rec);
    }

    /* DATA after the last COMMIT was fsynced (or at least survived) but has
     * no commit time: cover it so readers can tell, and exclude it from
     * latency statistics. Only the last batch can be uncovered. */
    if (s.have_data && (!s.have_commit || s.max_commit_last < s.last_data_rec)) {
        uint64_t first = s.first_data_rec;
        if (s.have_commit && s.max_commit_last + 1 > first)
            first = s.max_commit_last + 1;
        struct st_commit c = {
            .first_rec = first,
            .last_rec = s.last_data_rec,
            .t_commit_ns = st_now_real_ns(),
            .flags = GH_STORE_COMMIT_RECOVERY,
        };
        if (ensure_room(st, GH_STORE_COMMIT_REC_SIZE) != 0)
            return -1;
        st->buf_len += st_encode_commit(st->buf + st->buf_len, &c);
        if (flush_raw(st) != 0)
            return -1;
        LOG_INFO("store recovery: rec_no %" PRIu64 "..%" PRIu64 " had no COMMIT; wrote RECOVERY "
                 "COMMIT", first, s.last_data_rec);
    }
    return 0;
}

/* ---- public API ---- */

static void free_store(struct gh_store *st)
{
    if (!st)
        return;
    if (st->segfd >= 0 && close(st->segfd) != 0)
        log_errno("close(segment)");
    if (st->lockfd >= 0 && close(st->lockfd) != 0) /* releases the flock */
        log_errno("close(store LOCK)");
    if (st->dirfd >= 0 && close(st->dirfd) != 0)
        log_errno("close(store dir)");
    free(st->buf);
    free(st->dir);
    free(st);
}

struct gh_store *gh_store_open(const char *dir, const struct gh_store_cfg *cfg)
{
    if (!dir) {
        LOG_ERROR("gh_store_open: NULL dir");
        return NULL;
    }
    struct gh_store_cfg c;
    if (cfg)
        c = *cfg;
    else
        gh_store_cfg_default(&c);
    if (!cfg_valid(&c))
        return NULL;

    struct gh_store *st = calloc(1, sizeof *st);
    if (!st) {
        LOG_ERROR("gh_store_open: out of memory");
        return NULL;
    }
    st->dirfd = st->lockfd = st->segfd = -1;
    st->cfg = c;
    st->dir = strdup(dir);
    /* Room for a full batch plus one queued COMMIT. */
    st->buf_cap = (size_t)c.batch_records * GH_STORE_DATA_REC_SIZE + GH_STORE_COMMIT_REC_SIZE;
    st->buf = malloc(st->buf_cap);
    if (!st->dir || !st->buf) {
        LOG_ERROR("gh_store_open: out of memory");
        free_store(st);
        return NULL;
    }

    if (mkdir(dir, 0755) == 0) {
        if (fsync_parent(st, dir) != 0) {
            free_store(st);
            return NULL;
        }
    } else if (errno != EEXIST) {
        LOG_ERROR("mkdir(%s): %s", dir, strerror(errno));
        free_store(st);
        return NULL;
    }
    st->dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (st->dirfd < 0) {
        LOG_ERROR("open(%s, O_DIRECTORY): %s", dir, strerror(errno));
        free_store(st);
        return NULL;
    }
    st->lockfd = openat(st->dirfd, "LOCK", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (st->lockfd < 0) {
        LOG_ERROR("openat(%s/LOCK): %s", dir, strerror(errno));
        free_store(st);
        return NULL;
    }
    if (flock(st->lockfd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK)
            LOG_ERROR("store %s: another writer holds the lock", dir);
        else
            LOG_ERROR("flock(%s/LOCK): %s", dir, strerror(errno));
        free_store(st);
        return NULL;
    }

    uint64_t *segs = NULL;
    size_t n = 0;
    if (st_list_segments(st->dirfd, dir, &segs, &n) != 0) {
        free_store(st);
        return NULL;
    }
    int rc;
    if (n == 0) {
        rc = create_segment(st, 0);
        st->next_rec = 0;
        if (rc == 0)
            LOG_INFO("store open: %s new, created seg 0", dir);
    } else {
        rc = recover(st, segs, n);
    }
    free(segs);
    /* Enforce the disk bound now, not only at the next rotation (matters
     * when max_segments was lowered between runs). As in rotate(), a failed
     * unlink is logged and counted only; a failed dir fsync sets FAILED. */
    if (rc == 0)
        (void)apply_retention(st);
    if (rc != 0 || st->stats.failed) {
        LOG_ERROR("gh_store_open(%s) failed", dir);
        free_store(st);
        return NULL;
    }
    st->stats.next_rec_no = st->next_rec;
    return st;
}

int gh_store_flush(struct gh_store *st)
{
    if (!st)
        return -1;
    if (st->stats.failed)
        return -1;
    if (st->buf_records == 0)
        return 0; /* a queued COMMIT alone waits for the next batch or close */
    return flush_raw(st);
}

/* True if the buffer (DATA, or only a queued COMMIT) is at least T old.
 * buf_first_mono is set by the first DATA of a batch, or when flush_raw
 * queues a COMMIT into an otherwise empty buffer. */
static int batch_expired(const struct gh_store *st)
{
    if (st->buf_len == 0 || st->cfg.batch_ms == 0)
        return 0;
    return st_now_mono_ns() - st->buf_first_mono >= (uint64_t)st->cfg.batch_ms * 1000000ull;
}

int gh_store_append(struct gh_store *st, const struct gh_msg *m)
{
    if (!st || !m)
        return -1;
    if (st->stats.failed)
        return -1;
    if (gh_msg_validate(m) != GH_MSG_OK) {
        st->stats.invalid_msgs++;
        LOG_WARN("store: refusing invalid record: %s", gh_msg_strerror(gh_msg_validate(m)));
        return -1;
    }
    if (ensure_room(st, GH_STORE_DATA_REC_SIZE) != 0 || st->stats.failed)
        return -1;

    uint64_t t_append = st_now_real_ns();
    size_t n = st_encode_data(st->buf + st->buf_len, st->next_rec, t_append, m);
    if (n == 0) { /* cannot happen after validate; keep it honest */
        st->stats.invalid_msgs++;
        return -1;
    }
    if (st->buf_records == 0) {
        st->buf_first_rec = st->next_rec;
        st->buf_first_t_append = t_append;
        st->buf_first_mono = st_now_mono_ns();
    }
    st->buf_len += n;
    st->buf_records++;
    st->next_rec++;
    st->stats.next_rec_no = st->next_rec;
    st->stats.records_appended++;

    /* The record is in the batch now: a failed flush is -2 ("accepted, then
     * the store FAILED; may or may not be on disk"), not -1 ("refused"). */
    if (st->buf_records >= st->cfg.batch_records || batch_expired(st))
        return flush_raw(st) == 0 ? 0 : -2;
    return 0;
}

int gh_store_poll(struct gh_store *st)
{
    if (!st || st->stats.failed)
        return -1;
    if (!batch_expired(st))
        return 0;
    /* A COMMIT-only buffer was never room-checked (DATA is, in append):
     * it may need a rotation first, exactly like the final COMMIT at close. */
    if (st->buf_records == 0 && ensure_room(st, 0) != 0)
        return -1;
    return flush_raw(st);
}

int gh_store_close(struct gh_store *st)
{
    if (!st)
        return 0;
    int rc = 0;
    if (st->stats.failed) {
        LOG_WARN("store %s: closing in FAILED state; %u records of the failed batch are not "
                 "confirmed durable (reopen recovers whatever reached the file)",
                 st->dir, st->buf_records);
        rc = -1;
    } else {
        if (st->buf_records > 0 && flush_raw(st) != 0)
            rc = -1;
        /* Final COMMIT (queued by the last flush), made durable now. */
        if (rc == 0 && st->buf_len > 0) {
            if (ensure_room(st, 0) != 0 || flush_raw(st) != 0)
                rc = -1;
        }
        if (rc == 0)
            LOG_INFO("store close: %s next rec_no=%" PRIu64 " fsyncs=%" PRIu64 "+%" PRIu64
                     " bytes=%" PRIu64, st->dir, st->next_rec, st->stats.fsync_file,
                     st->stats.fsync_dir, st->stats.bytes_written);
    }
    free_store(st);
    return rc;
}

void gh_store_get_stats(const struct gh_store *st, struct gh_store_stats *out)
{
    if (!out)
        return;
    if (!st) {
        memset(out, 0, sizeof *out);
        return;
    }
    *out = st->stats;
}
