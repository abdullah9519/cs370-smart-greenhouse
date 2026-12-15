/* hub.c - the gh_hub process: configuration, signals, heartbeat, and the
 * poll() loop that ties sockets, store, health, analysis and the status
 * file together. See hub.h and docs/CONTRACT.md §1-§3, §5.
 *
 * Single thread. The hub never forks (CONTRACT §5 single-writer rule):
 * the store's flock must never be inherited by a child. */
#include "hub.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "analysis.h"
#include "log.h"
#include "simconf.h"

static struct hub g_hub; /* large (store wrapper, tables): static */

/* ------------------------------------------------------------- helpers */

static int clock_now(clockid_t id, uint64_t *out)
{
    struct timespec ts;
    if (clock_gettime(id, &ts) != 0) {
        log_errno(id == CLOCK_MONOTONIC ? "clock_gettime(CLOCK_MONOTONIC)"
                                        : "clock_gettime(CLOCK_REALTIME)");
        return -1;
    }
    *out = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return 0;
}

/* 1 if a rate-limited line may be logged now. The caller reports and then
 * clears r->suppressed. */
static int rl_may(struct hub_rl *r, uint64_t now)
{
    if (!r->used || now - r->last_ns >= HUB_LOG_RL_NS) {
        r->used = 1;
        r->last_ns = now;
        return 1;
    }
    r->suppressed++;
    return 0;
}

/* Resident set size in KiB from /proc/self/statm; -1 if unavailable. */
static long rss_kb(void)
{
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    if (close(fd) != 0)
        log_errno("close(/proc/self/statm)");
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    unsigned long size = 0, resident = 0;
    long page = sysconf(_SC_PAGESIZE);
    if (sscanf(buf, "%lu %lu", &size, &resident) != 2 || page <= 0)
        return -1;
    return (long)(resident * (unsigned long)page / 1024);
}

static const char *sname(int s)
{
    return gh_sensor_name((enum gh_sensor)s);
}

/* ------------------------------------------------------------ heartbeat */

/* GH_HEARTBEAT_FD, same rules as the sensor workers (CONTRACT §3):
 * absent -> -1; an open pipe opened for writing -> fd (made non-blocking,
 * close-on-exec); anything else -> -2 with a reason. */
static int heartbeat_fd_from_env(const char **why)
{
    const char *v = getenv("GH_HEARTBEAT_FD");
    if (!v || !*v)
        return -1;
    long fd = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9' || fd > 1000000) {
            *why = "GH_HEARTBEAT_FD is not a file descriptor number";
            return -2;
        }
        fd = fd * 10 + (*p - '0');
    }
    if (fcntl((int)fd, F_GETFD) < 0) {
        *why = "GH_HEARTBEAT_FD is not an open file descriptor";
        return -2;
    }
    struct stat sb;
    if (fstat((int)fd, &sb) != 0 || !S_ISFIFO(sb.st_mode)) {
        *why = "GH_HEARTBEAT_FD is not a pipe";
        return -2;
    }
    int fl = fcntl((int)fd, F_GETFL);
    if (fl >= 0 && (fl & O_ACCMODE) != O_WRONLY && (fl & O_ACCMODE) != O_RDWR) {
        *why = "GH_HEARTBEAT_FD is not open for writing (the read end of the pipe?)";
        return -2;
    }
    if (fl < 0 || fcntl((int)fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        fcntl((int)fd, F_SETFD, FD_CLOEXEC) != 0) {
        log_errno("fcntl(GH_HEARTBEAT_FD)");
        *why = "GH_HEARTBEAT_FD cannot be made non-blocking";
        return -2;
    }
    return (int)fd;
}

/* One byte per tick. 0, or -1 if the supervisor is gone. */
static int heartbeat(struct hub *h)
{
    if (h->hb_fd < 0)
        return 0;
    if (h->parent_pid > 0 && getppid() != h->parent_pid) {
        LOG_WARN("parent process changed (was pid %ld, now %ld): supervisor gone; shutting down",
                 (long)h->parent_pid, (long)getppid());
        return -1;
    }
    for (;;) {
        ssize_t n = write(h->hb_fd, "h", 1);
        if (n == 1) {
            h->heartbeats++;
            return 0;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            h->heartbeat_busy++; /* supervisor has not read yet; we are alive */
            return 0;
        }
        if (n < 0 && errno == EPIPE) {
            LOG_WARN("heartbeat pipe closed (supervisor gone); shutting down");
            return -1;
        }
        if (!h->hb_err_logged) {
            log_errno("write(heartbeat fd)");
            h->hb_err_logged = 1;
        }
        return 0;
    }
}

/* --------------------------------------------------------------- health */

static void health_changed(struct hub *h, int s, const struct hub_hev *ev, const char *cause)
{
    struct hub_sensor *S = &h->sensors[s];
    int eff = S->health.eff;
    if (eff == HUB_HEALTH_UNKNOWN) /* cannot happen: no path back to UNKNOWN */
        return;
    if (ev->prev == HUB_HEALTH_UNKNOWN || eff < ev->prev)
        LOG_INFO("%s health %s -> %s (%s)", sname(s), hub_health_name(ev->prev),
                 hub_health_name(eff), cause);
    else
        LOG_WARN("%s health %s -> %s (%s)", sname(s), hub_health_name(ev->prev),
                 hub_health_name(eff), cause);
    /* Not forwarded to the analysis: it sees record status through
     * analysis_feed and judges staleness itself (CONTRACT §2). */
}

/* ---------------------------------------------------------- connections */

static void close_conn(struct hub *h, struct hub_conn *c, const char *why)
{
    char who[24];
    snprintf(who, sizeof who, "%s", c->sensor >= 0 ? sname(c->sensor) : "unidentified");
    LOG_INFO("connection from pid %ld (%s) closed: %s; records=%llu seq_gaps=%llu lost=%llu "
             "regress=%llu decode_errors=%llu",
             (long)c->pid, who, why, (unsigned long long)c->records, (unsigned long long)c->gaps,
             (unsigned long long)c->lost, (unsigned long long)c->regress,
             (unsigned long long)c->decode_errors);
    if (close(c->fd) != 0)
        log_errno("close(connection)");
    hub_conn_reset(c);
    (void)h;
}

/* The peer ended the connection (EOF, reset, recv error). If it was the
 * last open connection bound to its sensor, the hub's best evidence is
 * that the worker process is gone: tell the analysis (CONTRACT §2), which
 * marks the sensor DOWN until its next record. Connections the hub closes
 * itself (protocol error, shutdown) do not come here. */
static void peer_gone(struct hub *h, struct hub_conn *c, const char *why)
{
    int s = c->sensor;
    close_conn(h, c, why);
    if (s < 0)
        return;
    for (int i = 0; i < HUB_MAX_CONNS; i++)
        if (h->conns[i].fd >= 0 && h->conns[i].sensor == s)
            return; /* another connection (e.g. the new worker) still serves s */
    LOG_INFO("%s: last connection ended (%s): analysis marks the sensor process down until "
             "its next record",
             sname(s), why);
    analysis_sensor_health((enum gh_sensor)s, GH_STATUS_FAULT);
}

static void on_record(struct hub *h, struct hub_conn *c, const struct gh_msg *m, uint64_t now)
{
    int s = (int)m->sensor_id;
    struct hub_sensor *S = &h->sensors[s];
    S->have_msg = 1;
    S->last = *m;
    S->last_rx_mono_ns = now;
    S->peer_pid = c->pid;
    if (m->backend != h->conf.backend) {
        S->backend_mismatch++;
        if (rl_may(&h->rl_backend, now)) {
            LOG_WARN("%s record from pid %ld is labeled %s but the run is %s; stored and shown "
                     "with its own label (%llu similar line(s) suppressed)",
                     sname(s), (long)c->pid, gh_backend_name(m->backend),
                     gh_backend_name(h->conf.backend),
                     (unsigned long long)h->rl_backend.suppressed);
            h->rl_backend.suppressed = 0;
        }
    }
    hub_store_append(&h->store, m, now);
    analysis_feed(m);
    struct hub_hev ev = hub_health_record(&S->health, m->status, now);
    if (ev.recovered)
        LOG_INFO("%s data RECOVERED: records arriving again after %llu ms without one", sname(s),
                 (unsigned long long)ev.silent_ms);
    if (ev.changed) {
        char cause[96];
        snprintf(cause, sizeof cause, "record seq %llu status %s from pid %ld",
                 (unsigned long long)m->seq, gh_status_name(m->status), (long)c->pid);
        health_changed(h, s, &ev, cause);
    }
}

static void drain(struct hub *h, struct hub_conn *c, uint64_t now)
{
    for (int i = 0; i < HUB_DRAIN_MAX; i++) {
        uint8_t buf[GH_MSG_WIRE_SIZE + 1];
        ssize_t n = hub_net_recv(c->fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            if (errno == ECONNRESET) {
                peer_gone(h, c, "connection reset");
                return;
            }
            log_errno("recv(connection)");
            peer_gone(h, c, "recv error");
            return;
        }
        if (n == 0) {
            peer_gone(h, c, "EOF");
            return;
        }
        struct gh_msg m;
        struct hub_pkt_info pi;
        int rc = hub_conn_packet(c, &h->ctr, buf, (size_t)n, &m, &pi);
        if (rc == HUB_PKT_BAD) {
            if (rl_may(&h->rl_decode, now)) {
                LOG_WARN("dropped bad packet from pid %ld (%s): %s (length %zd); %llu similar "
                         "line(s) suppressed",
                         (long)c->pid, c->sensor >= 0 ? sname(c->sensor) : "unidentified",
                         gh_msg_strerror(pi.decode_rc), n,
                         (unsigned long long)h->rl_decode.suppressed);
                h->rl_decode.suppressed = 0;
            }
            continue;
        }
        if (rc == HUB_PKT_PROTO) {
            LOG_WARN("protocol error: connection from pid %ld is bound to %s but sent a %s record "
                     "(seq %llu); closing it",
                     (long)c->pid, sname(c->sensor), sname(pi.wrong_sensor),
                     (unsigned long long)m.seq);
            close_conn(h, c, "protocol error (sensor switch)");
            return;
        }
        struct hub_sensor *S = &h->sensors[c->sensor];
        if (pi.first) {
            LOG_INFO("%s: pid %ld on a new connection, first seq %llu (%s)", sname(c->sensor),
                     (long)c->pid, (unsigned long long)m.seq,
                     S->bound_pid == c->pid ? "reconnect of the same worker process"
                     : m.seq == 0
                         ? "new worker process"
                         : "worker already running (seq continues), not seen by this hub before");
            S->bound_pid = c->pid;
        }
        if ((pi.gap || pi.regress) && rl_may(&h->rl_gap, now)) {
            if (pi.gap)
                LOG_WARN("%s pid %ld: %llu record(s) lost before seq %llu (transport loss within "
                         "one connection); %llu similar line(s) suppressed",
                         sname(c->sensor), (long)c->pid, (unsigned long long)pi.gap,
                         (unsigned long long)m.seq, (unsigned long long)h->rl_gap.suppressed);
            else
                LOG_WARN("%s pid %ld: seq went backwards to %llu within one connection; %llu "
                         "similar line(s) suppressed",
                         sname(c->sensor), (long)c->pid, (unsigned long long)m.seq,
                         (unsigned long long)h->rl_gap.suppressed);
            h->rl_gap.suppressed = 0;
        }
        on_record(h, c, &m, now);
    }
}

static void accept_all(struct hub *h, uint64_t now)
{
    for (;;) {
        pid_t pid = 0;
        int fd = hub_net_accept(h->lfd, &pid);
        if (fd < 0) {
            int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK)
                return;
            if (e == ECONNABORTED || e == EPROTO)
                continue;
            /* EMFILE/ENFILE (or any other persistent error): stop polling
             * the listener until the next tick, so a full fd table costs
             * one accept attempt a second instead of a busy loop. */
            h->listen_enabled = 0;
            struct hub_rl *rl;
            if (e == EMFILE || e == ENFILE) {
                h->accept_fd_exhausted++;
                rl = &h->rl_fd;
            } else {
                h->accept_errors++;
                rl = &h->rl_accept;
            }
            if (rl_may(rl, now)) {
                log_errno("accept4(hub.sock)");
                LOG_WARN("not accepting connections until the next tick (%llu fd-exhausted, %llu "
                         "other accept errors so far; %llu similar line(s) suppressed)",
                         (unsigned long long)h->accept_fd_exhausted,
                         (unsigned long long)h->accept_errors,
                         (unsigned long long)rl->suppressed);
                rl->suppressed = 0;
            }
            return;
        }
        struct hub_conn *slot = NULL;
        for (int i = 0; i < HUB_MAX_CONNS && !slot; i++)
            if (h->conns[i].fd < 0)
                slot = &h->conns[i];
        if (!slot) {
            h->conns_rejected++;
            if (close(fd) != 0)
                log_errno("close(rejected connection)");
            if (rl_may(&h->rl_reject, now)) {
                LOG_WARN("connection table full (%d): rejected a connection from pid %ld (%llu "
                         "rejected so far; %llu similar line(s) suppressed)",
                         HUB_MAX_CONNS, (long)pid, (unsigned long long)h->conns_rejected,
                         (unsigned long long)h->rl_reject.suppressed);
                h->rl_reject.suppressed = 0;
            }
            continue;
        }
        hub_conn_open(slot, fd, pid, now);
        h->conns_accepted++;
        LOG_INFO("connection accepted from pid %ld", (long)pid);
    }
}

/* ---------------------------------------------------------- status/stats */

static void write_status(struct hub *h, uint64_t mono)
{
    static char buf[HUB_STATUS_MAX];
    uint64_t real;
    if (clock_now(CLOCK_REALTIME, &real) != 0)
        real = 0;
    int n = hub_status_format(h, real, mono, rss_kb(), buf, sizeof buf);
    if (n < 0) {
        LOG_ERROR("status file does not fit in %d bytes; not written", HUB_STATUS_MAX);
        return;
    }
    const char *what = "?";
    if (hub_status_write(h, buf, (size_t)n, &what) != 0) {
        if (errno != h->status_errno) { /* once per errno */
            h->status_errno = errno;
            log_errno(what);
        }
        return;
    }
    if (h->status_errno) {
        LOG_INFO("status file written again");
        h->status_errno = 0;
    }
}

static void log_stats(struct hub *h, uint64_t mono, const char *prefix)
{
    struct gh_store_stats st;
    hub_store_totals(&h->store, &st);
    int open = 0;
    for (int c = 0; c < HUB_MAX_CONNS; c++)
        open += h->conns[c].fd >= 0;
    char per[3][160];
    for (int i = 0; i < GH_SENSOR_COUNT; i++) {
        const struct hub_sensor_counters *k = &h->ctr.s[i];
        snprintf(per[i], sizeof per[i],
                 "%s=%s records=%llu gaps=%llu lost=%llu decode=%llu proto=%llu stale_events=%llu",
                 sname(i), hub_health_name(h->sensors[i].health.eff),
                 (unsigned long long)k->records, (unsigned long long)k->seq_gaps,
                 (unsigned long long)k->records_lost, (unsigned long long)k->decode_errors,
                 (unsigned long long)k->protocol_errors,
                 (unsigned long long)h->sensors[i].health.stale_events);
    }
    LOG_INFO("%sstats: uptime_s=%llu loops=%llu conns open=%d accepted=%llu rejected=%llu "
             "fd_exhausted=%llu unidentified_decode=%llu | %s | %s | %s | store=%s appended=%llu "
             "committed=%llu dropped_down=%llu refused=%llu uncertain=%llu reopens=%llu | "
             "heartbeats=%llu rss_kb=%ld",
             prefix, (unsigned long long)((mono - h->start_mono_ns) / 1000000000ull),
             (unsigned long long)h->loop_iterations, open, (unsigned long long)h->conns_accepted,
             (unsigned long long)h->conns_rejected, (unsigned long long)h->accept_fd_exhausted,
             (unsigned long long)h->ctr.unidentified_decode_errors, per[0], per[1], per[2],
             h->store_closed ? "CLOSED" : h->store.down ? "DEGRADED" : "OK",
             (unsigned long long)st.records_appended, (unsigned long long)st.records_committed,
             (unsigned long long)h->store.dropped_down,
             (unsigned long long)h->store.dropped_refused,
             (unsigned long long)h->store.uncertain, (unsigned long long)h->store.reopens,
             (unsigned long long)h->heartbeats, rss_kb());
}

/* Once a second. 0, or -1 if the supervisor is gone. */
static int tick(struct hub *h, uint64_t mono)
{
    if (heartbeat(h) != 0)
        return -1;
    if (!h->listen_enabled) {
        h->listen_enabled = 1;
        LOG_DEBUG("listener re-enabled");
    }
    for (int s = 0; s < GH_SENSOR_COUNT; s++) {
        struct hub_hev ev = hub_health_check(&h->sensors[s].health, mono);
        if (ev.went_stale)
            LOG_WARN("%s data stale: no record for %llu ms (limit %llu ms); reported as "
                     "staleness only, worker liveness is the supervisor's call",
                     sname(s), (unsigned long long)ev.silent_ms,
                     (unsigned long long)h->sensors[s].health.stale_ms);
        if (ev.changed)
            health_changed(h, s, &ev, "data stale");
    }
    uint64_t real;
    if (clock_now(CLOCK_REALTIME, &real) == 0)
        analysis_tick(real);
    if (analysis_report(&h->report) == 0) {
        h->have_report = 1;
        h->report_err_logged = 0;
    } else if (!h->report_err_logged) {
        LOG_ERROR("analysis_report failed; status shows the last good report");
        h->report_err_logged = 1;
    }
    if (mono >= h->next_stats_ns) {
        log_stats(h, mono, "");
        h->next_stats_ns = mono + HUB_STATS_INTERVAL_NS;
    }
    write_status(h, mono);
    return 0;
}

/* ----------------------------------------------------------------- loop */

/* Returns the exit code; *why names the reason for the log. */
static int run(struct hub *h, const char **why)
{
    uint64_t now;
    if (clock_now(CLOCK_MONOTONIC, &now) != 0) {
        *why = "clock failure";
        return HUB_EXIT_FAILURE;
    }
    uint64_t next_tick = now; /* tick at once: heartbeat + first status */
    struct pollfd pfd[2 + HUB_MAX_CONNS];
    int slot_of[2 + HUB_MAX_CONNS];
    for (;;) {
        if (clock_now(CLOCK_MONOTONIC, &now) != 0) {
            *why = "clock failure";
            return HUB_EXIT_FAILURE;
        }
        if (now >= next_tick) {
            if (tick(h, now) != 0) {
                *why = "supervisor gone";
                return HUB_EXIT_OK;
            }
            next_tick += HUB_TICK_NS;
            if (next_tick <= now) /* late (stopped, slow disk): no burst */
                next_tick = now + HUB_TICK_NS;
        }
        int np = 0;
        pfd[np] = (struct pollfd){.fd = h->sfd, .events = POLLIN};
        slot_of[np++] = -1;
        if (h->listen_enabled) {
            pfd[np] = (struct pollfd){.fd = h->lfd, .events = POLLIN};
            slot_of[np++] = -2;
        }
        for (int i = 0; i < HUB_MAX_CONNS; i++) {
            if (h->conns[i].fd < 0)
                continue;
            pfd[np] = (struct pollfd){.fd = h->conns[i].fd, .events = POLLIN};
            slot_of[np++] = i;
        }
        uint64_t wait_ns = next_tick > now ? next_tick - now : 0;
        int timeout = (int)((wait_ns + 999999ull) / 1000000ull);
        if (timeout > 1000)
            timeout = 1000;
        int r = poll(pfd, (nfds_t)np, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            log_errno("poll");
            *why = "poll failure";
            return HUB_EXIT_FAILURE;
        }
        h->loop_iterations++;
        if (clock_now(CLOCK_MONOTONIC, &now) != 0) {
            *why = "clock failure";
            return HUB_EXIT_FAILURE;
        }
        for (int i = 0; i < np && r > 0; i++) {
            if (!pfd[i].revents)
                continue;
            if (slot_of[i] == -1) {
                struct signalfd_siginfo si;
                ssize_t n;
                while ((n = read(h->sfd, &si, sizeof si)) == (ssize_t)sizeof si) {
                    if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                        *why = si.ssi_signo == SIGTERM ? "SIGTERM" : "SIGINT";
                        return HUB_EXIT_OK;
                    }
                }
                if (n < 0 && errno != EAGAIN && errno != EINTR)
                    log_errno("read(signalfd)");
            } else if (slot_of[i] == -2) {
                accept_all(h, now);
            } else if (h->conns[slot_of[i]].fd == pfd[i].fd) {
                drain(h, &h->conns[slot_of[i]], now);
            }
        }
        hub_store_poll(&h->store, now);
    }
}

/* ----------------------------------------------------------------- main */

/* Parse GH_HUB_STALE_MIN_MS: absent -> default; plain decimal 0..max. */
static int stale_min_from_env(uint32_t *out)
{
    const char *v = getenv("GH_HUB_STALE_MIN_MS");
    *out = HUB_STALE_MIN_MS_DEFAULT;
    if (!v || !*v)
        return 0;
    uint64_t x = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        x = x * 10 + (uint64_t)(*p - '0');
        if (x > HUB_STALE_MIN_MS_MAX)
            return -1;
    }
    *out = (uint32_t)x;
    return 0;
}

static void shutdown_hub(struct hub *h, const char *why)
{
    uint64_t now = h->start_mono_ns;
    (void)clock_now(CLOCK_MONOTONIC, &now);
    for (int i = 0; i < HUB_MAX_CONNS; i++)
        if (h->conns[i].fd >= 0)
            close_conn(h, &h->conns[i], "hub shutting down");
    if (h->lfd >= 0) {
        hub_net_unlink_if_ours(h->sock_path, h->sock_dev, h->sock_ino);
        if (close(h->lfd) != 0)
            log_errno("close(hub.sock)");
        h->lfd = -1;
    }
    hub_store_stop(&h->store);
    h->store_closed = 1;
    write_status(h, now);
    analysis_free();
    char prefix[64];
    snprintf(prefix, sizeof prefix, "shutdown (%s): ", why);
    log_stats(h, now, prefix);
    if (h->hb_fd >= 0) {
        if (close(h->hb_fd) != 0)
            log_errno("close(heartbeat fd)");
        h->hb_fd = -1;
    }
}

static int hub_body(struct hub *h, int argc, char **argv)
{
    const char *prog = (argc > 0 && argv && argv[0]) ? argv[0] : "gh_hub";
    if (argc != 1) {
        fprintf(stderr,
                "usage: %s\n"
                "  env GH_RUN_DIR          run directory (default ./run)\n"
                "  env GH_HEARTBEAT_FD     optional heartbeat pipe from the supervisor\n"
                "  env GH_HUB_STALE_MIN_MS optional staleness floor in ms (default %u)\n",
                prog, HUB_STALE_MIN_MS_DEFAULT);
        return HUB_EXIT_CONFIG;
    }
    const char *run_dir = getenv("GH_RUN_DIR");
    if (!run_dir || !*run_dir)
        run_dir = "./run";
    size_t rl = strlen(run_dir);
    if (rl >= sizeof h->run_dir || rl + sizeof "/hub.sock" > sizeof h->sock_path) {
        fprintf(stderr, "%s: GH_RUN_DIR is too long for the socket path (limit %zu bytes)\n",
                prog, sizeof h->sock_path - sizeof "/hub.sock");
        return HUB_EXIT_CONFIG;
    }
    memcpy(h->run_dir, run_dir, rl + 1);
    snprintf(h->sock_path, sizeof h->sock_path, "%s/hub.sock", run_dir);
    snprintf(h->status_path, sizeof h->status_path, "%s/status", run_dir);
    snprintf(h->status_tmp, sizeof h->status_tmp, "%s/status.tmp", run_dir);

    char path[HUB_PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/logs", run_dir);
    int mkdir_errno = (mkdir(path, 0755) != 0 && errno != EEXIST) ? errno : 0;
    snprintf(path, sizeof path, "%s/logs/hub.log", run_dir);
    log_init("hub", path); /* on failure it reports and logs to stderr only */
    if (mkdir_errno) {
        errno = mkdir_errno;
        log_errno("mkdir(logs)");
    }

    /* sim.conf: present -> must be valid (exit 2 like the workers);
     * absent -> defaults. */
    snprintf(path, sizeof path, "%s/sim.conf", run_dir);
    struct stat sb;
    simconf_defaults(&h->conf);
    if (stat(path, &sb) == 0) {
        char err[256];
        if (simconf_load(path, &h->conf, err, sizeof err) != 0) {
            LOG_ERROR("configuration error: cannot use %s: %s", path, err);
            return HUB_EXIT_CONFIG;
        }
        h->have_conf = 1;
    } else if (errno != ENOENT) {
        log_errno("stat(sim.conf)");
        LOG_ERROR("configuration error: cannot check %s", path);
        return HUB_EXIT_CONFIG;
    }
    /* From here on every line carries the data-source label. */
    log_set_label(gh_backend_name(h->conf.backend));

    if (stale_min_from_env(&h->stale_min_ms) != 0) {
        LOG_ERROR("configuration error: GH_HUB_STALE_MIN_MS must be plain decimal 0..%u",
                  HUB_STALE_MIN_MS_MAX);
        return HUB_EXIT_CONFIG;
    }
    const char *why = NULL;
    int hb = heartbeat_fd_from_env(&why);
    if (hb == -2) {
        LOG_ERROR("configuration error: %s", why);
        return HUB_EXIT_CONFIG;
    }
    h->hb_fd = hb;
    h->parent_pid = hb >= 0 ? getppid() : 0;

    struct gh_store_cfg scfg;
    gh_store_cfg_default(&scfg);
    char data[HUB_PATH_MAX + 16];
    snprintf(data, sizeof data, "%s/data", run_dir);

    LOG_INFO("startup: gh_hub %s pid=%ld run_dir=%s backend=%s (%s) speed=%ux period_ms "
             "soil=%u climate=%u light=%u stale_after_ms soil=%llu climate=%llu light=%llu "
             "(floor %u) store dir=%s seg_max_bytes=%zu max_segments=%u batch_records=%u "
             "batch_ms=%u heartbeat=%s",
             HUB_VERSION, (long)h->pid, run_dir, gh_backend_name(h->conf.backend),
             h->have_conf ? "from sim.conf" : "defaults: no sim.conf", h->conf.speed,
             h->conf.period_ms[0], h->conf.period_ms[1], h->conf.period_ms[2],
             (unsigned long long)hub_stale_ms(h->conf.period_ms[0], h->stale_min_ms),
             (unsigned long long)hub_stale_ms(h->conf.period_ms[1], h->stale_min_ms),
             (unsigned long long)hub_stale_ms(h->conf.period_ms[2], h->stale_min_ms),
             h->stale_min_ms, data, scfg.seg_max_bytes, scfg.max_segments, scfg.batch_records,
             scfg.batch_ms, hb >= 0 ? "supervised" : "none");

    h->lfd = hub_net_listen(h->sock_path, &h->sock_dev, &h->sock_ino);
    if (h->lfd < 0)
        return HUB_EXIT_FAILURE; /* logged (another hub, or socket error) */
    h->listen_enabled = 1;

    uint64_t now;
    if (clock_now(CLOCK_MONOTONIC, &now) != 0) {
        shutdown_hub(h, "clock failure");
        return HUB_EXIT_FAILURE;
    }
    if (hub_store_start(&h->store, data, &scfg, now) < 0) {
        LOG_ERROR("configuration error: store directory path too long");
        shutdown_hub(h, "configuration error");
        return HUB_EXIT_CONFIG;
    }
    /* The analysis gets the same run settings as the hub: sim.conf, or the
     * defaults when there is none. */
    struct gh_analysis_cfg acfg;
    acfg.backend = h->conf.backend;
    acfg.speed = h->conf.speed;
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        acfg.period_ms[i] = h->conf.period_ms[i];
    if (analysis_init(&acfg) != 0) {
        LOG_ERROR("analysis_init failed");
        shutdown_hub(h, "analysis_init failed");
        return HUB_EXIT_FAILURE;
    }
    LOG_INFO("listening on %s; analysis started backend=%s speed=%u period_ms=%u/%u/%u",
             h->sock_path, gh_backend_name(acfg.backend), acfg.speed, acfg.period_ms[0],
             acfg.period_ms[1], acfg.period_ms[2]);
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        hub_health_init(&h->sensors[i].health, h->conf.period_ms[i], h->stale_min_ms, now);
    h->next_stats_ns = now + HUB_STATS_INTERVAL_NS;

    const char *reason = "?";
    int rc = run(h, &reason);
    LOG_INFO("stopping: %s", reason);
    shutdown_hub(h, reason);
    return rc;
}

int hub_main(int argc, char **argv)
{
    /* Signals first: SIGTERM/SIGINT stay blocked and are read from a
     * signalfd in the poll loop, so a stop that arrives during startup is
     * handled by the loop's first poll (clean exit 0), never by the default
     * action. SIGPIPE must never kill the hub; SIGHUP is ignored. The mask
     * is not restored: the process exits right after hub_main returns. */
    struct hub *h = &g_hub;
    memset(h, 0, sizeof *h);
    h->lfd = -1;
    h->sfd = -1;
    h->hb_fd = -1;
    h->pid = getpid();
    for (int i = 0; i < HUB_MAX_CONNS; i++)
        hub_conn_reset(&h->conns[i]);
    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    if (sigprocmask(SIG_BLOCK, &block, NULL) != 0 || sigaction(SIGPIPE, &ign, NULL) != 0 ||
        sigaction(SIGHUP, &ign, NULL) != 0) {
        perror("gh_hub: sigprocmask/sigaction");
        return HUB_EXIT_FAILURE;
    }
    h->sfd = signalfd(-1, &block, SFD_NONBLOCK | SFD_CLOEXEC);
    if (h->sfd < 0) {
        perror("gh_hub: signalfd");
        return HUB_EXIT_FAILURE;
    }
    if (clock_now(CLOCK_MONOTONIC, &h->start_mono_ns) != 0)
        return HUB_EXIT_FAILURE;
    int rc = hub_body(h, argc, argv);
    if (close(h->sfd) != 0)
        log_errno("close(signalfd)");
    h->sfd = -1;
    log_close();
    return rc;
}
