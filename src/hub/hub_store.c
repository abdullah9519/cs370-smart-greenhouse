/* hub_store.c - the hub's store wrapper: append results, FAILED -> close ->
 * reopen with backoff, drop counters. See hub.h and CONTRACT §5. */
#include "hub.h"

#include <string.h>

#include "log.h"

static void add_stats(struct gh_store_stats *acc, const struct gh_store_stats *s)
{
    acc->records_appended += s->records_appended;
    acc->records_committed += s->records_committed;
    acc->batches += s->batches;
    acc->fsync_file += s->fsync_file;
    acc->fsync_dir += s->fsync_dir;
    acc->bytes_written += s->bytes_written;
    acc->segments_created += s->segments_created;
    acc->segments_deleted += s->segments_deleted;
    acc->write_errors += s->write_errors;
    acc->invalid_msgs += s->invalid_msgs;
    if (s->max_commit_latency_ns > acc->max_commit_latency_ns)
        acc->max_commit_latency_ns = s->max_commit_latency_ns;
    acc->last_commit_latency_ns = s->last_commit_latency_ns;
    acc->cur_seg_no = s->cur_seg_no;
    acc->next_rec_no = s->next_rec_no;
}

/* Close the current instance and keep its counters. */
static int close_instance(struct hub_store *hs)
{
    if (!hs->st)
        return 0;
    struct gh_store_stats s;
    gh_store_get_stats(hs->st, &s);
    int rc = gh_store_close(hs->st); /* always frees; the store logged any failure */
    hs->st = NULL;
    add_stats(&hs->prev, &s);
    return rc;
}

static void go_down(struct hub_store *hs, uint64_t now, const char *why)
{
    int rc = close_instance(hs);
    hs->down = 1;
    hs->down_since_ns = now;
    hs->backoff_ms = HUB_STORE_BACKOFF_MIN_MS;
    hs->next_reopen_ns = now + (uint64_t)hs->backoff_ms * 1000000ull;
    hs->last_summary_ns = now;
    hs->dropped_at_down = hs->dropped_down;
    hs->attempts_this_outage = 0;
    hs->degraded_events++;
    LOG_ERROR("STORE DEGRADED: %s%s; records are not stored until the store reopens "
              "(retry in %llu ms, backoff up to %u s)",
              why, rc != 0 ? " (close reported a failure)" : "",
              (unsigned long long)hs->backoff_ms, HUB_STORE_BACKOFF_MAX_MS / 1000u);
}

int hub_store_start(struct hub_store *hs, const char *dir, const struct gh_store_cfg *cfg,
                    uint64_t now_mono_ns)
{
    memset(hs, 0, sizeof *hs);
    if (!dir || strlen(dir) >= sizeof hs->dir)
        return -1;
    memcpy(hs->dir, dir, strlen(dir) + 1);
    if (cfg)
        hs->cfg = *cfg;
    else
        gh_store_cfg_default(&hs->cfg);
    hs->st = gh_store_open(hs->dir, &hs->cfg);
    if (!hs->st) {
        go_down(hs, now_mono_ns, "gh_store_open failed at startup");
        return 1;
    }
    return 0;
}

void hub_store_append(struct hub_store *hs, const struct gh_msg *m, uint64_t now_mono_ns)
{
    if (hs->down || !hs->st) {
        hs->dropped_down++;
        return;
    }
    int rc = gh_store_append(hs->st, m);
    if (rc == 0)
        return;
    if (rc == -2) {
        /* accepted, then the flush failed: maybe on disk, not dropped */
        hs->uncertain++;
        go_down(hs, now_mono_ns, "flush failed after the record was accepted");
        return;
    }
    hs->dropped_refused++;
    struct gh_store_stats s;
    gh_store_get_stats(hs->st, &s);
    if (s.failed)
        go_down(hs, now_mono_ns, "append refused and the store is FAILED");
}

static void try_reopen(struct hub_store *hs, uint64_t now)
{
    hs->attempts_this_outage++;
    hs->st = gh_store_open(hs->dir, &hs->cfg);
    if (hs->st) {
        hs->down = 0;
        hs->reopens++;
        LOG_INFO("STORE RECOVERED after %.1f s (%llu reopen attempt(s)); %llu record(s) dropped "
                 "while down",
                 (double)(now - hs->down_since_ns) / 1e9,
                 (unsigned long long)hs->attempts_this_outage,
                 (unsigned long long)(hs->dropped_down - hs->dropped_at_down));
        return;
    }
    hs->reopen_failures++;
    hs->backoff_ms *= 2;
    if (hs->backoff_ms > HUB_STORE_BACKOFF_MAX_MS)
        hs->backoff_ms = HUB_STORE_BACKOFF_MAX_MS;
    hs->next_reopen_ns = now + (uint64_t)hs->backoff_ms * 1000000ull;
    LOG_DEBUG("store reopen failed; next try in %llu ms", (unsigned long long)hs->backoff_ms);
    if (now - hs->last_summary_ns >= HUB_STORE_SUMMARY_NS) {
        hs->last_summary_ns = now;
        LOG_WARN("store still DEGRADED after %.0f s: %llu reopen attempt(s) failed, %llu "
                 "record(s) dropped so far; next try in %llu ms",
                 (double)(now - hs->down_since_ns) / 1e9,
                 (unsigned long long)hs->attempts_this_outage,
                 (unsigned long long)(hs->dropped_down - hs->dropped_at_down),
                 (unsigned long long)hs->backoff_ms);
    }
}

void hub_store_poll(struct hub_store *hs, uint64_t now_mono_ns)
{
    if (hs->down) {
        if (now_mono_ns >= hs->next_reopen_ns)
            try_reopen(hs, now_mono_ns);
        return;
    }
    if (hs->st && gh_store_poll(hs->st) != 0)
        go_down(hs, now_mono_ns, "gh_store_poll failed");
}

int hub_store_stop(struct hub_store *hs)
{
    int rc = close_instance(hs);
    if (rc != 0)
        LOG_ERROR("store close reported a failure; the last batch may not be durable");
    return rc;
}

void hub_store_totals(const struct hub_store *hs, struct gh_store_stats *out)
{
    *out = hs->prev;
    out->failed = hs->down;
    if (hs->st) {
        struct gh_store_stats s;
        gh_store_get_stats(hs->st, &s);
        add_stats(out, &s);
        out->failed = s.failed;
    }
}
