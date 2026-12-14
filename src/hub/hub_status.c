/* hub_status.c - the status file: key=value lines, `backend=` first,
 * written to status.tmp and rename()d over status so readers never see a
 * partial file. Keys: docs/CONTRACT.md §3. */
#include "hub.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct sb {
    char *b;
    size_t cap, len;
    int over;
};

__attribute__((format(printf, 2, 3))) static void put(struct sb *s, const char *fmt, ...)
{
    if (s->over)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s->b + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= s->cap - s->len) {
        s->over = 1;
        return;
    }
    s->len += (size_t)n;
}

/* Values are free text only in analysis reasons: keep them on one line. */
static void clean_copy(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (ch < 0x20 || ch == 0x7f) ? ' ' : (char)ch;
    }
    dst[i] = '\0';
}

static const char *msg_err_key(int code)
{
    switch (code) {
    case GH_MSG_E_NULL: return "null";
    case GH_MSG_E_LEN: return "len";
    case GH_MSG_E_MAGIC: return "magic";
    case GH_MSG_E_VERSION: return "version";
    case GH_MSG_E_CRC: return "crc";
    case GH_MSG_E_RESERVED: return "reserved";
    case GH_MSG_E_ENUM: return "enum";
    case GH_MSG_E_FIELDS: return "fields";
    default: return "other";
    }
}

static const char *diag_name(int d)
{
    switch (d) {
    case GH_DIAG_SOIL_DRYING: return "SOIL_DRYING";
    case GH_DIAG_HEAT_STRESS: return "HEAT_STRESS";
    case GH_DIAG_SENSOR_SUSPECT: return "SENSOR_SUSPECT";
    default: return "INVALID";
    }
}

static const char *state_name(enum gh_state st)
{
    switch (st) {
    case GH_STATE_OK: return "OK";
    case GH_STATE_WATCH: return "WATCH";
    case GH_STATE_ALERT: return "ALERT";
    case GH_STATE_RECOVERING: return "RECOVERING";
    default: return "INVALID";
    }
}

static void put_val(struct sb *s, const char *pre, const char *key, int have, double v)
{
    if (!have)
        put(s, "%s.%s=-\n", pre, key);
    else if (isnan(v))
        put(s, "%s.%s=nan\n", pre, key);
    else
        put(s, "%s.%s=%.3f\n", pre, key, v);
}

static void put_decode(struct sb *s, const char *pre, uint64_t total, const uint64_t *by)
{
    put(s, "%s.decode_errors=%llu\n", pre, (unsigned long long)total);
    for (int e = GH_MSG_E_LEN; e < GH_MSG_E_COUNT; e++)
        put(s, "%s.decode_errors.%s=%llu\n", pre, msg_err_key(e), (unsigned long long)by[e]);
}

int hub_status_format(const struct hub *h, uint64_t real_ns, uint64_t mono_ns, long rss_kb,
                      char *buf, size_t cap)
{
    struct sb s = {buf, cap, 0, 0};
    if (cap == 0)
        return -1;
    buf[0] = '\0';
    put(&s, "backend=%s\n", gh_backend_name(h->conf.backend));
    put(&s, "timestamp_ns=%llu\n", (unsigned long long)real_ns);
    put(&s, "hub_version=%s\n", HUB_VERSION);
    put(&s, "pid=%ld\n", (long)h->pid);
    put(&s, "uptime_s=%llu\n", (unsigned long long)((mono_ns - h->start_mono_ns) / 1000000000ull));
    put(&s, "loop_iterations=%llu\n", (unsigned long long)h->loop_iterations);
    put(&s, "rss_kb=%ld\n", rss_kb);
    put(&s, "heartbeats=%llu\n", (unsigned long long)h->heartbeats);
    put(&s, "sim_conf=%s\n", h->have_conf ? "read" : "absent (defaults)");
    put(&s, "speed=%u\n", h->conf.speed);
    for (int i = 0; i < GH_SENSOR_COUNT; i++) {
        char lower[16];
        const char *n = gh_sensor_name((enum gh_sensor)i);
        size_t k = 0;
        for (; n[k] && k + 1 < sizeof lower; k++)
            lower[k] = (char)(n[k] >= 'A' && n[k] <= 'Z' ? n[k] - 'A' + 'a' : n[k]);
        lower[k] = '\0';
        put(&s, "period_ms_%s=%u\n", lower, h->conf.period_ms[i]);
    }
    put(&s, "stale_min_ms=%u\n", h->stale_min_ms);

    int open_total = 0;
    for (int c = 0; c < HUB_MAX_CONNS; c++)
        open_total += h->conns[c].fd >= 0;
    put(&s, "conns_open=%d\n", open_total);
    put(&s, "conns_accepted=%llu\n", (unsigned long long)h->conns_accepted);
    put(&s, "conns_rejected=%llu\n", (unsigned long long)h->conns_rejected);
    put(&s, "accept_fd_exhausted=%llu\n", (unsigned long long)h->accept_fd_exhausted);
    put(&s, "accept_errors=%llu\n", (unsigned long long)h->accept_errors);

    for (int i = 0; i < GH_SENSOR_COUNT; i++) {
        const struct hub_sensor *S = &h->sensors[i];
        const struct hub_sensor_counters *k = &h->ctr.s[i];
        char pre[32];
        snprintf(pre, sizeof pre, "sensor.%s", gh_sensor_name((enum gh_sensor)i));
        int open = 0;
        for (int c = 0; c < HUB_MAX_CONNS; c++)
            open += h->conns[c].fd >= 0 && h->conns[c].sensor == i;
        put(&s, "%s.state=%s\n", pre, hub_health_name(S->health.eff));
        put(&s, "%s.stale=%d\n", pre, S->health.stale);
        put(&s, "%s.stale_ms=%llu\n", pre, (unsigned long long)S->health.stale_ms);
        put(&s, "%s.backend=%s\n", pre,
            gh_backend_name(S->have_msg ? S->last.backend : h->conf.backend));
        if (S->have_msg) {
            put(&s, "%s.last_status=%s\n", pre, gh_status_name(S->last.status));
            put(&s, "%s.last_seq=%llu\n", pre, (unsigned long long)S->last.seq);
            put(&s, "%s.last_t_sample_ns=%llu\n", pre, (unsigned long long)S->last.t_sample_ns);
            put(&s, "%s.age_ms=%llu\n", pre,
                (unsigned long long)((mono_ns - S->last_rx_mono_ns) / 1000000ull));
        } else {
            put(&s, "%s.last_status=-\n%s.last_seq=-\n%s.last_t_sample_ns=-\n%s.age_ms=-\n", pre,
                pre, pre, pre);
        }
        switch (i) {
        case GH_SENSOR_SOIL:
            put_val(&s, pre, "soil_pct", S->have_msg, S->last.soil_pct);
            break;
        case GH_SENSOR_CLIMATE:
            put_val(&s, pre, "temp_c", S->have_msg, S->last.temp_c);
            put_val(&s, pre, "rh_pct", S->have_msg, S->last.rh_pct);
            break;
        default:
            put_val(&s, pre, "lux", S->have_msg, S->last.lux);
            break;
        }
        put(&s, "%s.peer_pid=%ld\n", pre, (long)S->peer_pid);
        put(&s, "%s.connections=%llu\n", pre, (unsigned long long)k->connections);
        put(&s, "%s.open_connections=%d\n", pre, open);
        put(&s, "%s.records=%llu\n", pre, (unsigned long long)k->records);
        put(&s, "%s.seq_gaps=%llu\n", pre, (unsigned long long)k->seq_gaps);
        put(&s, "%s.records_lost=%llu\n", pre, (unsigned long long)k->records_lost);
        put(&s, "%s.seq_regress=%llu\n", pre, (unsigned long long)k->seq_regress);
        put(&s, "%s.protocol_errors=%llu\n", pre, (unsigned long long)k->protocol_errors);
        put_decode(&s, pre, k->decode_errors, k->decode_err);
        put(&s, "%s.stale_events=%llu\n", pre, (unsigned long long)S->health.stale_events);
        put(&s, "%s.backend_mismatch=%llu\n", pre, (unsigned long long)S->backend_mismatch);
    }
    put_decode(&s, "unidentified", h->ctr.unidentified_decode_errors,
               h->ctr.unidentified_decode_err);

    struct gh_store_stats st;
    hub_store_totals(&h->store, &st);
    const struct hub_store *hs = &h->store;
    put(&s, "store.state=%s\n", h->store_closed ? "CLOSED" : hs->down ? "DEGRADED" : "OK");
    put(&s, "store.records_appended=%llu\n", (unsigned long long)st.records_appended);
    put(&s, "store.records_committed=%llu\n", (unsigned long long)st.records_committed);
    put(&s, "store.batches=%llu\n", (unsigned long long)st.batches);
    put(&s, "store.fsync_file=%llu\n", (unsigned long long)st.fsync_file);
    put(&s, "store.fsync_dir=%llu\n", (unsigned long long)st.fsync_dir);
    put(&s, "store.bytes_written=%llu\n", (unsigned long long)st.bytes_written);
    put(&s, "store.write_errors=%llu\n", (unsigned long long)st.write_errors);
    put(&s, "store.last_commit_latency_ns=%llu\n", (unsigned long long)st.last_commit_latency_ns);
    put(&s, "store.max_commit_latency_ns=%llu\n", (unsigned long long)st.max_commit_latency_ns);
    put(&s, "store.next_rec_no=%llu\n", (unsigned long long)st.next_rec_no);
    put(&s, "store.records_dropped_store_down=%llu\n", (unsigned long long)hs->dropped_down);
    put(&s, "store.records_dropped_store_refused=%llu\n", (unsigned long long)hs->dropped_refused);
    put(&s, "store.records_uncertain=%llu\n", (unsigned long long)hs->uncertain);
    put(&s, "store.reopens=%llu\n", (unsigned long long)hs->reopens);
    put(&s, "store.reopen_failures=%llu\n", (unsigned long long)hs->reopen_failures);
    put(&s, "store.degraded_events=%llu\n", (unsigned long long)hs->degraded_events);

    if (h->have_report) {
        const struct gh_report *r = &h->report;
        put(&s, "analysis.backend=%s\n", gh_backend_name(r->backend));
        put(&s, "analysis.generated_ns=%llu\n", (unsigned long long)r->generated_ns);
        put(&s, "analysis.degraded=%d\n", r->degraded ? 1 : 0);
        for (int d = 0; d < GH_DIAG_COUNT; d++) {
            const struct gh_diag_report *dr = &r->diag[d];
            char reason[GH_REASON_MAX];
            clean_copy(reason, sizeof reason, dr->reason);
            put(&s, "analysis.%s.state=%s\n", diag_name(d), state_name(dr->state));
            put(&s, "analysis.%s.confidence=%.3f\n", diag_name(d), dr->confidence);
            put(&s, "analysis.%s.degraded=%d\n", diag_name(d), dr->degraded ? 1 : 0);
            put(&s, "analysis.%s.reason=%s\n", diag_name(d), reason);
        }
    } else {
        put(&s, "analysis.state=unavailable\n");
    }
    return s.over ? -1 : (int)s.len;
}

static int write_all(int fd, const char *b, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, b, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        b += n;
        len -= (size_t)n;
    }
    return 0;
}

int hub_status_write(const struct hub *h, const char *buf, size_t len, const char **what)
{
    int fd = open(h->status_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        *what = "open(status.tmp)";
        return -1;
    }
    if (write_all(fd, buf, len) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        *what = "write(status.tmp)";
        return -1;
    }
    if (close(fd) != 0) {
        *what = "close(status.tmp)";
        return -1;
    }
    if (rename(h->status_tmp, h->status_path) != 0) {
        *what = "rename(status.tmp, status)";
        return -1;
    }
    return 0;
}
