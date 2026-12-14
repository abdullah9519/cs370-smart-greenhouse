/* test_sensor.c - the simulated sensor worker (B2).
 *
 * Part 1 drives the worker core with a FAKE clock: exact slots, timestamps,
 * heartbeat cadence, deterministic restarts, period independence, a 48 h
 * run. Part 2 runs REAL worker processes (fork + sensor_main) against the
 * temporary test hub: message correctness, live fault injection, kill -9
 * during an unplug, missing samples vs liveness, hub failure, graceful
 * shutdown, invalid configurations, and the real gh_sensor binary. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <time.h>
#include <unistd.h>

#include "evfile.h"
#include "hubstub.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "sensor.h"
#include "sim.h"
#include "simconf.h"
#include "tmpdir.h"

#define MS 1000000ull
#define SEC 1000000000ull
#define FAKE_EPOCH_MONO (1000 * SEC)
#define FAKE_EPOCH_REAL 1765530000000000000ull

static char g_dir[SENSOR_PATH_MAX];
static char g_self[1024]; /* argv[0], to find build/.../bin/gh_sensor */
static struct sensor g_s[4]; /* large structs: static, not on the stack */

/* ------------------------------------------------------------------ helpers */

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

static void make_conf(struct simconf *c, const char *scenario, uint32_t speed, uint32_t period_ms,
                      uint64_t epoch_mono, uint64_t epoch_real)
{
    simconf_defaults(c);
    snprintf(c->scenario, sizeof c->scenario, "%s", scenario);
    c->seed = 2026;
    c->speed = speed;
    c->epoch_mono_ns = epoch_mono;
    c->epoch_real_ns = epoch_real;
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        c->period_ms[i] = period_ms;
}

static void make_cfg(struct sensor_cfg *cfg, enum gh_sensor id, const struct simconf *c, int hb_fd)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->sensor = id;
    snprintf(cfg->run_dir, sizeof cfg->run_dir, "%s", g_dir);
    cfg->conf = *c;
    cfg->hb_fd = hb_fd;
}

static void events_put(const char *text)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
    tmp_append_file(path, (const unsigned char *)text, strlen(text));
}

/* The reference: what slot k of sensor id must contain, from a simulator
 * built exactly like the worker's (scenario + seed + events file). */
static int reference(const struct simconf *c, enum gh_sensor id, uint64_t slot, struct gh_msg *out)
{
    static struct sim ref;
    static struct evfile ev;
    char path[512];
    snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
    evfile_init(&ev, path);
    if (evfile_load_sim(&ev, &ref, c->scenario, c->seed) < 0)
        return -1;
    uint64_t t_ms = slot * (uint64_t)c->period_ms[id] * c->speed;
    return sim_measure(&ref, id, (double)t_ms / 1000.0, out);
}

/* Same reading (status and every value bit for bit), seq/time ignored. */
static int same_reading(const struct gh_msg *a, const struct gh_msg *b)
{
    return a->sensor_id == b->sensor_id && a->status == b->status && a->backend == b->backend &&
           memcmp(&a->soil_pct, &b->soil_pct, 8) == 0 && memcmp(&a->temp_c, &b->temp_c, 8) == 0 &&
           memcmp(&a->rh_pct, &b->rh_pct, 8) == 0 && memcmp(&a->lux, &b->lux, 8) == 0;
}

static int collect(struct hubstub *h, struct gh_msg *out, int max, int wait_ms)
{
    int n = 0;
    struct gh_msg m;
    while (n < max && hub_recv(h, &m, wait_ms) == 1)
        out[n++] = m;
    return n;
}

static char *slurp_str(const char *path)
{
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(path, &buf, &len) != 0)
        return NULL;
    char *s = malloc(len + 1);
    if (s) {
        memcpy(s, buf, len);
        s[len] = '\0';
    }
    free(buf);
    return s;
}

static int log_has(const char *name, const char *needle)
{
    char path[512];
    snprintf(path, sizeof path, "%s/logs/%s", g_dir, name);
    char *s = slurp_str(path);
    int hit = s && strstr(s, needle) != NULL;
    if (!hit)
        fprintf(stderr, "  log %s lacks \"%s\"\n", name, needle);
    free(s);
    return hit;
}

static int count_lines(const char *path, const char *needle)
{
    char *s = slurp_str(path);
    if (!s)
        return -1;
    int n = 0;
    for (char *line = s; line && *line;) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        if (!needle || strstr(line, needle))
            n++;
        line = nl ? nl + 1 : NULL;
    }
    free(s);
    return n;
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

/* Tick sensor s exactly at the deadline of `slot`; the wall clock it reads
 * is 2 ms + 7 ns later, so tests can tell the two clocks apart. */
static int64_t tick_slot(struct sensor *s, const struct simconf *c, enum gh_sensor id, uint64_t slot)
{
    uint64_t mono = c->epoch_mono_ns + slot * (uint64_t)c->period_ms[id] * MS;
    uint64_t real = c->epoch_real_ns + slot * (uint64_t)c->period_ms[id] * MS + 2 * MS + 7;
    return sensor_tick(s, mono, real);
}

/* ------------------------------------------------- part 1: fake clock */

static void test_open_rejects_bad_config(void)
{
    fresh_dir("sens_open");
    struct simconf c;
    make_conf(&c, "normal", 1, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, -1);
    cfg.sensor = (enum gh_sensor)7;
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), -1);
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, -1);
    cfg.conf.speed = 0;
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), -1);
    CHECK(strstr(err, "speed") != NULL);
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, -1);
    memset(cfg.run_dir, 'r', 150);
    cfg.run_dir[0] = '/';
    cfg.run_dir[150] = '\0';
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), -1);
    CHECK(strstr(err, "sun_path") != NULL);
    tmp_rm_rf(g_dir);
}

/* seq from 0, t_sample_ns = CLOCK_REALTIME passed in (not simulated time),
 * backend SIM, values equal to the reference simulator, including the
 * recovery scenario's light unplug (FAULT records are still sent). */
static void test_records_timestamps_and_values(void)
{
    fresh_dir("sens_ts");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "recovery", 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_LIGHT, &c, -1);
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), 0);
    enum { N = 200 };
    static struct gh_msg got[N + 10];
    int n = 0, faults = 0, bad = 0;
    for (uint64_t k = 0; k < N; k++) {
        int64_t next = tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k);
        CHECK(next > 0);
        n += collect(&h, got + n, N + 10 - n, 0);
    }
    sensor_close(&g_s[0], "test");
    n += collect(&h, got + n, N + 10 - n, 100);
    CHECK_EQ_INT(n, N);
    for (int i = 0; i < n; i++) {
        struct gh_msg want;
        CHECK_EQ_INT(reference(&c, GH_SENSOR_LIGHT, (uint64_t)i, &want), 1);
        if (got[i].seq != (uint64_t)i || got[i].backend != GH_BACKEND_SIM ||
            got[i].sensor_id != GH_SENSOR_LIGHT ||
            got[i].t_sample_ns != FAKE_EPOCH_REAL + (uint64_t)i * SEC + 2 * MS + 7 ||
            !same_reading(&got[i], &want))
            bad++;
        if (got[i].status == GH_STATUS_FAULT)
            faults++;
    }
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(faults, 3); /* unplug light 36000..37800 s = slots 60, 61, 62 */
    CHECK(h.bad_len == 0 && h.bad_decode == 0);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A worker that wakes 10 periods late samples the latest slot only. */
static void test_late_wake_skips_slots_without_burst(void)
{
    fresh_dir("sens_skip");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "normal", 60, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_CLIMATE, &c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    tick_slot(&g_s[0], &c, GH_SENSOR_CLIMATE, 0);
    tick_slot(&g_s[0], &c, GH_SENSOR_CLIMATE, 10);
    tick_slot(&g_s[0], &c, GH_SENSOR_CLIMATE, 10); /* same moment again: nothing new */
    struct gh_msg got[8];
    int n = collect(&h, got, 8, 100);
    CHECK_EQ_INT(n, 2);
    CHECK_EQ_INT((long long)g_s[0].st.slots_skipped, 9);
    CHECK_EQ_INT((long long)g_s[0].st.slots, 2);
    struct gh_msg want;
    reference(&c, GH_SENSOR_CLIMATE, 10, &want);
    CHECK(n == 2 && got[1].seq == 1 && same_reading(&got[1], &want));
    sensor_close(&g_s[0], "test");
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A 60 s sampling period still heartbeats every second; no wake is ever more
 * than a second away. */
static void test_heartbeat_independent_of_period(void)
{
    fresh_dir("sens_hb");
    int p[2];
    CHECK_EQ_INT(pipe(p), 0);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    struct simconf c;
    make_conf(&c, "normal", 1, 60000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, p[1]);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    uint64_t mono = FAKE_EPOCH_MONO, worst_gap = 0;
    while (mono < FAKE_EPOCH_MONO + 30 * SEC) {
        int64_t next = sensor_tick(&g_s[0], mono, FAKE_EPOCH_REAL + (mono - FAKE_EPOCH_MONO));
        CHECK(next > (int64_t)mono);
        if ((uint64_t)next - mono > worst_gap)
            worst_gap = (uint64_t)next - mono;
        mono = (uint64_t)next;
    }
    char buf[256];
    ssize_t beats = read(p[0], buf, sizeof buf);
    CHECK(beats >= 30 && beats <= 32);
    CHECK(worst_gap <= SENSOR_HB_INTERVAL_NS);
    CHECK(g_s[0].st.slots == 1); /* only slot 0 was due in 30 s */
    sensor_close(&g_s[0], "test");
    char tail[4];
    CHECK_EQ_INT((int)read(p[0], tail, sizeof tail), 0); /* EOF: worker closed it */
    close(p[0]);

    /* supervisor gone: the next heartbeat sees EPIPE and the tick says STOP */
    CHECK_EQ_INT(pipe(p), 0);
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, p[1]);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    close(p[0]);
    CHECK_EQ_INT((int)sensor_tick(&g_s[0], FAKE_EPOCH_MONO, FAKE_EPOCH_REAL), SENSOR_TICK_STOP);
    sensor_close(&g_s[0], "test");
    tmp_rm_rf(g_dir);
}

/* Run sensor id over slots [0, n) with restarts before each slot in
 * restarts[]; return the received records (seq ignored later). */
static int run_with_restarts(const struct simconf *c, enum gh_sensor id, int n, const int *restarts,
                             int nrestarts, struct hubstub *h, struct gh_msg *out, int max)
{
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, id, c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    int got = 0, r = 0;
    for (int k = 0; k < n; k++) {
        if (r < nrestarts && k == restarts[r]) {
            sensor_close(&g_s[0], "restart");
            got += collect(h, out + got, max - got, 20);
            sensor_open(&g_s[0], &cfg, err, sizeof err);
            /* the new worker starts in the middle of the previous slot */
            uint64_t mono = c->epoch_mono_ns + ((uint64_t)k - 1) * c->period_ms[id] * MS +
                            c->period_ms[id] * MS / 2;
            sensor_tick(&g_s[0], mono, c->epoch_real_ns + (mono - c->epoch_mono_ns));
            r++;
        }
        tick_slot(&g_s[0], c, id, (uint64_t)k);
        got += collect(h, out + got, max - got, 0);
    }
    sensor_close(&g_s[0], "end");
    got += collect(h, out + got, max - got, 50);
    return got;
}

/* Restarting a worker (even mid-fault, mid-stuck-soil) changes nothing: the
 * records equal those of one uninterrupted worker, for every fault scenario
 * and every sensor. */
static void test_restart_is_deterministic(void)
{
    static const char *scn[] = {"dropout", "missing", "stuck", "spike", "drift", "recovery"};
    static const int restarts[] = {121, 168, 290};
    enum { N = 360, MAXR = N + 8 };
    static struct gh_msg a[MAXR], b[MAXR];
    int total_bad = 0, total_records = 0;
    for (size_t si = 0; si < sizeof scn / sizeof scn[0]; si++) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            fresh_dir("sens_restart");
            struct hubstub h;
            hub_open(&h, g_dir);
            struct simconf c;
            make_conf(&c, scn[si], 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
            int na = run_with_restarts(&c, (enum gh_sensor)id, N, NULL, 0, &h, a, MAXR);
            int nb = run_with_restarts(&c, (enum gh_sensor)id, N, restarts, 3, &h, b, MAXR);
            if (na != nb) {
                fprintf(stderr, "  %s/%s: %d vs %d records\n", scn[si],
                        gh_sensor_name((enum gh_sensor)id), na, nb);
                total_bad++;
            }
            for (int i = 0; i < na && i < nb; i++)
                if (!same_reading(&a[i], &b[i]) || a[i].t_sample_ns != b[i].t_sample_ns)
                    total_bad++;
            total_records += na;
            hub_close(&h);
            tmp_rm_rf(g_dir);
        }
    }
    CHECK_EQ_INT(total_bad, 0);
    CHECK(total_records > 6 * 3 * 300); /* missing samples are the only gaps */
}

/* Different periods, same simulated instants, same readings. */
static void test_period_independence(void)
{
    fresh_dir("sens_period");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c100, c300;
    make_conf(&c100, "spike", 600, 100, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    make_conf(&c300, "spike", 600, 300, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    static struct gh_msg a[1000], b[400];
    int na = run_with_restarts(&c100, GH_SENSOR_SOIL, 900, NULL, 0, &h, a, 1000);
    int nb = run_with_restarts(&c300, GH_SENSOR_SOIL, 300, NULL, 0, &h, b, 400);
    CHECK_EQ_INT(na, 900);
    CHECK_EQ_INT(nb, 300);
    int bad = 0, spikes = 0;
    static struct sim truth;
    sim_init(&truth, "spike", c300.seed, NULL);
    for (int j = 0; j < nb && 3 * j < na; j++) {
        if (!same_reading(&a[3 * j], &b[j]))
            bad++;
        /* a spike is +40 % on the reading; noise is ~1 %, so a reading more
         * than 20 % off the true soil is a spike */
        struct sim_env env;
        double t = (double)((uint64_t)j * 300u * 600u) / 1000.0;
        if (sim_truth_at(&truth, t, &env) == 0 && fabs(b[j].soil_pct - env.soil_pct) > 20.0)
            spikes++;
    }
    CHECK_EQ_INT(bad, 0);
    /* the compared range (0..15 h) overlaps the 12..36 h spike window, so the
     * equality above really covers spiked readings, not only clean ones */
    CHECK(spikes > 0);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Three workers, one shared events file appended while they run: all three
 * see the same greenhouse as one reference simulator. */
static void test_three_workers_share_live_events(void)
{
    fresh_dir("sens_shared");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "normal", 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    events_put(EVFILE_HEADER);
    for (int id = 0; id < GH_SENSOR_COUNT; id++) {
        struct sensor_cfg cfg;
        char err[200];
        make_cfg(&cfg, (enum gh_sensor)id, &c, -1);
        CHECK_EQ_INT(sensor_open(&g_s[id], &cfg, err, sizeof err), 0);
    }
    enum { N = 150 };
    static struct gh_msg got[3 * N + 10];
    int n = 0;
    for (uint64_t k = 0; k < N; k++) {
        if (k == 40) /* injected live, for future simulated times */
            events_put("unplug SOIL 30000 36000 0 0\nheat none 40000 70000 8 0\n"
                       "stuck LIGHT 50000 60000 0 0\n");
        for (int id = 0; id < GH_SENSOR_COUNT; id++)
            tick_slot(&g_s[id], &c, (enum gh_sensor)id, k);
        n += collect(&h, got + n, 3 * N + 10 - n, 0);
    }
    for (int id = 0; id < GH_SENSOR_COUNT; id++)
        sensor_close(&g_s[id], "test");
    n += collect(&h, got + n, 3 * N + 10 - n, 100);
    CHECK_EQ_INT(n, 3 * N);
    int bad = 0, soil_faults = 0;
    for (int i = 0; i < n; i++) {
        struct gh_msg want;
        reference(&c, got[i].sensor_id, got[i].seq, &want);
        if (!same_reading(&got[i], &want))
            bad++;
        if (got[i].sensor_id == GH_SENSOR_SOIL && got[i].status == GH_STATUS_FAULT)
            soil_faults++;
    }
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(soil_faults, 10); /* 30000..36000 s at 600 s per slot */
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* 48 simulated hours at real-time speed: exact counters, bounded queue,
 * constant fds, and a quiet log (stats every 10 min + transitions). */
static void test_48h_long_run(void)
{
    fresh_dir("sens_48h");
    char logpath[512];
    snprintf(logpath, sizeof logpath, "%s/logs/long.log", g_dir);
    log_init("test_sensor", logpath);
    log_set_label("SIMULATED");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "normal", 1, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    c.period_ms[GH_SENSOR_SOIL] = 5000;
    struct sensor_cfg cl, cs;
    char err[200];
    make_cfg(&cl, GH_SENSOR_LIGHT, &c, -1);
    make_cfg(&cs, GH_SENSOR_SOIL, &c, -1);
    sensor_open(&g_s[0], &cl, err, sizeof err);
    sensor_open(&g_s[1], &cs, err, sizeof err);
    int fds_before = -1;
    uint64_t received = 0, last_seq_ok = 1;
    uint64_t next_seq[GH_SENSOR_COUNT] = {0};
    const uint64_t slots = 48ull * 3600;
    for (uint64_t k = 0; k < slots; k++) {
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k);
        if (k % 5 == 0)
            tick_slot(&g_s[1], &c, GH_SENSOR_SOIL, k / 5);
        if (k % 32 == 0 || k + 1 == slots) {
            struct gh_msg m;
            while (hub_recv(&h, &m, 0) == 1) {
                if (m.seq != next_seq[m.sensor_id]++)
                    last_seq_ok = 0;
                received++;
            }
        }
        if (k == 100)
            fds_before = count_fds();
    }
    CHECK_EQ_INT(count_fds(), fds_before);
    sensor_close(&g_s[0], "test end");
    sensor_close(&g_s[1], "test end");
    struct gh_msg m;
    while (hub_recv(&h, &m, 50) == 1)
        received++;
    log_init("test_sensor", NULL);
    CHECK_EQ_INT((long long)received, (long long)(slots + slots / 5));
    CHECK(last_seq_ok);
    CHECK_EQ_INT((long long)g_s[0].st.records, (long long)slots);
    CHECK_EQ_INT((long long)g_s[1].st.records, (long long)(slots / 5));
    CHECK(g_s[0].up.st.dropped_overflow == 0 && g_s[0].up.st.queue_hwm <= 2);
    CHECK_EQ_INT((long long)g_s[0].st.stats_lines, 48 * 6 - 1); /* every 10 min after start */
    int stats = count_lines(logpath, "stats:");
    int all = count_lines(logpath, NULL);
    CHECK_EQ_INT(stats, 2 * (48 * 6 - 1) + 2); /* both sensors, plus the final lines */
    CHECK(all <= stats + 20);                  /* nothing else repeats */
    CHECK(count_lines(logpath, "rss_kb=") == stats);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Past SIM_MAX_T_S the worker stops with "timeline exhausted". */
static void test_timeline_end(void)
{
    fresh_dir("sens_end");
    struct simconf c;
    make_conf(&c, "normal", 3600, 60000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_LIGHT, &c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    /* slot 160 is exactly SIM_MAX_T_S (160 * 216000 s), slot 161 is past it */
    CHECK(tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, 160) > 0);
    CHECK_EQ_INT((int)tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, 161), SENSOR_TICK_DONE);
    sensor_close(&g_s[0], "test");
    tmp_rm_rf(g_dir);
}

/* A synchronised start: sim t = 0 lies slightly in the future. Before it:
 * heartbeat only, no record, wake exactly at the epoch. At it: slot 0.
 * After it: slot 1 on the grid. */
static void test_epoch_before_at_after(void)
{
    fresh_dir("sens_epoch");
    struct hubstub h;
    hub_open(&h, g_dir);
    int p[2];
    CHECK_EQ_INT(pipe(p), 0);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    struct simconf c;
    make_conf(&c, "normal", 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_CLIMATE, &c, p[1]);
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), 0);
    int64_t next = sensor_tick(&g_s[0], FAKE_EPOCH_MONO - 500 * MS, FAKE_EPOCH_REAL - 500 * MS);
    CHECK_EQ_INT(next, (int64_t)FAKE_EPOCH_MONO);
    struct gh_msg got[4];
    CHECK_EQ_INT(collect(&h, got, 4, 50), 0);
    char buf[16];
    CHECK_EQ_INT((int)read(p[0], buf, sizeof buf), 1); /* alive before t = 0 */
    CHECK(g_s[0].st.slots == 0 && !g_s[0].started);

    /* the real wake comes a little AFTER the epoch: slot 0 is still due
     * (the worker was up before it), and is sampled, not skipped */
    CHECK(sensor_tick(&g_s[0], FAKE_EPOCH_MONO + 3 * MS, FAKE_EPOCH_REAL + 3 * MS) > 0);
    CHECK(tick_slot(&g_s[0], &c, GH_SENSOR_CLIMATE, 1) > 0);
    CHECK_EQ_INT((long long)g_s[0].st.slots_skipped, 0);
    int n = collect(&h, got, 4, 100);
    CHECK_EQ_INT(n, 2);
    for (int i = 0; i < n; i++) {
        struct gh_msg want;
        reference(&c, GH_SENSOR_CLIMATE, (uint64_t)i, &want);
        CHECK(got[i].seq == (uint64_t)i && same_reading(&got[i], &want));
    }
    CHECK(n >= 1 && got[0].t_sample_ns == FAKE_EPOCH_REAL + 3 * MS);
    sensor_close(&g_s[0], "test");
    close(p[0]);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* A worker restarted EXACTLY on a slot deadline (its predecessor sampled
 * the slot before) samples that slot: no slot lost, none repeated. */
static void test_restart_exactly_at_slot_boundary(void)
{
    fresh_dir("sens_boundary");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "recovery", 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    enum { N = 80 };
    static struct gh_msg a[N + 8], b[N + 8];
    int na = run_with_restarts(&c, GH_SENSOR_LIGHT, N, NULL, 0, &h, a, N + 8);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_LIGHT, &c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    int nb = 0;
    for (int k = 0; k < N; k++) {
        if (k == 20 || k == 61) { /* 61: inside the 60..62 unplug window */
            sensor_close(&g_s[0], "restart");
            nb += collect(&h, b + nb, N + 8 - nb, 20);
            sensor_open(&g_s[0], &cfg, err, sizeof err);
            CHECK_EQ_INT((long long)g_s[0].seq, 0); /* restart resets seq */
        }
        /* after a restart, the first tick is exactly on the deadline */
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, (uint64_t)k);
        nb += collect(&h, b + nb, N + 8 - nb, 0);
    }
    sensor_close(&g_s[0], "end");
    nb += collect(&h, b + nb, N + 8 - nb, 50);
    CHECK_EQ_INT(na, N);
    CHECK_EQ_INT(nb, N);
    int bad = 0;
    for (int i = 0; i < na && i < nb; i++)
        if (!same_reading(&a[i], &b[i]) || a[i].t_sample_ns != b[i].t_sample_ns)
            bad++;
    CHECK_EQ_INT(bad, 0);
    CHECK(nb == N && b[20].seq == 0 && b[61].seq == 0 && b[60].seq == 40);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* events.txt replaced while the worker runs (contract broken): the worker
 * rebuilds and then equals a fresh worker reading the new file. */
static void test_events_rewrite_rebuilds_worker(void)
{
    fresh_dir("sens_rewrite");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "normal", 600, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    events_put(EVFILE_HEADER "unplug SOIL 12000 18000 0 0\n"); /* slots 20..29 */
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_SOIL, &c, -1);
    CHECK_EQ_INT(sensor_open(&g_s[0], &cfg, err, sizeof err), 0);
    static struct gh_msg got[64];
    int n = 0;
    for (uint64_t k = 0; k < 40; k++) {
        if (k == 10) { /* rename a new file over it: new inode, no unplug */
            char tmp[600], path[600];
            snprintf(tmp, sizeof tmp, "%s/events.new", g_dir);
            snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
            const char *t = EVFILE_HEADER "heat none 30000 40000 5 0\n";
            tmp_write_file(tmp, (const unsigned char *)t, strlen(t));
            CHECK_EQ_INT(rename(tmp, path), 0);
        }
        tick_slot(&g_s[0], &c, GH_SENSOR_SOIL, k);
        n += collect(&h, got + n, 64 - n, 0);
    }
    sensor_close(&g_s[0], "test");
    n += collect(&h, got + n, 64 - n, 100);
    CHECK_EQ_INT(n, 40);
    CHECK_EQ_INT((long long)g_s[0].st.rebuilds, 1);
    int faults = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        struct gh_msg want;
        reference(&c, GH_SENSOR_SOIL, (uint64_t)i, &want); /* from the NEW file */
        if (got[i].status == GH_STATUS_FAULT)
            faults++;
        if (i >= 10 && !same_reading(&got[i], &want))
            bad++;
    }
    CHECK_EQ_INT(faults, 0);
    CHECK_EQ_INT(bad, 0);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Hub reads 10 records, leaves 3 unread in its socket and dies, stays down
 * 5 slots, comes back. seq never resets on a reconnect; the only gap is the
 * 3 records that were accepted by send() but died unread in the old socket
 * (a successful send is not delivery); the 5 queued records arrive. */
static void test_reconnect_keeps_seq_gap_is_dead_socket_only(void)
{
    fresh_dir("sens_seqgap");
    struct hubstub h;
    hub_open(&h, g_dir);
    struct simconf c;
    make_conf(&c, "normal", 60, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_LIGHT, &c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    static struct gh_msg got[64];
    int n = 0;
    for (uint64_t k = 0; k < 10; k++) {
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k);
        n += collect(&h, got + n, 64 - n, 0);
    }
    n += collect(&h, got + n, 64 - n, 50);
    CHECK_EQ_INT(n, 10);
    for (uint64_t k = 10; k < 13; k++)
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k); /* sent, never read */
    uint64_t sent_before = g_s[0].up.st.sent;
    CHECK_EQ_INT((long long)sent_before, 13);
    hub_close(&h);
    for (uint64_t k = 13; k < 18; k++)
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k); /* hub down: queued */
    CHECK(!uplink_connected(&g_s[0].up));
    CHECK_EQ_INT((int)uplink_queued(&g_s[0].up), 5);
    hub_open(&h, g_dir);
    int m = n;
    for (uint64_t k = 18; k < 26; k++) {
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k);
        n += collect(&h, got + n, 64 - n, 0);
    }
    n += collect(&h, got + n, 64 - n, 100);
    CHECK_EQ_INT(n - m, 13); /* seq 13..25 */
    long long lost = (long long)sent_before - 10;
    CHECK_EQ_INT(lost, 3);
    CHECK(n > m && got[m].seq == got[m - 1].seq + 1 + (uint64_t)lost);
    int contiguous = 1;
    for (int i = m + 1; i < n; i++)
        if (got[i].seq != got[i - 1].seq + 1)
            contiguous = 0;
    CHECK(contiguous);
    CHECK(n > 0 && got[n - 1].seq == 25);
    sensor_close(&g_s[0], "test");
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

static int count_log(const char *name, const char *needle)
{
    char path[512];
    snprintf(path, sizeof path, "%s/logs/%s", g_dir, name);
    return count_lines(path, needle);
}

/* A recurring measurement error is logged once, then at most once a minute
 * with a count; the counter still counts every one. */
static void test_measure_errors_rate_limited(void)
{
    fresh_dir("sens_errlimit");
    char logpath[512];
    snprintf(logpath, sizeof logpath, "%s/logs/err.log", g_dir);
    log_init("test_sensor", logpath);
    struct simconf c;
    make_conf(&c, "normal", 1, 1000, FAKE_EPOCH_MONO, FAKE_EPOCH_REAL);
    struct sensor_cfg cfg;
    char err[200];
    make_cfg(&cfg, GH_SENSOR_LIGHT, &c, -1);
    sensor_open(&g_s[0], &cfg, err, sizeof err);
    tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, 0); /* startup (indexes by sensor) with a valid id */
    /* from now on every sim_measure fails (only sample() sees the id; an
     * id is never used as an index after startup) */
    g_s[0].cfg.sensor = (enum gh_sensor)7;
    for (uint64_t k = 1; k <= 600; k++) /* 10 minutes */
        tick_slot(&g_s[0], &c, GH_SENSOR_LIGHT, k);
    log_init("test_sensor", NULL);
    CHECK_EQ_INT((long long)g_s[0].st.measure_errors, 600);
    int lines = count_log("err.log", "sim_measure(");
    fprintf(stderr, "  600 measure errors -> %d log lines\n", lines);
    CHECK(lines >= 1 && lines <= 11);
    CHECK(count_log("err.log", "59 similar line(s) suppressed") >= 1); /* the minute in between */
    g_s[0].cfg.sensor = GH_SENSOR_LIGHT;
    sensor_close(&g_s[0], "test");
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------- part 2: real processes */

static void write_conf_now(const char *scenario, uint32_t speed, uint32_t period_ms)
{
    struct simconf c;
    /* two statements: MONOTONIC first, then REALTIME (argument evaluation
     * order would be unspecified) */
    uint64_t mono = clock_ns(CLOCK_MONOTONIC);
    uint64_t real = clock_ns(CLOCK_REALTIME);
    make_conf(&c, scenario, speed, period_ms, mono, real);
    char path[512];
    snprintf(path, sizeof path, "%s/sim.conf", g_dir);
    if (simconf_write_atomic(path, &c) != 0)
        CHECK(0);
}

static struct simconf read_conf(void)
{
    struct simconf c;
    char path[512], err[200];
    snprintf(path, sizeof path, "%s/sim.conf", g_dir);
    if (simconf_load(path, &c, err, sizeof err) != 0)
        CHECK(0);
    return c;
}

/* fork a worker: sensor_main in the child with GH_RUN_DIR (and the
 * heartbeat fd). The child keeps only stdin/out/err and the heartbeat fd. */
static pid_t spawn_keep(const char *run_dir, const char *sensor, int hb_fd, int keep_fd,
                        int argc_override)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    for (int fd = 3; fd < 256; fd++)
        if (fd != hb_fd && fd != keep_fd)
            close(fd);
    setenv("GH_RUN_DIR", run_dir, 1);
    if (hb_fd >= 0) {
        char num[16];
        snprintf(num, sizeof num, "%d", hb_fd);
        setenv("GH_HEARTBEAT_FD", num, 1);
    } else {
        unsetenv("GH_HEARTBEAT_FD");
    }
    log_set_stderr(0);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0 && devnull != STDERR_FILENO) {
        dup2(devnull, STDERR_FILENO); /* usage text of the bad-argv cases */
        close(devnull);
    }
    char *argv[] = {"gh_sensor", (char *)sensor, "extra", NULL};
    int argc = argc_override ? argc_override : 2;
    if (argc == 2)
        argv[2] = NULL;
    _exit(sensor_main(argc, argv));
}

static pid_t spawn(const char *run_dir, const char *sensor, int hb_fd, int argc_override)
{
    return spawn_keep(run_dir, sensor, hb_fd, -1, argc_override);
}

/* waitpid with a time limit; returns the exit code, or -1 (killed: -signal) */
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

static int alive(pid_t pid)
{
    int status;
    return waitpid(pid, &status, WNOHANG) == 0;
}

/* Three real worker processes: every record decodes, is labeled SIM,
 * carries CLOCK_REALTIME, seq counts from 0, and the values match the
 * simulator at the slot the timestamp falls in. SIGTERM -> exit 0. */
static void test_proc_three_workers(void)
{
    fresh_dir("sens_p3");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    struct simconf c = read_conf();
    uint64_t real_before = clock_ns(CLOCK_REALTIME);
    pid_t pids[3];
    for (int id = 0; id < 3; id++)
        pids[id] = spawn(g_dir, gh_sensor_name((enum gh_sensor)id), -1, 0);
    static struct gh_msg got[200];
    int n = 0;
    uint64_t until = clock_ns(CLOCK_MONOTONIC) + 2 * SEC;
    while (n < 200 && clock_ns(CLOCK_MONOTONIC) < until)
        n += collect(&h, got + n, 200 - n, 50);
    uint64_t real_after = clock_ns(CLOCK_REALTIME);
    for (int id = 0; id < 3; id++) {
        kill(pids[id], SIGTERM);
        CHECK_EQ_INT(wait_exit(pids[id], 5000), 0);
    }
    n += collect(&h, got + n, 200 - n, 100);
    int per[3] = {0}, bad_seq = 0, bad_time = 0, bad_value = 0;
    uint64_t next[3] = {0};
    int64_t last_slot[3] = {-1, -1, -1};
    for (int i = 0; i < n; i++) {
        int id = got[i].sensor_id;
        per[id]++;
        if (got[i].seq != next[id]++)
            bad_seq++;
        if (got[i].backend != GH_BACKEND_SIM || got[i].t_sample_ns < real_before ||
            got[i].t_sample_ns > real_after)
            bad_time++;
        /* The wall clock only ESTIMATES the slot (it can be slewed or
         * stepped relative to the monotonic grid). The record must equal the
         * reference at exactly one slot near the estimate, and slots must
         * increase per sensor. */
        int64_t est = (int64_t)((got[i].t_sample_ns - c.epoch_real_ns) / (c.period_ms[id] * MS));
        int64_t match = -1;
        for (int64_t k = est - 2; k <= est + 2; k++) {
            struct gh_msg want;
            if (k > last_slot[id] && reference(&c, (enum gh_sensor)id, (uint64_t)k, &want) == 1 &&
                same_reading(&got[i], &want)) {
                match = k;
                break;
            }
        }
        if (match < 0)
            bad_value++;
        else
            last_slot[id] = match;
    }
    for (int id = 0; id < 3; id++)
        CHECK(per[id] >= 4);
    CHECK_EQ_INT(bad_seq, 0);
    CHECK_EQ_INT(bad_time, 0);
    CHECK_EQ_INT(bad_value, 0);
    CHECK(h.bad_len == 0 && h.bad_decode == 0);
    CHECK_EQ_INT((int)h.eofs, 3);
    CHECK(log_has("sensor-soil.log", "[SIMULATED] startup: sensor=SOIL backend=SIMULATED"));
    CHECK(log_has("sensor-light.log", "connected to hub"));
    CHECK(log_has("sensor-climate.log", "shutdown (SIGTERM)"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* An unplug appended while the worker runs: FAULT records in the window.
 * kill -9 in the middle and restart: the new worker reports FAULT at once
 * (it does not assume a healthy sensor), then the sensor recovers. */
static void test_proc_unplug_injection_and_restart(void)
{
    fresh_dir("sens_unplug");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200); /* 120 simulated s per slot */
    struct simconf c = read_conf();
    pid_t pid = spawn(g_dir, "SOIL", -1, 0);
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 3000) == 1);
    /* unplug from 1 s to 4 s of wall time from now */
    double now_s = (double)(clock_ns(CLOCK_MONOTONIC) - c.epoch_mono_ns) / 1e9 * 600.0;
    double start = ceil(now_s / 120.0) * 120.0 + 600.0, end = start + 1800.0;
    char line[128];
    snprintf(line, sizeof line, "unplug SOIL %.0f %.0f 0 0\n", start, end);
    events_put(line);
    /* wait for the first FAULT record, then two more, then kill -9 */
    int faults = 0;
    uint64_t until = clock_ns(CLOCK_MONOTONIC) + 5 * SEC;
    while (faults < 3 && clock_ns(CLOCK_MONOTONIC) < until)
        if (hub_recv(&h, &m, 100) == 1 && m.status == GH_STATUS_FAULT)
            faults++;
    CHECK_EQ_INT(faults, 3);
    kill(pid, SIGKILL);
    CHECK_EQ_INT(wait_exit(pid, 3000), -SIGKILL);
    while (hub_recv(&h, &m, 50) == 1) {
    }
    pid = spawn(g_dir, "SOIL", -1, 0);
    /* the restarted worker's first record: seq 0, FAULT (still unplugged) */
    CHECK(hub_recv(&h, &m, 3000) == 1);
    CHECK(m.seq == 0);
    CHECK(m.status == GH_STATUS_FAULT && isnan(m.soil_pct));
    /* then the window ends and the readings come back */
    int ok_after = 0;
    until = clock_ns(CLOCK_MONOTONIC) + 8 * SEC;
    while (!ok_after && clock_ns(CLOCK_MONOTONIC) < until)
        if (hub_recv(&h, &m, 100) == 1 && m.status == GH_STATUS_OK && isfinite(m.soil_pct))
            ok_after = 1;
    CHECK(ok_after);
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 5000), 0);
    CHECK(log_has("sensor-soil.log", "events.txt line 1 applied: unplug SOIL"));
    CHECK(log_has("sensor-soil.log", "injected fault window begins: unplug on SOIL"));
    CHECK(log_has("sensor-soil.log", "startup: injected SIMULATED fault active on SOIL: unplug"));
    CHECK(log_has("sensor-soil.log", "sensor state UNKNOWN until the first sample"));
    CHECK(log_has("sensor-soil.log", "first sample: SOIL reports FAULT"));
    CHECK(log_has("sensor-soil.log", "injected fault window ends: unplug on SOIL"));
    CHECK(log_has("sensor-soil.log", "SOIL reading OK again"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Every climate sample missing: no records at all, yet the heartbeat keeps
 * coming, so a supervisor would (correctly) not restart this worker. */
static void test_proc_missing_samples_keep_heartbeat(void)
{
    fresh_dir("sens_missing");
    struct hubstub h;
    hub_open(&h, g_dir);
    events_put(EVFILE_HEADER "missing CLIMATE 0 1000000 0 1\n");
    write_conf_now("normal", 600, 200);
    int p[2];
    CHECK_EQ_INT(pipe(p), 0);
    pid_t pid = spawn(g_dir, "CLIMATE", p[1], 0);
    close(p[1]);
    struct gh_msg got[16];
    int n = collect(&h, got, 16, 3000);
    char buf[64];
    ssize_t beats = read(p[0], buf, sizeof buf);
    CHECK_EQ_INT(n, 0);
    CHECK(beats >= 2);
    CHECK(alive(pid));
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 5000), 0);
    close(p[0]);
    CHECK(log_has("sensor-climate.log", "CLIMATE sample missing"));
    CHECK(log_has("sensor-climate.log", "missing="));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* The hub dies for 1.5 s: the worker keeps running, reconnects, and its seq
 * continues (no reset); only records lost in the dead socket leave a gap. */
static void test_proc_hub_failure_and_reconnect(void)
{
    fresh_dir("sens_hubfail");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    pid_t pid = spawn(g_dir, "LIGHT", -1, 0);
    struct gh_msg m;
    uint64_t last = 0;
    int before = 0;
    while (before < 3 && hub_recv(&h, &m, 3000) == 1) {
        last = m.seq;
        before++;
    }
    CHECK_EQ_INT(before, 3);
    hub_close(&h);
    sleep_ms(1500);
    CHECK(alive(pid));
    CHECK_EQ_INT(hub_open(&h, g_dir), 0);
    CHECK(hub_recv(&h, &m, 8000) == 1);
    /* a reconnect keeps seq (no reset to 0); the gap is only what died in
     * the old socket plus queue overflow, and both are bounded here */
    CHECK(m.seq > last);
    CHECK(m.seq <= last + 1 + 20);
    uint64_t prev = m.seq;
    int consecutive = 1;
    for (int i = 0; i < 5; i++) {
        if (hub_recv(&h, &m, 3000) != 1 || m.seq != prev + 1)
            consecutive = 0;
        prev = m.seq;
    }
    CHECK(consecutive); /* after the reconnect, nothing is lost */
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 5000), 0);
    CHECK(log_has("sensor-light.log", "connected to hub (after"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* SIGINT/SIGTERM: exit 0, hub sees EOF, heartbeat pipe sees EOF, final
 * labeled stats line. Supervisor gone (pipe closed): exit 0 too. */
static void test_proc_graceful_shutdown(void)
{
    fresh_dir("sens_shutdown");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    int p[2];
    CHECK_EQ_INT(pipe(p), 0);
    pid_t pid = spawn(g_dir, "LIGHT", p[1], 0);
    close(p[1]);
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 3000) == 1);
    kill(pid, SIGINT);
    CHECK_EQ_INT(wait_exit(pid, 2000), 0);
    while (hub_recv(&h, &m, 100) == 1) {
    }
    CHECK_EQ_INT((int)h.eofs, 1);
    char buf[256];
    ssize_t r;
    while ((r = read(p[0], buf, sizeof buf)) > 0) {
    }
    CHECK_EQ_INT((int)r, 0); /* EOF: the worker closed its end */
    close(p[0]);
    CHECK(log_has("sensor-light.log", "[SIMULATED] shutdown (SIGINT): stats:"));

    /* supervisor gone */
    CHECK_EQ_INT(pipe(p), 0);
    pid = spawn(g_dir, "LIGHT", p[1], 0);
    close(p[1]);
    CHECK(hub_recv(&h, &m, 3000) == 1);
    close(p[0]);
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    CHECK(log_has("sensor-light.log", "heartbeat pipe closed"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Configuration errors exit 2 (do not restart in a loop), with a reason. */
static void test_proc_invalid_configs(void)
{
    fresh_dir("sens_badcfg");
    /* argv */
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 1), 3000), SENSOR_EXIT_CONFIG);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 3), 3000), SENSOR_EXIT_CONFIG);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "PUMP", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    /* no sim.conf */
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-soil.log", "sim.conf"));
    /* bad sim.conf */
    char path[512];
    snprintf(path, sizeof path, "%s/sim.conf", g_dir);
    const char *real_conf = "version=1\nbackend=REAL\nscenario=normal\nseed=1\nspeed=1\n"
                            "epoch_mono_ns=1\nepoch_real_ns=1\n";
    tmp_write_file(path, (const unsigned char *)real_conf, strlen(real_conf));
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-soil.log", "REAL"));
    write_conf_now("normal", 1, 1000);
    /* heartbeat fd not open, then not a pipe */
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", 99, 0), 3000), SENSOR_EXIT_CONFIG);
    int fd = open(path, O_RDONLY);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", fd, 0), 3000), SENSOR_EXIT_CONFIG);
    close(fd);
    CHECK(log_has("sensor-soil.log", "GH_HEARTBEAT_FD"));
    /* epoch from the future (another boot) */
    struct simconf c = read_conf();
    c.epoch_mono_ns = clock_ns(CLOCK_MONOTONIC) + 3600 * SEC;
    simconf_write_atomic(path, &c);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-soil.log", "epoch_mono_ns is in the future"));
    /* run directory too long for the socket path */
    char deep[256];
    snprintf(deep, sizeof deep, "%s", g_dir);
    while (strlen(deep) < 130) {
        strncat(deep, "/dddddddddd", sizeof deep - strlen(deep) - 1);
        mkdir(deep, 0755);
    }
    char logs[300];
    snprintf(logs, sizeof logs, "%s/logs", deep);
    mkdir(logs, 0755);
    snprintf(path, sizeof path, "%s/sim.conf", deep);
    make_conf(&c, "normal", 1, 1000, clock_ns(CLOCK_MONOTONIC), clock_ns(CLOCK_REALTIME));
    simconf_write_atomic(path, &c);
    CHECK_EQ_INT(wait_exit(spawn(deep, "SOIL", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    tmp_rm_rf(g_dir);
}

/* The real product binary: bad usage -> 2; running -> records; SIGTERM -> 0. */
static void test_exec_real_binary(void)
{
    char tmp[1024], bin[1100];
    snprintf(tmp, sizeof tmp, "%s", g_self);
    char *testdir = dirname(tmp);   /* build/tests or build/asan/tests */
    char *top = dirname(testdir);   /* build or build/asan */
    snprintf(bin, sizeof bin, "%s/bin/gh_sensor", top);
    CHECK(access(bin, X_OK) == 0);

    fresh_dir("sens_exec");
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO); /* the usage text is expected */
        execl(bin, "gh_sensor", (char *)NULL);
        _exit(127);
    }
    CHECK_EQ_INT(wait_exit(pid, 5000), SENSOR_EXIT_CONFIG);

    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        setenv("GH_RUN_DIR", g_dir, 1);
        unsetenv("GH_HEARTBEAT_FD");
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO);
        execl(bin, "gh_sensor", "CLIMATE", (char *)NULL);
        _exit(127);
    }
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 5000) == 1);
    CHECK(m.sensor_id == GH_SENSOR_CLIMATE && m.backend == GH_BACKEND_SIM && m.seq == 0);
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 5000), 0);
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* sim.conf written as text, so the tests also pin the on-disk format. */
static void write_conf_text(uint64_t epoch_mono, uint64_t epoch_real, uint32_t speed,
                            uint32_t period_ms, const char *extra)
{
    char text[1024], path[512];
    snprintf(text, sizeof text,
             "version=1\nbackend=SIMULATED\nscenario=normal\nseed=2026\nspeed=%u\n"
             "epoch_mono_ns=%llu\nepoch_real_ns=%llu\nperiod_ms_soil=%u\n"
             "period_ms_climate=%u\nperiod_ms_light=%u\n%s",
             speed, (unsigned long long)epoch_mono, (unsigned long long)epoch_real, period_ms,
             period_ms, period_ms, extra ? extra : "");
    snprintf(path, sizeof path, "%s/sim.conf", g_dir);
    tmp_write_file(path, (const unsigned char *)text, strlen(text));
}

/* This machine's boot id, or 0 if the system has none (not Linux). */
static int local_boot_id(char out[40])
{
    /* /proc files report size 0, so read() until EOF instead of stat() */
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY);
    if (fd < 0)
        return 0;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    if (n < 36)
        return 0;
    memcpy(out, buf, 36);
    out[36] = '\0';
    return 1;
}

/* Heartbeat descriptor checks: the READ end of the pipe (wrong direction)
 * is a configuration error (exit 2), not a worker that silently never
 * heartbeats and gets restarted in a loop. */
static void test_proc_heartbeat_fd_direction(void)
{
    fresh_dir("sens_hbdir");
    write_conf_now("normal", 600, 200);
    int p[2];
    CHECK_EQ_INT(pipe(p), 0);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "LIGHT", p[0], 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-light.log", "GH_HEARTBEAT_FD is not open for writing"));
    /* the write end is accepted */
    pid_t pid = spawn(g_dir, "LIGHT", p[1], 0);
    char b;
    CHECK_EQ_INT((int)read(p[0], &b, 1), 1);
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    close(p[0]);
    close(p[1]);
    tmp_rm_rf(g_dir);
}

#ifdef __linux__
/* A supervisor that got fd hygiene wrong: its heartbeat pipe has no
 * O_CLOEXEC and the READ end leaks into the worker, so the worker's write
 * never fails with EPIPE when the supervisor dies. The parent-process
 * safeguard must still stop the worker (exit 0, no orphan). A worker with
 * no heartbeat fd (manual run) is not supervised and keeps running when its
 * parent goes away. (This test process is a child subreaper, so it inherits
 * and can reap the orphaned worker.) */
static void test_proc_orphan_safeguard(void)
{
    fresh_dir("sens_orphan");
    write_conf_now("normal", 600, 200);
    CHECK_EQ_INT(prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0), 0);
    for (int supervised = 1; supervised >= 0; supervised--) {
        int info[2];
        CHECK_EQ_INT(pipe(info), 0);
        pid_t sup = fork();
        if (sup == 0) {
            int p[2];
            if (pipe(p) != 0) /* deliberately NOT pipe2(O_CLOEXEC) */
                _exit(1);
            pid_t w = supervised ? spawn_keep(g_dir, "LIGHT", p[1], p[0], 0)
                                 : spawn(g_dir, "LIGHT", -1, 0);
            if (write(info[1], &w, sizeof w) != (ssize_t)sizeof w)
                _exit(1);
            if (supervised) {
                char b; /* the worker is past startup once it heartbeats */
                if (read(p[0], &b, 1) != 1)
                    _exit(1);
            } else {
                sleep_ms(500);
            }
            _exit(0); /* the supervisor dies */
        }
        close(info[1]);
        pid_t w = -1;
        CHECK_EQ_INT((int)read(info[0], &w, sizeof w), (int)sizeof w);
        close(info[0]);
        int st;
        waitpid(sup, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        if (w <= 0)
            continue;
        if (supervised) {
            CHECK_EQ_INT(wait_exit(w, 4000), 0);
        } else {
            sleep_ms(1500);
            CHECK(alive(w));
            kill(w, SIGTERM);
            CHECK_EQ_INT(wait_exit(w, 3000), 0);
        }
    }
    prctl(PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0);
    CHECK(log_has("sensor-light.log", "parent process changed"));
    tmp_rm_rf(g_dir);
}
#endif

/* Startup relative to the shared epoch and boot. */
static void test_proc_epochs_and_boot_id(void)
{
    fresh_dir("sens_boot");
    struct hubstub h;
    hub_open(&h, g_dir);
    /* sim t = 0 is 800 ms in the future (synchronised start): the worker
     * waits, then its first record is slot 0. */
    uint64_t mono = clock_ns(CLOCK_MONOTONIC);
    uint64_t real = clock_ns(CLOCK_REALTIME);
    write_conf_text(mono + 800 * MS, real + 800 * MS, 600, 200, NULL);
    struct simconf c = read_conf();
    pid_t pid = spawn(g_dir, "CLIMATE", -1, 0);
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 4000) == 1);
    uint64_t mono_got = clock_ns(CLOCK_MONOTONIC);
    struct gh_msg want;
    reference(&c, GH_SENSOR_CLIMATE, 0, &want);
    CHECK(m.seq == 0 && same_reading(&m, &want));
    CHECK(mono_got >= c.epoch_mono_ns); /* nothing before t = 0 */
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    CHECK(log_has("sensor-climate.log", "in the future; waiting"));
    while (hub_recv(&h, &m, 50) == 1) {
    }

    /* more than SENSOR_EPOCH_FUTURE_MAX_NS ahead: refused */
    mono = clock_ns(CLOCK_MONOTONIC);
    real = clock_ns(CLOCK_REALTIME);
    write_conf_text(mono + SENSOR_EPOCH_FUTURE_MAX_NS + 5 * SEC, real, 600, 200, NULL);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "CLIMATE", -1, 0), 3000), SENSOR_EXIT_CONFIG);

    /* no boot_id, and the two epochs disagree by an hour (sim.conf from
     * another boot, or a stepped clock): WARN, but run */
    mono = clock_ns(CLOCK_MONOTONIC);
    real = clock_ns(CLOCK_REALTIME);
    write_conf_text(mono - 1 * SEC, real - 3600 * SEC, 600, 200, NULL);
    pid = spawn(g_dir, "CLIMATE", -1, 0);
    CHECK(hub_recv(&h, &m, 3000) == 1);
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    CHECK(log_has("sensor-climate.log", "may be from another boot"));
    while (hub_recv(&h, &m, 50) == 1) {
    }

    char id[40];
    if (local_boot_id(id)) {
        char line[80];
        /* this boot: accepted */
        mono = clock_ns(CLOCK_MONOTONIC);
        real = clock_ns(CLOCK_REALTIME);
        snprintf(line, sizeof line, "boot_id=%s\n", id);
        write_conf_text(mono, real, 600, 200, line);
        pid = spawn(g_dir, "CLIMATE", -1, 0);
        CHECK(hub_recv(&h, &m, 3000) == 1);
        kill(pid, SIGTERM);
        CHECK_EQ_INT(wait_exit(pid, 3000), 0);
        /* another boot (one hex digit changed), epoch otherwise plausible:
         * refused, exit 2 */
        id[0] = id[0] == '0' ? '1' : '0';
        snprintf(line, sizeof line, "boot_id=%s\n", id);
        write_conf_text(mono, real, 600, 200, line);
        CHECK_EQ_INT(wait_exit(spawn(g_dir, "CLIMATE", -1, 0), 3000), SENSOR_EXIT_CONFIG);
        CHECK(log_has("sensor-climate.log", "written on another boot"));
    } else {
        fprintf(stderr, "  (no boot id on this system: boot_id cases skipped)\n");
    }
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* SIGTERM that arrives during startup (here: already pending when
 * sensor_main starts) stops the worker cleanly before its first sample. */
static void test_proc_stop_during_startup(void)
{
    fresh_dir("sens_earlystop");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        setenv("GH_RUN_DIR", g_dir, 1);
        unsetenv("GH_HEARTBEAT_FD");
        log_set_stderr(0);
        sigset_t b;
        sigemptyset(&b);
        sigaddset(&b, SIGTERM);
        sigprocmask(SIG_BLOCK, &b, NULL);
        raise(SIGTERM); /* pending: delivered at sensor_main's first chance */
        char *argv[] = {"gh_sensor", "SOIL", NULL};
        _exit(sensor_main(2, argv));
    }
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    struct gh_msg m;
    CHECK_EQ_INT(hub_recv(&h, &m, 300), 0); /* no sample was taken */
    CHECK(log_has("sensor-soil.log", "stop requested during startup (SIGTERM)"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* Sensor names are exact upper case, as in the contract and events.txt. */
static void test_proc_sensor_name_exact(void)
{
    fresh_dir("sens_names");
    write_conf_now("normal", 600, 200);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "soil", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "Light", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    tmp_rm_rf(g_dir);
}

/* events.txt replaced while a real worker runs: it rebuilds before the old
 * file's unplug window, so no FAULT record is ever sent. */
static void test_proc_events_rewritten_while_running(void)
{
    fresh_dir("sens_prewrite");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200); /* 120 simulated s per slot */
    struct simconf c = read_conf();
    double now_s = (double)(clock_ns(CLOCK_MONOTONIC) - c.epoch_mono_ns) / 1e9 * 600.0;
    double start = ceil(now_s / 120.0) * 120.0 + 1200.0, end = start + 1200.0; /* ~2..4 s ahead */
    char text[200];
    snprintf(text, sizeof text, EVFILE_HEADER "unplug SOIL %.0f %.0f 0 0\n", start, end);
    events_put(text);
    pid_t pid = spawn(g_dir, "SOIL", -1, 0);
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 3000) == 1);
    char tmp[600], path[600];
    snprintf(tmp, sizeof tmp, "%s/events.new", g_dir);
    snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
    tmp_write_file(tmp, (const unsigned char *)EVFILE_HEADER, strlen(EVFILE_HEADER));
    CHECK_EQ_INT(rename(tmp, path), 0);
    int faults = 0, n = 0;
    uint64_t until = clock_ns(CLOCK_MONOTONIC) + 5 * SEC;
    while (clock_ns(CLOCK_MONOTONIC) < until)
        if (hub_recv(&h, &m, 100) == 1) {
            n++;
            if (m.status == GH_STATUS_FAULT)
                faults++;
        }
    kill(pid, SIGTERM);
    CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    CHECK(n >= 15);
    CHECK_EQ_INT(faults, 0);
    CHECK(log_has("sensor-soil.log", "simulator rebuilt from scratch"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* ---- Awwad's B2 review findings (worker side) ---- */

/* GH_HEARTBEAT_FD must be the write end of a pipe at fd >= 3. A standard
 * stream (0-2) and a FIFO opened O_RDWR (it never reports EPIPE, so a dead
 * supervisor would go unnoticed) are configuration errors (exit 2). */
static void test_proc_heartbeat_fd_strict(void)
{
    fresh_dir("sens_hbstrict");
    write_conf_now("normal", 600, 200);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "LIGHT", STDOUT_FILENO, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-light.log", "is a standard stream"));
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "LIGHT", STDERR_FILENO, 0), 3000), SENSOR_EXIT_CONFIG);
    char fifo[600];
    snprintf(fifo, sizeof fifo, "%s/hb.fifo", g_dir);
    CHECK_EQ_INT(mkfifo(fifo, 0600), 0);
    int fd = open(fifo, O_RDWR | O_NONBLOCK);
    CHECK(fd >= 3);
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "LIGHT", fd, 0), 3000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-light.log", "open read-write"));
    close(fd);
    tmp_rm_rf(g_dir);
}

/* A sim.conf that exists but cannot be read is a runtime failure (exit 1:
 * the supervisor restarts with backoff), not a configuration error (exit
 * 2: never restarted in a loop). The worker runs with a descriptor limit
 * that lets its log file open (fd 3) but not sim.conf (EMFILE); this works
 * as root too, unlike chmod 000. A missing sim.conf stays exit 2
 * (test_proc_invalid_configs). */
static void test_proc_unreadable_simconf_is_exit_1(void)
{
    fresh_dir("sens_unread");
    write_conf_now("normal", 600, 200);
    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        setenv("GH_RUN_DIR", g_dir, 1);
        unsetenv("GH_HEARTBEAT_FD");
        log_set_stderr(0);
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
            _exit(90);
        rl.rlim_cur = 4; /* soft limit only: fds 0-2 + the log file */
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            _exit(91);
        char *argv[] = {"gh_sensor", "SOIL", NULL};
        _exit(sensor_main(2, argv));
    }
    CHECK_EQ_INT(wait_exit(pid, 3000), SENSOR_EXIT_FAILURE);
    CHECK(log_has("sensor-soil.log", "runtime failure, not a configuration error"));
    tmp_rm_rf(g_dir);
}

/* An events.txt whose header names another format version would make the
 * worker ignore every injected event. At startup and after a rewrite
 * while running, the worker stops with exit 2 instead. */
static void test_proc_bad_events_header_is_exit_2(void)
{
    fresh_dir("sens_badhdr");
    write_conf_now("normal", 600, 200);
    events_put("# gh-events v2: from the future\nunplug SOIL 1 2 0 0\n");
    CHECK_EQ_INT(wait_exit(spawn(g_dir, "SOIL", -1, 0), 3000), SENSOR_EXIT_CONFIG);
    /* refused at startup, before the first sample (not on the first tick) */
    CHECK(log_has("sensor-soil.log", "header is not gh-events v1 (whole file refused)"));
    CHECK_EQ_INT(count_log("sensor-soil.log", "UNKNOWN until"), 0);
    tmp_rm_rf(g_dir);

    fresh_dir("sens_badhdr_run");
    struct hubstub h;
    hub_open(&h, g_dir);
    write_conf_now("normal", 600, 200);
    events_put(EVFILE_HEADER);
    pid_t pid = spawn(g_dir, "SOIL", -1, 0);
    struct gh_msg m;
    CHECK(hub_recv(&h, &m, 3000) == 1); /* running */
    char tmp[600], path[600];
    snprintf(tmp, sizeof tmp, "%s/events.new", g_dir);
    snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
    const char *v2 = "# gh-events v2\n";
    tmp_write_file(tmp, (const unsigned char *)v2, strlen(v2));
    CHECK_EQ_INT(rename(tmp, path), 0);
    CHECK_EQ_INT(wait_exit(pid, 5000), SENSOR_EXIT_CONFIG);
    CHECK(log_has("sensor-soil.log", "stopping (exit 2)"));
    hub_close(&h);
    tmp_rm_rf(g_dir);
}

/* The event table at capacity survives worker restarts: injection fills
 * it to exactly SIM_MAX_EVENTS (scenario "recovery" has 3 built-in, so 13
 * injected), the next injection is refused, and two successive worker
 * processes (a restart) each apply the same 13 lines and reject none. */
static void test_proc_restart_with_full_event_table(void)
{
    fresh_dir("sens_fullev");
    write_conf_now("recovery", 600, 200);
    char path[600];
    snprintf(path, sizeof path, "%s/%s", g_dir, EVFILE_NAME);
    CHECK_EQ_INT(evfile_create(path), 0);
    const int room = SIM_MAX_EVENTS - 3;
    for (int i = 0; i <= room; i++) {
        struct sim_event e = {SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 300000.0 + 1000.0 * i,
                              300100.0 + 1000.0 * i, 0.0, 0.0};
        CHECK_EQ_INT(evfile_append(path, &e), i < room ? EVFILE_APPEND_OK : EVFILE_APPEND_FULL);
    }
    for (int run = 0; run < 2; run++) {
        pid_t pid = spawn(g_dir, "LIGHT", -1, 0);
        sleep_ms(400);
        kill(pid, SIGTERM);
        CHECK_EQ_INT(wait_exit(pid, 3000), 0);
    }
    CHECK_EQ_INT(count_log("sensor-light.log", " applied: unplug LIGHT"), 2 * room);
    CHECK_EQ_INT(count_log("sensor-light.log", " rejected:"), 0); /* no "line N rejected: ..." */
    char summary[80];
    snprintf(summary, sizeof summary, "(events.txt: %d applied, 0 invalid, 0 rejected)", room);
    CHECK_EQ_INT(count_log("sensor-light.log", summary), 2); /* both processes */
    tmp_rm_rf(g_dir);
}

int main(int argc, char **argv)
{
    (void)argc;
    snprintf(g_self, sizeof g_self, "%s", argv[0]);
    signal(SIGPIPE, SIG_IGN);
    log_set_stderr(0);
    /* part 1: fake clock */
    RUN(test_open_rejects_bad_config);
    RUN(test_records_timestamps_and_values);
    RUN(test_late_wake_skips_slots_without_burst);
    RUN(test_heartbeat_independent_of_period);
    RUN(test_restart_is_deterministic);
    RUN(test_period_independence);
    RUN(test_three_workers_share_live_events);
    RUN(test_48h_long_run);
    RUN(test_timeline_end);
    RUN(test_epoch_before_at_after);
    RUN(test_restart_exactly_at_slot_boundary);
    RUN(test_events_rewrite_rebuilds_worker);
    RUN(test_reconnect_keeps_seq_gap_is_dead_socket_only);
    RUN(test_measure_errors_rate_limited);
    /* part 2: real processes */
    RUN(test_proc_three_workers);
    RUN(test_proc_unplug_injection_and_restart);
    RUN(test_proc_missing_samples_keep_heartbeat);
    RUN(test_proc_hub_failure_and_reconnect);
    RUN(test_proc_graceful_shutdown);
    RUN(test_proc_invalid_configs);
    RUN(test_exec_real_binary);
    RUN(test_proc_heartbeat_fd_direction);
#ifdef __linux__
    RUN(test_proc_orphan_safeguard);
#endif
    RUN(test_proc_epochs_and_boot_id);
    RUN(test_proc_stop_during_startup);
    RUN(test_proc_sensor_name_exact);
    RUN(test_proc_events_rewritten_while_running);
    RUN(test_proc_heartbeat_fd_strict);
    RUN(test_proc_unreadable_simconf_is_exit_1);
    RUN(test_proc_bad_events_header_is_exit_2);
    RUN(test_proc_restart_with_full_event_table);
    return TEST_REPORT();
}
