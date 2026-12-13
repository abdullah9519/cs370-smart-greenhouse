/* store_scan.c - read-only time-range scan with COMMIT join.
 *
 * DATA records wait in a FIFO until the COMMIT covering them is seen; the
 * FIFO persists across segments because after a rotation a batch's COMMIT is
 * the first record of the next segment. A writer puts at most batch_records
 * (<= GH_STORE_BATCH_MAX) DATA records between COMMITs, so the default
 * capacity GH_STORE_PENDING_DEFAULT (= BATCH_MAX + 1) never overflows for a
 * log written by this code. On overflow the oldest record is yielded with
 * commit_flags = UNKNOWN and counted.
 *
 * Live writer: the snapshot of segment names is taken once. A bad record
 * followed by a valid one is corruption in any segment (WARN, resync at the
 * next valid record): a write in progress is only ever a tail. Every listed
 * segment except the last was fsynced before its successor existed, so a bad
 * tail there is also corruption (WARN). A bad/incomplete tail in the last
 * listed segment is a write in progress (DEBUG). A listed segment that is
 * gone (ENOENT) is skipped and counted; silently if every older listed
 * segment is gone too (retention), with a WARN otherwise. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "store_internal.h"

struct scan_ctx {
    uint64_t t_from, t_to;
    gh_store_cb cb;
    void *user;
    struct gh_store_scan_stats *ss;
    struct gh_store_rec *ring;
    unsigned cap, head, count;
    uint64_t seg_no;
    bool have_last;   /* a DATA record has been accepted */
    uint64_t last_rec; /* rec_no of the last accepted DATA record */
};

/* 1 if the user callback asked to stop. */
static int yield(struct scan_ctx *sc, const struct gh_store_rec *r)
{
    if (r->msg.t_sample_ns < sc->t_from || r->msg.t_sample_ns >= sc->t_to)
        return 0;
    if (r->commit_flags == GH_STORE_COMMIT_UNKNOWN)
        sc->ss->commit_unknown++;
    sc->ss->yielded++;
    return sc->cb && sc->cb(r, sc->user) ? 1 : 0;
}

static struct gh_store_rec *front(struct scan_ctx *sc)
{
    return &sc->ring[sc->head];
}

static void pop(struct scan_ctx *sc)
{
    sc->head = (sc->head + 1) % sc->cap;
    sc->count--;
}

static int on_record(const struct st_rec *r, size_t off, void *ctx)
{
    struct scan_ctx *sc = ctx;
    if (r->kind == ST_KIND_DATA) {
        /* rec_no must strictly increase; the FIFO join depends on it. */
        if (sc->have_last && r->rec_no <= sc->last_rec) {
            sc->ss->rec_no_out_of_order++;
            LOG_WARN("store scan: seg %" PRIu64 " offset %zu: out-of-order rec_no %" PRIu64
                     " after %" PRIu64 "; skipped", sc->seg_no, off, r->rec_no, sc->last_rec);
            return 0;
        }
        sc->have_last = true;
        sc->last_rec = r->rec_no;
        if (sc->count == sc->cap) {
            struct gh_store_rec old = *front(sc);
            pop(sc);
            sc->ss->pending_overflow++;
            if (yield(sc, &old))
                return 1;
        }
        struct gh_store_rec *slot = &sc->ring[(sc->head + sc->count) % sc->cap];
        memset(slot, 0, sizeof *slot);
        slot->rec_no = r->rec_no;
        slot->seg_no = sc->seg_no;
        slot->t_append_ns = r->t_append_ns;
        slot->commit_flags = GH_STORE_COMMIT_UNKNOWN;
        slot->msg = r->msg;
        sc->count++;
        return 0;
    }
    /* COMMIT: release every pending record up to last_rec. */
    while (sc->count > 0 && front(sc)->rec_no <= r->c.last_rec) {
        struct gh_store_rec out = *front(sc);
        pop(sc);
        if (out.rec_no >= r->c.first_rec) {
            out.t_commit_ns = r->c.t_commit_ns;
            out.commit_seg_no = sc->seg_no;
            out.commit_flags = r->c.flags;
        }
        if (yield(sc, &out))
            return 1;
    }
    return 0;
}

int gh_store_scan(const char *dir, const struct gh_store_scan_opts *opts, gh_store_cb cb,
                  void *ctx, struct gh_store_scan_stats *out)
{
    struct gh_store_scan_stats ss;
    memset(&ss, 0, sizeof ss);
    if (out)
        memset(out, 0, sizeof *out);
    if (!dir) {
        LOG_ERROR("gh_store_scan: NULL dir");
        return -1;
    }

    struct scan_ctx sc = {
        .t_from = opts ? opts->t_from_ns : 0,
        .t_to = opts && opts->t_to_ns ? opts->t_to_ns : UINT64_MAX, /* 0 = no bound */
        .cb = cb,
        .user = ctx,
        .ss = &ss,
        .cap = opts && opts->pending_cap ? opts->pending_cap : GH_STORE_PENDING_DEFAULT,
    };
    sc.ring = malloc((size_t)sc.cap * sizeof *sc.ring);
    if (!sc.ring) {
        LOG_ERROR("gh_store_scan: out of memory (pending_cap=%u)", sc.cap);
        return -1;
    }

    int dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        LOG_ERROR("gh_store_scan: open(%s): %s", dir, strerror(errno));
        free(sc.ring);
        return -1;
    }
    uint64_t *segs = NULL;
    size_t n = 0;
    int rc = st_list_segments(dirfd, dir, &segs, &n);
    int stopped = 0;

    for (size_t i = 0; rc == 0 && !stopped && i < n; i++) {
        uint8_t *buf;
        size_t len;
        int rr = st_read_segment(dirfd, segs[i], &buf, &len);
        if (rr == 1) { /* gone since listing */
            ss.segments_vanished++;
            /* Retention deletes oldest-first, so if any older listed segment
             * still exists, retention cannot explain this gap. */
            for (size_t j = 0; j < i; j++) {
                char older[32];
                struct stat sb;
                st_seg_name(older, sizeof older, segs[j]);
                if (fstatat(dirfd, older, &sb, 0) == 0) {
                    LOG_WARN("store scan: seg %" PRIu64 " vanished but older seg %" PRIu64
                             " still exists (not retention); its records are missing",
                             segs[i], segs[j]);
                    break;
                }
            }
            continue;
        }
        if (rr != 0) {
            rc = -1;
            break;
        }
        sc.seg_no = segs[i];
        struct st_seg_result res;
        stopped = st_scan_buf(buf, len, on_record, &sc, &res);
        free(buf);
        if (res.corrupt_regions > 0) {
            /* Valid records after a bad one: corruption in any segment,
             * including the last (a write in progress is only ever a tail). */
            ss.corrupt_records += res.corrupt_regions;
            LOG_WARN("store scan: seg %" PRIu64 " has a corrupt record at offset %zu (%u corrupt "
                     "region%s; resynced at the next valid record)", segs[i], res.first_bad_off,
                     res.corrupt_regions, res.corrupt_regions == 1 ? "" : "s");
        }
        if (stopped || res.end == ST_PARSE_OK)
            continue;
        if (i == n - 1) {
            ss.tail_incomplete++;
            LOG_DEBUG("store scan: seg %" PRIu64 " ends with %zu bytes of in-progress or torn "
                      "data at offset %zu (end of data)", segs[i], len - res.good_off,
                      res.good_off);
        } else {
            ss.corrupt_records++;
            LOG_WARN("store scan: seg %" PRIu64 " has a %s record at offset %zu; skipping the "
                     "remaining %zu bytes of this segment", segs[i],
                     res.end == ST_PARSE_BAD ? "corrupt" : "truncated", res.good_off,
                     len - res.good_off);
        }
    }

    /* Whatever never saw a COMMIT. */
    while (rc == 0 && !stopped && sc.count > 0) {
        struct gh_store_rec r = *front(&sc);
        pop(&sc);
        stopped = yield(&sc, &r);
    }

    free(segs);
    free(sc.ring);
    if (close(dirfd) != 0)
        log_errno("close(store dir)");
    if (out)
        *out = ss;
    return rc;
}
