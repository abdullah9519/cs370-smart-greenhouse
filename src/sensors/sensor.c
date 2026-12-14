/* sensor.c - the simulated sensor worker. See sensor.h for the design:
 * monotonic slot grid, integer simulated time, CLOCK_REALTIME labels,
 * heartbeat separate from data, events.txt shared by all workers. */
#include "sensor.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "msg.h"

/* SIM_MAX_T_S in whole milliseconds (400 days). */
#define SIM_MAX_T_MS ((uint64_t)(SIM_MAX_T_S * 1000.0))

static const char *lower_name(enum gh_sensor id)
{
    switch (id) {
    case GH_SENSOR_SOIL: return "soil";
    case GH_SENSOR_CLIMATE: return "climate";
    case GH_SENSOR_LIGHT: return "light";
    default: return "invalid";
    }
}

/* ---------------------------------------------------------------- open */

int sensor_open(struct sensor *s, const struct sensor_cfg *cfg, char *err, size_t errcap)
{
    char dummy[8];
    if (!err || errcap == 0) {
        err = dummy;
        errcap = sizeof dummy;
    }
    if (!s || !cfg) {
        snprintf(err, errcap, "NULL argument");
        return -1;
    }
    if ((unsigned)cfg->sensor >= GH_SENSOR_COUNT) {
        snprintf(err, errcap, "invalid sensor id %d", (int)cfg->sensor);
        return -1;
    }
    const char *why = simconf_check(&cfg->conf);
    if (why) {
        snprintf(err, errcap, "sim.conf: %s", why);
        return -1;
    }
    if (memchr(cfg->run_dir, '\0', sizeof cfg->run_dir) == NULL || cfg->run_dir[0] == '\0') {
        snprintf(err, errcap, "run directory missing or too long");
        return -1;
    }
    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    if (s->cfg.stats_interval_ns == 0)
        s->cfg.stats_interval_ns = SENSOR_STATS_INTERVAL_NS;
    uint32_t period_ms = cfg->conf.period_ms[cfg->sensor];
    s->period_ns = (uint64_t)period_ms * 1000000ull;
    s->step_ms = (uint64_t)period_ms * cfg->conf.speed;

    if (uplink_init(&s->up, cfg->run_dir, err, errcap) != 0)
        return -1;
    char path[SENSOR_PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/%s", cfg->run_dir, EVFILE_NAME);
    if (evfile_init(&s->ev, path) != 0) {
        snprintf(err, errcap, "events file path too long");
        return -1;
    }
    /* Same code path as a rebuild: scenario + every line of events.txt. A
     * read error (rc 1) is logged and retried by later polls. */
    if (evfile_load_sim(&s->ev, &s->sim, cfg->conf.scenario, cfg->conf.seed) < 0) {
        snprintf(err, errcap, "cannot build the simulator for scenario %s", cfg->conf.scenario);
        return -1;
    }
    if (s->ev.refused) {
        snprintf(err, errcap, "%s header is not gh-events v1 (whole file refused)", EVFILE_NAME);
        return -1;
    }
    s->next_hb_ns = 0; /* heartbeat on the first tick */
    return 0;
}

/* ------------------------------------------------------------ helpers */

/* Resident set size in KiB from /proc/self/statm (Linux). Falls back to
 * getrusage's peak RSS, flagged with *peak = 1. -1 if neither works. */
static long rss_kb(int *peak)
{
    *peak = 0;
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[128];
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            unsigned long size = 0, resident = 0;
            if (sscanf(buf, "%lu %lu", &size, &resident) == 2) {
                long page = sysconf(_SC_PAGESIZE);
                if (page > 0)
                    return (long)(resident * (unsigned long)page / 1024);
            }
        }
    }
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        *peak = 1;
        return (long)ru.ru_maxrss; /* KiB on Linux */
    }
    return -1;
}

static void log_stats(struct sensor *s, const char *prefix)
{
    int peak;
    long rss = rss_kb(&peak);
    const struct evfile_stats *e = &s->ev.st;
    const struct uplink_stats *u = &s->up.st;
    LOG_INFO("%sstats: sensor=%s slots=%llu records=%llu missing=%llu skipped=%llu sent=%llu "
             "queued=%zu dropped=%llu connects=%llu disconnects=%llu events_applied=%llu "
             "events_invalid=%llu events_rejected=%llu rebuilds=%llu heartbeats=%llu "
             "rss_kb=%ld%s",
             prefix, gh_sensor_name(s->cfg.sensor), (unsigned long long)s->st.slots,
             (unsigned long long)s->st.records, (unsigned long long)s->st.missing,
             (unsigned long long)s->st.slots_skipped, (unsigned long long)u->sent,
             uplink_queued(&s->up), (unsigned long long)u->dropped_overflow,
             (unsigned long long)u->connects, (unsigned long long)u->disconnects,
             (unsigned long long)e->applied, (unsigned long long)e->invalid,
             (unsigned long long)e->rejected, (unsigned long long)s->st.rebuilds,
             (unsigned long long)s->st.heartbeats, rss, peak ? " (peak)" : "");
}

/* One heartbeat byte. 0, or -1 if the supervisor is gone (EPIPE). A full
 * pipe is fine: the supervisor just has not read yet, and we are alive. */
static int heartbeat(struct sensor *s)
{
    if (s->cfg.hb_fd < 0)
        return 0;
    for (;;) {
        ssize_t n = write(s->cfg.hb_fd, "h", 1);
        if (n == 1) {
            s->st.heartbeats++;
            return 0;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            s->st.heartbeat_busy++;
            return 0;
        }
        if (n < 0 && errno == EPIPE) {
            LOG_WARN("heartbeat pipe closed (supervisor gone); shutting down");
            return -1;
        }
        if (!s->hb_err_logged) {
            log_errno("write(heartbeat fd)");
            s->hb_err_logged = 1;
        }
        return 0;
    }
}

/* The injected fault (if any) on this sensor at simulated time t. */
static int find_fault(const struct sensor *s, double t, struct sim_event *out)
{
    const struct sim_event *ev;
    size_t n = sim_events(&s->sim, &ev);
    for (size_t i = 0; i < n; i++) {
        if (sim_event_is_fault(ev[i].type) && ev[i].target == s->cfg.sensor &&
            sim_event_active(&ev[i], t)) {
            *out = ev[i];
            return 1;
        }
    }
    return 0;
}

static int same_event(const struct sim_event *a, const struct sim_event *b)
{
    return a->type == b->type && a->target == b->target && a->start_s == b->start_s &&
           a->end_s == b->end_s && a->mag == b->mag && a->prob == b->prob;
}

/* Log when an injected fault window on this sensor begins or ends. These
 * lines are ground truth for the soak log: the fault was injected, and it
 * is labeled SIMULATED like everything else here. */
static void track_fault(struct sensor *s, double t)
{
    struct sim_event now;
    int has = find_fault(s, t, &now);
    const char *name = gh_sensor_name(s->cfg.sensor);
    if (s->has_fault && (!has || !same_event(&now, &s->fault)))
        LOG_INFO("injected fault window ends: %s on %s (SIMULATED fault, window %.3f..%.3f s) at "
                 "sim t=%.3f s", sim_event_name(s->fault.type), name, s->fault.start_s,
                 s->fault.end_s, t);
    if (has && (!s->has_fault || !same_event(&now, &s->fault)))
        LOG_WARN("injected fault window begins: %s on %s (SIMULATED fault, mag %g, prob %g) at "
                 "sim t=%.3f s, until %.3f s", sim_event_name(now.type), name, now.mag, now.prob,
                 t, now.end_s);
    s->has_fault = has;
    if (has)
        s->fault = now;
}

static void startup_log(struct sensor *s, double now_sim)
{
    const struct simconf *c = &s->cfg.conf;
    const struct sim_event *ev;
    size_t n_ev = sim_events(&s->sim, &ev);
    const char *name = gh_sensor_name(s->cfg.sensor);
    LOG_INFO("startup: sensor=%s backend=%s scenario=%s seed=%llu speed=%ux period_ms=%u "
             "(%.3f simulated s per sample) sim_t=%.3f s epoch_real_ns=%llu; events in effect: %zu "
             "(events.txt: %llu applied, %llu invalid, %llu rejected); sensor state UNKNOWN until "
             "the first sample",
             name, gh_backend_name(c->backend), c->scenario, (unsigned long long)c->seed, c->speed,
             c->period_ms[s->cfg.sensor], (double)s->step_ms / 1000.0, now_sim,
             (unsigned long long)c->epoch_real_ns, n_ev, (unsigned long long)s->ev.st.applied,
             (unsigned long long)s->ev.st.invalid, (unsigned long long)s->ev.st.rejected);
    s->has_fault = find_fault(s, now_sim, &s->fault);
    if (s->has_fault)
        LOG_WARN("startup: injected SIMULATED fault active on %s: %s (window %.3f..%.3f s)", name,
                 sim_event_name(s->fault.type), s->fault.start_s, s->fault.end_s);
    else
        LOG_INFO("startup: no injected fault active on %s at sim t=%.3f s", name, now_sim);
}

/* Record status changes in the log (worker's view of the SENSOR's health;
 * the worker's own health is the heartbeat). */
static void track_status(struct sensor *s, enum gh_status st, double t)
{
    const char *name = gh_sensor_name(s->cfg.sensor);
    if (s->missing_run > 0) {
        LOG_INFO("%llu %s sample(s) missing (sim t %.3f..%.3f s); readings arriving again",
                 (unsigned long long)s->missing_run, name, s->missing_from_s, s->missing_to_s);
        s->missing_run = 0;
    }
    if (!s->have_status) {
        LOG_INFO("first sample: %s reports %s at sim t=%.3f s", name, gh_status_name(st), t);
    } else if (st != s->last_status) {
        if (st == GH_STATUS_FAULT)
            LOG_WARN("%s reports FAULT (no reading) at sim t=%.3f s", name, t);
        else
            LOG_INFO("%s reading %s again at sim t=%.3f s", name, gh_status_name(st), t);
    }
    s->have_status = 1;
    s->last_status = st;
}

/* A recurring ERROR (sim_measure/gh_msg_encode refusing every sample) is
 * logged the first time, then at most once per SENSOR_ERR_LOG_NS with the
 * number suppressed; the stats counters still count every one. */
static int err_may_log(struct sensor *s, uint64_t mono)
{
    if (!s->err_logged || mono - s->err_log_ns >= SENSOR_ERR_LOG_NS) {
        s->err_logged = 1;
        s->err_log_ns = mono;
        return 1;
    }
    s->errs_suppressed++;
    return 0;
}

/* Sample one slot. 0, or SENSOR_TICK_DONE past the simulated timeline. */
static int sample(struct sensor *s, uint64_t slot, uint64_t mono, uint64_t real)
{
    uint64_t t_ms = slot * s->step_ms;
    if (slot != 0 && t_ms / slot != s->step_ms) /* overflow: far past the end */
        return SENSOR_TICK_DONE;
    if (t_ms > SIM_MAX_T_MS)
        return SENSOR_TICK_DONE;
    double t = (double)t_ms / 1000.0;
    s->st.slots++;
    track_fault(s, t);

    struct gh_msg m;
    int rc = sim_measure(&s->sim, s->cfg.sensor, t, &m);
    if (rc < 0) {
        s->st.measure_errors++;
        if (err_may_log(s, mono)) {
            LOG_ERROR("sim_measure(%s, t=%.3f) failed: programming error (%llu so far, %llu "
                      "similar line(s) suppressed)", gh_sensor_name(s->cfg.sensor), t,
                      (unsigned long long)s->st.measure_errors,
                      (unsigned long long)s->errs_suppressed);
            s->errs_suppressed = 0;
        }
        return 0;
    }
    if (rc == 0) {
        /* Missing sample: nothing is sent and seq does not advance. */
        s->st.missing++;
        if (s->missing_run == 0) {
            s->missing_from_s = t;
            LOG_WARN("%s sample missing at sim t=%.3f s (no record sent; worker alive)",
                     gh_sensor_name(s->cfg.sensor), t);
        }
        s->missing_run++;
        s->missing_to_s = t;
        return 0;
    }
    m.seq = s->seq;
    m.t_sample_ns = real; /* CLOCK_REALTIME at sample time, never simulated time */
    uint8_t wire[GH_MSG_WIRE_SIZE];
    int enc = gh_msg_encode(&m, wire);
    if (enc != 0) {
        s->st.encode_errors++;
        if (err_may_log(s, mono)) {
            LOG_ERROR("gh_msg_encode refused a %s record at sim t=%.3f: %s (%llu so far, %llu "
                      "similar line(s) suppressed)", gh_sensor_name(s->cfg.sensor), t,
                      gh_msg_strerror(enc), (unsigned long long)s->st.encode_errors,
                      (unsigned long long)s->errs_suppressed);
            s->errs_suppressed = 0;
        }
        return 0;
    }
    s->seq++;
    s->st.records++;
    track_status(s, m.status, t);
    LOG_DEBUG("record seq=%llu slot=%llu sim_t=%.3f status=%s", (unsigned long long)m.seq,
              (unsigned long long)slot, t, gh_status_name(m.status));
    uplink_submit(&s->up, wire, mono);
    return 0;
}

static void note_skipped(struct sensor *s, uint64_t skipped, uint64_t mono)
{
    s->st.slots_skipped += skipped;
    s->skips_unlogged += skipped;
    if (!s->skip_logged || mono - s->skip_log_ns >= SENSOR_SKIP_LOG_NS) {
        LOG_WARN("worker was late: %llu sampling slot(s) skipped (%llu in total); no catch-up burst",
                 (unsigned long long)s->skips_unlogged, (unsigned long long)s->st.slots_skipped);
        s->skip_logged = 1;
        s->skip_log_ns = mono;
        s->skips_unlogged = 0;
    }
}

static uint64_t min_u64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* ---------------------------------------------------------------- tick */

int64_t sensor_tick(struct sensor *s, uint64_t mono, uint64_t real)
{
    const struct simconf *c = &s->cfg.conf;

    /* Supervisor gone even though the heartbeat pipe still "works" (its
     * read end leaked somewhere): we were reparented. */
    if (s->cfg.parent_pid > 0 && getppid() != s->cfg.parent_pid) {
        LOG_WARN("parent process changed (was pid %ld, now %ld): supervisor gone; shutting down",
                 (long)s->cfg.parent_pid, (long)getppid());
        return SENSOR_TICK_STOP;
    }
    /* Liveness first, so slow work below can never delay it. */
    if (mono >= s->next_hb_ns) {
        if (heartbeat(s) != 0)
            return SENSOR_TICK_STOP;
        s->next_hb_ns = mono + SENSOR_HB_INTERVAL_NS;
    }
    if (!s->have_first) { /* the moment this worker came up */
        s->have_first = 1;
        s->first_mono_ns = mono;
    }
    if (mono < c->epoch_mono_ns) /* before sim t = 0: nothing is due yet */
        return (int64_t)min_u64(c->epoch_mono_ns, s->next_hb_ns);

    uint64_t elapsed = mono - c->epoch_mono_ns;
    uint64_t due = elapsed / s->period_ns; /* latest slot whose time has come */
    uint64_t due_ms = due * s->step_ms;
    double now_sim = (double)(due_ms > SIM_MAX_T_MS ? SIM_MAX_T_MS : due_ms) / 1000.0;

    /* New events are applied before sampling, in file order. */
    if (evfile_poll(&s->ev, &s->sim, now_sim) == EVFILE_REWRITTEN) {
        s->st.rebuilds++;
        if (evfile_load_sim(&s->ev, &s->sim, c->scenario, c->seed) < 0)
            LOG_ERROR("rebuild after events.txt rewrite failed; keeping the old simulator");
        else
            LOG_WARN("simulator rebuilt from scratch after events.txt rewrite: %llu event(s) "
                     "applied", (unsigned long long)s->ev.st.applied);
    }
    if (s->ev.refused) {
        /* The header names another format version (logged by evfile). Its
         * events would be ignored, so injected faults would silently not
         * happen: stop as a configuration error instead. */
        LOG_ERROR("configuration error: %s header is not gh-events v1; stopping (exit 2)",
                  EVFILE_NAME);
        return SENSOR_TICK_CONFIG;
    }

    if (!s->started) {
        s->started = 1;
        /* First slot whose deadline is at or after the moment this worker
         * came up (its first tick, maybe before the epoch): a restarted
         * worker continues the grid and never repeats its predecessor's
         * slot, and a worker that waited for the epoch samples slot 0 even
         * though it wakes a little after the deadline. */
        uint64_t up = s->first_mono_ns > c->epoch_mono_ns ? s->first_mono_ns - c->epoch_mono_ns : 0;
        s->next_slot = up / s->period_ns + (up % s->period_ns ? 1 : 0);
        s->next_stats_ns = mono + s->cfg.stats_interval_ns;
        startup_log(s, now_sim);
    }

    if (due >= s->next_slot) {
        if (due > s->next_slot)
            note_skipped(s, due - s->next_slot, mono);
        if (sample(s, due, mono, real) == SENSOR_TICK_DONE) {
            LOG_WARN("simulated timeline exhausted: slot %llu is past %.0f simulated s",
                     (unsigned long long)due, SIM_MAX_T_S);
            return SENSOR_TICK_DONE;
        }
        s->next_slot = due + 1;
    }

    uplink_pump(&s->up, mono); /* reconnect / flush even without new data */

    if (mono >= s->next_stats_ns) {
        s->st.stats_lines++;
        log_stats(s, "");
        s->next_stats_ns = mono + s->cfg.stats_interval_ns;
    }

    uint64_t wake = c->epoch_mono_ns + s->next_slot * s->period_ns;
    wake = min_u64(wake, s->next_hb_ns);
    wake = min_u64(wake, s->next_stats_ns);
    wake = min_u64(wake, uplink_next_wake(&s->up, mono));
    if (wake <= mono)
        wake = mono + 1;
    return (int64_t)wake;
}

/* --------------------------------------------------------------- close */

void sensor_close(struct sensor *s, const char *why)
{
    uplink_close(&s->up);
    if (s->cfg.hb_fd >= 0) {
        if (close(s->cfg.hb_fd) != 0)
            log_errno("close(heartbeat fd)");
        s->cfg.hb_fd = -1;
    }
    char prefix[96];
    snprintf(prefix, sizeof prefix, "shutdown (%s): ", why ? why : "?");
    log_stats(s, prefix);
}

/* ----------------------------------------------------------------- run */

static int now_ns(clockid_t id, uint64_t *out)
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

int sensor_run(struct sensor *s, volatile sig_atomic_t *stop)
{
    sigset_t during_wait;
    sigemptyset(&during_wait); /* every signal may interrupt the wait */
    while (!*stop) {
        uint64_t mono, real;
        if (now_ns(CLOCK_MONOTONIC, &mono) != 0 || now_ns(CLOCK_REALTIME, &real) != 0)
            return SENSOR_EXIT_FAILURE;
        int64_t next = sensor_tick(s, mono, real);
        if (next == SENSOR_TICK_DONE)
            return SENSOR_EXIT_SIM_DONE;
        if (next == SENSOR_TICK_STOP)
            return SENSOR_EXIT_OK;
        if (next == SENSOR_TICK_CONFIG)
            return SENSOR_EXIT_CONFIG;
        if (*stop)
            break;
        if (now_ns(CLOCK_MONOTONIC, &mono) != 0)
            return SENSOR_EXIT_FAILURE;
        if ((uint64_t)next <= mono)
            continue;
        uint64_t wait = (uint64_t)next - mono;
        struct timespec ts = {(time_t)(wait / 1000000000ull), (long)(wait % 1000000000ull)};
        /* pselect unblocks SIGTERM/SIGINT only while waiting, atomically:
         * a signal that arrived during the tick interrupts this wait at
         * once instead of being lost until the next wake. */
        if (pselect(0, NULL, NULL, NULL, &ts, &during_wait) < 0 && errno != EINTR) {
            log_errno("pselect");
            return SENSOR_EXIT_FAILURE;
        }
    }
    return SENSOR_EXIT_OK;
}

/* ---------------------------------------------------------------- main */

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_signal;
static struct sensor g_sensor; /* ~19 KiB: static, not on the stack */

static void on_signal(int sig)
{
    g_signal = sig;
    g_stop = 1;
}

/* GH_HEARTBEAT_FD: absent -> -1; the write end of a pipe (opened O_WRONLY,
 * fd >= 3) -> fd, made non-blocking and close-on-exec; anything else -> -2
 * with a reason. fds 0-2 are refused: closing or writing them as the
 * heartbeat would break the standard streams. O_RDWR is refused: only a
 * FIFO opened O_RDWR has that mode, and it never reports EPIPE, so the
 * worker could not see the supervisor die. */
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
    if (fd <= STDERR_FILENO) {
        *why = "GH_HEARTBEAT_FD is a standard stream (0, 1 or 2), not a heartbeat pipe";
        return -2;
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
    if (fl >= 0 && (fl & O_ACCMODE) == O_RDWR) {
        *why = "GH_HEARTBEAT_FD is open read-write (a FIFO?), not the write end of a pipe";
        return -2;
    }
    if (fl >= 0 && (fl & O_ACCMODE) != O_WRONLY) {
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

static int stop_requested(const sigset_t *block);
static int check_boot(const struct simconf *c, uint64_t mono, uint64_t real);
static const char *stop_name(void);

/* Everything after the signal setup. Returns the exit code; the caller
 * restores the signal mask and closes the log. */
static int sensor_main_body(int argc, char **argv, const sigset_t *block)
{
    const char *prog = (argc > 0 && argv && argv[0]) ? argv[0] : "gh_sensor";
    if (argc != 2 || !argv[1]) {
        fprintf(stderr,
                "usage: %s <SOIL|CLIMATE|LIGHT>\n"
                "  env GH_RUN_DIR      run directory (default ./run)\n"
                "  env GH_HEARTBEAT_FD optional heartbeat pipe from the supervisor\n"
                "All readings are SIMULATED (synthesized), never real measurements.\n",
                prog);
        return SENSOR_EXIT_CONFIG;
    }
    int id = -1;
    for (int i = 0; i < GH_SENSOR_COUNT; i++) /* exact, like events.txt and the contract */
        if (strcmp(argv[1], gh_sensor_name((enum gh_sensor)i)) == 0)
            id = i;
    if (id < 0) {
        fprintf(stderr, "%s: unknown sensor \"%s\" (expected SOIL, CLIMATE or LIGHT, upper case)\n",
                prog, argv[1]);
        return SENSOR_EXIT_CONFIG;
    }
    const char *run_dir = getenv("GH_RUN_DIR");
    if (!run_dir || !*run_dir)
        run_dir = "./run";
    if (strlen(run_dir) >= SENSOR_PATH_MAX) {
        fprintf(stderr, "%s: GH_RUN_DIR is too long (limit %d)\n", prog, SENSOR_PATH_MAX - 1);
        return SENSOR_EXIT_CONFIG;
    }

    /* Logging first, so configuration errors land in the log file too. */
    char component[32], logpath[SENSOR_PATH_MAX + 64];
    snprintf(component, sizeof component, "sensor-%s", lower_name((enum gh_sensor)id));
    snprintf(logpath, sizeof logpath, "%s/logs/%s.log", run_dir, component);
    log_init(component, logpath); /* on failure it reports and uses stderr only */

    const char *why = NULL;
    int hb_fd = heartbeat_fd_from_env(&why);
    if (hb_fd == -2) {
        LOG_ERROR("configuration error: %s", why);
        return SENSOR_EXIT_CONFIG;
    }
    /* Supervised: remember the parent now. The supervisor must fork+exec
     * us directly, so the parent IS the supervisor. */
    pid_t parent = hb_fd >= 0 ? getppid() : 0;

    struct sensor_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sensor = (enum gh_sensor)id;
    memcpy(cfg.run_dir, run_dir, strlen(run_dir) + 1);
    cfg.hb_fd = hb_fd;
    cfg.parent_pid = parent;
    char path[SENSOR_PATH_MAX + 32], err[256];
    snprintf(path, sizeof path, "%s/sim.conf", run_dir);
    int lrc = simconf_load(path, &cfg.conf, err, sizeof err);
    if (lrc == SIMCONF_LOAD_IO) {
        /* It exists but could not be read: maybe transient, so exit 1 and
         * let the supervisor restart us with backoff. */
        LOG_ERROR("cannot read %s: %s (runtime failure, not a configuration error)", path, err);
        return SENSOR_EXIT_FAILURE;
    }
    if (lrc != 0) {
        LOG_ERROR("configuration error: cannot use %s: %s", path, err);
        return SENSOR_EXIT_CONFIG;
    }
    /* From here on every line is labeled with the data source. */
    log_set_label(gh_backend_name(cfg.conf.backend));

    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        log_errno("clock_gettime(CLOCK_MONOTONIC)");
        return SENSOR_EXIT_FAILURE;
    }
    uint64_t mono = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        log_errno("clock_gettime(CLOCK_REALTIME)");
        return SENSOR_EXIT_FAILURE;
    }
    uint64_t real = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    int brc = check_boot(&cfg.conf, mono, real);
    if (brc >= 0)
        return brc;
    if (cfg.conf.epoch_mono_ns > mono + SENSOR_EPOCH_FUTURE_MAX_NS) {
        LOG_ERROR("configuration error: sim.conf epoch_mono_ns is in the future by %.1f s (limit "
                  "%.0f s): written on another boot? The supervisor must start a new run",
                  (double)(cfg.conf.epoch_mono_ns - mono) / 1e9,
                  (double)SENSOR_EPOCH_FUTURE_MAX_NS / 1e9);
        return SENSOR_EXIT_CONFIG;
    }
    if (cfg.conf.epoch_mono_ns > mono)
        LOG_INFO("sim t = 0 is %.3f s in the future; waiting (heartbeat continues, no samples "
                 "before it)", (double)(cfg.conf.epoch_mono_ns - mono) / 1e9);

    if (stop_requested(block)) {
        LOG_INFO("stop requested during startup (%s); exiting before the first sample",
                 stop_name());
        if (hb_fd >= 0 && close(hb_fd) != 0)
            log_errno("close(heartbeat fd)");
        return SENSOR_EXIT_OK;
    }
    if (sensor_open(&g_sensor, &cfg, err, sizeof err) != 0) {
        LOG_ERROR("configuration error: %s", err);
        if (hb_fd >= 0 && close(hb_fd) != 0)
            log_errno("close(heartbeat fd)");
        return SENSOR_EXIT_CONFIG;
    }
    if (stop_requested(block)) {
        LOG_INFO("stop requested during startup (%s); exiting before the first sample",
                 stop_name());
        sensor_close(&g_sensor, stop_name());
        return SENSOR_EXIT_OK;
    }

    int rc = sensor_run(&g_sensor, &g_stop);
    const char *reason;
    if (g_stop)
        reason = stop_name();
    else if (rc == SENSOR_EXIT_OK)
        reason = "supervisor gone";
    else if (rc == SENSOR_EXIT_SIM_DONE)
        reason = "simulated timeline exhausted";
    else if (rc == SENSOR_EXIT_CONFIG)
        reason = "configuration error";
    else
        reason = "runtime failure";
    sensor_close(&g_sensor, reason);
    return rc;
}

/* Deliver a SIGTERM/SIGINT that arrived while they were blocked (startup),
 * then block them again. Returns 1 if a stop was requested. */
static int stop_requested(const sigset_t *block)
{
    if (sigprocmask(SIG_UNBLOCK, block, NULL) != 0 || sigprocmask(SIG_BLOCK, block, NULL) != 0)
        log_errno("sigprocmask(startup check)");
    return g_stop != 0;
}

static const char *stop_name(void)
{
    return g_signal == SIGINT ? "SIGINT" : "SIGTERM";
}

/* Is sim.conf from this boot? Exit code, or -1 to continue.
 *   boot_id present: must equal this boot's (the reliable check).
 *   boot_id absent:  the two epochs must agree with the two clocks; if
 *                    they disagree by more than SENSOR_EPOCH_SKEW_WARN_NS,
 *                    WARN (a stepped wall clock or a suspend can do that
 *                    too, so it is not refused). */
static int check_boot(const struct simconf *c, uint64_t mono, uint64_t real)
{
    if (c->boot_id[0]) {
        char mine[SIMCONF_BOOT_ID_LEN + 1];
        if (simconf_local_boot_id(mine, sizeof mine) != 0) {
            LOG_WARN("sim.conf names boot_id %s but this system has no readable boot id; "
                     "cannot verify the epoch's boot", c->boot_id);
            return -1;
        }
        if (strcmp(mine, c->boot_id) != 0) {
            LOG_ERROR("configuration error: sim.conf was written on another boot (boot_id %s, this "
                      "boot %s): its CLOCK_MONOTONIC epoch means nothing now. The supervisor must "
                      "start a new run", c->boot_id, mine);
            return SENSOR_EXIT_CONFIG;
        }
        return -1;
    }
    int64_t dm = (int64_t)(mono - c->epoch_mono_ns); /* wrap-around: two's complement */
    int64_t dr = (int64_t)(real - c->epoch_real_ns);
    int64_t skew = dm > dr ? dm - dr : dr - dm;
    if ((uint64_t)skew > SENSOR_EPOCH_SKEW_WARN_NS)
        LOG_WARN("sim.conf epochs disagree with the clocks by %.0f s (monotonic says %.0f s "
                 "since the epoch, wall clock says %.0f s): sim.conf may be from another boot "
                 "(no boot_id to check), or the wall clock was stepped; continuing on the "
                 "monotonic epoch",
                 (double)skew / 1e9, (double)dm / 1e9, (double)dr / 1e9);
    return -1;
}

int sensor_main(int argc, char **argv)
{
    /* Signals first, before any slow step: SIGTERM/SIGINT ask for a clean
     * stop and stay blocked except while waiting (pselect) and at the
     * startup checkpoints, so a stop that arrives during startup is never
     * the default "killed by signal". SIGPIPE must never kill us (a dead
     * hub or supervisor is an error code, not a signal); SIGHUP is ignored
     * (no controlling terminal under the supervisor). */
    g_stop = 0;
    g_signal = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    if (sigprocmask(SIG_BLOCK, &block, &old) != 0 || sigaction(SIGTERM, &sa, NULL) != 0 ||
        sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGPIPE, &ign, NULL) != 0 ||
        sigaction(SIGHUP, &ign, NULL) != 0) {
        perror("gh_sensor: sigaction/sigprocmask");
        return SENSOR_EXIT_FAILURE;
    }
    int rc = sensor_main_body(argc, argv, &block);
    if (sigprocmask(SIG_SETMASK, &old, NULL) != 0)
        log_errno("sigprocmask(restore)");
    log_close();
    return rc;
}
