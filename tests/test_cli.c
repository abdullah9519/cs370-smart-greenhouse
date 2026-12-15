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
#include "runner.h"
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
    CHECK_EQ_INT(ctl("--help", NULL), 0);
    CHECK(has(g_out, "usage:"));
    fx_end();
}

int main(void)
{
    RUN(test_status_fresh);
    RUN(test_status_stale);
    RUN(test_status_missing);
    RUN(test_status_dead_pid);
    RUN(test_status_malformed);
    RUN(test_status_no_analysis);
    RUN(test_bad_args);
    return TEST_REPORT();
}
