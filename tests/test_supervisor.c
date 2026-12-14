/* test_supervisor.c - the supervisor as a process: the real
 * build/bin/gh_supervisor starting the real gh_hub and gh_sensor workers in
 * a temporary run directory.
 *
 * Fake sensor: for exit codes a real worker cannot be made to produce on
 * demand (2, 3, a crash loop), the supervisor is pointed (GH_SUP_BIN_DIR) at
 * a directory where gh_hub is the real hub and gh_sensor is THIS test
 * binary. Started as "gh_sensor <S>", it reads $GH_RUN_DIR/fake.<S>: "exit N"
 * makes it send one heartbeat byte and exit N; no file makes it exec the
 * real worker (same pid, same heartbeat fd). */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "evfile.h"
#include "log.h"
#include "runner.h"
#include "simconf.h"
#include "store.h"
#include "supervisor.h"
#include "tmpdir.h"

static char g_self[PATH_MAX];
static char g_dir[256];
static char g_sup_bin[PATH_MAX + 32], g_hub_bin[PATH_MAX + 32], g_sensor_bin[PATH_MAX + 32];
static char g_fake_dir[256];

static const char *const NAMES[4] = {"hub", "SOIL", "CLIMATE", "LIGHT"};

/* ------------------------------------------------------------ fake sensor */

static int fake_sensor(int argc, char **argv)
{
    const char *rd = getenv("GH_RUN_DIR");
    char p[512];
    snprintf(p, sizeof p, "%s/fake.%s", rd ? rd : "./run", argc > 1 ? argv[1] : "?");
    FILE *f = fopen(p, "r");
    int code = -1;
    if (f) {
        if (fscanf(f, "exit %d", &code) != 1)
            code = -1;
        fclose(f);
    }
    if (code < 0) { /* behave as the real worker */
        const char *real = getenv("GH_TEST_REAL_SENSOR");
        if (!real)
            return 99;
        execv(real, argv);
        return 98;
    }
    const char *hb = getenv("GH_HEARTBEAT_FD");
    if (hb && write(atoi(hb), "h", 1) != 1)
        return 97;
    struct timespec ts = {0, 100 * 1000000L};
    nanosleep(&ts, NULL);
    return code;
}

/* ---------------------------------------------------------------- helpers */

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void path_in(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "%s/%s", g_dir, name);
}

static void fresh_dir(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(1);
}

static pid_t xfork(void)
{
    fflush(stdout);
    fflush(stderr);
    return fork();
}

/* Start gh_supervisor with args (NULL-terminated, without argv[0]). fake:
 * use the fake bin dir. Environment: run dir, 1 s heartbeat lines. */
static pid_t spawn_sup(const char *const *args, int fake)
{
    pid_t pid = xfork();
    if (pid == 0) {
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        setenv("GH_RUN_DIR", g_dir, 1);
        setenv("GH_SUP_HEARTBEAT_SEC", "1", 1);
        setenv("GH_TEST_REAL_SENSOR", g_sensor_bin, 1);
        unsetenv("GH_HEARTBEAT_FD");
        if (fake)
            setenv("GH_SUP_BIN_DIR", g_fake_dir, 1);
        else
            unsetenv("GH_SUP_BIN_DIR");
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[16];
        int n = 0;
        argv[n++] = "gh_supervisor";
        for (int i = 0; args[i] && n < 15; i++)
            argv[n++] = (char *)args[i];
        argv[n] = NULL;
        execv(g_sup_bin, argv);
        _exit(127);
    }
    return pid;
}

static const char *const NEW_RUN[] = {"--new-run", "--speed", "600", "--hours", "1", NULL};
static const char *const CONTINUE[] = {"--continue", "--hours", "1", NULL};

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

/* The whole file as a NUL-terminated malloc'd string, or NULL. */
static char *slurp(const char *name)
{
    char p[512];
    path_in(p, sizeof p, name);
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(p, &buf, &len) != 0)
        return NULL;
    unsigned char *z = realloc(buf, len + 1);
    if (!z) {
        free(buf);
        return NULL;
    }
    z[len] = '\0';
    return (char *)z;
}

static int count_in(const char *file, const char *s)
{
    char *z = slurp(file);
    if (!z)
        return 0;
    int n = 0;
    for (char *q = z; (q = strstr(q, s)) != NULL; q += strlen(s))
        n++;
    free(z);
    return n;
}

#define SUPLOG "logs/supervisor.log"
#define HUBLOG "logs/hub.log"

static int sup_count(const char *s)
{
    return count_in(SUPLOG, s);
}

static int wait_count(const char *file, const char *s, int min, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        if (count_in(file, s) >= min)
            return 1;
        sleep_ms(50);
    }
    fprintf(stderr, "  %s: \"%s\" %d time(s), wanted >= %d\n", file, s, count_in(file, s), min);
    return 0;
}

/* pid of the newest "spawned <name> pid=" line, or 0. */
static pid_t pid_of(const char *name)
{
    char *z = slurp(SUPLOG);
    if (!z)
        return 0;
    char pat[64];
    snprintf(pat, sizeof pat, "spawned %s pid=", name);
    pid_t pid = 0;
    for (char *q = z; (q = strstr(q, pat)) != NULL; q += strlen(pat))
        pid = (pid_t)atol(q + strlen(pat));
    free(z);
    return pid;
}

static pid_t wait_new_pid(const char *name, pid_t old, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 50) {
        pid_t p = pid_of(name);
        if (p > 0 && p != old)
            return p;
        sleep_ms(50);
    }
    fprintf(stderr, "  no new %s pid (old %d) within %d ms\n", name, (int)old, limit_ms);
    return 0;
}

/* /proc/<pid>/stat: state char, ppid, pgrp. 0 or -1 (gone). */
static int proc_stat(pid_t pid, char *state, long *ppid, long *pgrp)
{
    char p[64], z[1024];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, z, sizeof z - 1);
    close(fd);
    if (n <= 0)
        return -1;
    z[n] = '\0';
    char *q = strrchr(z, ')');
    char st = 0;
    long pp = 0, pg = 0;
    if (!q || sscanf(q + 1, " %c %ld %ld", &st, &pp, &pg) != 3)
        return -1;
    if (state)
        *state = st;
    if (ppid)
        *ppid = pp;
    if (pgrp)
        *pgrp = pg;
    return 0;
}

static int gone(pid_t pid)
{
    return kill(pid, 0) != 0 && errno == ESRCH;
}

static int wait_gone(pid_t pid, int limit_ms)
{
    for (int waited = 0; waited <= limit_ms; waited += 20) {
        if (gone(pid))
            return 1;
        sleep_ms(20);
    }
    fprintf(stderr, "  pid %d still exists after %d ms\n", (int)pid, limit_ms);
    return 0;
}

/* Children of ppid in state Z. */
static int zombies_of(pid_t ppid)
{
    int n = 0;
    DIR *d = opendir("/proc");
    if (!d)
        return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char st;
        long pp;
        if (proc_stat((pid_t)atol(e->d_name), &st, &pp, NULL) == 0 && pp == ppid && st == 'Z')
            n++;
    }
    closedir(d);
    return n;
}

static int fd_count(pid_t pid)
{
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/fd", (int)pid);
    DIR *d = opendir(p);
    if (!d)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n;
}

/* Value of key in the hub's status file, or "". */
static const char *status_get(const char *key)
{
    static char val[256];
    val[0] = '\0';
    char *z = slurp("status");
    if (!z)
        return val;
    if (sup_kv_get(z, key, val, sizeof val) != 0)
        val[0] = '\0';
    free(z);
    return val;
}

static long long status_num(const char *key)
{
    const char *v = status_get(key);
    if (!*v || *v < '0' || *v > '9')
        return -1;
    return strtoll(v, NULL, 10);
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

/* Records from this sensor's CURRENT worker reach the hub (peer_pid). */
static int wait_flowing(const char *sensor, int limit_ms)
{
    char k[64], want[24];
    snprintf(want, sizeof want, "%d", (int)pid_of(sensor));
    snprintf(k, sizeof k, "sensor.%s.peer_pid", sensor);
    if (!wait_status_eq(k, want, limit_ms))
        return 0;
    snprintf(k, sizeof k, "sensor.%s.records", sensor);
    long long r = status_num(k);
    return wait_status_ge(k, r + 1, limit_ms);
}

/* Supervisor up: all four spawned (n-th time for each), hub status written. */
static int wait_all_spawned(int n)
{
    char pat[48];
    for (int i = 0; i < 4; i++) {
        snprintf(pat, sizeof pat, "spawned %s pid=", NAMES[i]);
        if (!wait_count(SUPLOG, pat, n, 15000))
            return 0;
    }
    return 1;
}

static pid_t start_run(int fake)
{
    pid_t sup = spawn_sup(NEW_RUN, fake);
    CHECK(wait_all_spawned(1));
    CHECK(wait_status_eq("backend", "SIMULATED", 15000));
    return sup;
}

static void stop_sup(pid_t sup)
{
    kill(sup, SIGTERM);
    CHECK_EQ_INT(wait_exit(sup, 30000), 0);
}

static void write_fake(const char *sensor, const char *text)
{
    char p[512], n[64];
    snprintf(n, sizeof n, "fake.%s", sensor);
    path_in(p, sizeof p, n);
    FILE *f = fopen(p, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

/* Store: clean scan, every record SIMULATED; returns the record count. */
static size_t g_nrecs;
static int g_rec_bad;

static int scan_cb(const struct gh_store_rec *r, void *ctx)
{
    (void)ctx;
    g_nrecs++;
    if (r->msg.backend != GH_BACKEND_SIM)
        g_rec_bad++;
    return 0;
}

static long long scan_clean(void)
{
    char p[512];
    path_in(p, sizeof p, "data");
    struct gh_store_scan_stats ss;
    g_nrecs = 0;
    g_rec_bad = 0;
    CHECK_EQ_INT(gh_store_scan(p, NULL, scan_cb, NULL, &ss), 0);
    CHECK_EQ_INT(ss.corrupt_records, 0);
    CHECK_EQ_INT(ss.rec_no_out_of_order, 0);
    CHECK_EQ_INT(g_rec_bad, 0);
    return (long long)g_nrecs;
}

struct fid {
    ino_t ino;
    off_t size;
    struct timespec mtime;
};

static struct fid fid_of(const char *name)
{
    struct fid f;
    memset(&f, 0, sizeof f);
    char p[512];
    path_in(p, sizeof p, name);
    struct stat sb;
    if (stat(p, &sb) == 0) {
        f.ino = sb.st_ino;
        f.size = sb.st_size;
        f.mtime = sb.st_mtim;
    }
    return f;
}

static int fid_same(struct fid a, struct fid b)
{
    return a.ino != 0 && a.ino == b.ino && a.size == b.size && a.mtime.tv_sec == b.mtime.tv_sec &&
           a.mtime.tv_nsec == b.mtime.tv_nsec;
}

/* ------------------------------------------------------------------ tests */

/* All four children up, each a direct child in its own process group;
 * records flow; startup and heartbeat lines are there. */
static void test_normal_start(void)
{
    fresh_dir("supok");
    pid_t sup = start_run(0);
    for (int i = 0; i < 4; i++) {
        pid_t c = pid_of(NAMES[i]);
        long ppid = 0, pgrp = 0;
        char st = 0;
        CHECK(c > 0 && proc_stat(c, &st, &ppid, &pgrp) == 0);
        CHECK_EQ_INT(ppid, sup);
        CHECK_EQ_INT(pgrp, c); /* own group: a terminal Ctrl-C does not hit it */
    }
    CHECK(wait_flowing("SOIL", 20000));
    CHECK(wait_flowing("CLIMATE", 20000));
    CHECK(wait_flowing("LIGHT", 20000));
    CHECK(wait_count(SUPLOG, "heartbeat: uptime_s=", 2, 5000));
    CHECK(wait_count(SUPLOG, "heartbeat: hub_status age_ms=", 1, 5000));
    CHECK_EQ_INT(sup_count("startup: gh_supervisor"), 1);
    CHECK_EQ_INT(sup_count("git="), 1);
    CHECK_EQ_INT(sup_count("backend=SIMULATED"), 1);
    CHECK_EQ_INT(sup_count("mode=new-run"), 1);
    CHECK(sup_count("[SIMULATED] startup") == 1);
    /* the supervisor's own RSS is a number > 0 */
    char *z = slurp(SUPLOG);
    char *q = z ? strstr(z, "sup_rss_kb=") : NULL;
    CHECK(q && atol(q + strlen("sup_rss_kb=")) > 0);
    q = z ? strstr(z, "| hub pid=") : NULL; /* the hub's part of a heartbeat line */
    q = q ? strstr(q, " rss_kb=") : NULL;
    CHECK(q && atol(q + strlen(" rss_kb=")) > 0);
    free(z);
    char p[512];
    path_in(p, sizeof p, "sim.conf");
    struct simconf c;
    char err[128];
    CHECK(simconf_load(p, &c, err, sizeof err) == 0);
    CHECK_EQ_INT(c.speed, 600);
    CHECK(c.boot_id[0] != '\0');
    CHECK_EQ_INT(sup_count("hung: no heartbeat"), 0);
    CHECK_EQ_INT(sup_count("deaths_total=0"), sup_count("heartbeat: uptime_s="));
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* kill -9 each child in turn: reaped (signal 9), EOF on its heartbeat,
 * restarted with a new pid; records flow again. */
static void test_kill9_each_child(void)
{
    fresh_dir("supk9");
    pid_t sup = start_run(0);
    CHECK(wait_flowing("CLIMATE", 20000));
    for (int i = 0; i < 4; i++) {
        pid_t old = pid_of(NAMES[i]);
        CHECK(old > 0);
        kill(old, SIGKILL);
        pid_t now = wait_new_pid(NAMES[i], old, 10000);
        CHECK(now > 0);
        char pat[96];
        snprintf(pat, sizeof pat, "%s pid=%d killed by signal 9", NAMES[i], (int)old);
        CHECK_EQ_INT(sup_count(pat), 1);
        snprintf(pat, sizeof pat, "heartbeat EOF from %s pid=%d", NAMES[i], (int)old);
        CHECK_EQ_INT(sup_count(pat), 1);
        snprintf(pat, sizeof pat, "restarting %s in 1000 ms", NAMES[i]);
        CHECK_EQ_INT(sup_count(pat), 1);
        CHECK(gone(old));
    }
    CHECK(wait_status_eq("backend", "SIMULATED", 10000));
    CHECK(wait_flowing("CLIMATE", 30000)); /* uplink backoff is at most 5 s */
    CHECK(wait_flowing("LIGHT", 30000));
    CHECK_EQ_INT(sup_count("shows no EOF"), 0);
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* A SIGTERM the supervisor did not send: the worker exits 0, and is
 * restarted anyway (otherwise one stray signal would end a sensor). */
static void test_sigterm_sensor_restarted(void)
{
    fresh_dir("supst");
    pid_t sup = start_run(0);
    pid_t old = pid_of("CLIMATE");
    kill(old, SIGTERM);
    pid_t now = wait_new_pid("CLIMATE", old, 10000);
    CHECK(now > 0);
    char pat[96];
    snprintf(pat, sizeof pat, "CLIMATE pid=%d exited code=0", (int)old);
    CHECK_EQ_INT(sup_count(pat), 1);
    CHECK_EQ_INT(sup_count("CLIMATE exit 0 not requested by the supervisor"), 1);
    CHECK(now > 0 && !gone(now));
    CHECK(wait_flowing("CLIMATE", 30000));
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* SIGSTOP: no heartbeat -> hung after ~5 s -> SIGTERM (pending: it is
 * stopped) -> SIGKILL 2 s later -> reaped -> restarted. */
static void test_sigstop_hung(void)
{
    fresh_dir("suphung");
    pid_t sup = start_run(0);
    pid_t old = pid_of("LIGHT");
    uint64_t t0 = mono_ms();
    kill(old, SIGSTOP);
    char pat[128];
    snprintf(pat, sizeof pat, "LIGHT pid=%d hung: no heartbeat", (int)old);
    CHECK(wait_count(SUPLOG, pat, 1, 10000));
    uint64_t t_hung = mono_ms() - t0;
    printf("    (hung detected %llu ms after SIGSTOP)\n", (unsigned long long)t_hung);
    CHECK(t_hung >= 4000 && t_hung <= 8000);
    snprintf(pat, sizeof pat, "LIGHT pid=%d did not exit within 2000 ms of SIGTERM; SIGKILL",
             (int)old);
    CHECK(wait_count(SUPLOG, pat, 1, 5000));
    snprintf(pat, sizeof pat, "LIGHT pid=%d killed by signal 9", (int)old);
    CHECK(wait_count(SUPLOG, pat, 1, 5000));
    pid_t now = wait_new_pid("LIGHT", old, 10000);
    CHECK(now > 0);
    CHECK(gone(old));
    CHECK_EQ_INT(sup_count("restarting LIGHT in 1000 ms (death 1: hung"), 1);
    CHECK(wait_flowing("LIGHT", 30000));
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* exit 2: FAILED-CONFIG once, not restarted in a loop; others run on. */
static void test_exit2_no_loop(void)
{
    fresh_dir("supx2");
    write_fake("SOIL", "exit 2\n");
    pid_t sup = start_run(1);
    CHECK(wait_count(SUPLOG, "SOIL FAILED-CONFIG (exit 2", 1, 10000));
    sleep_ms(10000);
    CHECK_EQ_INT(sup_count("spawned SOIL pid="), 1);
    CHECK_EQ_INT(sup_count("SOIL FAILED-CONFIG (exit 2"), 1);
    CHECK(wait_flowing("CLIMATE", 10000));
    CHECK(sup_count("state=FAILED-CONFIG") >= 1); /* shown in the heartbeat line */
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* exit 3: simulated timeline exhausted, never restarted. */
static void test_exit3_never(void)
{
    fresh_dir("supx3");
    write_fake("SOIL", "exit 3\n");
    pid_t sup = start_run(1);
    CHECK(wait_count(SUPLOG, "SOIL DONE: simulated timeline exhausted", 1, 10000));
    sleep_ms(8000);
    CHECK_EQ_INT(sup_count("spawned SOIL pid="), 1);
    CHECK_EQ_INT(sup_count("restarting SOIL"), 0);
    CHECK(wait_flowing("LIGHT", 10000));
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* A crash loop: after the sixth death within 2 min, FAILED-BACKOFF, no
 * seventh start in the next seconds; the others keep running. */
static void test_storm_limit(void)
{
    fresh_dir("supstorm");
    write_fake("LIGHT", "exit 1\n");
    pid_t sup = start_run(1);
    pid_t climate = pid_of("CLIMATE");
    CHECK(wait_count(SUPLOG, "LIGHT FAILED-BACKOFF: restart storm, 6 deaths", 1, 60000));
    CHECK_EQ_INT(sup_count("spawned LIGHT pid="), 6);
    CHECK(wait_flowing("CLIMATE", 15000));
    CHECK_EQ_INT(pid_of("CLIMATE"), climate);
    sleep_ms(3000);
    CHECK_EQ_INT(sup_count("spawned LIGHT pid="), 6);
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* 16 restarts (4 rounds x 4 children; 4 deaths per child, below the storm
 * limit): no zombie after any round, the supervisor's fd count unchanged. */
static void test_no_zombies_fd_stable(void)
{
    fresh_dir("supfd");
    pid_t sup = start_run(0);
    sleep_ms(500);
    int fd0 = fd_count(sup);
    CHECK(fd0 > 0);
    for (int round = 0; round < 4; round++) {
        pid_t old[4];
        for (int i = 0; i < 4; i++) {
            old[i] = pid_of(NAMES[i]);
            kill(old[i], SIGKILL);
        }
        for (int i = 0; i < 4; i++)
            CHECK(wait_new_pid(NAMES[i], old[i], 20000) > 0);
        CHECK_EQ_INT(zombies_of(sup), 0);
    }
    sleep_ms(500);
    int fd1 = fd_count(sup);
    printf("    (supervisor fds: %d before, %d after 16 restarts)\n", fd0, fd1);
    CHECK_EQ_INT(fd1, fd0);
    CHECK_EQ_INT(sup_count("FAILED-BACKOFF:"), 0);
    CHECK_EQ_INT(sup_count("shows no EOF"), 0);
    stop_sup(sup);
    CHECK_EQ_INT(zombies_of(sup), 0);
    tmp_rm_rf(g_dir);
}

/* --continue keeps sim.conf and events.txt as they are; refusals. */
static void test_continue_keeps_files(void)
{
    fresh_dir("supcont");
    pid_t sup = start_run(0);
    stop_sup(sup);
    struct fid c0 = fid_of("sim.conf"), e0 = fid_of(EVFILE_NAME);
    CHECK(c0.ino != 0 && e0.ino != 0);

    sup = spawn_sup(CONTINUE, 0);
    CHECK(wait_all_spawned(2));
    CHECK_EQ_INT(sup_count("continuing the run: kept sim.conf"), 1);
    CHECK_EQ_INT(sup_count("mode=continue"), 1);
    CHECK(wait_flowing("LIGHT", 20000));
    stop_sup(sup);
    CHECK(fid_same(c0, fid_of("sim.conf")));
    CHECK(fid_same(e0, fid_of(EVFILE_NAME)));

    /* --new-run on a used run dir */
    CHECK_EQ_INT(wait_exit(spawn_sup(NEW_RUN, 0), 10000), SUP_EXIT_CONFIG);
    CHECK_EQ_INT(sup_count("refusing --new-run"), 1);
    CHECK(fid_same(c0, fid_of("sim.conf")));
    /* --continue with another speed */
    const char *const other[] = {"--continue", "--speed", "60", NULL};
    CHECK_EQ_INT(wait_exit(spawn_sup(other, 0), 10000), SUP_EXIT_CONFIG);
    CHECK_EQ_INT(sup_count("--scenario/--seed/--speed differ"), 1);
    /* --continue without events.txt */
    char a[512], b[512];
    path_in(a, sizeof a, EVFILE_NAME);
    path_in(b, sizeof b, "events.away");
    CHECK(rename(a, b) == 0);
    CHECK_EQ_INT(wait_exit(spawn_sup(CONTINUE, 0), 10000), SUP_EXIT_CONFIG);
    CHECK_EQ_INT(sup_count("refusing --continue:"), 2);
    CHECK(rename(b, a) == 0);
    CHECK(fid_same(e0, fid_of(EVFILE_NAME)));
    /* --continue on another boot (boot_id differs) */
    char p[512], err[128];
    path_in(p, sizeof p, "sim.conf");
    struct simconf c;
    CHECK(simconf_load(p, &c, err, sizeof err) == 0);
    c.boot_id[0] = c.boot_id[0] == '0' ? '1' : '0';
    CHECK(simconf_write_atomic(p, &c) == 0);
    CHECK_EQ_INT(wait_exit(spawn_sup(CONTINUE, 0), 10000), SUP_EXIT_CONFIG);
    CHECK_EQ_INT(sup_count("is not this boot's"), 1);
    CHECK_EQ_INT(sup_count("spawned hub pid="), 2); /* no refused run started a child */
    tmp_rm_rf(g_dir);
}

/* speed x duration reaching 390 simulated days is refused before anything
 * is written. */
static void test_speed_margin_refused(void)
{
    fresh_dir("supspd");
    const char *const fast[] = {"--new-run", "--speed", "3600", "--hours", "72", NULL};
    CHECK_EQ_INT(wait_exit(spawn_sup(fast, 0), 10000), SUP_EXIT_CONFIG);
    const char *const edge[] = {"--new-run", "--speed", "195", "--hours", "48", NULL};
    CHECK_EQ_INT(wait_exit(spawn_sup(edge, 0), 10000), SUP_EXIT_CONFIG);
    CHECK_EQ_INT(fid_of("sim.conf").ino, 0);
    CHECK_EQ_INT(fid_of(EVFILE_NAME).ino, 0);
    CHECK_EQ_INT(sup_count("reaches the 390-day margin"), 2);
    CHECK_EQ_INT(sup_count("spawned"), 0);
    /* bad option values are usage errors */
    const char *const bad[] = {"--new-run", "--speed", "0", NULL};
    CHECK_EQ_INT(wait_exit(spawn_sup(bad, 0), 10000), SUP_EXIT_CONFIG);
    const char *const both[] = {"--new-run", "--continue", NULL};
    CHECK_EQ_INT(wait_exit(spawn_sup(both, 0), 10000), SUP_EXIT_CONFIG);
    tmp_rm_rf(g_dir);
}

/* SIGTERM: sensors stopped first, then the hub; every child gone; exit 0;
 * the store is closed and holds exactly what the hub appended. */
static void test_sigterm_orderly(void)
{
    fresh_dir("supterm");
    pid_t sup = start_run(0);
    CHECK(wait_flowing("SOIL", 20000));
    CHECK(wait_flowing("LIGHT", 20000));
    pid_t pids[4];
    for (int i = 0; i < 4; i++)
        pids[i] = pid_of(NAMES[i]);
    kill(sup, SIGTERM);
    CHECK_EQ_INT(wait_exit(sup, 20000), 0);
    for (int i = 0; i < 4; i++)
        CHECK(gone(pids[i]));
    CHECK_EQ_INT(sup_count("orderly shutdown (SIGTERM)"), 1);
    char *z = slurp(SUPLOG);
    CHECK(z != NULL);
    if (z) {
        char pat[96];
        snprintf(pat, sizeof pat, "hub pid=%d exited code=0", (int)pids[0]);
        char *hub_end = strstr(z, pat);
        CHECK(hub_end && strstr(hub_end, "(requested)"));
        for (int i = 1; i < 4; i++) {
            snprintf(pat, sizeof pat, "%s pid=%d exited code=0", NAMES[i], (int)pids[i]);
            char *s_end = strstr(z, pat);
            CHECK(s_end != NULL);
            CHECK(s_end && hub_end && s_end < hub_end); /* sensors before the hub */
        }
        free(z);
    }
    CHECK_EQ_INT(count_in(HUBLOG, "shutdown (SIGTERM)"), 1);
    CHECK(strcmp(status_get("store.state"), "CLOSED") == 0);
    long long appended = status_num("store.records_appended");
    CHECK(appended > 0);
    CHECK_EQ_INT(scan_clean(), appended);
    tmp_rm_rf(g_dir);
}

/* One supervisor per run dir. */
static void test_second_supervisor_refused(void)
{
    fresh_dir("sup2nd");
    pid_t sup = start_run(0);
    pid_t hub = pid_of("hub");
    CHECK_EQ_INT(wait_exit(spawn_sup(CONTINUE, 0), 10000), SUP_EXIT_FAILURE);
    CHECK_EQ_INT(sup_count("another supervisor holds"), 1);
    CHECK(!gone(sup));
    CHECK_EQ_INT(pid_of("hub"), hub);
    CHECK_EQ_INT(sup_count("spawned hub pid="), 1);
    stop_sup(sup);
    tmp_rm_rf(g_dir);
}

/* kill -9 the supervisor: every child notices (heartbeat EPIPE or parent
 * change) and exits on its own, no orphans. --continue picks the run up. */
static void test_supervisor_crash(void)
{
    fresh_dir("supcrash");
    pid_t sup = start_run(0);
    CHECK(wait_flowing("CLIMATE", 20000));
    struct fid c0 = fid_of("sim.conf"), e0 = fid_of(EVFILE_NAME);
    pid_t pids[4];
    for (int i = 0; i < 4; i++)
        pids[i] = pid_of(NAMES[i]);
    uint64_t t0 = mono_ms();
    kill(sup, SIGKILL);
    CHECK_EQ_INT(wait_exit(sup, 5000), -SIGKILL);
    for (int i = 0; i < 4; i++)
        CHECK(wait_gone(pids[i], 3000));
    printf("    (all four children gone %llu ms after the supervisor's SIGKILL)\n",
           (unsigned long long)(mono_ms() - t0));
    char p[512];
    struct stat sb;
    path_in(p, sizeof p, "hub.sock");
    int sock_left = lstat(p, &sb) == 0;
    printf("    (hub.sock %s)\n", sock_left ? "left behind" : "removed by the exiting hub");

    sup = spawn_sup(CONTINUE, 0);
    CHECK(wait_all_spawned(2));
    CHECK_EQ_INT(sup_count("another supervisor holds"), 0);
    CHECK(wait_flowing("SOIL", 30000));
    CHECK(wait_flowing("CLIMATE", 30000));
    CHECK(wait_flowing("LIGHT", 30000));
    if (sock_left)
        CHECK_EQ_INT(count_in(HUBLOG, "stale socket removed"), 1);
    CHECK_EQ_INT(count_in(HUBLOG, "another hub is already listening"), 0);
    CHECK(fid_same(c0, fid_of("sim.conf")));
    CHECK(fid_same(e0, fid_of(EVFILE_NAME)));
    stop_sup(sup);
    long long appended = status_num("store.records_appended");
    long long n = scan_clean();
    CHECK(appended > 0 && n >= appended);
    tmp_rm_rf(g_dir);
}

/* ------------------------------------------------------------------- main */

static int make_fake_bin_dir(void)
{
    if (tmp_make(g_fake_dir, sizeof g_fake_dir, "supbin") != 0)
        return -1;
    char p[512];
    snprintf(p, sizeof p, "%s/gh_hub", g_fake_dir);
    if (symlink(g_hub_bin, p) != 0)
        return -1;
    snprintf(p, sizeof p, "%s/gh_sensor", g_fake_dir);
    return symlink(g_self, p);
}

int main(int argc, char **argv)
{
    if (argc >= 1 && strcmp(argv[0], "gh_sensor") == 0)
        return fake_sensor(argc, argv);
    if (!realpath(argv[0], g_self)) {
        perror("realpath");
        return 1;
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", g_self);
    char *testdir = dirname(tmp); /* build/tests or build/asan/tests */
    char *top = dirname(testdir); /* build or build/asan */
    snprintf(g_sup_bin, sizeof g_sup_bin, "%s/bin/gh_supervisor", top);
    snprintf(g_hub_bin, sizeof g_hub_bin, "%s/bin/gh_hub", top);
    snprintf(g_sensor_bin, sizeof g_sensor_bin, "%s/bin/gh_sensor", top);
    if (access(g_sup_bin, X_OK) != 0 || access(g_hub_bin, X_OK) != 0 ||
        access(g_sensor_bin, X_OK) != 0) {
        fprintf(stderr, "missing binaries under %s/bin (make builds them)\n", top);
        return 1;
    }
    if (make_fake_bin_dir() != 0) {
        perror("fake bin dir");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    log_set_stderr(0);
    RUN(test_normal_start);
    RUN(test_kill9_each_child);
    RUN(test_sigterm_sensor_restarted);
    RUN(test_sigstop_hung);
    RUN(test_exit2_no_loop);
    RUN(test_exit3_never);
    RUN(test_storm_limit);
    RUN(test_no_zombies_fd_stable);
    RUN(test_continue_keeps_files);
    RUN(test_speed_margin_refused);
    RUN(test_sigterm_orderly);
    RUN(test_second_supervisor_refused);
    RUN(test_supervisor_crash);
    tmp_rm_rf(g_fake_dir);
    return TEST_REPORT();
}
