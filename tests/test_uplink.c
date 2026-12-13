/* test_uplink.c - the worker's SEQPACKET client: message framing, order,
 * reconnect backoff, hub restarts, backpressure, bounded queue, fd hygiene.
 * Uses the in-process temporary hub (hubstub.h) and a fake clock. (B2) */
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hubstub.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "tmpdir.h"
#include "uplink.h"

#define MS 1000000ull

static char g_dir[256];

static void make_rec(uint64_t seq, uint8_t out[GH_MSG_WIRE_SIZE])
{
    struct gh_msg m;
    gh_msg_init(&m, GH_SENSOR_LIGHT, GH_BACKEND_SIM);
    m.seq = seq;
    m.t_sample_ns = 1765530000000000000ull + seq;
    m.lux = (double)seq;
    if (gh_msg_encode(&m, out) != 0)
        abort();
}

static double wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (!d)
        d = opendir("/dev/fd");
    if (!d)
        return -1;
    int n = 0;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static int count_lines_with(const char *path, const char *needle)
{
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(path, &buf, &len) != 0)
        return -1;
    int n = 0;
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != '\n')
            continue;
        char line[2048];
        size_t l = i - start < sizeof line - 1 ? i - start : sizeof line - 1;
        memcpy(line, buf + start, l);
        line[l] = '\0';
        if (strstr(line, needle))
            n++;
        start = i + 1;
    }
    free(buf);
    return n;
}

/* Receive until `want` records arrived or the time runs out, pumping the
 * uplink in between (the socket may be full). Returns how many arrived;
 * their seqs go to seqs[]. */
static int drain(struct hubstub *h, struct uplink *u, uint64_t now, uint64_t *seqs, int want)
{
    int got = 0;
    double until = wall_ms() + 10000.0;
    while (got < want && wall_ms() < until) {
        uplink_pump(u, now);
        struct gh_msg m;
        while (got < want && hub_recv(h, &m, 20) == 1)
            seqs[got++] = m.seq;
    }
    return got;
}

static void test_init_path_limits(void)
{
    struct uplink u;
    char err[160];
    CHECK_EQ_INT(uplink_init(&u, "/tmp/run", err, sizeof err), 0);
    CHECK(strcmp(u.path, "/tmp/run/hub.sock") == 0);
    CHECK(!uplink_connected(&u) && uplink_queued(&u) == 0);
    char longdir[200];
    memset(longdir, 'd', sizeof longdir - 1);
    longdir[sizeof longdir - 1] = '\0';
    longdir[0] = '/';
    CHECK_EQ_INT(uplink_init(&u, longdir, err, sizeof err), -1);
    CHECK(strstr(err, "sun_path") != NULL);
    CHECK_EQ_INT(uplink_init(&u, NULL, err, sizeof err), -1);
}

/* No hub: attempts follow the doubling backoff exactly, capped at 5 s, and
 * the log gets one error line per outage plus one summary per minute. */
static void test_backoff_schedule_and_log_rate(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_backoff");
    char logpath[600];
    snprintf(logpath, sizeof logpath, "%s/uplink.log", g_dir);
    log_init("test_uplink", logpath);
    struct uplink u;
    char err[160];
    CHECK_EQ_INT(uplink_init(&u, g_dir, err, sizeof err), 0);
    uint64_t times[32];
    int n = 0;
    uint64_t last_fail = 0;
    for (uint64_t now = 0; now <= 20000 * MS; now += 10 * MS) {
        uplink_pump(&u, now);
        if (u.st.connect_failures != last_fail) {
            last_fail = u.st.connect_failures;
            if (n < 32)
                times[n++] = now / MS;
        }
    }
    static const uint64_t want[] = {0, 100, 300, 700, 1500, 3100, 6300, 11300, 16300};
    CHECK_EQ_INT(n, 9);
    for (int i = 0; i < 9 && i < n; i++)
        CHECK_EQ_INT((long long)times[i], (long long)want[i]);
    CHECK(uplink_next_wake(&u, 20000 * MS) == 21300 * MS);
    /* keep failing for two more minutes: two summary lines */
    for (uint64_t now = 20000 * MS; now <= 130000 * MS; now += 100 * MS)
        uplink_pump(&u, now);
    log_init("test_uplink", NULL);
    CHECK_EQ_INT(count_lines_with(logpath, "connect("), 1);
    CHECK_EQ_INT(count_lines_with(logpath, "still not connected to hub"), 2);
    uplink_close(&u);
    tmp_rm_rf(g_dir);
}

/* Records queued while the hub is down arrive in order once it is up; every
 * packet is exactly 64 bytes and decodes. */
static void test_queued_records_delivered_in_order(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_order");
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    uint8_t rec[GH_MSG_WIRE_SIZE];
    for (uint64_t i = 0; i < 50; i++) {
        make_rec(i, rec);
        uplink_submit(&u, rec, i * MS);
    }
    CHECK(!uplink_connected(&u));
    CHECK_EQ_INT((int)uplink_queued(&u), 50);
    struct hubstub h;
    CHECK_EQ_INT(hub_open(&h, g_dir), 0);
    uint64_t seqs[64];
    int got = drain(&h, &u, 10000 * MS, seqs, 50);
    CHECK_EQ_INT(got, 50);
    for (int i = 0; i < got; i++)
        CHECK_EQ_INT((long long)seqs[i], i);
    CHECK(uplink_connected(&u));
    CHECK(u.st.sent == 50 && u.st.connects == 1);
    CHECK(h.bad_len == 0 && h.bad_decode == 0);
    uplink_close(&u);
    struct gh_msg m;
    hub_recv(&h, &m, 200);
    CHECK(h.eofs == 1); /* closing the uplink is seen by the hub */
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* 300 records with no hub: the queue keeps the newest 256 and counts 44 drops. */
static void test_queue_overflow_drops_oldest(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_overflow");
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    uint8_t rec[GH_MSG_WIRE_SIZE];
    for (uint64_t i = 0; i < 300; i++) {
        make_rec(i, rec);
        uplink_submit(&u, rec, 0);
    }
    CHECK_EQ_INT((int)uplink_queued(&u), (int)UPLINK_QUEUE_CAP);
    CHECK_EQ_INT((long long)u.st.dropped_overflow, 44);
    CHECK_EQ_INT((long long)u.st.queue_hwm, (long long)UPLINK_QUEUE_CAP);
    struct hubstub h;
    hub_open(&h, g_dir);
    uint64_t seqs[300];
    int got = drain(&h, &u, 10000 * MS, seqs, 256);
    CHECK_EQ_INT(got, 256);
    for (int i = 0; i < got; i++)
        CHECK_EQ_INT((long long)seqs[i], 44 + i); /* the gap is visible in seq */
    uplink_close(&u);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* The hub dies and comes back: the worker notices on its next send,
 * reconnects with backoff, and nothing still queued is lost. */
static void test_hub_restart_reconnects(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_restart");
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    struct hubstub h;
    hub_open(&h, g_dir);
    uint8_t rec[GH_MSG_WIRE_SIZE];
    uint64_t seqs[64];
    for (uint64_t i = 0; i < 10; i++) {
        make_rec(i, rec);
        uplink_submit(&u, rec, 1000 * MS);
    }
    CHECK_EQ_INT(drain(&h, &u, 1000 * MS, seqs, 10), 10);
    hub_close(&h); /* hub crash: connection closed, hub.sock gone */

    for (uint64_t i = 10; i < 20; i++) {
        make_rec(i, rec);
        uplink_submit(&u, rec, 2000 * MS + i * MS);
    }
    CHECK(!uplink_connected(&u));
    CHECK(u.st.disconnects == 1);
    CHECK_EQ_INT((int)uplink_queued(&u), 10);

    CHECK_EQ_INT(hub_open(&h, g_dir), 0); /* hub restarted */
    int got = drain(&h, &u, 60000 * MS, seqs, 10);
    CHECK_EQ_INT(got, 10);
    for (int i = 0; i < got; i++)
        CHECK_EQ_INT((long long)seqs[i], 10 + i);
    CHECK(u.st.connects == 2);
    uplink_close(&u);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A hub that accepts nothing and reads nothing: the socket fills, the queue
 * fills, the oldest records are dropped, and no call ever blocks. */
static void test_backpressure_never_blocks(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_busy");
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    struct hubstub h;
    hub_open(&h, g_dir);
    enum { N = 5000 };
    uint8_t rec[GH_MSG_WIRE_SIZE];
    double worst = 0.0;
    for (uint64_t i = 0; i < N; i++) {
        make_rec(i, rec);
        double t0 = wall_ms();
        uplink_submit(&u, rec, 1000 * MS);
        double dt = wall_ms() - t0;
        if (dt > worst)
            worst = dt;
    }
    CHECK(worst < 50.0);
    CHECK(uplink_connected(&u));
    CHECK_EQ_INT((int)uplink_queued(&u), (int)UPLINK_QUEUE_CAP);
    CHECK(u.st.dropped_overflow > 0);
    CHECK(u.st.sent + uplink_queued(&u) + u.st.dropped_overflow == N);
    CHECK(uplink_next_wake(&u, 1000 * MS) == 1000 * MS + UPLINK_RETRY_BUSY_NS);
    /* now the hub reads: everything sent plus the queue arrives, in order,
     * and the newest record is among them */
    uint64_t want = u.st.sent + uplink_queued(&u);
    static uint64_t seqs[N];
    int got = drain(&h, &u, 2000 * MS, seqs, (int)want);
    CHECK_EQ_INT(got, (int)want);
    int ordered = 1;
    for (int i = 1; i < got; i++)
        if (seqs[i] <= seqs[i - 1])
            ordered = 0;
    CHECK(ordered);
    CHECK(got > 0 && seqs[got - 1] == N - 1);
    CHECK(seqs[0] == 0);
    uplink_close(&u);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A hub that accepts every connection and drops it at once (crash loop,
 * or a hub that rejects the worker). connect() succeeds every time, so the
 * connect backoff alone never kicks in. Required: short-lived connections
 * back off like failed connects, the log stays quiet, and once the hub
 * behaves again the connection is kept, declared stable, and the backoff
 * is reset. */
static void test_flapping_hub_backs_off_and_recovers(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_flap");
    char logpath[600];
    snprintf(logpath, sizeof logpath, "%s/uplink.log", g_dir);
    log_init("test_uplink", logpath);
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    struct hubstub h;
    CHECK_EQ_INT(hub_open(&h, g_dir), 0);
    uint8_t rec[GH_MSG_WIRE_SIZE];
    uint64_t seq = 0;
    /* 60 s of a dropping hub, one record per second */
    for (uint64_t now = 0; now <= 60000 * MS; now += 10 * MS) {
        if (now % (1000 * MS) == 0) {
            make_rec(seq++, rec);
            uplink_submit(&u, rec, now);
        } else {
            uplink_pump(&u, now);
        }
        hub_drop_all(&h);
    }
    unsigned long long flap_connects = u.st.connects;
    fprintf(stderr, "  flapping hub: %llu connects, %llu short-lived in 60 s\n", flap_connects,
            (unsigned long long)u.st.short_lived);
    CHECK(flap_connects <= 20);     /* one per record (61+) without backoff */
    CHECK(u.st.short_lived >= 5);
    log_init("test_uplink", NULL);
    int send_lines = count_lines_with(logpath, "send(");
    int conn_lines = count_lines_with(logpath, "connected to hub");
    CHECK(send_lines >= 1 && send_lines <= 4);
    CHECK(conn_lines >= 1 && conn_lines <= 4);
    log_init("test_uplink", logpath);

    /* the hub behaves again: the next connection is kept */
    uint64_t now = 60010 * MS;
    uint64_t seqs[400];
    int got = 0;
    for (; now <= 90000 * MS; now += 10 * MS) {
        if (now % (1000 * MS) == 0) {
            make_rec(seq++, rec);
            uplink_submit(&u, rec, now);
        } else {
            uplink_pump(&u, now);
        }
        struct gh_msg m;
        while (got < 400 && hub_recv(&h, &m, 0) == 1)
            seqs[got++] = m.seq;
    }
    CHECK(uplink_connected(&u));
    CHECK_EQ_INT((long long)u.st.connects, (long long)flap_connects + 1);
    CHECK(u.backoff_ns == UPLINK_BACKOFF_MIN_NS); /* reset once stable */
    CHECK(got >= 30);
    int ordered = 1;
    for (int i = 1; i < got; i++)
        if (seqs[i] <= seqs[i - 1])
            ordered = 0;
    CHECK(ordered);
    CHECK(got > 0 && seqs[got - 1] == seq - 1); /* the newest record arrived */
    uplink_close(&u);
    log_init("test_uplink", NULL);
    CHECK_EQ_INT(count_lines_with(logpath, "stable again"), 1);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A connection that was stable for a long time and then drops is retried at
 * once (the hub may already be back), with no backoff. */
static void test_stable_connection_drop_retries_at_once(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_stable");
    struct uplink u;
    char err[160];
    uplink_init(&u, g_dir, err, sizeof err);
    struct hubstub h;
    hub_open(&h, g_dir);
    uint8_t rec[GH_MSG_WIRE_SIZE];
    uint64_t seqs[64];
    make_rec(0, rec);
    uplink_submit(&u, rec, 0);
    CHECK_EQ_INT(drain(&h, &u, 0, seqs, 1), 1);
    uplink_pump(&u, 30000 * MS); /* 30 s later: stable */
    hub_close(&h);
    CHECK_EQ_INT(hub_open(&h, g_dir), 0); /* hub restarted at once */
    make_rec(1, rec);
    uplink_submit(&u, rec, 30001 * MS); /* old socket fails, reconnect now */
    CHECK(u.st.disconnects == 1);
    CHECK(u.st.short_lived == 0);
    CHECK(uplink_connected(&u));
    CHECK_EQ_INT(drain(&h, &u, 30001 * MS, seqs, 1), 1);
    CHECK_EQ_INT((long long)seqs[0], 1);
    uplink_close(&u);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Connect/disconnect cycles leave no file descriptor behind. */
static void test_no_fd_leak(void)
{
    tmp_make(g_dir, sizeof g_dir, "up_fds");
    int before = count_fds();
    uint8_t rec[GH_MSG_WIRE_SIZE];
    uint64_t seqs[4];
    for (int i = 0; i < 100; i++) {
        struct uplink u;
        char err[160];
        uplink_init(&u, g_dir, err, sizeof err);
        struct hubstub h;
        hub_open(&h, g_dir);
        make_rec((uint64_t)i, rec);
        uplink_submit(&u, rec, 0);
        drain(&h, &u, 0, seqs, 1);
        hub_close(&h);
        uplink_submit(&u, rec, MS); /* notices the dead hub */
        uplink_pump(&u, 10 * MS);   /* failed reconnect */
        uplink_close(&u);
    }
    CHECK_EQ_INT(count_fds(), before);
    tmp_rm_rf(g_dir);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN); /* belt and braces: uplink also uses MSG_NOSIGNAL */
    log_set_stderr(0);
    RUN(test_init_path_limits);
    RUN(test_backoff_schedule_and_log_rate);
    RUN(test_queued_records_delivered_in_order);
    RUN(test_queue_overflow_drops_oldest);
    RUN(test_hub_restart_reconnects);
    RUN(test_backpressure_never_blocks);
    RUN(test_flapping_hub_backs_off_and_recovers);
    RUN(test_stable_connection_drop_retries_at_once);
    RUN(test_no_fd_leak);
    return TEST_REPORT();
}
