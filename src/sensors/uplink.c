/* uplink.c - non-blocking SEQPACKET client with a bounded queue and
 * reconnect backoff. See uplink.h. */
#include "uplink.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "log.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* non-Linux: the worker ignores SIGPIPE instead */
#endif

int uplink_init(struct uplink *u, const char *run_dir, char *err, size_t errcap)
{
    char dummy[8];
    if (!err || errcap == 0) {
        err = dummy;
        errcap = sizeof dummy;
    }
    if (!u || !run_dir) {
        snprintf(err, errcap, "NULL argument");
        return -1;
    }
    struct sockaddr_un a;
    char path[512];
    int n = snprintf(path, sizeof path, "%s/%s", run_dir, UPLINK_SOCK_NAME);
    if (n < 0 || (size_t)n >= sizeof a.sun_path || (size_t)n >= sizeof u->path) {
        snprintf(err, errcap, "socket path \"%.60s...\" is longer than sun_path (%zu bytes)", path,
                 sizeof a.sun_path - 1);
        return -1;
    }
    memset(u, 0, sizeof *u);
    memcpy(u->path, path, (size_t)n + 1);
    u->fd = -1;
    u->next_attempt_ns = 0; /* the first pump connects */
    u->backoff_ns = UPLINK_BACKOFF_MIN_NS;
    return 0;
}

int uplink_connected(const struct uplink *u)
{
    return u->fd >= 0;
}

size_t uplink_queued(const struct uplink *u)
{
    return u->q_len;
}

static int make_socket(void)
{
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    return socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#else
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0)
        return -1;
    int fl = fcntl(fd, F_GETFL);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
#endif
}

/* Start (or continue) an outage at now. */
static void outage_begin(struct uplink *u, uint64_t now)
{
    if (!u->in_outage) {
        u->in_outage = 1;
        u->outage_start_ns = now;
        u->outage_failures = 0;
        u->last_summary_ns = now;
    }
}

static void connect_failed(struct uplink *u, uint64_t now, const char *call)
{
    int first = !u->in_outage;
    outage_begin(u, now);
    u->outage_failures++;
    u->st.connect_failures++;
    if (first) {
        char what[UPLINK_PATH_MAX + 40];
        snprintf(what, sizeof what, "%s(%s)", call, u->path);
        log_errno(what); /* first failure of this outage, with the reason */
        LOG_WARN("hub not reachable; records are queued (max %u) and the connection is retried "
                 "with backoff %llu ms .. %llu ms", UPLINK_QUEUE_CAP,
                 (unsigned long long)(UPLINK_BACKOFF_MIN_NS / 1000000),
                 (unsigned long long)(UPLINK_BACKOFF_MAX_NS / 1000000));
    } else if (now - u->last_summary_ns >= UPLINK_SUMMARY_NS) {
        LOG_INFO("still not connected to hub: %llu failed attempts in %.0f s, %zu records queued, "
                 "%llu dropped so far", (unsigned long long)u->outage_failures,
                 (double)(now - u->outage_start_ns) / 1e9, u->q_len,
                 (unsigned long long)u->st.dropped_overflow);
        u->last_summary_ns = now;
    }
    u->next_attempt_ns = now + u->backoff_ns;
    u->backoff_ns = u->backoff_ns * 2 > UPLINK_BACKOFF_MAX_NS ? UPLINK_BACKOFF_MAX_NS : u->backoff_ns * 2;
}

/* While connections keep being short-lived (flaps), may this event be
 * logged now? The first UPLINK_FLAP_LOG_FREE are; then one per minute. */
static int flap_may_log(struct uplink *u, uint64_t now)
{
    if (u->flaps <= UPLINK_FLAP_LOG_FREE)
        return 1;
    if (!u->flap_logged || now - u->flap_log_ns >= UPLINK_SUMMARY_NS) {
        u->flap_logged = 1;
        u->flap_log_ns = now;
        return 1;
    }
    u->flap_suppressed++;
    return 0;
}

static void try_connect(struct uplink *u, uint64_t now)
{
    int fd = make_socket();
    if (fd < 0) {
        connect_failed(u, now, "socket");
        return;
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, u->path, strlen(u->path) + 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = errno;
        if (close(fd) != 0)
            log_errno("close(failed hub socket)");
        errno = e;
        connect_failed(u, now, "connect");
        return;
    }
    u->fd = fd;
    u->st.connects++;
    u->connected_ns = now;
    if (u->flaps > 0) {
        /* The backoff is NOT reset: this connection has to prove itself
         * by staying up UPLINK_STABLE_NS (check_stable). */
        if (flap_may_log(u, now))
            LOG_INFO("connected to hub (after %llu failed attempts, %.1f s outage), %zu records "
                     "queued; on probation after %llu short-lived connection(s), %llu log "
                     "line(s) suppressed", (unsigned long long)u->outage_failures,
                     (double)(now - u->outage_start_ns) / 1e9, u->q_len,
                     (unsigned long long)u->flaps, (unsigned long long)u->flap_suppressed);
    } else {
        if (u->in_outage)
            LOG_INFO("connected to hub (after %llu failed attempts, %.1f s outage), %zu records "
                     "queued", (unsigned long long)u->outage_failures,
                     (double)(now - u->outage_start_ns) / 1e9, u->q_len);
        else
            LOG_INFO("connected to hub at %s", u->path);
        u->backoff_ns = UPLINK_BACKOFF_MIN_NS;
    }
    u->in_outage = 0;
}

/* A connection that stayed up UPLINK_STABLE_NS ends a flapping episode. */
static void check_stable(struct uplink *u, uint64_t now)
{
    if (u->fd < 0 || u->flaps == 0 || now - u->connected_ns < UPLINK_STABLE_NS)
        return;
    LOG_INFO("connection to hub stable again after %llu short-lived connection(s) (%llu log "
             "line(s) suppressed)", (unsigned long long)u->flaps,
             (unsigned long long)u->flap_suppressed);
    u->flaps = 0;
    u->flap_logged = 0;
    u->flap_suppressed = 0;
    u->backoff_ns = UPLINK_BACKOFF_MIN_NS;
}

/* The connection is gone. Decide when to try again: at once after a stable
 * connection (the hub may already be back), after the growing backoff
 * after a short-lived one. */
static void disconnect(struct uplink *u, uint64_t now)
{
    if (close(u->fd) != 0)
        log_errno("close(hub socket)");
    u->fd = -1;
    u->st.disconnects++;
    outage_begin(u, now);
    if (now - u->connected_ns < UPLINK_STABLE_NS) {
        u->st.short_lived++;
        u->flaps++;
        u->next_attempt_ns = now + u->backoff_ns;
        u->backoff_ns =
            u->backoff_ns * 2 > UPLINK_BACKOFF_MAX_NS ? UPLINK_BACKOFF_MAX_NS : u->backoff_ns * 2;
    } else {
        u->flaps = 0;
        u->flap_logged = 0;
        u->flap_suppressed = 0;
        u->next_attempt_ns = now;
        u->backoff_ns = UPLINK_BACKOFF_MIN_NS;
    }
}

/* Send queued records oldest first. 0 = done or socket full, -1 = the
 * connection was lost (records stay queued). */
static int flush(struct uplink *u, uint64_t now)
{
    while (u->q_len > 0) {
        ssize_t n = send(u->fd, u->q[u->q_head], GH_MSG_WIRE_SIZE, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == (ssize_t)GH_MSG_WIRE_SIZE) {
            u->q_head = (u->q_head + 1) % UPLINK_QUEUE_CAP;
            u->q_len--;
            u->st.sent++;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0; /* backpressure: try again later, never block */
        int err = errno;
        disconnect(u, now); /* first, so the log below knows if it flapped */
        if (flap_may_log(u, now)) {
            if (n < 0) {
                char what[UPLINK_PATH_MAX + 64];
                snprintf(what, sizeof what, "send(%s) [connection up %.1f s]", u->path,
                         (double)(now - u->connected_ns) / 1e9);
                errno = err;
                log_errno(what);
            } else {
                LOG_ERROR("send(%s) sent %zd of %u bytes; treating the connection as broken",
                          u->path, n, GH_MSG_WIRE_SIZE);
            }
            if (u->flaps > 0)
                LOG_WARN("hub connection was short-lived (%llu in a row, %llu line(s) "
                         "suppressed): next attempt in %llu ms",
                         (unsigned long long)u->flaps, (unsigned long long)u->flap_suppressed,
                         (unsigned long long)((u->next_attempt_ns - now) / 1000000));
        }
        return -1;
    }
    return 0;
}

void uplink_pump(struct uplink *u, uint64_t now_ns)
{
    /* At most two rounds: if the connection breaks while flushing, try one
     * immediate reconnect (the hub may have restarted already). */
    check_stable(u, now_ns);
    for (int round = 0; round < 2; round++) {
        if (u->fd < 0) {
            if (now_ns < u->next_attempt_ns)
                return;
            try_connect(u, now_ns);
            if (u->fd < 0)
                return;
        }
        if (flush(u, now_ns) == 0)
            return;
    }
}

void uplink_submit(struct uplink *u, const uint8_t rec[GH_MSG_WIRE_SIZE], uint64_t now_ns)
{
    if (u->q_len == UPLINK_QUEUE_CAP) {
        /* Full: drop the OLDEST record, keep the newest data. */
        u->q_head = (u->q_head + 1) % UPLINK_QUEUE_CAP;
        u->q_len--;
        u->st.dropped_overflow++;
        u->drops_unlogged++;
        if (!u->drop_logged || now_ns - u->drop_log_ns >= UPLINK_SUMMARY_NS) {
            LOG_WARN("uplink queue full (%u records): dropped %llu oldest record(s), %llu in total; "
                     "the hub will see a gap in seq", UPLINK_QUEUE_CAP,
                     (unsigned long long)u->drops_unlogged,
                     (unsigned long long)u->st.dropped_overflow);
            u->drop_logged = 1;
            u->drop_log_ns = now_ns;
            u->drops_unlogged = 0;
        }
    }
    size_t tail = (u->q_head + u->q_len) % UPLINK_QUEUE_CAP;
    memcpy(u->q[tail], rec, GH_MSG_WIRE_SIZE);
    u->q_len++;
    if (u->q_len > u->st.queue_hwm)
        u->st.queue_hwm = u->q_len;
    uplink_pump(u, now_ns);
}

uint64_t uplink_next_wake(const struct uplink *u, uint64_t now_ns)
{
    if (u->fd < 0)
        return u->next_attempt_ns > now_ns ? u->next_attempt_ns : now_ns;
    if (u->q_len > 0)
        return now_ns + UPLINK_RETRY_BUSY_NS;
    return UINT64_MAX;
}

void uplink_close(struct uplink *u)
{
    if (u->fd >= 0) {
        (void)flush(u, 0); /* last chance, still non-blocking */
        if (u->fd >= 0) {
            if (close(u->fd) != 0)
                log_errno("close(hub socket)");
            u->fd = -1;
        }
    }
    if (u->q_len > 0)
        LOG_WARN("uplink closed with %zu record(s) not delivered to the hub", u->q_len);
}
