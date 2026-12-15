/* test_hub.c - the hub as a process: the real build/bin/gh_hub and real
 * build/bin/gh_sensor workers in a temporary run directory, plus a raw
 * SEQPACKET client for corrupted, wrong-field and sensor-switch packets.
 * Two tests run hub_main in a forked child instead of exec, because they
 * need something the product binary must not have: the store fault hook
 * (test library only) and a lowered RLIMIT_NOFILE set before startup. */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "crc32.h"
#include "evfile.h"
#include "hub.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "sim.h"
#include "simconf.h"
#include "store.h"
#include "tmpdir.h"

#define SEC 1000000000ull
#define SPEED 60u
#define PERIOD_MS 200u

static char g_self[1024];
static char g_dir[256];
static char g_hub_bin[1100], g_sensor_bin[1100];

/* ---------------------------------------------------------------- helpers */

static uint64_t clock_ns(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * SEC + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void fresh_dir(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(1);
    char logs[512];
    snprintf(logs, sizeof logs, "%s/logs", g_dir);
    mkdir(logs, 0755);
}

static void path_in(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "%s/%s", g_dir, name);
}

static struct simconf g_conf;

/* sim.conf as the supervisor writes it: epoch now, this boot; SOIL every
 * soil_ms, the others every PERIOD_MS. */
static void write_conf_soil_ms(uint32_t soil_ms)
{
    simconf_defaults(&g_conf);
    snprintf(g_conf.scenario, sizeof g_conf.scenario, "normal");
    g_conf.seed = 370;
    g_conf.speed = SPEED;
    g_conf.epoch_mono_ns = clock_ns(CLOCK_MONOTONIC);
    g_conf.epoch_real_ns = clock_ns(CLOCK_REALTIME);
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        g_conf.period_ms[i] = PERIOD_MS;
    g_conf.period_ms[GH_SENSOR_SOIL] = soil_ms;
    if (simconf_local_boot_id(g_conf.boot_id, sizeof g_conf.boot_id) != 0)
        g_conf.boot_id[0] = '\0';
    char p[512];
    path_in(p, sizeof p, "sim.conf");
    CHECK(simconf_write_atomic(p, &g_conf) == 0);
}

static void write_conf(void)
{
    write_conf_soil_ms(PERIOD_MS);
}

/* Child side of every spawn: only stdio (stderr -> /dev/null) and, if
 * keep_fd >= 0, that fd as fd 10. Environment for the run directory. */
static void child_setup(int keep_fd, const char *stale_min)
{
    if (keep_fd >= 0 && keep_fd != 10) {
        dup2(keep_fd, 10); /* the copy is not close-on-exec */
        keep_fd = 10;
    }
    for (int fd = 3; fd < 1024; fd++)
        if (fd != keep_fd)
            close(fd);
    setenv("GH_RUN_DIR", g_dir, 1);
    if (keep_fd >= 0)
        setenv("GH_HEARTBEAT_FD", "10", 1);
    else
        unsetenv("GH_HEARTBEAT_FD");
    if (stale_min)
        setenv("GH_HUB_STALE_MIN_MS", stale_min, 1);
    else
        unsetenv("GH_HUB_STALE_MIN_MS");
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0 && devnull != STDERR_FILENO) {
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }
    log_set_stderr(0);
}

/* fork with stdio flushed, so no child repeats the parent's buffered
 * test output. */
static pid_t xfork(void)
{
    fflush(stdout);
    fflush(stderr);
    return fork();
}

static pid_t spawn_hub_fd(int hb_fd)
{
    pid_t pid = xfork();
    if (pid == 0) {
        child_setup(hb_fd, "500");
        execl(g_hub_bin, "gh_hub", (char *)NULL);
        _exit(127);
    }
    return pid;
}

static pid_t spawn_hub(void)
{
    return spawn_hub_fd(-1);
}

static pid_t spawn_sensor(const char *name)
{
    pid_t pid = xfork();
    if (pid == 0) {
        child_setup(-1, NULL);
        execl(g_sensor_bin, "gh_sensor", name, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* hub_main in a forked child (test library: store hooks available). */
enum inproc_setup { SETUP_NONE, SETUP_STORE_FAULT, SETUP_LOW_NOFILE };

static pid_t spawn_hub_inproc(enum inproc_setup what)
{
    pid_t pid = xfork();
    if (pid == 0) {
        child_setup(-1, "500");
        if (what == SETUP_STORE_FAULT)
            gh_store_test_fault(GH_STORE_FAULT_FSYNC, 6, EIO);
        if (what == SETUP_LOW_NOFILE) {
            /* Lower only the soft limit (it is what makes accept4 fail
             * with EMFILE). Keeping the hard limit is also what valgrind
             * requires: it refuses any change to the hard limit. */
            struct rlimit rl;
            if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
                _exit(99);
            rl.rlim_cur = 16;
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
                _exit(99);
        }
        char *argv[] = {"gh_hub", NULL};
        _exit(hub_main(1, argv));
    }
    return pid;
}

/* waitpid with a time limit: exit code, -signal, or -1000 (killed by us). */
static int wait_exit(pid_t pid, int limit_ms)
{
    int status;
    for (int waited = 0; waited <= limit_ms; waited += 10) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
        sleep_ms(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    fprintf(stderr, "  pid %d did not exit within %d ms\n", (int)pid, limit_ms);
    return -1000;
}

static int alive_check(pid_t pid)
{
    int status;
    return waitpid(pid, &status, WNOHANG) == 0;
}

static int stop(pid_t pid)
{
    kill(pid, SIGTERM);
    return wait_exit(pid, 20000);
}

/* Value of key in the status file, or "" (file or key missing). */
static const char *status_get(const char *key)
{
    static char val[256];
    val[0] = '\0';
    char p[512];
    path_in(p, sizeof p, "status");
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(p, &buf, &len) != 0)
        return val;
    size_t klen = strlen(key);
    for (size_t i = 0; i < len;) {
        size_t j = i;
        while (j < len && buf[j] != '\n')
            j++;
        if (j - i > klen && memcmp(buf + i, key, klen) == 0 && buf[i + klen] == '=') {
            size_t n = j - i - klen - 1;
            if (n >= sizeof val)
                n = sizeof val - 1;
            memcpy(val, buf + i + klen + 1, n);
            val[n] = '\0';
            break;
        }
        i = j + 1;
    }
    free(buf);
    return val;
}

static long long status_num(const char *key)
{
    const char *v = status_get(key);
    if (!*v || *v < '0' || *v > '9')
        return -1;
    return strtoll(v, NULL, 10);
}

static int wait_status_eq(const char *key, const char *want, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        if (strcmp(status_get(key), want) == 0)
            return 1;
        sleep_ms(50);
    }
    fprintf(stderr, "  status %s=%s, wanted %s\n", key, status_get(key), want);
    return 0;
}

static int wait_status_ge(const char *key, long long min, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        if (status_num(key) >= min)
            return 1;
        sleep_ms(50);
    }
    fprintf(stderr, "  status %s=%lld, wanted >= %lld\n", key, status_num(key), min);
    return 0;
}

/* 1 if any analysis.<diag>.reason in the status file contains sub. */
static int reason_has(const char *sub)
{
    static const char *const keys[] = {"analysis.SOIL_DRYING.reason",
                                       "analysis.HEAT_STRESS.reason",
                                       "analysis.SENSOR_SUSPECT.reason"};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (strstr(status_get(keys[i]), sub))
            return 1;
    return 0;
}

static int wait_reason(const char *sub, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        if (reason_has(sub))
            return 1;
        sleep_ms(50);
    }
    fprintf(stderr, "  no analysis reason contains \"%s\" (SENSOR_SUSPECT: %s)\n", sub,
            status_get("analysis.SENSOR_SUSPECT.reason"));
    return 0;
}

/* Hub up: the status file exists (written at the first tick, after listen). */
static int wait_hub_up(void)
{
    return wait_status_eq("backend", "SIMULATED", 15000);
}

/* Occurrences of s in logs/hub.log. */
static int log_count(const char *s)
{
    char p[512];
    path_in(p, sizeof p, "logs/hub.log");
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(p, &buf, &len) != 0)
        return 0;
    unsigned char *z = realloc(buf, len + 1);
    if (!z) {
        free(buf);
        return 0;
    }
    z[len] = '\0';
    int n = 0;
    for (char *q = (char *)z; (q = strstr(q, s)) != NULL; q += strlen(s))
        n++;
    free(z);
    return n;
}

static int wait_log(const char *s, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        if (log_count(s) > 0)
            return 1;
        sleep_ms(50);
    }
    fprintf(stderr, "  hub.log has no \"%s\"\n", s);
    return 0;
}

static int sock_exists(void)
{
    char p[512];
    struct stat sb;
    path_in(p, sizeof p, "hub.sock");
    return lstat(p, &sb) == 0;
}

/* Raw SEQPACKET client. nonblock: connect fails with EAGAIN instead of
 * waiting when the backlog is full. fd or -1. */
static int client(int nonblock)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | (nonblock ? SOCK_NONBLOCK : 0), 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(g_dir) + sizeof "/hub.sock" > sizeof a.sun_path) {
        close(fd);
        return -1;
    }
    memcpy(a.sun_path, g_dir, strlen(g_dir));
    memcpy(a.sun_path + strlen(g_dir), "/hub.sock", sizeof "/hub.sock");
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put_f64le(uint8_t *p, double d)
{
    uint64_t v;
    memcpy(&v, &d, sizeof v);
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void recrc(uint8_t *b)
{
    put_u32le(b + 60, gh_crc32(b, 60));
}

static void pkt(uint8_t b[GH_MSG_WIRE_SIZE + 1], enum gh_sensor s, uint64_t seq)
{
    struct gh_msg m;
    gh_msg_init(&m, s, GH_BACKEND_SIM);
    m.seq = seq;
    m.t_sample_ns = clock_ns(CLOCK_REALTIME);
    switch (s) {
    case GH_SENSOR_SOIL: m.soil_pct = 40.0; break;
    case GH_SENSOR_CLIMATE: m.temp_c = 22.0; m.rh_pct = 55.0; break;
    default: m.lux = 1000.0; break;
    }
    if (gh_msg_encode(&m, b) != 0)
        CHECK(0);
    b[GH_MSG_WIRE_SIZE] = 0;
}

static int send_raw(int fd, const uint8_t *b, size_t len)
{
    return send(fd, b, len, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

static int send_valid(int fd, enum gh_sensor s, uint64_t seq)
{
    uint8_t b[GH_MSG_WIRE_SIZE + 1];
    pkt(b, s, seq);
    return send_raw(fd, b, GH_MSG_WIRE_SIZE);
}

/* Store scan into a table. */
#define SCAN_MAX 200000
static struct gh_store_rec g_recs[SCAN_MAX];
static size_t g_nrecs;

static int scan_cb(const struct gh_store_rec *r, void *ctx)
{
    (void)ctx;
    if (g_nrecs < SCAN_MAX)
        g_recs[g_nrecs] = *r;
    g_nrecs++;
    return 0;
}

static int scan_all(struct gh_store_scan_stats *ss)
{
    char p[512];
    path_in(p, sizeof p, "data");
    g_nrecs = 0;
    return gh_store_scan(p, NULL, scan_cb, NULL, ss);
}

/* No corrupt record, rec_no strictly increasing, every record SIMULATED. */
static void check_scan_clean(void)
{
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(scan_all(&ss), 0);
    CHECK_EQ_INT(ss.corrupt_records, 0);
    CHECK_EQ_INT(ss.rec_no_out_of_order, 0);
    CHECK(g_nrecs > 0 && g_nrecs <= SCAN_MAX);
    for (size_t i = 0; i < g_nrecs && i < SCAN_MAX; i++) {
        CHECK(g_recs[i].msg.backend == GH_BACKEND_SIM);
        if (i > 0 && g_recs[i].rec_no <= g_recs[i - 1].rec_no) {
            CHECK(0);
            break;
        }
    }
}

static const char *SENSORS[3] = {"SOIL", "CLIMATE", "LIGHT"};

static void key(char *out, size_t cap, int s, const char *field)
{
    snprintf(out, cap, "sensor.%s.%s", SENSORS[s], field);
}

/* ------------------------------------------------------------------ tests */

/* Three real workers: records flow, every sensor OK, labeled SIMULATED,
 * no errors; SIGTERM -> exit 0, socket removed, store holds exactly what
 * the hub appended. */
static void test_three_workers(void)
{
    fresh_dir("hub3");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    pid_t w[3];
    for (int i = 0; i < 3; i++)
        w[i] = spawn_sensor(SENSORS[i]);
    char k[64];
    for (int i = 0; i < 3; i++) {
        key(k, sizeof k, i, "records");
        CHECK(wait_status_ge(k, 5, 15000));
        key(k, sizeof k, i, "state");
        CHECK(wait_status_eq(k, "OK", 5000));
        key(k, sizeof k, i, "backend");
        CHECK(strcmp(status_get(k), "SIMULATED") == 0);
        key(k, sizeof k, i, "decode_errors");
        CHECK_EQ_INT(status_num(k), 0);
        key(k, sizeof k, i, "seq_gaps");
        CHECK_EQ_INT(status_num(k), 0);
        key(k, sizeof k, i, "peer_pid");
        CHECK_EQ_INT(status_num(k), w[i]);
    }
    CHECK(strcmp(status_get("backend"), "SIMULATED") == 0);
    CHECK(strcmp(status_get("store.state"), "OK") == 0);
    CHECK(status_num("rss_kb") > 0);
    CHECK(log_count("startup: gh_hub") == 1);
    CHECK(log_count("[SIMULATED] startup") == 1);
    CHECK(log_count("new worker process") == 3);

    CHECK_EQ_INT(stop(hub), 0);
    CHECK(!sock_exists());
    CHECK(strcmp(status_get("store.state"), "CLOSED") == 0);
    long long appended = status_num("store.records_appended");
    CHECK(appended > 0);
    check_scan_clean();
    CHECK_EQ_INT((long long)g_nrecs, appended);
    CHECK(log_count("shutdown (SIGTERM)") == 1);
    for (int i = 0; i < 3; i++)
        CHECK_EQ_INT(stop(w[i]), 0);
    tmp_rm_rf(g_dir);
}

/* Raw client: bad packets counted by kind and dropped; a record for another
 * sensor closes the connection; the store holds exactly the valid ones. */
static void test_raw_client_bad_packets(void)
{
    fresh_dir("hubraw");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());

    int u = client(0); /* unbound: a bad packet before any valid one */
    CHECK(u >= 0);
    uint8_t b[GH_MSG_WIRE_SIZE + 1];
    pkt(b, GH_SENSOR_SOIL, 0);
    CHECK(send_raw(u, b, 10) == 0);

    int c = client(0);
    CHECK(c >= 0);
    const int K = 10;
    for (int i = 0; i < K; i++) {
        CHECK(send_valid(c, GH_SENSOR_SOIL, (uint64_t)i) == 0);
        pkt(b, GH_SENSOR_SOIL, 100);
        switch (i) {
        case 0: CHECK(send_raw(c, b, 63) == 0); break;
        case 1: CHECK(send_raw(c, b, 65) == 0); break;
        case 2: b[0] ^= 0xff; CHECK(send_raw(c, b, 64) == 0); break;
        case 3: b[30] ^= 1; CHECK(send_raw(c, b, 64) == 0); break;
        case 4: b[11] = 1; recrc(b); CHECK(send_raw(c, b, 64) == 0); break;
        case 5: put_f64le(b + 28, NAN); recrc(b); CHECK(send_raw(c, b, 64) == 0); break;
        case 6: b[6] = 9; recrc(b); CHECK(send_raw(c, b, 64) == 0); break;
        default: break;
        }
    }
    CHECK(wait_status_ge("sensor.SOIL.records", K, 10000));
    CHECK(wait_status_ge("sensor.SOIL.decode_errors", 7, 5000));
    CHECK_EQ_INT(status_num("sensor.SOIL.records"), K);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors"), 7);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.len"), 2);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.magic"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.crc"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.reserved"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.fields"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.decode_errors.enum"), 1);
    CHECK_EQ_INT(status_num("unidentified.decode_errors"), 1);
    CHECK_EQ_INT(status_num("unidentified.decode_errors.len"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.seq_gaps"), 0);

    /* sensor switch: a valid CLIMATE record on the SOIL connection */
    CHECK(send_valid(c, GH_SENSOR_CLIMATE, 0) == 0);
    CHECK(wait_status_eq("sensor.SOIL.protocol_errors", "1", 5000));
    CHECK_EQ_INT(status_num("sensor.CLIMATE.records"), 0);
    int closed = 0;
    for (int i = 0; i < 100 && !closed; i++) {
        if (send_valid(c, GH_SENSOR_SOIL, (uint64_t)(K + i)) != 0)
            closed = errno == EPIPE || errno == ECONNRESET;
        else
            sleep_ms(20);
    }
    CHECK(closed);
    CHECK(log_count("protocol error: connection from pid") == 1);
    /* the hub closed it itself: not evidence that a worker process died */
    sleep_ms(1500); /* a tick or more, so a wrong report would show */
    CHECK_EQ_INT(log_count("last connection ended"), 0);
    CHECK(!reason_has("process down"));
    close(c);
    close(u);

    CHECK_EQ_INT(stop(hub), 0);
    check_scan_clean();
    CHECK_EQ_INT((long long)g_nrecs, K);
    for (size_t i = 0; i < g_nrecs && i < SCAN_MAX; i++) {
        CHECK(g_recs[i].msg.sensor_id == GH_SENSOR_SOIL);
        CHECK_EQ_INT(g_recs[i].msg.seq, i);
    }
    tmp_rm_rf(g_dir);
}

/* Two connections for one sensor at once (old worker draining, new one
 * starting) keep separate seq state; a gap in one is counted once. */
static void test_overlapping_connections(void)
{
    fresh_dir("hubovl");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    int a = client(0), b = client(0);
    CHECK(a >= 0 && b >= 0);
    for (int i = 0; i < 20; i++) {
        CHECK(send_valid(a, GH_SENSOR_SOIL, 1000 + (uint64_t)i) == 0);
        CHECK(send_valid(b, GH_SENSOR_SOIL, (uint64_t)i) == 0);
    }
    CHECK(wait_status_ge("sensor.SOIL.records", 40, 10000));
    CHECK_EQ_INT(status_num("sensor.SOIL.seq_gaps"), 0);
    CHECK_EQ_INT(status_num("sensor.SOIL.seq_regress"), 0);
    CHECK_EQ_INT(status_num("sensor.SOIL.connections"), 2);
    CHECK_EQ_INT(status_num("sensor.SOIL.open_connections"), 2);
    CHECK(send_valid(b, GH_SENSOR_SOIL, 23) == 0); /* b skips 20..22 */
    CHECK(send_valid(a, GH_SENSOR_SOIL, 1020) == 0);
    CHECK(wait_status_ge("sensor.SOIL.records", 42, 10000));
    CHECK_EQ_INT(status_num("sensor.SOIL.seq_gaps"), 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.records_lost"), 3);
    close(a);
    close(b);
    CHECK(wait_status_eq("sensor.SOIL.open_connections", "0", 5000));
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

/* An injected unplug (appended to events.txt the way the CLI will) makes
 * the SOIL worker send FAULT records: the hub goes OK -> FAULT -> OK.
 * SOIL samples every 3 s here: a wrong "process down" (which lasts until
 * the next record) then stays in the analysis report for ~3 ticks, so
 * polling every 50 ms through the whole window must see it. */
#define FLT_SOIL_MS 3000u
static void test_fault_via_events(void)
{
    fresh_dir("hubflt");
    write_conf_soil_ms(FLT_SOIL_MS);
    char ev[512];
    path_in(ev, sizeof ev, EVFILE_NAME);
    CHECK(evfile_create(ev) == 0);
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    pid_t w = spawn_sensor("SOIL");
    CHECK(wait_status_eq("sensor.SOIL.state", "OK", 15000));

    double now_sim = (double)(clock_ns(CLOCK_MONOTONIC) - g_conf.epoch_mono_ns) / 1e9 * SPEED;
    struct sim_event e;
    memset(&e, 0, sizeof e);
    e.type = SIM_EV_UNPLUG;
    e.target = GH_SENSOR_SOIL;
    e.start_s = floor(now_sim) + 2.0 * SPEED; /* 2 wall s ahead              */
    e.end_s = e.start_s + 10.0 * SPEED;       /* 10 wall s: ~3 FAULT records */
    CHECK(evfile_append(ev, &e) == 0);

    /* Poll every 50 ms from the append until SOIL is OK again after its
     * FAULT. The analysis sees the FAULT records themselves; the worker
     * process is alive, so no report may ever say "process down". */
    int said_down = 0, said_fault = 0, was_fault = 0, back = 0;
    for (int waited = 0; waited <= 40000 && !back; waited += 50) {
        said_down |= reason_has("process down");
        said_fault |= reason_has("SOIL reports FAULT");
        const char *st = status_get("sensor.SOIL.state");
        if (strcmp(st, "FAULT") == 0 && !was_fault) {
            was_fault = 1;
            CHECK(strcmp(status_get("sensor.SOIL.last_status"), "FAULT") == 0);
            CHECK(strcmp(status_get("sensor.SOIL.soil_pct"), "nan") == 0);
        }
        back = was_fault && strcmp(st, "OK") == 0;
        sleep_ms(50);
    }
    CHECK(was_fault);
    CHECK(back);
    CHECK(said_fault);
    CHECK(!said_down);
    CHECK(!reason_has("process down"));
    CHECK_EQ_INT(log_count("last connection ended"), 0);
    CHECK(log_count("SOIL health OK -> FAULT") == 1);
    CHECK(log_count("SOIL health FAULT -> OK") == 1);
    CHECK_EQ_INT(status_num("sensor.SOIL.stale_events"), 0);
    CHECK_EQ_INT(stop(w), 0);
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

/* kill -9 the SOIL worker: its only connection ends by EOF, so the
 * analysis says "process down" until the new worker's first record. */
static void test_kill9_sensor_process_down(void)
{
    fresh_dir("hubdown");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    pid_t w = spawn_sensor("SOIL");
    CHECK(wait_status_eq("sensor.SOIL.state", "OK", 15000));
    CHECK(wait_status_ge("sensor.SOIL.records", 3, 10000));
    CHECK(!reason_has("process down"));

    kill(w, SIGKILL);
    CHECK_EQ_INT(wait_exit(w, 5000), -SIGKILL);
    CHECK(wait_log("SOIL: last connection ended (EOF)", 5000));
    CHECK(wait_reason("SOIL process down", 5000));
    sleep_ms(1500); /* still down while no new process sends anything */
    CHECK(reason_has("SOIL process down"));
    CHECK_EQ_INT(log_count("last connection ended"), 1);

    long long before = status_num("sensor.SOIL.records");
    w = spawn_sensor("SOIL");
    CHECK(wait_status_ge("sensor.SOIL.records", before + 1, 15000));
    int cleared = 0;
    for (int waited = 0; waited <= 5000 && !cleared; waited += 50) {
        cleared = !reason_has("process down");
        if (!cleared)
            sleep_ms(50);
    }
    CHECK(cleared);
    CHECK_EQ_INT(stop(w), 0);
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

/* A stopped worker: data stale -> DEGRADED (one WARN); it resumes ->
 * RECOVERED, OK. The hub never calls it dead or hung. */
static void test_staleness_sigstop(void)
{
    fresh_dir("hubstl");
    write_conf();
    pid_t hub = spawn_hub(); /* GH_HUB_STALE_MIN_MS=500: stale after 600 ms */
    CHECK(wait_hub_up());
    pid_t w = spawn_sensor("LIGHT");
    CHECK(wait_status_eq("sensor.LIGHT.state", "OK", 15000));
    CHECK_EQ_INT(status_num("sensor.LIGHT.stale_ms"), 600);
    kill(w, SIGSTOP);
    CHECK(wait_status_eq("sensor.LIGHT.state", "DEGRADED", 10000));
    CHECK(strcmp(status_get("sensor.LIGHT.stale"), "1") == 0);
    CHECK(wait_log("LIGHT data stale", 3000));
    CHECK(log_count("LIGHT health OK -> DEGRADED (data stale)") == 1);
    sleep_ms(1500); /* still one WARN while it stays silent */
    CHECK(log_count("LIGHT data stale") == 1);
    kill(w, SIGCONT);
    CHECK(wait_status_eq("sensor.LIGHT.state", "OK", 10000));
    CHECK(wait_log("LIGHT data RECOVERED", 3000));
    CHECK_EQ_INT(status_num("sensor.LIGHT.stale_events"), 1);
    CHECK(log_count("hung") == 0);
    CHECK_EQ_INT(stop(w), 0);
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

/* The store fails (fault hook: one fsync returns EIO): STORE DEGRADED once,
 * the hub keeps running, reopens, STORE RECOVERED once; no corrupt record. */
static void test_store_failure(void)
{
    fresh_dir("hubsto");
    write_conf();
    pid_t hub = spawn_hub_inproc(SETUP_STORE_FAULT);
    CHECK(wait_hub_up());
    pid_t w[3];
    for (int i = 0; i < 3; i++)
        w[i] = spawn_sensor(SENSORS[i]);
    CHECK(wait_status_ge("store.degraded_events", 1, 30000));
    CHECK(wait_status_ge("store.reopens", 1, 30000));
    CHECK(wait_status_eq("store.state", "OK", 10000));
    long long rec = status_num("sensor.CLIMATE.records");
    CHECK(wait_status_ge("sensor.CLIMATE.records", rec + 5, 10000)); /* still running */
    CHECK_EQ_INT(log_count("STORE DEGRADED"), 1);
    CHECK_EQ_INT(log_count("STORE RECOVERED"), 1);
    /* ~1 s down with ~15 records/s arriving: some were dropped and counted */
    CHECK(status_num("store.records_dropped_store_down") >= 1);
    CHECK_EQ_INT(stop(hub), 0);
    check_scan_clean();
    for (int i = 0; i < 3; i++)
        CHECK_EQ_INT(stop(w[i]), 0);
    tmp_rm_rf(g_dir);
}

/* kill -9 the hub mid-traffic: the stale socket file stays; a new hub
 * removes it, the workers reconnect, the store recovers, no corrupt record. */
static void test_kill9_restart(void)
{
    fresh_dir("hubk9");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    pid_t w[3];
    for (int i = 0; i < 3; i++)
        w[i] = spawn_sensor(SENSORS[i]);
    char k[64];
    for (int i = 0; i < 3; i++) {
        key(k, sizeof k, i, "records");
        CHECK(wait_status_ge(k, 10, 15000));
    }
    kill(hub, SIGKILL);
    CHECK_EQ_INT(wait_exit(hub, 5000), -SIGKILL);
    CHECK(sock_exists());
    char st[512];
    path_in(st, sizeof st, "status");
    unlink(st); /* so wait_hub_up sees the new hub */

    hub = spawn_hub();
    CHECK(wait_hub_up());
    CHECK(log_count("stale socket removed") == 1);
    for (int i = 0; i < 3; i++) {
        key(k, sizeof k, i, "records");
        CHECK(wait_status_ge(k, 5, 30000)); /* uplink backoff is at most 5 s */
        key(k, sizeof k, i, "seq_gaps");
        CHECK_EQ_INT(status_num(k), 0);
    }
    CHECK(log_count("worker already running") >= 1);
    for (int i = 0; i < 3; i++)
        CHECK(alive_check(w[i]));
    CHECK_EQ_INT(stop(hub), 0);
    long long appended = status_num("store.records_appended");
    check_scan_clean();
    CHECK((long long)g_nrecs >= appended);
    for (int i = 0; i < 3; i++)
        CHECK_EQ_INT(stop(w[i]), 0);
    tmp_rm_rf(g_dir);
}

/* A second hub on a live socket refuses to start (exit 1) and leaves the
 * first one's socket alone. */
static void test_second_hub_refused(void)
{
    fresh_dir("hub2nd");
    write_conf();
    pid_t hub = spawn_hub();
    CHECK(wait_hub_up());
    pid_t second = spawn_hub();
    CHECK_EQ_INT(wait_exit(second, 15000), HUB_EXIT_FAILURE);
    CHECK(log_count("another hub is already listening") == 1);
    CHECK(sock_exists());
    long long before = status_num("conns_accepted");
    int c = client(0);
    CHECK(c >= 0);
    CHECK(wait_status_ge("conns_accepted", before + 1, 5000));
    close(c);
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

/* pipe with both ends close-on-exec (as the supervisor must create it;
 * pipe2 is not declared under _DEFAULT_SOURCE). */
static int cloexec_pipe(int p[2])
{
    if (pipe(p) != 0)
        return -1;
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

/* Heartbeat: about one byte per second; the read end closed -> exit 0;
 * the read end passed instead of the write end -> exit 2. */
static void test_heartbeat(void)
{
    fresh_dir("hubhb");
    write_conf();
    int p[2];
    CHECK(cloexec_pipe(p) == 0);
    pid_t hub = spawn_hub_fd(p[1]);
    close(p[1]);
    CHECK(wait_hub_up());
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    char buf[256];
    while (read(p[0], buf, sizeof buf) > 0) {
    }
    sleep_ms(5000);
    ssize_t total = 0, n;
    while ((n = read(p[0], buf, sizeof buf)) > 0)
        total += n;
    CHECK(total >= 4 && total <= 7);
    if (total < 4 || total > 7)
        fprintf(stderr, "  %zd heartbeat bytes in 5 s\n", total);
    close(p[0]);
    CHECK_EQ_INT(wait_exit(hub, 10000), 0);
    CHECK(wait_log("heartbeat pipe closed", 1000));
    CHECK(!sock_exists());

    CHECK(cloexec_pipe(p) == 0);
    hub = spawn_hub_fd(p[0]); /* wrong direction */
    CHECK_EQ_INT(wait_exit(hub, 10000), HUB_EXIT_CONFIG);
    close(p[0]);
    close(p[1]);
    tmp_rm_rf(g_dir);
}

/* CPU seconds used so far by pid (utime + stime), or -1. */
static double cpu_s(pid_t pid)
{
    /* /proc files report size 0, so read() until EOF (no fseek/ftell) */
    char p[64], z[1024];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t len = 0;
    ssize_t n;
    while (len < sizeof z - 1 && (n = read(fd, z + len, sizeof z - 1 - len)) > 0)
        len += (size_t)n;
    close(fd);
    z[len] = '\0';
    char *q = strrchr(z, ')'); /* comm may contain spaces */
    unsigned long ut = 0, stt = 0;
    int ok = q && sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut,
                         &stt) == 2;
    long hz = sysconf(_SC_CLK_TCK);
    return ok && hz > 0 ? (double)(ut + stt) / (double)hz : -1;
}

/* A full fd table must not make the hub spin: accept4 fails with EMFILE,
 * the listener is left out of poll() until the next tick. */
static void test_fd_exhaustion_no_spin(void)
{
    fresh_dir("hubfd");
    write_conf();
    pid_t hub = spawn_hub_inproc(SETUP_LOW_NOFILE);
    CHECK(wait_hub_up());
    int fds[24], nf = 0;
    for (int i = 0; i < 24; i++) {
        int c = client(1);
        if (c >= 0)
            fds[nf++] = c;
    }
    CHECK(nf >= 10);
    sleep_ms(500);
    double c0 = cpu_s(hub);
    uint64_t t0 = clock_ns(CLOCK_MONOTONIC);
    sleep_ms(5000);
    double c1 = cpu_s(hub);
    double wall = (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e9;
    CHECK(c0 >= 0 && c1 >= 0);
    double share = (c1 - c0) / wall;
    printf("    (hub CPU with a full fd table: %.1f%% of wall time)\n", share * 100.0);
    CHECK(share < 0.30);
    CHECK(wait_log("not accepting connections until the next tick", 1000));
    for (int i = 0; i < nf; i++)
        close(fds[i]);
    /* fds free again: status writes resume and show the count */
    CHECK(wait_status_ge("accept_fd_exhausted", 1, 15000));
    CHECK(wait_status_eq("conns_open", "0", 15000));
    CHECK_EQ_INT(stop(hub), 0);
    tmp_rm_rf(g_dir);
}

int main(int argc, char **argv)
{
    (void)argc;
    snprintf(g_self, sizeof g_self, "%s", argv[0]);
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", g_self);
    char *testdir = dirname(tmp); /* build/tests or build/asan/tests */
    char *top = dirname(testdir); /* build or build/asan */
    snprintf(g_hub_bin, sizeof g_hub_bin, "%s/bin/gh_hub", top);
    snprintf(g_sensor_bin, sizeof g_sensor_bin, "%s/bin/gh_sensor", top);
    if (access(g_hub_bin, X_OK) != 0 || access(g_sensor_bin, X_OK) != 0) {
        fprintf(stderr, "missing %s or %s (make builds them)\n", g_hub_bin, g_sensor_bin);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    log_set_stderr(0);
    RUN(test_three_workers);
    RUN(test_raw_client_bad_packets);
    RUN(test_overlapping_connections);
    RUN(test_fault_via_events);
    RUN(test_kill9_sensor_process_down);
    RUN(test_staleness_sigstop);
    RUN(test_store_failure);
    RUN(test_kill9_restart);
    RUN(test_second_hub_refused);
    RUN(test_heartbeat);
    RUN(test_fd_exhaustion_no_spin);
    return TEST_REPORT();
}
