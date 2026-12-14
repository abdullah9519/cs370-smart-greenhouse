/* test_simconf.c - sim.conf parsing, validation and atomic writing (B2). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"
#include "runner.h"
#include "simconf.h"
#include "tmpdir.h"

static const char *GOOD =
    "# gh-simconf v1\n"
    "version=1\n"
    "backend=SIMULATED\n"
    "scenario=dropout\n"
    "seed=42\n"
    "speed=600\n"
    "epoch_mono_ns=123456789000\n"
    "epoch_real_ns=1765530000000000000\n"
    "period_ms_soil=2000\n"
    "period_ms_climate=500\n"
    "period_ms_light=250\n";

static int parse_str(const char *text, struct simconf *c, char *err, size_t cap)
{
    return simconf_parse(text, strlen(text), c, err, cap);
}

static void test_good_file(void)
{
    struct simconf c;
    char err[160] = "";
    CHECK_EQ_INT(parse_str(GOOD, &c, err, sizeof err), 0);
    CHECK(c.backend == GH_BACKEND_SIM);
    CHECK(strcmp(c.scenario, "dropout") == 0);
    CHECK(c.seed == 42);
    CHECK(c.speed == 600);
    CHECK(c.epoch_mono_ns == 123456789000ull);
    CHECK(c.epoch_real_ns == 1765530000000000000ull);
    CHECK(c.period_ms[GH_SENSOR_SOIL] == 2000);
    CHECK(c.period_ms[GH_SENSOR_CLIMATE] == 500);
    CHECK(c.period_ms[GH_SENSOR_LIGHT] == 250);
}

static void test_defaults_for_periods(void)
{
    const char *t = "version=1\nbackend=SIMULATED\nscenario=normal\nseed=0\nspeed=1\n"
                    "epoch_mono_ns=1\nepoch_real_ns=2\n";
    struct simconf c;
    char err[160];
    CHECK_EQ_INT(parse_str(t, &c, err, sizeof err), 0);
    CHECK(c.period_ms[GH_SENSOR_SOIL] == 5000);
    CHECK(c.period_ms[GH_SENSOR_CLIMATE] == 1000);
    CHECK(c.period_ms[GH_SENSOR_LIGHT] == 1000);
    struct simconf d;
    simconf_defaults(&d);
    CHECK(simconf_check(&d) == NULL);
    CHECK(d.backend == GH_BACKEND_SIM);
}

static void test_format_round_trip(void)
{
    struct simconf c, back;
    char err[160];
    CHECK_EQ_INT(parse_str(GOOD, &c, err, sizeof err), 0);
    char buf[1024];
    int n = simconf_format(&c, buf, sizeof buf);
    CHECK(n > 0);
    CHECK(strstr(buf, "backend=SIMULATED\n") != NULL); /* the file is labeled */
    CHECK_EQ_INT(simconf_parse(buf, (size_t)n, &back, err, sizeof err), 0);
    CHECK(memcmp(&c, &back, sizeof c) == 0);
    /* too small a buffer */
    CHECK_EQ_INT(simconf_format(&c, buf, 20), -1);
    /* invalid configuration is not formatted */
    c.speed = 0;
    CHECK_EQ_INT(simconf_format(&c, buf, sizeof buf), -1);
}

/* Build GOOD with line `skip` removed (1-based over the 11 lines) or replaced. */
static void variant(char *out, size_t cap, int skip, const char *replacement)
{
    out[0] = '\0';
    const char *p = GOOD;
    int line = 0;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = (size_t)(nl - p) + 1;
        line++;
        if (line == skip) {
            if (replacement)
                strncat(out, replacement, cap - strlen(out) - 1);
        } else {
            strncat(out, p, len < cap - strlen(out) - 1 ? len : cap - strlen(out) - 1);
        }
        p += len;
    }
}

/* Parse must fail, the reason must mention `want`, and *out stays untouched. */
static void expect_fail(const char *text, size_t len, const char *want)
{
    struct simconf c;
    memset(&c, 0xA5, sizeof c);
    unsigned char before[sizeof c];
    memcpy(before, &c, sizeof c);
    char err[200] = "";
    int rc = simconf_parse(text, len, &c, err, sizeof err);
    CHECK_EQ_INT(rc, -1);
    CHECK(memcmp(before, &c, sizeof c) == 0);
    if (!strstr(err, want)) {
        fprintf(stderr, "  reason \"%s\" does not mention \"%s\"\n", err, want);
        CHECK(0);
    }
}

static void expect_fail_str(const char *text, const char *want)
{
    expect_fail(text, strlen(text), want);
}

static void test_missing_required_keys(void)
{
    static const char *keys[] = {"version", "backend", "scenario", "seed",
                                 "speed", "epoch_mono_ns", "epoch_real_ns"};
    char buf[1024];
    for (int i = 0; i < 7; i++) {
        variant(buf, sizeof buf, i + 2, NULL); /* line 1 is the comment */
        expect_fail_str(buf, keys[i]);
    }
}

static void test_bad_keys_and_values(void)
{
    char buf[1024];
    /* duplicate key */
    snprintf(buf, sizeof buf, "%sseed=43\n", GOOD);
    expect_fail_str(buf, "duplicate");
    /* unknown key */
    snprintf(buf, sizeof buf, "%scolour=green\n", GOOD);
    expect_fail_str(buf, "unknown key");
    /* no '=' */
    snprintf(buf, sizeof buf, "%sjunk\n", GOOD);
    expect_fail_str(buf, "key=value");
    /* spaces around '=' are not allowed */
    variant(buf, sizeof buf, 5, "seed = 42\n");
    expect_fail_str(buf, "unknown key");
    /* version */
    variant(buf, sizeof buf, 2, "version=2\n");
    expect_fail_str(buf, "version");
    /* backends that B2 does not implement are refused by name */
    variant(buf, sizeof buf, 3, "backend=REAL\n");
    expect_fail_str(buf, "REAL");
    variant(buf, sizeof buf, 3, "backend=REPLAY\n");
    expect_fail_str(buf, "REPLAY");
    variant(buf, sizeof buf, 3, "backend=simulated\n");
    expect_fail_str(buf, "backend");
    /* scenario */
    variant(buf, sizeof buf, 4, "scenario=tornado\n");
    expect_fail_str(buf, "scenario");
    variant(buf, sizeof buf, 4, "scenario=\n");
    expect_fail_str(buf, "scenario");
    /* seed: negative (strtoull would accept it!), overflow, junk */
    variant(buf, sizeof buf, 5, "seed=-1\n");
    expect_fail_str(buf, "seed");
    variant(buf, sizeof buf, 5, "seed=18446744073709551616\n");
    expect_fail_str(buf, "seed");
    variant(buf, sizeof buf, 5, "seed=12x\n");
    expect_fail_str(buf, "seed");
    variant(buf, sizeof buf, 5, "seed=+1\n");
    expect_fail_str(buf, "seed");
    /* the largest seed is fine */
    variant(buf, sizeof buf, 5, "seed=18446744073709551615\n");
    struct simconf c;
    char err[160];
    CHECK_EQ_INT(parse_str(buf, &c, err, sizeof err), 0);
    CHECK(c.seed == UINT64_MAX);
    /* speed */
    variant(buf, sizeof buf, 6, "speed=0\n");
    expect_fail_str(buf, "speed");
    variant(buf, sizeof buf, 6, "speed=3601\n");
    expect_fail_str(buf, "speed");
    variant(buf, sizeof buf, 6, "speed=1.5\n");
    expect_fail_str(buf, "speed");
    variant(buf, sizeof buf, 6, "speed=nan\n");
    expect_fail_str(buf, "speed");
    variant(buf, sizeof buf, 6, "speed=3600\n");
    CHECK_EQ_INT(parse_str(buf, &c, err, sizeof err), 0);
    /* periods */
    variant(buf, sizeof buf, 9, "period_ms_soil=99\n");
    expect_fail_str(buf, "period_ms_soil");
    variant(buf, sizeof buf, 10, "period_ms_climate=60001\n");
    expect_fail_str(buf, "period_ms_climate");
    variant(buf, sizeof buf, 11, "period_ms_light=\n");
    expect_fail_str(buf, "period_ms_light");
    /* epochs */
    variant(buf, sizeof buf, 7, "epoch_mono_ns=abc\n");
    expect_fail_str(buf, "epoch_mono_ns");
}

static void test_line_and_file_limits(void)
{
    char buf[8192];
    /* a line longer than SIMCONF_LINE_MAX */
    memset(buf, 0, sizeof buf);
    strcpy(buf, GOOD);
    strcat(buf, "#");
    size_t at = strlen(buf);
    memset(buf + at, 'x', 300);
    buf[at + 300] = '\n';
    buf[at + 301] = '\0';
    expect_fail_str(buf, "too long");
    /* a file larger than SIMCONF_MAX_BYTES (comments only, still refused) */
    size_t n = 0;
    while (n < SIMCONF_MAX_BYTES + 10) {
        memcpy(buf + n, "# padding padding padding\n", 26);
        n += 26;
    }
    expect_fail(buf, n, "too large");
    /* NUL byte inside */
    char nul[300];
    size_t gl = strlen(GOOD);
    memcpy(nul, GOOD, gl);
    memcpy(nul + gl, "seed\0=1\n", 8);
    expect_fail(nul, gl + 8, "control");
}

static void test_crlf_and_no_final_newline(void)
{
    struct simconf c;
    char err[160];
    const char *crlf = "version=1\r\nbackend=SIMULATED\r\nscenario=normal\r\nseed=7\r\n"
                       "speed=1\r\nepoch_mono_ns=5\r\nepoch_real_ns=6";
    CHECK_EQ_INT(parse_str(crlf, &c, err, sizeof err), 0);
    CHECK(c.seed == 7);
    CHECK(c.epoch_real_ns == 6);
}

static void test_write_atomic_and_load(void)
{
    char dir[256];
    if (tmp_make(dir, sizeof dir, "simconf") != 0) {
        CHECK(0);
        return;
    }
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/sim.conf", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);

    struct simconf c, back;
    char err[200];
    CHECK_EQ_INT(parse_str(GOOD, &c, err, sizeof err), 0);
    CHECK_EQ_INT(simconf_write_atomic(path, &c), 0);
    struct stat sb;
    CHECK(stat(tmp, &sb) != 0); /* no temp file left behind */
    CHECK_EQ_INT(simconf_load(path, &back, err, sizeof err), 0);
    CHECK(memcmp(&c, &back, sizeof c) == 0);

    /* overwrite with a new seed */
    c.seed = 99;
    CHECK_EQ_INT(simconf_write_atomic(path, &c), 0);
    CHECK_EQ_INT(simconf_load(path, &back, err, sizeof err), 0);
    CHECK(back.seed == 99);

    /* invalid config is never written */
    c.speed = 0;
    CHECK_EQ_INT(simconf_write_atomic(path, &c), -1);
    CHECK_EQ_INT(simconf_load(path, &back, err, sizeof err), 0);
    CHECK(back.speed == 600);

    /* missing file and a directory are load errors with a reason */
    char missing[512];
    snprintf(missing, sizeof missing, "%s/nope.conf", dir);
    CHECK_EQ_INT(simconf_load(missing, &back, err, sizeof err), -1);
    CHECK(strstr(err, "nope.conf") != NULL);
    CHECK_EQ_INT(simconf_load(dir, &back, err, sizeof err), -1);

    /* too large on disk */
    char big[SIMCONF_MAX_BYTES + 100];
    memset(big, '#', sizeof big);
    big[sizeof big - 1] = '\n';
    CHECK_EQ_INT(tmp_write_file(path, (const unsigned char *)big, sizeof big), 0);
    CHECK_EQ_INT(simconf_load(path, &back, err, sizeof err), -1);
    CHECK(strstr(err, "too large") != NULL);

    tmp_rm_rf(dir);
}

/* boot_id (optional): a Linux boot UUID, kept exactly, written back, and
 * strictly validated. Absent = empty string. */
static void test_boot_id_key(void)
{
    char text[1024], err[200];
    struct simconf c, back;
    snprintf(text, sizeof text, "%sboot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88\n", GOOD);
    CHECK_EQ_INT(parse_str(text, &c, err, sizeof err), 0);
    CHECK(strcmp(c.boot_id, "0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88") == 0);
    char out[1024];
    int n = simconf_format(&c, out, sizeof out);
    CHECK(n > 0 && strstr(out, "boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88\n") != NULL);
    CHECK_EQ_INT(simconf_parse(out, (size_t)n, &back, err, sizeof err), 0);
    CHECK(memcmp(&c, &back, sizeof c) == 0);

    CHECK_EQ_INT(parse_str(GOOD, &c, err, sizeof err), 0);
    CHECK(c.boot_id[0] == '\0');
    n = simconf_format(&c, out, sizeof out);
    CHECK(n > 0 && strstr(out, "boot_id") == NULL); /* absent stays absent */

    static const char *bad[] = {
        "boot_id=\n",
        "boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f8\n",   /* 35 chars */
        "boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f888\n", /* 37 chars */
        "boot_id=0F3C2A51-8E4D-4B7E-9A10-3D2B1C0E9F88\n",  /* upper case */
        "boot_id=0f3c2a51x8e4d-4b7e-9a10-3d2b1c0e9f88\n",  /* dash missing */
        "boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9fgg\n",  /* not hex */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        snprintf(text, sizeof text, "%s%s", GOOD, bad[i]);
        CHECK_EQ_INT(parse_str(text, &c, err, sizeof err), -1);
        CHECK(strstr(err, "boot_id") != NULL);
    }
    snprintf(text, sizeof text, "%sboot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88\n"
                                "boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88\n", GOOD);
    CHECK_EQ_INT(parse_str(text, &c, err, sizeof err), -1); /* duplicate */

    /* this machine's id, when the system has one, is in the same format */
    char mine[SIMCONF_BOOT_ID_LEN + 1];
    if (simconf_local_boot_id(mine, sizeof mine) == 0) {
        snprintf(text, sizeof text, "%sboot_id=%s\n", GOOD, mine);
        CHECK_EQ_INT(parse_str(text, &c, err, sizeof err), 0);
    } else {
        fprintf(stderr, "  (no boot id on this system: local check skipped)\n");
    }
}

/* Missing or invalid sim.conf is a configuration error (a worker exits 2);
 * one that exists but cannot be read (here: no free descriptor, EMFILE)
 * is SIMCONF_LOAD_IO (a worker exits 1 and is restarted). Awwad's B2
 * finding: a transient read error must not stop the worker for good. */
static void test_load_error_kinds(void)
{
    char dir[256];
    if (tmp_make(dir, sizeof dir, "simconf_err") != 0) {
        CHECK(0);
        return;
    }
    char path[512], missing[512], err[200];
    snprintf(path, sizeof path, "%s/sim.conf", dir);
    snprintf(missing, sizeof missing, "%s/nope.conf", dir);
    struct simconf c, back;
    CHECK_EQ_INT(parse_str(GOOD, &c, err, sizeof err), 0);
    CHECK_EQ_INT(simconf_write_atomic(path, &c), 0);
    CHECK_EQ_INT(simconf_load(missing, &back, err, sizeof err), SIMCONF_LOAD_CONFIG);
    CHECK_EQ_INT(simconf_load(dir, &back, err, sizeof err), SIMCONF_LOAD_CONFIG);
    CHECK(strstr(err, "not a regular file") != NULL);
    const char *bad = "version=1\nbackend=REAL\n";
    char badpath[520];
    snprintf(badpath, sizeof badpath, "%s/bad.conf", dir);
    CHECK_EQ_INT(tmp_write_file(badpath, (const unsigned char *)bad, strlen(bad)), 0);
    CHECK_EQ_INT(simconf_load(badpath, &back, err, sizeof err), SIMCONF_LOAD_CONFIG);

    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
            _exit(3);
        rl.rlim_cur = 3; /* only stdin/out/err: the next open() fails with EMFILE */
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            _exit(3);
        char e2[200];
        struct simconf b2;
        int rc = simconf_load(path, &b2, e2, sizeof e2);
        _exit(rc == SIMCONF_LOAD_IO && strstr(e2, "cannot open") ? 0 : 1);
    }
    int status = 0;
    CHECK_EQ_INT((int)waitpid(pid, &status, 0), (int)pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ_INT(simconf_load(path, &back, err, sizeof err), 0); /* readable again */
    tmp_rm_rf(dir);
}

int main(void)
{
    log_set_stderr(0); /* expected errors would clutter the test output */
    RUN(test_good_file);
    RUN(test_defaults_for_periods);
    RUN(test_format_round_trip);
    RUN(test_missing_required_keys);
    RUN(test_bad_keys_and_values);
    RUN(test_line_and_file_limits);
    RUN(test_crlf_and_no_final_newline);
    RUN(test_write_atomic_and_load);
    RUN(test_boot_id_key);
    RUN(test_load_error_kinds);
    return TEST_REPORT();
}
