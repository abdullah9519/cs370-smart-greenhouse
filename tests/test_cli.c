/* test_cli.c - greenhousectl (B4) against fixture run directories.
 * Owner: Abdullah (src/cli). No running system is needed: each test builds
 * the files the hub, supervisor and store would leave in a run dir, then
 * calls ctl_main in-process (so ASan and Valgrind see every path). */
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "evfile.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "sim.h"
#include "simconf.h"
#include "store.h"
#include "tmpdir.h"

#define NS 1000000000ull

static char g_out[1 << 17], g_err[1 << 16];
static char g_dir[512];

static uint64_t now_real(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * NS + (uint64_t)ts.tv_nsec;
}

static void slurp_stream(FILE *f, char *buf, size_t cap)
{
    fflush(f);
    rewind(f);
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
}

/* Run greenhousectl with the given arguments (NULL-terminated). Output and
 * errors land in g_out / g_err. Returns the exit code. */
static int ctl(const char *first, ...)
{
    char *argv[16];
    int argc = 0;
    argv[argc++] = (char *)"greenhousectl";
    va_list ap;
    va_start(ap, first);
    for (const char *a = first; a && argc < 15; a = va_arg(ap, const char *))
        argv[argc++] = (char *)a;
    va_end(ap);
    argv[argc] = NULL;
    FILE *o = tmpfile(), *e = tmpfile();
    if (!o || !e) {
        perror("tmpfile");
        exit(99);
    }
    int rc = ctl_main(argc, argv, o, e);
    slurp_stream(o, g_out, sizeof g_out);
    slurp_stream(e, g_err, sizeof g_err);
    return rc;
}

static int has(const char *hay, const char *needle)
{
    return strstr(hay, needle) != NULL;
}

static int write_text(const char *rel, const char *text)
{
    char p[768];
    snprintf(p, sizeof p, "%s/%s", g_dir, rel);
    FILE *f = fopen(p, "w");
    if (!f)
        return -1;
    fputs(text, f);
    return fclose(f);
}

/* ---- fixture ---- */

static void fx_begin(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(99);
    setenv("GH_RUN_DIR", g_dir, 1);
}

static void fx_end(void)
{
    tmp_rm_rf(g_dir);
}

/* A status file in the hub's format (CONTRACT §3), written at ts_ns by pid. */
static void fx_status(uint64_t ts_ns, long pid, int with_backend)
{
    char b[4096];
    int n = snprintf(b, sizeof b,
                     "%s"
                     "timestamp_ns=%llu\nhub_version=m3\npid=%ld\nuptime_s=3600\n"
                     "sim_conf=read\nspeed=10\n"
                     "sensor.SOIL.state=OK\nsensor.SOIL.backend=SIMULATED\n"
                     "sensor.SOIL.last_status=OK\nsensor.SOIL.age_ms=1200\n"
                     "sensor.SOIL.soil_pct=41.250\n"
                     "sensor.CLIMATE.state=DEGRADED\nsensor.CLIMATE.backend=SIMULATED\n"
                     "sensor.CLIMATE.last_status=OK\nsensor.CLIMATE.age_ms=300\n"
                     "sensor.CLIMATE.temp_c=24.500\nsensor.CLIMATE.rh_pct=55.000\n"
                     "sensor.LIGHT.state=FAULT\nsensor.LIGHT.backend=SIMULATED\n"
                     "sensor.LIGHT.last_status=FAULT\nsensor.LIGHT.age_ms=800\n"
                     "sensor.LIGHT.lux=nan\n"
                     "store.state=OK\nstore.records_appended=900\nstore.records_committed=896\n"
                     "store.records_dropped_store_down=0\n"
                     "analysis.backend=SIMULATED\nanalysis.generated_ns=%llu\nanalysis.degraded=1\n"
                     "analysis.SOIL_DRYING.state=WATCH\nanalysis.SOIL_DRYING.confidence=0.620\n"
                     "analysis.SOIL_DRYING.degraded=0\n"
                     "analysis.SOIL_DRYING.reason=soil falling 1.2 %%/h\n"
                     "analysis.HEAT_STRESS.state=OK\nanalysis.HEAT_STRESS.confidence=0.900\n"
                     "analysis.HEAT_STRESS.degraded=1\nanalysis.HEAT_STRESS.reason=no light data\n"
                     "analysis.SENSOR_SUSPECT.state=ALERT\n"
                     "analysis.SENSOR_SUSPECT.confidence=0.950\n"
                     "analysis.SENSOR_SUSPECT.degraded=0\n"
                     "analysis.SENSOR_SUSPECT.reason=LIGHT unplugged (FAULT records)\n",
                     with_backend ? "backend=SIMULATED\n" : "", (unsigned long long)ts_ns, pid,
                     (unsigned long long)ts_ns);
    if (n < 0 || (size_t)n >= sizeof b || write_text("status", b) != 0)
        exit(99);
}

/* "2026-12-14T10:00:00.123Z", as log.c writes it. */
static void log_time(uint64_t ns, char *out, size_t cap)
{
    time_t t = (time_t)(ns / NS);
    struct tm tm;
    gmtime_r(&t, &tm);
    char b[32];
    strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(out, cap, "%s.%03uZ", b, (unsigned)((ns % NS) / 1000000u));
}

static void fx_mkdir(const char *rel)
{
    char p[768];
    snprintf(p, sizeof p, "%s/%s", g_dir, rel);
    if (mkdir(p, 0755) != 0 && errno != EEXIST)
        exit(99);
}

/* Stored records (Mechanism D), relative to now:
 *   SOIL    -120 min 10.0 (outside a 60 min window), -30 min 40.0,
 *           -20 min 50.0, -15 min 60.0, -10 min FAULT (NaN)
 *   CLIMATE -25 min 20.0 C / 50 %, -5 min 30.0 C / 70 %
 *   LIGHT   -5 min 12000 lux */
static void fx_store(uint64_t now)
{
    char p[768];
    snprintf(p, sizeof p, "%s/data", g_dir);
    struct gh_store *st = gh_store_open(p, NULL);
    if (!st)
        exit(99);
    struct {
        enum gh_sensor s;
        int min_ago;
        enum gh_status status;
        double a, b;
    } rs[] = {
        {GH_SENSOR_SOIL, 120, GH_STATUS_OK, 10.0, 0},
        {GH_SENSOR_SOIL, 30, GH_STATUS_OK, 40.0, 0},
        {GH_SENSOR_CLIMATE, 25, GH_STATUS_OK, 20.0, 50.0},
        {GH_SENSOR_SOIL, 20, GH_STATUS_OK, 50.0, 0},
        {GH_SENSOR_SOIL, 15, GH_STATUS_OK, 60.0, 0},
        {GH_SENSOR_SOIL, 10, GH_STATUS_FAULT, NAN, 0},
        {GH_SENSOR_CLIMATE, 5, GH_STATUS_OK, 30.0, 70.0},
        {GH_SENSOR_LIGHT, 5, GH_STATUS_OK, 12000.0, 0},
    };
    uint64_t seq[GH_SENSOR_COUNT] = {0, 0, 0};
    for (size_t i = 0; i < sizeof rs / sizeof rs[0]; i++) {
        struct gh_msg m;
        gh_msg_init(&m, rs[i].s, GH_BACKEND_SIM);
        m.status = rs[i].status;
        m.seq = seq[rs[i].s]++;
        m.t_sample_ns = now - (uint64_t)rs[i].min_ago * 60u * NS;
        if (rs[i].s == GH_SENSOR_SOIL)
            m.soil_pct = rs[i].a;
        else if (rs[i].s == GH_SENSOR_CLIMATE) {
            m.temp_c = rs[i].a;
            m.rh_pct = rs[i].b;
        } else
            m.lux = rs[i].a;
        if (gh_store_append(st, &m) != 0)
            exit(99);
    }
    if (gh_store_close(st) != 0)
        exit(99);
}

/* logs/hub.log with diagnosis changes at -30 min, -3 h and -30 h, plus lines
 * the CLI must ignore. */
static void fx_hub_log(uint64_t now)
{
    fx_mkdir("logs");
    char t1[40], t2[40], t3[40], t4[40], b[2048];
    log_time(now - 30 * 60 * NS, t1, sizeof t1);
    log_time(now - 3 * 3600 * NS, t2, sizeof t2);
    log_time(now - 30 * 3600 * NS, t3, sizeof t3);
    log_time(now - 60 * NS, t4, sizeof t4);
    snprintf(b, sizeof b,
             "%s INFO  hub[77] [SIMULATED] startup: gh_hub m3\n"
             "%s INFO  hub[77] [SIMULATED] analysis: diag HEAT_STRESS OK -> WATCH conf=0.40: "
             "old one (SIMULATED data)\n"
             "%s WARN  hub[77] [SIMULATED] analysis: diag SENSOR_SUSPECT OK -> ALERT conf=0.95 "
             "degraded: LIGHT unplugged: FAULT records (SIMULATED data)\n"
             "%s WARN  hub[77] [SIMULATED] analysis: sensor LIGHT OK -> FAULT: unplugged "
             "(SIMULATED data)\n"
             "%s INFO  hub[77] [SIMULATED] analysis: diag SOIL_DRYING OK -> WATCH conf=0.62: "
             "soil falling 1.2 %%/h (SIMULATED data)\n"
             "garbage line analysis: diag X Y -> Z conf=1: no timestamp\n"
             "%s INFO  hub[77] [SIMULATED] stats: records=900\n",
             t3, t3, t2, t2, t1, t4);
    if (write_text("logs/hub.log", b) != 0)
        exit(99);
}

/* One supervisor heartbeat round (the two lines supervisor.c logs). */
static int hb_round(char *b, size_t cap, uint64_t t_ns, int hub_pid, int restarts)
{
    char t[40];
    log_time(t_ns, t, sizeof t);
    return snprintf(b, cap,
                    "%s INFO  supervisor[50] [SIMULATED] heartbeat: uptime_s=600 sup_pid=50 "
                    "sup_rss_kb=1800 deaths_total=%d restarts_total=%d hung_total=0 "
                    "sigkills_total=0 | hub pid=%d alive=1 state=RUNNING restarts=%d deaths=%d "
                    "hung=0 last_exit=- rss_kb=2100 cpu_ticks=40 | SOIL pid=301 alive=1 "
                    "state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=900 cpu_ticks=5 "
                    "| CLIMATE pid=302 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 "
                    "last_exit=- rss_kb=900 cpu_ticks=6 | LIGHT pid=303 alive=1 state=RUNNING "
                    "restarts=0 deaths=0 hung=0 last_exit=- rss_kb=900 cpu_ticks=7\n"
                    "%s INFO  supervisor[50] [SIMULATED] heartbeat: hub_status age_ms=%d "
                    "SOIL=OK records=120 stale=0 | CLIMATE=OK records=600 stale=0 | LIGHT=OK "
                    "records=600 stale=0 | store=OK appended=1320 dropped_store_down=0 "
                    "degraded_events=0\n",
                    t, restarts, restarts, hub_pid, restarts, restarts, t, 400 + restarts);
}

/* logs/supervisor.log: startup at -10 min, a round at r1_ago, a newer one at
 * r2_ago (ns before now), then `tail` (may be ""). */
static void fx_sup_log(uint64_t now, uint64_t r1_ago, uint64_t r2_ago, const char *tail)
{
    fx_mkdir("logs");
    char b[8192], t[40];
    log_time(now - 600 * NS, t, sizeof t);
    int n = snprintf(b, sizeof b,
                     "%s INFO  supervisor[50] [SIMULATED] startup: gh_supervisor m3 git=abc "
                     "pid=50 backend=SIMULATED\n",
                     t);
    n += hb_round(b + n, sizeof b - (size_t)n, now - r1_ago, 111, 0);
    n += hb_round(b + n, sizeof b - (size_t)n, now - r2_ago, 222, 1);
    n += snprintf(b + n, sizeof b - (size_t)n, "%s", tail);
    if (n <= 0 || (size_t)n >= sizeof b || write_text("logs/supervisor.log", b) != 0)
        exit(99);
}

static uint64_t now_mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS + (uint64_t)ts.tv_nsec;
}

/* sim.conf (sim t = 0 was g_epoch_ago_s ago, speed 10, default periods
 * 5000/1000/1000 ms) and an events.txt with only its header, as the
 * supervisor writes them for a new run. g_epoch_ago_s is 1000 s, or less
 * when CLOCK_MONOTONIC itself is smaller (a VM booted minutes ago: Docker
 * Desktop), so the epoch never wraps below 0. */
#define FX_SPEED 10u
static uint64_t g_epoch_ago_s;
static void fx_run_files(const char *boot_id)
{
    struct simconf sc;
    simconf_defaults(&sc);
    sc.speed = FX_SPEED;
    uint64_t mono = now_mono();
    g_epoch_ago_s = mono / NS > 1001u ? 1000u : (mono / NS > 1u ? mono / NS - 1u : 0u);
    sc.epoch_mono_ns = mono - g_epoch_ago_s * NS;
    sc.epoch_real_ns = now_real() - g_epoch_ago_s * NS;
    snprintf(sc.boot_id, sizeof sc.boot_id, "%s", boot_id ? boot_id : "");
    char p[768];
    snprintf(p, sizeof p, "%s/sim.conf", g_dir);
    if (simconf_write_atomic(p, &sc) != 0)
        exit(99);
    snprintf(p, sizeof p, "%s/%s", g_dir, EVFILE_NAME);
    if (evfile_create(p) != 0)
        exit(99);
}

/* Whole events.txt into buf (NUL-terminated). */
static void read_events(char *buf, size_t cap)
{
    char p[768];
    snprintf(p, sizeof p, "%s/%s", g_dir, EVFILE_NAME);
    FILE *f = fopen(p, "r");
    size_t n = f ? fread(buf, 1, cap - 1, f) : 0;
    buf[n] = '\0';
    if (f)
        fclose(f);
}

/* The last line of events.txt, parsed. 0 or -1. */
static int last_event(struct sim_event *e)
{
    char buf[8192];
    read_events(buf, sizeof buf);
    size_t n = strlen(buf);
    if (n == 0 || buf[n - 1] != '\n')
        return -1;
    buf[--n] = '\0';
    char *start = strrchr(buf, '\n');
    start = start ? start + 1 : buf;
    const char *why;
    return evfile_parse_line(start, strlen(start), e, &why);
}

/* A pid that is certainly not running: a child that has exited and been
 * reaped (pids are not reused that quickly). */
static long dead_pid(void)
{
    fflush(stdout); /* or the child may print the parent's buffered results again */
    fflush(stderr);
    pid_t p = fork();
    if (p == 0)
        _exit(0);
    int st;
    waitpid(p, &st, 0);
    return (long)p;
}

/* ---- status ---- */

static void test_status_fresh(void)
{
    fx_begin("cli_status");
    fx_status(now_real(), (long)getpid(), 1);
    CHECK_EQ_INT(ctl("status", NULL), 0);
    CHECK(strncmp(g_out, "DATA: SIMULATED", 15) == 0); /* label is the first line */
    CHECK(has(g_out, "SOIL"));
    CHECK(has(g_out, "soil_pct=41.250"));
    CHECK(has(g_out, "CLIMATE"));
    CHECK(has(g_out, "temp_c=24.500 rh_pct=55.000"));
    CHECK(has(g_out, "LIGHT"));
    CHECK(has(g_out, "lux=nan"));
    CHECK(has(g_out, "SOIL_DRYING"));
    CHECK(has(g_out, "HEAT_STRESS"));
    CHECK(has(g_out, "SENSOR_SUSPECT"));
    CHECK(has(g_out, "LIGHT unplugged (FAULT records)"));
    CHECK(has(g_out, "store: OK"));
    CHECK(g_err[0] == '\0');
    fx_end();
}

static void test_status_stale(void)
{
    fx_begin("cli_stale");
    fx_status(now_real() - 3600 * NS, (long)getpid(), 1);
    CHECK_EQ_INT(ctl("status", NULL), 3);
    CHECK(has(g_err, "stale"));
    CHECK(g_out[0] == '\0');
    fx_status(now_real() - 6 * NS, (long)getpid(), 1); /* just over the 5 s limit */
    CHECK_EQ_INT(ctl("status", NULL), 3);
    fx_status(now_real() - 2 * NS, (long)getpid(), 1); /* inside it */
    CHECK_EQ_INT(ctl("status", NULL), 0);
    fx_end();
}

static void test_status_missing(void)
{
    fx_begin("cli_missing");
    CHECK_EQ_INT(ctl("status", NULL), 3);
    CHECK(has(g_err, "no status file"));
    fx_end();
    setenv("GH_RUN_DIR", "/nonexistent/gh_cli_run", 1);
    CHECK_EQ_INT(ctl("status", NULL), 3);
    CHECK(has(g_err, "does not exist"));
}

static void test_status_dead_pid(void)
{
    fx_begin("cli_deadpid");
    fx_status(now_real(), dead_pid(), 1);
    CHECK_EQ_INT(ctl("status", NULL), 3);
    CHECK(has(g_err, "not running"));
    fx_end();
}

static void test_status_malformed(void)
{
    fx_begin("cli_malformed");
    fx_status(now_real(), (long)getpid(), 0); /* no backend= line */
    CHECK_EQ_INT(ctl("status", NULL), 1);
    CHECK(has(g_err, "no backend="));
    CHECK_EQ_INT(write_text("status", "backend=SIMULATED\ntimestamp_ns=12x\n"), 0);
    CHECK_EQ_INT(ctl("status", NULL), 1);
    CHECK(has(g_err, "timestamp_ns"));
    fx_end();
}

static void test_status_no_analysis(void)
{
    fx_begin("cli_noan");
    char b[256];
    snprintf(b, sizeof b, "backend=SIMULATED\ntimestamp_ns=%llu\npid=%ld\nanalysis.state=unavailable\n",
             (unsigned long long)now_real(), (long)getpid());
    CHECK_EQ_INT(write_text("status", b), 0);
    CHECK_EQ_INT(ctl("status", NULL), 0);
    CHECK(has(g_out, "diagnoses: unavailable"));
    CHECK(has(g_out, "soil_pct=-")); /* absent values print as - */
    fx_end();
}

/* ---- history ---- */

static void test_history_soil(void)
{
    fx_begin("cli_hist");
    uint64_t now = now_real();
    fx_store(now);
    CHECK_EQ_INT(ctl("history", "SOIL", "60", NULL), 0);
    CHECK(strncmp(g_out, "DATA: SIMULATED", 15) == 0);
    CHECK(has(g_out, "summary: 4 readings, 1 FAULT")); /* the -120 min one is outside */
    CHECK(has(g_out, "soil_pct n=3 min=40.000 mean=50.000 max=60.000")); /* NaN skipped */
    CHECK(!has(g_out, "10.000"));
    CHECK(has(g_out, "nan"));
    CHECK(has(g_out, "SIMULATED\n")); /* every row carries its label */
    CHECK_EQ_INT(ctl("history", "SOIL", "180", NULL), 0);
    CHECK(has(g_out, "summary: 5 readings, 1 FAULT"));
    CHECK(has(g_out, "soil_pct n=4 min=10.000 mean=40.000 max=60.000"));
    fx_end();
}

static void test_history_climate_light(void)
{
    fx_begin("cli_hist2");
    uint64_t now = now_real();
    fx_store(now);
    CHECK_EQ_INT(ctl("history", "CLIMATE", "60", NULL), 0);
    CHECK(has(g_out, "summary: 2 readings, 0 FAULT"));
    CHECK(has(g_out, "temp_c   n=2 min=20.000 mean=25.000 max=30.000"));
    CHECK(has(g_out, "rh_pct   n=2 min=50.000 mean=60.000 max=70.000"));
    CHECK_EQ_INT(ctl("history", "CLIMATE", "10", NULL), 0); /* only the -5 min one */
    CHECK(has(g_out, "summary: 1 readings"));
    CHECK_EQ_INT(ctl("history", "LIGHT", "60", NULL), 0);
    CHECK(has(g_out, "lux      n=1 min=12000.000 mean=12000.000 max=12000.000"));
    fx_end();
}

static void test_history_empty_and_missing(void)
{
    fx_begin("cli_hist3");
    CHECK_EQ_INT(ctl("history", "SOIL", "60", NULL), 3); /* no data/ at all */
    CHECK(has(g_err, "no storage directory"));
    fx_mkdir("data");
    CHECK_EQ_INT(ctl("history", "SOIL", "60", NULL), 0); /* empty store */
    CHECK(strncmp(g_out, "DATA: none", 10) == 0);
    CHECK(has(g_out, "no SOIL readings in the last 60 min"));
    fx_end();
}

/* ---- alerts ---- */

static void test_alerts(void)
{
    fx_begin("cli_alerts");
    uint64_t now = now_real();
    fx_hub_log(now);
    CHECK_EQ_INT(ctl("alerts", NULL), 0); /* default: 24 h */
    CHECK(strncmp(g_out, "DATA: SIMULATED", 15) == 0);
    CHECK(has(g_out, "2 state changes, 1 into ALERT"));
    CHECK(has(g_out, "SOIL_DRYING"));
    CHECK(has(g_out, "OK -> WATCH"));
    CHECK(has(g_out, "SENSOR_SUSPECT"));
    CHECK(has(g_out, "OK -> ALERT"));
    CHECK(has(g_out, " 0.95 yes      LIGHT unplugged: FAULT records (SIMULATED data)  [SIMULATED]"));
    CHECK(has(g_out, " 0.62 no       soil falling 1.2 %/h"));
    CHECK(!has(g_out, "old one"));
    CHECK(!has(g_out, "analysis: sensor"));
    CHECK(!has(g_out, "no timestamp"));
    CHECK_EQ_INT(ctl("alerts", "1", NULL), 0);
    CHECK(has(g_out, "1 state changes, 0 into ALERT"));
    CHECK_EQ_INT(ctl("alerts", "48", NULL), 0);
    CHECK(has(g_out, "3 state changes, 1 into ALERT"));
    CHECK(has(g_out, "old one"));
    fx_end();
}

static void test_alerts_none_and_missing(void)
{
    fx_begin("cli_alerts2");
    CHECK_EQ_INT(ctl("alerts", NULL), 3);
    CHECK(has(g_err, "no hub log"));
    fx_mkdir("logs");
    CHECK_EQ_INT(write_text("logs/hub.log", "2026-01-01T00:00:00.000Z INFO  hub[1] [SIMULATED] x\n"), 0);
    CHECK_EQ_INT(ctl("alerts", NULL), 0);
    CHECK(has(g_out, "no diagnosis state changes in the last 24 h"));
    fx_end();
}

/* ---- heartbeat ---- */

static void test_heartbeat_latest(void)
{
    fx_begin("cli_hb");
    uint64_t now = now_real();
    fx_sup_log(now, 120 * NS, 30 * NS, "");
    CHECK_EQ_INT(ctl("heartbeat", NULL), 0);
    CHECK(strncmp(g_out, "DATA: SIMULATED", 15) == 0);
    CHECK(has(g_out, "interval 60 s")); /* GH_SUP_HEARTBEAT_SEC default */
    CHECK(has(g_out, "supervisor: uptime_s=600 sup_pid=50 sup_rss_kb=1800 deaths_total=1 "
                     "restarts_total=1"));
    CHECK(has(g_out, "  hub      pid=222 alive=1 state=RUNNING restarts=1"));
    CHECK(has(g_out, "  SOIL     pid=301"));
    CHECK(has(g_out, "  CLIMATE  pid=302"));
    CHECK(has(g_out, "  LIGHT    pid=303"));
    CHECK(!has(g_out, "pid=111")); /* the older round is not shown */
    CHECK(has(g_out, "hub status (as the supervisor read it): age_ms=401 SOIL=OK"));
    CHECK(g_err[0] == '\0');
    fx_end();
}

static void test_heartbeat_stopped_and_stale(void)
{
    fx_begin("cli_hb2");
    uint64_t now = now_real();
    char t[40], tail[256];
    log_time(now - 10 * NS, t, sizeof t);
    snprintf(tail, sizeof tail,
             "%s INFO  supervisor[50] [SIMULATED] orderly shutdown (SIGTERM): uptime_s=620\n", t);
    fx_sup_log(now, 120 * NS, 30 * NS, tail);
    CHECK_EQ_INT(ctl("heartbeat", NULL), 3);
    CHECK(has(g_err, "orderly shutdown"));
    CHECK(has(g_out, "pid=222")); /* the summary is still shown */

    fx_sup_log(now, 7200 * NS, 3600 * NS, ""); /* last round 1 h ago */
    CHECK_EQ_INT(ctl("heartbeat", NULL), 3);
    CHECK(has(g_err, "is 3600"));
    CHECK(has(g_err, "limit 125 s"));

    fx_sup_log(now, 120 * NS, 30 * NS, ""); /* 30 s old: fine at 60 s ... */
    CHECK_EQ_INT(ctl("heartbeat", NULL), 0);
    setenv("GH_SUP_HEARTBEAT_SEC", "10", 1); /* ... stale at 10 s (limit 25 s) */
    CHECK_EQ_INT(ctl("heartbeat", NULL), 3);
    CHECK(has(g_err, "limit 25 s"));
    unsetenv("GH_SUP_HEARTBEAT_SEC");
    fx_end();
}

static void test_heartbeat_restarted_and_missing(void)
{
    fx_begin("cli_hb3");
    CHECK_EQ_INT(ctl("heartbeat", NULL), 3);
    CHECK(has(g_err, "no supervisor log"));
    uint64_t now = now_real();
    char t1[40], t2[40], tail[512];
    log_time(now - 20 * NS, t1, sizeof t1);
    log_time(now - 5 * NS, t2, sizeof t2);
    snprintf(tail, sizeof tail,
             "%s INFO  supervisor[50] [SIMULATED] orderly shutdown (SIGTERM): uptime_s=620\n"
             "%s INFO  supervisor[60] [SIMULATED] startup: gh_supervisor m3 git=abc pid=60\n",
             t1, t2);
    fx_sup_log(now, 120 * NS, 30 * NS, tail);
    CHECK_EQ_INT(ctl("heartbeat", NULL), 0); /* new supervisor, first heartbeat not due */
    CHECK(has(g_out, "no heartbeat from it yet"));
    CHECK_EQ_INT(write_text("logs/supervisor.log", "no heartbeat lines here\n"), 0);
    CHECK_EQ_INT(ctl("heartbeat", NULL), 3);
    CHECK(has(g_err, "no supervisor heartbeat"));
    fx_end();
}

/* ---- inject ---- */

static void test_inject_unplug(void)
{
    fx_begin("cli_inj");
    fx_status(now_real(), (long)getpid(), 1);
    uint64_t m_pre = now_mono(); /* fx_run_files sets epoch = (its own now) - 1000 s */
    fx_run_files(NULL);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "60", NULL), 0);
    uint64_t m_post = now_mono();
    CHECK(strncmp(g_out, "DATA: SIMULATED", 15) == 0);
    CHECK(has(g_out, "injected into"));
    CHECK(has(g_out, "lasts 60 s (wall clock; speed 10, so 600 simulated s)"));
    struct sim_event e;
    CHECK_EQ_INT(last_event(&e), 0);
    CHECK(e.type == SIM_EV_UNPLUG);
    CHECK(e.target == GH_SENSOR_SOIL);
    CHECK(e.mag == 0.0 && e.prob == 0.0);
    CHECK(e.end_s - e.start_s == 600.0); /* 60 wall s x speed 10 */
    /* The CLI read sim now = (mono - epoch) x speed somewhere between
     * ago x 10 and (ago + (m_post - m_pre)) x 10 simulated s. The lead is
     * 1 s + 2 x 5000 ms (SOIL period) = 11 wall s = 110 simulated s, and
     * start is rounded up to a whole second. */
    double lo = (double)g_epoch_ago_s * FX_SPEED + 110.0;
    double hi = ((double)g_epoch_ago_s + (double)(m_post - m_pre) / 1e9) * FX_SPEED + 111.0;
    CHECK(g_epoch_ago_s >= 60); /* the test means something only with some history */
    CHECK(e.start_s >= lo);
    CHECK(e.start_s <= hi);
    CHECK(e.start_s == floor(e.start_s)); /* whole simulated seconds */

    /* Same sensor, overlapping window: the workers would reject it, so the
     * CLI refuses it and the file is unchanged. */
    char a[8192], b[8192];
    read_events(a, sizeof a);
    CHECK_EQ_INT(ctl("inject", "stuck", "SOIL", "30", NULL), 1);
    CHECK(has(g_err, "refused, nothing written"));
    read_events(b, sizeof b);
    CHECK(strcmp(a, b) == 0);

    /* Another sensor at the same time is fine; CLIMATE's lead is shorter
     * (1 s + 2 x 1000 ms). */
    CHECK_EQ_INT(ctl("inject", "stuck", "CLIMATE", "30", NULL), 0);
    CHECK_EQ_INT(last_event(&e), 0);
    CHECK(e.type == SIM_EV_STUCK && e.target == GH_SENSOR_CLIMATE);
    CHECK(e.end_s - e.start_s == 300.0);
    fx_end();
}

static void test_inject_spike(void)
{
    fx_begin("cli_inj2");
    fx_status(now_real(), (long)getpid(), 1);
    fx_run_files(NULL);
    struct sim_event e;
    CHECK_EQ_INT(ctl("inject", "spike", "LIGHT", "20", NULL), 0);
    CHECK_EQ_INT(last_event(&e), 0);
    CHECK(e.type == SIM_EV_SPIKE && e.target == GH_SENSOR_LIGHT);
    CHECK(e.mag == 50000.0 && e.prob == 0.2); /* defaults */
    CHECK_EQ_INT(ctl("inject", "spike", "CLIMATE", "20", "--mag", "-5.5", "--prob", "0.5", NULL), 0);
    CHECK_EQ_INT(last_event(&e), 0);
    CHECK(e.target == GH_SENSOR_CLIMATE && e.mag == -5.5 && e.prob == 0.5);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "20", "--prob", "1", NULL), 0);
    CHECK_EQ_INT(last_event(&e), 0);
    CHECK(e.target == GH_SENSOR_SOIL && e.mag == 40.0 && e.prob == 1.0);
    fx_end();
}

static void test_inject_table_full(void)
{
    fx_begin("cli_inj3");
    fx_status(now_real(), (long)getpid(), 1);
    fx_run_files(NULL);
    char p[768];
    snprintf(p, sizeof p, "%s/%s", g_dir, EVFILE_NAME);
    for (int k = 0; k < SIM_MAX_EVENTS; k++) { /* "normal" has no built-in events */
        struct sim_event d = {SIM_EV_DRIFT, GH_SENSOR_LIGHT, 2e6 + k * 1000.0,
                              2e6 + k * 1000.0 + 500.0, 10.0, 0.0};
        CHECK_EQ_INT(evfile_append(p, &d), 0);
    }
    char a[8192], b[8192];
    read_events(a, sizeof a);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 1);
    CHECK(has(g_err, "event table is full (16/16"));
    read_events(b, sizeof b);
    CHECK(strcmp(a, b) == 0);
    fx_end();
}

static void test_inject_not_running(void)
{
    fx_begin("cli_inj4");
    fx_run_files(NULL);
    char a[8192], b[8192];
    read_events(a, sizeof a);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 3); /* no status file */
    fx_status(now_real() - 3600 * NS, (long)getpid(), 1);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 3); /* stale status */
    CHECK(has(g_err, "stale"));
    read_events(b, sizeof b);
    CHECK(strcmp(a, b) == 0);

    fx_status(now_real(), (long)getpid(), 1);
    char ev[768], conf[768];
    snprintf(ev, sizeof ev, "%s/%s", g_dir, EVFILE_NAME);
    snprintf(conf, sizeof conf, "%s/sim.conf", g_dir);
    CHECK_EQ_INT(unlink(ev), 0);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 3);
    CHECK(has(g_err, "no events file"));
    CHECK_EQ_INT(unlink(conf), 0);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 3);
    CHECK(has(g_err, "no sim.conf"));

    /* sim.conf of another boot: its monotonic epoch means nothing here (on
     * a system with no boot id, the CLI cannot check it and refuses too). */
    fx_run_files("00000000-0000-4000-8000-000000000000");
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", NULL), 3);
    CHECK(has(g_err, "boot"));
    fx_end();
}

/* ---- bad arguments ---- */

static void test_bad_args(void)
{
    fx_begin("cli_args");
    fx_status(now_real(), (long)getpid(), 1);
    CHECK_EQ_INT(ctl(NULL), 2);
    CHECK(has(g_err, "usage:"));
    CHECK_EQ_INT(ctl("bogus", NULL), 2);
    CHECK(has(g_err, "unknown command 'bogus'"));
    CHECK_EQ_INT(ctl("status", "extra", NULL), 2);
    CHECK_EQ_INT(ctl("history", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", NULL), 2);
    CHECK_EQ_INT(ctl("history", "soil", "60", NULL), 2); /* exact upper case */
    CHECK(has(g_err, "unknown sensor 'soil'"));
    CHECK_EQ_INT(ctl("history", "SOIL", "0", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", "-5", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", "10x", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", " 10", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", "99999999999999999999999", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", "525601", NULL), 2);
    CHECK_EQ_INT(ctl("history", "SOIL", "60", "x", NULL), 2);
    CHECK_EQ_INT(ctl("alerts", "0", NULL), 2);
    CHECK_EQ_INT(ctl("alerts", "8761", NULL), 2);
    CHECK_EQ_INT(ctl("alerts", "1.5", NULL), 2);
    CHECK_EQ_INT(ctl("alerts", "1", "2", NULL), 2);
    CHECK(has(g_err, "usage:"));
    CHECK_EQ_INT(ctl("heartbeat", "now", NULL), 2);
    CHECK_EQ_INT(ctl("inject", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "heat", "SOIL", "10", NULL), 2); /* not a CLI fault */
    CHECK(has(g_err, "unknown fault 'heat'"));
    CHECK_EQ_INT(ctl("inject", "unplug", "soil", "10", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "0", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "86401", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "1e3", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "unplug", "SOIL", "10", "--mag", "5", NULL), 2);
    CHECK(has(g_err, "only for spike"));
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--mag", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--mag", "0", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--mag", "nan", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--prob", "0", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--prob", "1.5", NULL), 2);
    CHECK_EQ_INT(ctl("inject", "spike", "SOIL", "10", "--bogus", "1", NULL), 2);
    CHECK_EQ_INT(ctl("--help", NULL), 0);
    CHECK(has(g_out, "usage:"));
    fx_end();
}

int main(void)
{
    log_init("test_cli", NULL);
    unsetenv("GH_SUP_HEARTBEAT_SEC");
    RUN(test_status_fresh);
    RUN(test_status_stale);
    RUN(test_status_missing);
    RUN(test_status_dead_pid);
    RUN(test_status_malformed);
    RUN(test_status_no_analysis);
    RUN(test_history_soil);
    RUN(test_history_climate_light);
    RUN(test_history_empty_and_missing);
    RUN(test_alerts);
    RUN(test_alerts_none_and_missing);
    RUN(test_heartbeat_latest);
    RUN(test_heartbeat_stopped_and_stale);
    RUN(test_heartbeat_restarted_and_missing);
    RUN(test_inject_unplug);
    RUN(test_inject_spike);
    RUN(test_inject_table_full);
    RUN(test_inject_not_running);
    RUN(test_bad_args);
    return TEST_REPORT();
}
