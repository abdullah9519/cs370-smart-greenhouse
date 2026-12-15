/* supervisor.c - the gh_supervisor process: options, run directory,
 * sim.conf and events.txt, the four children, liveness, reaping, restart
 * policy, heartbeat log lines and orderly shutdown. See supervisor.h and
 * docs/CONTRACT.md ("Supervisor process", §3, §5).
 *
 * Single thread. The supervisor never opens the store (§5): it only creates
 * the data/ directory. Children are started with fork + execve directly
 * (sup_spawn.c), so each worker's parent is this process. */
#include "supervisor.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "evfile.h"
#include "log.h"
#include "sim.h"
#include "simconf.h"

#ifndef GH_GIT_HASH
#define GH_GIT_HASH "unknown" /* the Makefile passes -DGH_GIT_HASH="..." */
#endif

extern char **environ;

#define SUP_PATH_MAX 200
#define SUP_SOCK_PATH_MAX 108 /* Linux sun_path */
#define SUP_NCHILD 4
#define SUP_STATUS_MAX 16384
#define SUP_POLL_MAX_MS 1000ull

struct child {
    const char *name;      /* "hub", "SOIL", "CLIMATE", "LIGHT"            */
    const char *log_name;  /* its log under logs/, for messages            */
    enum sup_kind kind;
    char *argv[3];
    pid_t pid;             /* 0 = no process                               */
    int hb_fd;             /* heartbeat read end, or -1                    */
    uint64_t spawned_ns, last_hb_ns, eof_ns;
    int eof;               /* heartbeat EOF seen, not reaped yet           */
    int kill_stage;        /* 0 none, 1 SIGTERM sent (hung), 2 SIGKILL sent */
    const char *kill_reason;
    uint64_t kill_deadline_ns;
    int stop_requested;    /* shutdown: its end is not a death             */
    struct sup_policy pol;
    uint64_t spawns, deaths, hung_kills, sigkills;
    int have_last, last_exited, last_code;
    int proc_errno;        /* errno of the last logged /proc failure       */
};

struct sup {
    char run_dir[SUP_PATH_MAX];
    char bin_dir[SUP_PATH_MAX];
    char hub_bin[SUP_PATH_MAX + 16], sensor_bin[SUP_PATH_MAX + 16];
    char status_path[SUP_PATH_MAX + 16], sock_path[SUP_SOCK_PATH_MAX];
    struct simconf conf;
    int mode_continue;
    uint32_t hours, hb_sec;
    pid_t pid;
    int sfd, lock_fd;
    char **envp;
    int max_fd;
    uint64_t start_ns, next_hb_line_ns;
    struct child ch[SUP_NCHILD];
    uint64_t unknown_reaped;
    uint64_t hb_lines_cut; /* heartbeat lines with a cut field (WARN once) */
    int status_errno;
};

static struct sup g_sup;

static char a_hub[] = "gh_hub", a_sensor[] = "gh_sensor";
static char a_soil[] = "SOIL", a_climate[] = "CLIMATE", a_light[] = "LIGHT";
static char hb_env[32]; /* "GH_HEARTBEAT_FD=3" */

/* ------------------------------------------------------------- helpers */

static uint64_t now_ns(clockid_t id)
{
    struct timespec ts;
    if (clock_gettime(id, &ts) != 0) {
        log_errno(id == CLOCK_MONOTONIC ? "clock_gettime(CLOCK_MONOTONIC)"
                                        : "clock_gettime(CLOCK_REALTIME)");
        return 0;
    }
    return (uint64_t)ts.tv_sec * SUP_SEC_NS + (uint64_t)ts.tv_nsec;
}

static uint64_t mono(void)
{
    return now_ns(CLOCK_MONOTONIC);
}

/* Plain decimal digits only, value <= max. 0 or -1. */
static int parse_u64(const char *s, uint64_t max, uint64_t *out)
{
    if (!s || !*s)
        return -1;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (max - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

static const char *sig_name(int sig)
{
    switch (sig) {
    case SIGKILL: return "SIGKILL";
    case SIGTERM: return "SIGTERM";
    case SIGINT: return "SIGINT";
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGILL: return "SIGILL";
    case SIGPIPE: return "SIGPIPE";
    case SIGHUP: return "SIGHUP";
    default: return "signal";
    }
}

static void fmt_last(const struct child *c, char *out, size_t cap)
{
    if (!c->have_last)
        snprintf(out, cap, "-");
    else if (c->last_exited)
        snprintf(out, cap, "code=%d", c->last_code);
    else
        snprintf(out, cap, "sig=%d", c->last_code);
}

static uint64_t restarts(const struct child *c)
{
    return c->spawns > 0 ? c->spawns - 1 : 0;
}

/* Is a hub listening on hub.sock? 1 yes, 0 no, -1 could not tell. */
static int hub_listening(const struct sup *s)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        log_errno("socket(probe hub.sock)");
        return -1;
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, s->sock_path, strlen(s->sock_path) + 1);
    int rc = connect(fd, (struct sockaddr *)&a, sizeof a);
    int e = errno;
    if (close(fd) != 0)
        log_errno("close(probe socket)");
    if (rc == 0 || e == EAGAIN)
        return 1;
    return (e == ECONNREFUSED || e == ENOENT) ? 0 : -1;
}

/* ------------------------------------------------------------ children */

static void log_decision(struct child *c, const struct sup_decision *d, const char *reason)
{
    switch (d->state) {
    case SUP_ST_STOPPED:
        break;
    case SUP_ST_DONE:
        LOG_WARN("%s DONE: simulated timeline exhausted (exit 3); never restarted", c->name);
        break;
    case SUP_ST_FAILED_CONFIG:
        if (d->entered)
            LOG_ERROR("%s FAILED-CONFIG (exit 2: configuration error, see logs/%s.log); not "
                      "restarted in a loop: next retry in %llu s; the others keep running",
                      c->name, c->log_name, (unsigned long long)(d->delay_ms / 1000));
        else
            LOG_INFO("%s still FAILED-CONFIG (exit 2 again); next retry in %llu s", c->name,
                     (unsigned long long)(d->delay_ms / 1000));
        break;
    case SUP_ST_FAILED_BACKOFF:
        if (d->entered)
            LOG_ERROR("%s FAILED-BACKOFF: restart storm, %u deaths in %llu ms (limit %u in %llu "
                      "s); retry every %llu s; the others keep running",
                      c->name, d->window_deaths, (unsigned long long)d->window_ms,
                      SUP_STORM_DEATHS, (unsigned long long)(SUP_STORM_WINDOW_NS / SUP_SEC_NS),
                      (unsigned long long)(d->delay_ms / 1000));
        else
            LOG_INFO("%s still FAILED-BACKOFF (%s during a retry); next retry in %llu s", c->name,
                     reason, (unsigned long long)(d->delay_ms / 1000));
        break;
    case SUP_ST_BACKOFF:
        LOG_WARN("restarting %s in %llu ms (death %llu: %s; %u death(s) in the last %llu ms)",
                 c->name, (unsigned long long)d->delay_ms, (unsigned long long)c->deaths, reason,
                 d->window_deaths, (unsigned long long)d->window_ms);
        break;
    default:
        break;
    }
}

static void start_child(struct sup *s, struct child *c, uint64_t now)
{
    enum sup_state before = c->pol.state;
    const char *bin = c->kind == SUP_KIND_HUB ? s->hub_bin : s->sensor_bin;
    int rd = -1;
    c->spawns++;
    pid_t pid = sup_spawn(bin, c->argv, s->envp, s->max_fd, &rd);
    sup_policy_started(&c->pol, now);
    if (pid < 0) {
        LOG_ERROR("cannot start %s (attempt %llu); handled as a death", c->name,
                  (unsigned long long)c->spawns);
        c->deaths++;
        struct sup_decision d = sup_policy_end(&c->pol, SUP_OUT_DEATH, now);
        log_decision(c, &d, "start failed");
        return;
    }
    c->pid = pid;
    c->hb_fd = rd;
    c->spawned_ns = now;
    c->last_hb_ns = now;
    c->eof = 0;
    c->kill_stage = 0;
    c->kill_reason = NULL;
    c->stop_requested = 0;
    LOG_INFO("spawned %s pid=%ld (attempt %llu%s%s)", c->name, (long)pid,
             (unsigned long long)c->spawns,
             before == SUP_ST_FAILED_BACKOFF || before == SUP_ST_FAILED_CONFIG ? ", retry from "
                                                                                : "",
             before == SUP_ST_FAILED_BACKOFF || before == SUP_ST_FAILED_CONFIG
                 ? sup_state_name(before)
                 : "");
}

/* Hung (or alive after EOF): SIGTERM now, SIGKILL after SUP_KILL_GRACE_NS. */
static void start_kill(struct child *c, uint64_t now, const char *reason)
{
    c->hung_kills++;
    c->kill_reason = reason;
    c->kill_stage = 1;
    c->kill_deadline_ns = now + SUP_KILL_GRACE_NS;
    if (kill(c->pid, SIGTERM) != 0 && errno != ESRCH)
        log_errno("kill(child, SIGTERM)");
}

/* A child ended (reaped). */
static void on_child_end(struct sup *s, struct child *c, int st, uint64_t now)
{
    int exited = WIFEXITED(st);
    int code = exited ? WEXITSTATUS(st) : WTERMSIG(st);
    /* Read what is left of the heartbeat pipe: the child is gone, so it
     * must end in EOF, unless another copy of the write end is still open
     * somewhere (fd hygiene broken), which is worth a WARN. */
    if (c->hb_fd >= 0) {
        char buf[256];
        ssize_t n;
        while ((n = read(c->hb_fd, buf, sizeof buf)) > 0) {
        }
        if (n == 0)
            LOG_INFO("heartbeat EOF from %s pid=%ld (seen when reaped)", c->name, (long)c->pid);
        else if (errno == EAGAIN || errno == EWOULDBLOCK)
            LOG_WARN("%s pid=%ld was reaped but its heartbeat pipe shows no EOF: a copy of the "
                     "write end is still open elsewhere",
                     c->name, (long)c->pid);
        else
            log_errno("read(heartbeat at reap)");
        if (close(c->hb_fd) != 0)
            log_errno("close(heartbeat read end)");
        c->hb_fd = -1;
    }
    uint64_t up_ms = (now - c->spawned_ns) / 1000000ull;
    c->have_last = 1;
    c->last_exited = exited;
    c->last_code = code;
    const char *req = c->stop_requested ? "requested"
                      : c->kill_stage   ? "killed by the supervisor"
                                        : "not requested";
    if (exited)
        LOG_INFO("%s pid=%ld exited code=%d after %llu ms (%s)", c->name, (long)c->pid, code,
                 (unsigned long long)up_ms, req);
    else
        LOG_INFO("%s pid=%ld killed by signal %d (%s) after %llu ms (%s)", c->name, (long)c->pid,
                 code, sig_name(code), (unsigned long long)up_ms, req);

    enum sup_outcome o = sup_classify(c->kind, exited, code, c->stop_requested);
    const char *reason = c->kill_reason;
    char rbuf[48];
    if (!reason) {
        if (exited)
            snprintf(rbuf, sizeof rbuf, "exit %d", code);
        else
            snprintf(rbuf, sizeof rbuf, "killed by %s", sig_name(code));
        reason = rbuf;
    }
    if (o == SUP_OUT_DEATH) {
        c->deaths++;
        if (exited && code == 0 && !c->kill_reason)
            LOG_WARN("%s exit 0 not requested by the supervisor (stray SIGTERM?); restarting it "
                     "anyway",
                     c->name);
        if (c->kind == SUP_KIND_HUB && exited && code == 1 && hub_listening(s) == 1)
            LOG_ERROR("hub exited 1: another hub is already listening on %s (another supervisor "
                      "or a stray gh_hub on this run dir?); retrying with backoff",
                      s->sock_path);
    }
    c->pid = 0;
    c->eof = 0;
    c->kill_stage = 0;
    c->kill_reason = NULL;
    struct sup_decision d = sup_policy_end(&c->pol, o, now);
    log_decision(c, &d, reason);
}

static struct child *find_child(struct sup *s, pid_t pid)
{
    for (int i = 0; i < SUP_NCHILD; i++)
        if (s->ch[i].pid == pid)
            return &s->ch[i];
    return NULL;
}

/* Reap every child that has ended. Stopped children are not reported
 * (no WUNTRACED): a SIGSTOPped worker is caught by the heartbeat check. */
static void reap_all(struct sup *s)
{
    for (;;) {
        int st;
        pid_t pid = waitpid(-1, &st, WNOHANG);
        if (pid == 0)
            return;
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            if (errno != ECHILD)
                log_errno("waitpid");
            return;
        }
        struct child *c = find_child(s, pid);
        if (!c) {
            s->unknown_reaped++;
            LOG_WARN("reaped an unknown child pid=%ld", (long)pid);
            continue;
        }
        on_child_end(s, c, st, mono());
    }
}

static void on_heartbeat(struct child *c, uint64_t now)
{
    char buf[256];
    ssize_t n = read(c->hb_fd, buf, sizeof buf);
    if (n > 0) {
        c->last_hb_ns = now;
        return;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (n == 0)
        LOG_INFO("heartbeat EOF from %s pid=%ld (exited, or closed its pipe)", c->name,
                 (long)c->pid);
    else
        log_errno("read(heartbeat)"); /* handled like EOF: no busy loop on a broken fd */
    if (close(c->hb_fd) != 0)
        log_errno("close(heartbeat read end)");
    c->hb_fd = -1;
    c->eof = 1;
    c->eof_ns = now;
}

/* Deadlines: hung detection, SIGKILL after a hung SIGTERM, restarts. */
static void check_timers(struct sup *s, uint64_t now)
{
    for (int i = 0; i < SUP_NCHILD; i++) {
        struct child *c = &s->ch[i];
        if (c->pid > 0) {
            if (c->kill_stage == 1 && now >= c->kill_deadline_ns) {
                LOG_WARN("%s pid=%ld did not exit within %llu ms of SIGTERM; SIGKILL", c->name,
                         (long)c->pid, (unsigned long long)(SUP_KILL_GRACE_NS / 1000000ull));
                if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)
                    log_errno("kill(child, SIGKILL)");
                c->kill_stage = 2;
                c->sigkills++;
            } else if (c->kill_stage == 0 && !c->stop_requested) {
                if (c->eof && now - c->eof_ns >= SUP_EOF_GRACE_NS) {
                    LOG_WARN("%s pid=%ld alive %llu ms after heartbeat EOF (not supervisable); "
                             "SIGTERM",
                             c->name, (long)c->pid,
                             (unsigned long long)((now - c->eof_ns) / 1000000ull));
                    start_kill(c, now, "alive after heartbeat EOF");
                } else if (!c->eof && now - c->last_hb_ns >= SUP_HUNG_NS) {
                    LOG_WARN("%s pid=%ld hung: no heartbeat for %llu ms (limit %llu ms); SIGTERM",
                             c->name, (long)c->pid,
                             (unsigned long long)((now - c->last_hb_ns) / 1000000ull),
                             (unsigned long long)(SUP_HUNG_NS / 1000000ull));
                    start_kill(c, now, "hung");
                }
            }
            enum sup_state from = sup_policy_stable(&c->pol, c->spawned_ns, now);
            if (from == SUP_ST_FAILED_BACKOFF || from == SUP_ST_FAILED_CONFIG)
                LOG_INFO("%s RECOVERED: pid=%ld up %llu s after %s", c->name, (long)c->pid,
                         (unsigned long long)(SUP_STABLE_NS / SUP_SEC_NS), sup_state_name(from));
        } else if ((c->pol.state == SUP_ST_BACKOFF || c->pol.state == SUP_ST_FAILED_BACKOFF ||
                    c->pol.state == SUP_ST_FAILED_CONFIG) &&
                   now >= c->pol.next_start_ns) {
            start_child(s, c, now);
        }
    }
}

/* Milliseconds until the nearest deadline, at most SUP_POLL_MAX_MS. */
static int poll_timeout(const struct sup *s, uint64_t now)
{
    uint64_t next = now + SUP_POLL_MAX_MS * 1000000ull;
#define SUP_EARLIER(t) do { if ((t) < next) next = (t); } while (0)
    SUP_EARLIER(s->next_hb_line_ns);
    for (int i = 0; i < SUP_NCHILD; i++) {
        const struct child *c = &s->ch[i];
        if (c->pid > 0) {
            if (c->kill_stage == 1)
                SUP_EARLIER(c->kill_deadline_ns);
            else if (c->kill_stage == 0 && c->eof)
                SUP_EARLIER(c->eof_ns + SUP_EOF_GRACE_NS);
            else if (c->kill_stage == 0)
                SUP_EARLIER(c->last_hb_ns + SUP_HUNG_NS);
            if (!c->pol.stable_done)
                SUP_EARLIER(c->spawned_ns + SUP_STABLE_NS);
        } else if (c->pol.next_start_ns) {
            SUP_EARLIER(c->pol.next_start_ns);
        }
    }
#undef SUP_EARLIER
    if (next <= now)
        return 0;
    return (int)((next - now + 999999ull) / 1000000ull);
}

/* ----------------------------------------------------------- heartbeat */

static void log_heartbeat(struct sup *s, uint64_t now)
{
    struct sup_hb_child hc[SUP_NCHILD];
    char last[SUP_NCHILD][24];
    struct sup_hb_totals tot = {0};
    for (int i = 0; i < SUP_NCHILD; i++) {
        struct child *c = &s->ch[i];
        fmt_last(c, last[i], sizeof last[i]);
        hc[i] = (struct sup_hb_child){.name = c->name,
                                      .pid = (long)c->pid,
                                      .state = c->pol.state,
                                      .restarts = restarts(c),
                                      .deaths = c->deaths,
                                      .hung = c->hung_kills,
                                      .last_exit = last[i],
                                      .rss_kb = -1,
                                      .cpu_ticks = -1};
        if (c->pid > 0) {
            long r = sup_proc_rss_kb(c->pid);
            int e = errno;
            long long t = sup_proc_cpu_ticks(c->pid);
            if (t < 0)
                e = errno;
            if ((r < 0 || t < 0) && e != c->proc_errno) { /* once per errno */
                c->proc_errno = e;
                errno = e;
                log_errno("read /proc/<child> for the heartbeat line");
            }
            hc[i].rss_kb = r;
            hc[i].cpu_ticks = t;
        }
        tot.deaths += c->deaths;
        tot.restarts += restarts(c);
        tot.hung += c->hung_kills;
        tot.sigkills += c->sigkills;
    }
    tot.uptime_s = (now - s->start_ns) / SUP_SEC_NS;
    tot.sup_pid = (long)s->pid;
    tot.sup_rss_kb = sup_proc_rss_kb(s->pid);
    static char line[SUP_HB_LINE_MAX];
    if (sup_hb_line_fmt(line, sizeof line, &tot, hc, SUP_NCHILD) != 0) {
        if (s->hb_lines_cut++ == 0)
            LOG_WARN("heartbeat line cut: a field did not fit its buffer (SUP_HB_CHILD_MAX / "
                     "SUP_HB_LINE_MAX); counted in hb_lines_cut, further cuts not logged");
    }
    LOG_INFO("%s", line);

    static char st[SUP_STATUS_MAX];
    if (sup_read_file(s->status_path, st, sizeof st) < 0) {
        LOG_INFO("heartbeat: hub_status=missing (%s)", strerror(errno));
        return;
    }
    static const char *const keys[] = {
        "sensor.SOIL.state",    "sensor.SOIL.records",    "sensor.SOIL.stale",
        "sensor.CLIMATE.state", "sensor.CLIMATE.records", "sensor.CLIMATE.stale",
        "sensor.LIGHT.state",   "sensor.LIGHT.records",   "sensor.LIGHT.stale",
        "store.state",          "store.records_appended", "store.records_dropped_store_down",
        "store.degraded_events"};
    enum { NK = sizeof keys / sizeof keys[0] };
    char v[NK][32];
    for (int k = 0; k < NK; k++)
        if (sup_kv_get(st, keys[k], v[k], sizeof v[k]) != 0)
            snprintf(v[k], sizeof v[k], "-");
    char ts[32];
    long long age_ms = -1;
    uint64_t t = 0, real = now_ns(CLOCK_REALTIME);
    if (sup_kv_get(st, "timestamp_ns", ts, sizeof ts) == 0 && parse_u64(ts, UINT64_MAX, &t) == 0)
        age_ms = real > t ? (long long)((real - t) / 1000000ull) : 0;
    LOG_INFO("heartbeat: hub_status age_ms=%lld SOIL=%s records=%s stale=%s | CLIMATE=%s "
             "records=%s stale=%s | LIGHT=%s records=%s stale=%s | store=%s appended=%s "
             "dropped_store_down=%s degraded_events=%s",
             age_ms, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11],
             v[12]);
}

/* ------------------------------------------------------------ the loop */

/* Drain the signalfd. Returns the stop signal (SIGTERM/SIGINT) or 0;
 * reaps on SIGCHLD. */
static int read_signals(struct sup *s)
{
    int stop = 0;
    struct signalfd_siginfo si;
    ssize_t n;
    while ((n = read(s->sfd, &si, sizeof si)) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGCHLD)
            reap_all(s);
        else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
            stop = (int)si.ssi_signo;
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR)
        log_errno("read(signalfd)");
    return stop;
}

/* Returns the exit code; *why names the reason. */
static int run(struct sup *s, const char **why)
{
    struct pollfd pfd[SUP_NCHILD + 1];
    struct child *who[SUP_NCHILD + 1];
    for (;;) {
        uint64_t now = mono();
        check_timers(s, now);
        if (now >= s->next_hb_line_ns) {
            log_heartbeat(s, now);
            s->next_hb_line_ns += (uint64_t)s->hb_sec * SUP_SEC_NS;
            if (s->next_hb_line_ns <= now)
                s->next_hb_line_ns = now + (uint64_t)s->hb_sec * SUP_SEC_NS;
        }
        /* heartbeat pipes first, so an EOF is read before the SIGCHLD of
         * the same death */
        int np = 0;
        for (int i = 0; i < SUP_NCHILD; i++) {
            if (s->ch[i].hb_fd < 0)
                continue;
            pfd[np] = (struct pollfd){.fd = s->ch[i].hb_fd, .events = POLLIN};
            who[np++] = &s->ch[i];
        }
        pfd[np] = (struct pollfd){.fd = s->sfd, .events = POLLIN};
        who[np++] = NULL;
        int r = poll(pfd, (nfds_t)np, poll_timeout(s, now));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            log_errno("poll");
            *why = "poll failure";
            return SUP_EXIT_FAILURE;
        }
        now = mono();
        int stop = 0;
        for (int i = 0; i < np && r > 0; i++) {
            if (!pfd[i].revents)
                continue;
            if (who[i] == NULL)
                stop = read_signals(s);
            else if (who[i]->hb_fd == pfd[i].fd)
                on_heartbeat(who[i], now);
        }
        reap_all(s); /* safety net: a coalesced or missed SIGCHLD */
        if (stop) {
            *why = stop == SIGTERM ? "SIGTERM" : "SIGINT";
            return SUP_EXIT_OK;
        }
    }
}

/* SIGTERM every running child of this kind, wait up to SUP_STOP_GRACE_NS,
 * SIGKILL the stragglers, wait again. */
static void stop_kind(struct sup *s, enum sup_kind kind)
{
    int any = 0;
    for (int i = 0; i < SUP_NCHILD; i++) {
        struct child *c = &s->ch[i];
        if (c->kind != kind || c->pid <= 0)
            continue;
        c->stop_requested = 1;
        LOG_INFO("stopping %s pid=%ld: SIGTERM", c->name, (long)c->pid);
        if (kill(c->pid, SIGTERM) != 0 && errno != ESRCH)
            log_errno("kill(child, SIGTERM)");
        any = 1;
    }
    if (!any)
        return;
    uint64_t deadline = mono() + SUP_STOP_GRACE_NS;
    int killed = 0;
    for (;;) {
        reap_all(s);
        int left = 0;
        for (int i = 0; i < SUP_NCHILD; i++)
            left += s->ch[i].kind == kind && s->ch[i].pid > 0;
        if (!left)
            return;
        uint64_t now = mono();
        if (now >= deadline) {
            if (killed) {
                LOG_ERROR("%d child(ren) still not reaped %llu s after SIGKILL; giving up", left,
                          (unsigned long long)(SUP_STOP_GRACE_NS / SUP_SEC_NS));
                return;
            }
            for (int i = 0; i < SUP_NCHILD; i++) {
                struct child *c = &s->ch[i];
                if (c->kind != kind || c->pid <= 0)
                    continue;
                LOG_WARN("%s pid=%ld did not stop within %llu s of SIGTERM; SIGKILL", c->name,
                         (long)c->pid, (unsigned long long)(SUP_STOP_GRACE_NS / SUP_SEC_NS));
                if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)
                    log_errno("kill(child, SIGKILL)");
                c->sigkills++;
            }
            killed = 1;
            deadline = now + SUP_STOP_GRACE_NS;
        }
        struct pollfd p = {.fd = s->sfd, .events = POLLIN};
        if (poll(&p, 1, 100) < 0 && errno != EINTR)
            log_errno("poll(shutdown)");
        if (p.revents)
            (void)read_signals(s); /* a second SIGTERM changes nothing */
    }
}

static void shutdown_all(struct sup *s, const char *why)
{
    LOG_INFO("stopping (%s): sensors first, then the hub (it flushes the store last)", why);
    stop_kind(s, SUP_KIND_SENSOR);
    stop_kind(s, SUP_KIND_HUB);
    uint64_t spawns = 0, rs = 0, deaths = 0, hung = 0, kills = 0;
    char per[SUP_NCHILD][64];
    for (int i = 0; i < SUP_NCHILD; i++) {
        struct child *c = &s->ch[i];
        char last[24];
        fmt_last(c, last, sizeof last);
        snprintf(per[i], sizeof per[i], "%s=%s last_exit=%s", c->name,
                 sup_state_name(c->pol.state), last);
        spawns += c->spawns;
        rs += restarts(c);
        deaths += c->deaths;
        hung += c->hung_kills;
        kills += c->sigkills;
    }
    LOG_INFO("orderly shutdown (%s): uptime_s=%llu spawns=%llu restarts=%llu deaths=%llu "
             "hung_kills=%llu sigkills=%llu unknown_reaped=%llu hb_lines_cut=%llu | %s | %s | "
             "%s | %s",
             why, (unsigned long long)((mono() - s->start_ns) / SUP_SEC_NS),
             (unsigned long long)spawns, (unsigned long long)rs,
             (unsigned long long)deaths, (unsigned long long)hung, (unsigned long long)kills,
             (unsigned long long)s->unknown_reaped, (unsigned long long)s->hb_lines_cut, per[0],
             per[1], per[2], per[3]);
}

/* ---------------------------------------------------------------- setup */

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s (--new-run | --continue) [--scenario NAME] [--seed N] [--speed N] "
            "[--hours N]\n"
            "  --new-run        start a new run: write sim.conf and events.txt (refused if the\n"
            "                   run dir already holds a run)\n"
            "  --continue       continue the run in GH_RUN_DIR; sim.conf and events.txt are kept\n"
            "  --scenario NAME  simulated scenario (default normal)\n"
            "  --seed N         simulator seed (default 0)\n"
            "  --speed N        simulated seconds per wall second, 1..%u (default 1)\n"
            "  --hours N        planned wall-clock duration (default %u); speed x duration must\n"
            "                   stay below %llu simulated days\n"
            "  env GH_RUN_DIR            run directory (default ./run)\n"
            "  env GH_SUP_HEARTBEAT_SEC  heartbeat log interval, 1..%u (default %u)\n"
            "  env GH_SUP_BIN_DIR        directory of gh_hub and gh_sensor (default: this "
            "binary's)\n",
            prog, SIMCONF_SPEED_MAX, SUP_HOURS_DEFAULT, SUP_SIM_MARGIN_DAYS,
            SUP_HEARTBEAT_SEC_MAX, SUP_HEARTBEAT_SEC_DEFAULT);
}

struct opts {
    int new_run, cont;
    const char *scenario;
    int have_seed, have_speed;
    uint64_t seed, speed, hours;
};

static int parse_opts(int argc, char **argv, struct opts *o)
{
    memset(o, 0, sizeof *o);
    o->speed = 1;
    o->hours = SUP_HOURS_DEFAULT;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--new-run") == 0) {
            o->new_run = 1;
        } else if (strcmp(a, "--continue") == 0) {
            o->cont = 1;
        } else if (strcmp(a, "--scenario") == 0 && v) {
            o->scenario = v;
            i++;
        } else if (strcmp(a, "--seed") == 0 && v) {
            if (parse_u64(v, UINT64_MAX, &o->seed) != 0)
                return -1;
            o->have_seed = 1;
            i++;
        } else if (strcmp(a, "--speed") == 0 && v) {
            if (parse_u64(v, SIMCONF_SPEED_MAX, &o->speed) != 0 || o->speed == 0)
                return -1;
            o->have_speed = 1;
            i++;
        } else if (strcmp(a, "--hours") == 0 && v) {
            if (parse_u64(v, SUP_HOURS_MAX, &o->hours) != 0 || o->hours == 0)
                return -1;
            i++;
        } else {
            return -1;
        }
    }
    if (o->new_run == o->cont) /* exactly one */
        return -1;
    if (o->scenario) {
        enum sim_scenario sc;
        if (sim_scenario_lookup(o->scenario, &sc) != 0 ||
            strlen(o->scenario) > SIMCONF_SCENARIO_MAX)
            return -1;
    }
    return 0;
}

static int path_exists(const char *path, int *err)
{
    struct stat sb;
    if (lstat(path, &sb) == 0)
        return 1;
    if (errno != ENOENT) {
        *err = errno;
        return -1;
    }
    return 0;
}

/* 1 if dir exists and holds anything, 0 if absent or empty, -1 error. */
static int dir_nonempty(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return errno == ENOENT ? 0 : -1;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            found = 1;
            break;
        }
    if (closedir(d) != 0)
        log_errno("closedir(data)");
    return found;
}

static int make_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST)
        return 0;
    char what[SUP_PATH_MAX + 32];
    snprintf(what, sizeof what, "mkdir(%s)", path);
    log_errno(what);
    return -1;
}

/* --new-run: refuse a used run dir, then write sim.conf and events.txt
 * (both before any child exists). */
static int setup_new_run(struct sup *s, const struct opts *o)
{
    char p[SUP_PATH_MAX + 32];
    const char *names[] = {"sim.conf", EVFILE_NAME};
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "%s/%s", s->run_dir, names[i]);
        int err = 0, ex = path_exists(p, &err);
        if (ex != 0) {
            if (ex < 0) {
                errno = err;
                log_errno("lstat(run dir file)");
            }
            LOG_ERROR("refusing --new-run: %s already exists (this run dir holds a run); use "
                      "--continue or a fresh GH_RUN_DIR",
                      p);
            return SUP_EXIT_CONFIG;
        }
    }
    snprintf(p, sizeof p, "%s/data", s->run_dir);
    int ne = dir_nonempty(p);
    if (ne != 0) {
        if (ne < 0)
            log_errno("opendir(data)");
        LOG_ERROR("refusing --new-run: %s is not empty (old store data must not mix with a new "
                  "run); use --continue or a fresh GH_RUN_DIR",
                  p);
        return SUP_EXIT_CONFIG;
    }
    if (!sup_speed_margin_ok((uint32_t)o->speed, o->hours, 0)) {
        LOG_ERROR("refusing the run: speed %llu x %llu h = %.1f simulated days reaches the %llu-day "
                  "margin (the simulated timeline ends at 400 days; workers exit 3 there)",
                  (unsigned long long)o->speed, (unsigned long long)o->hours,
                  (double)o->speed * (double)o->hours / 24.0, SUP_SIM_MARGIN_DAYS);
        return SUP_EXIT_CONFIG;
    }
    struct simconf *c = &s->conf;
    simconf_defaults(c);
    c->backend = GH_BACKEND_SIM;
    snprintf(c->scenario, sizeof c->scenario, "%s", o->scenario ? o->scenario : "normal");
    c->seed = o->seed;
    c->speed = (uint32_t)o->speed;
    if (simconf_local_boot_id(c->boot_id, sizeof c->boot_id) != 0) {
        LOG_ERROR("cannot read this machine's boot id (/proc/sys/kernel/random/boot_id); a "
                  "sim.conf without it could not be checked after a reboot");
        return SUP_EXIT_FAILURE;
    }
    uint64_t m = mono(), r = now_ns(CLOCK_REALTIME);
    if (m == 0 || r == 0)
        return SUP_EXIT_FAILURE;
    c->epoch_mono_ns = m + SUP_EPOCH_AHEAD_NS;
    c->epoch_real_ns = r + SUP_EPOCH_AHEAD_NS;
    const char *bad = simconf_check(c);
    if (bad) {
        LOG_ERROR("configuration error: %s", bad);
        return SUP_EXIT_CONFIG;
    }
    if (make_dir(p) != 0) /* data/ (the hub's store creates it too) */
        return SUP_EXIT_FAILURE;
    snprintf(p, sizeof p, "%s/sim.conf", s->run_dir);
    if (simconf_write_atomic(p, c) != 0) {
        LOG_ERROR("cannot write %s", p);
        return SUP_EXIT_FAILURE;
    }
    snprintf(p, sizeof p, "%s/%s", s->run_dir, EVFILE_NAME);
    if (evfile_create(p) != 0) {
        LOG_ERROR("cannot create %s", p);
        return SUP_EXIT_FAILURE;
    }
    return 0;
}

/* --continue: keep sim.conf and events.txt exactly as they are. */
static int setup_continue(struct sup *s, const struct opts *o)
{
    char p[SUP_PATH_MAX + 32], q[SUP_PATH_MAX + 32];
    struct stat sc, se;
    snprintf(p, sizeof p, "%s/sim.conf", s->run_dir);
    snprintf(q, sizeof q, "%s/%s", s->run_dir, EVFILE_NAME);
    if (stat(p, &sc) != 0 || stat(q, &se) != 0) {
        log_errno("stat(sim.conf / events.txt)");
        LOG_ERROR("refusing --continue: %s and %s must both exist (they are never recreated "
                  "during a run); use --new-run with a fresh GH_RUN_DIR",
                  p, q);
        return SUP_EXIT_CONFIG;
    }
    char err[256];
    if (simconf_load(p, &s->conf, err, sizeof err) != 0) {
        LOG_ERROR("refusing --continue: cannot use %s: %s", p, err);
        return SUP_EXIT_CONFIG;
    }
    char boot[SIMCONF_BOOT_ID_LEN + 1];
    if (simconf_local_boot_id(boot, sizeof boot) != 0) {
        LOG_ERROR("refusing --continue: cannot read this machine's boot id");
        return SUP_EXIT_CONFIG;
    }
    if (s->conf.boot_id[0] == '\0' || strcmp(boot, s->conf.boot_id) != 0) {
        LOG_ERROR("refusing --continue: sim.conf boot_id '%s' is not this boot's (%s); its "
                  "CLOCK_MONOTONIC epoch means nothing after a reboot: start a new run",
                  s->conf.boot_id, boot);
        return SUP_EXIT_CONFIG;
    }
    if ((o->scenario && strcmp(o->scenario, s->conf.scenario) != 0) ||
        (o->have_seed && o->seed != s->conf.seed) ||
        (o->have_speed && o->speed != s->conf.speed)) {
        LOG_ERROR("refusing --continue: --scenario/--seed/--speed differ from sim.conf "
                  "(scenario=%s seed=%llu speed=%u); a run keeps its configuration",
                  s->conf.scenario, (unsigned long long)s->conf.seed, s->conf.speed);
        return SUP_EXIT_CONFIG;
    }
    uint64_t m = mono();
    uint64_t elapsed = m > s->conf.epoch_mono_ns ? (m - s->conf.epoch_mono_ns) / SUP_SEC_NS : 0;
    if (!sup_speed_margin_ok(s->conf.speed, s->hours, elapsed)) {
        LOG_ERROR("refusing --continue: speed %u x (%llu s elapsed + %u h planned) reaches the "
                  "%llu-day margin of the simulated timeline",
                  s->conf.speed, (unsigned long long)elapsed, s->hours, SUP_SIM_MARGIN_DAYS);
        return SUP_EXIT_CONFIG;
    }
    snprintf(p, sizeof p, "%s/data", s->run_dir);
    if (make_dir(p) != 0)
        return SUP_EXIT_FAILURE;
    LOG_INFO("continuing the run: kept sim.conf (inode %llu) and %s (inode %llu, %lld bytes); "
             "%llu s since sim t = 0",
             (unsigned long long)sc.st_ino, EVFILE_NAME, (unsigned long long)se.st_ino,
             (long long)se.st_size, (unsigned long long)elapsed);
    return 0;
}

/* Child binaries: $GH_SUP_BIN_DIR, else this executable's directory. */
static int find_bins(struct sup *s)
{
    const char *d = getenv("GH_SUP_BIN_DIR");
    if (d && *d) {
        if (strlen(d) >= sizeof s->bin_dir) {
            LOG_ERROR("configuration error: GH_SUP_BIN_DIR too long");
            return -1;
        }
        snprintf(s->bin_dir, sizeof s->bin_dir, "%s", d);
    } else {
        ssize_t n = readlink("/proc/self/exe", s->bin_dir, sizeof s->bin_dir - 1);
        if (n < 0) {
            log_errno("readlink(/proc/self/exe)");
            return -1;
        }
        if ((size_t)n >= sizeof s->bin_dir - 1) {
            LOG_ERROR("configuration error: executable path too long");
            return -1;
        }
        s->bin_dir[n] = '\0';
        char *slash = strrchr(s->bin_dir, '/');
        if (!slash) {
            LOG_ERROR("configuration error: cannot find this executable's directory");
            return -1;
        }
        *slash = '\0';
    }
    snprintf(s->hub_bin, sizeof s->hub_bin, "%s/gh_hub", s->bin_dir);
    snprintf(s->sensor_bin, sizeof s->sensor_bin, "%s/gh_sensor", s->bin_dir);
    if (access(s->hub_bin, X_OK) != 0 || access(s->sensor_bin, X_OK) != 0) {
        log_errno("access(child binary)");
        LOG_ERROR("configuration error: %s or %s is not executable", s->hub_bin, s->sensor_bin);
        return -1;
    }
    return 0;
}

/* The children's environment: ours, with GH_HEARTBEAT_FD=3. Built once,
 * before any fork (the child must not allocate). */
static int build_envp(struct sup *s)
{
    snprintf(hb_env, sizeof hb_env, "GH_HEARTBEAT_FD=%d", SUP_HB_FD);
    size_t n = 0;
    for (char **e = environ; *e; e++)
        n++;
    s->envp = malloc((n + 2) * sizeof *s->envp);
    if (!s->envp) {
        LOG_ERROR("out of memory building the child environment (%zu entries)", n + 2);
        return -1;
    }
    size_t k = 0;
    for (char **e = environ; *e; e++)
        if (strncmp(*e, "GH_HEARTBEAT_FD=", 16) != 0)
            s->envp[k++] = *e;
    s->envp[k++] = hb_env;
    s->envp[k] = NULL;
    return 0;
}

static void init_children(struct sup *s)
{
    static const char *const names[SUP_NCHILD] = {"hub", "SOIL", "CLIMATE", "LIGHT"};
    static const char *const logs[SUP_NCHILD] = {"hub", "sensor-soil", "sensor-climate",
                                                 "sensor-light"};
    char *args[SUP_NCHILD] = {NULL, a_soil, a_climate, a_light};
    for (int i = 0; i < SUP_NCHILD; i++) {
        struct child *c = &s->ch[i];
        memset(c, 0, sizeof *c);
        c->name = names[i];
        c->log_name = logs[i];
        c->kind = i == 0 ? SUP_KIND_HUB : SUP_KIND_SENSOR;
        c->argv[0] = i == 0 ? a_hub : a_sensor;
        c->argv[1] = args[i];
        c->argv[2] = NULL;
        c->hb_fd = -1;
        sup_policy_init(&c->pol);
    }
}

static int body(struct sup *s, int argc, char **argv)
{
    const char *prog = (argc > 0 && argv && argv[0]) ? argv[0] : "gh_supervisor";
    struct opts o;
    if (parse_opts(argc, argv, &o) != 0) {
        usage(prog);
        return SUP_EXIT_CONFIG;
    }
    s->hours = (uint32_t)o.hours;
    const char *hb = getenv("GH_SUP_HEARTBEAT_SEC");
    uint64_t hbv = SUP_HEARTBEAT_SEC_DEFAULT;
    if (hb && *hb && (parse_u64(hb, SUP_HEARTBEAT_SEC_MAX, &hbv) != 0 || hbv == 0)) {
        fprintf(stderr, "%s: GH_SUP_HEARTBEAT_SEC must be plain decimal 1..%u\n", prog,
                SUP_HEARTBEAT_SEC_MAX);
        return SUP_EXIT_CONFIG;
    }
    s->hb_sec = (uint32_t)hbv;
    const char *run_dir = getenv("GH_RUN_DIR");
    if (!run_dir || !*run_dir)
        run_dir = "./run";
    if (strlen(run_dir) + sizeof "/hub.sock" > SUP_SOCK_PATH_MAX) {
        fprintf(stderr, "%s: GH_RUN_DIR is too long for the hub socket path (limit %zu bytes)\n",
                prog, (size_t)SUP_SOCK_PATH_MAX - sizeof "/hub.sock");
        return SUP_EXIT_CONFIG;
    }
    snprintf(s->run_dir, sizeof s->run_dir, "%s", run_dir);
    snprintf(s->sock_path, sizeof s->sock_path, "%s/hub.sock", run_dir);
    snprintf(s->status_path, sizeof s->status_path, "%s/status", run_dir);

    /* run dir and logs/ first, so everything after this is in the log */
    char p[SUP_PATH_MAX + 32];
    if (mkdir(run_dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir(%s): %s\n", prog, run_dir, strerror(errno));
        return SUP_EXIT_FAILURE;
    }
    snprintf(p, sizeof p, "%s/logs", run_dir);
    int mkdir_errno = (mkdir(p, 0755) != 0 && errno != EEXIST) ? errno : 0;
    snprintf(p, sizeof p, "%s/logs/supervisor.log", run_dir);
    log_init("supervisor", p); /* on failure it reports and logs to stderr only */
    log_set_label(gh_backend_name(GH_BACKEND_SIM)); /* the only backend it runs */
    if (mkdir_errno) {
        errno = mkdir_errno;
        log_errno("mkdir(logs)");
    }

    /* One supervisor per run dir: the lock is held for the whole run.
     * O_CLOEXEC, and every child closes it anyway (sup_spawn). */
    snprintf(p, sizeof p, "%s/supervisor.lock", run_dir);
    s->lock_fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (s->lock_fd < 0) {
        log_errno("open(supervisor.lock)");
        return SUP_EXIT_FAILURE;
    }
    if (flock(s->lock_fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK)
            LOG_ERROR("another supervisor holds %s; refusing to start (one supervisor per run "
                      "dir)",
                      p);
        else
            log_errno("flock(supervisor.lock)");
        return SUP_EXIT_FAILURE;
    }
    if (find_bins(s) != 0)
        return SUP_EXIT_CONFIG;

    s->mode_continue = o.cont;
    int rc = o.cont ? setup_continue(s, &o) : setup_new_run(s, &o);
    if (rc != 0)
        return rc;
    /* From here on the label comes from the run's own sim.conf. */
    log_set_label(gh_backend_name(s->conf.backend));

    if (setenv("GH_RUN_DIR", run_dir, 1) != 0) {
        log_errno("setenv(GH_RUN_DIR)");
        return SUP_EXIT_FAILURE;
    }
    if (build_envp(s) != 0)
        return SUP_EXIT_FAILURE;
    struct rlimit rl;
    s->max_fd = 65536;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
        rl.rlim_cur < (rlim_t)s->max_fd)
        s->max_fd = (int)rl.rlim_cur;

    LOG_INFO("startup: gh_supervisor %s git=%s pid=%ld run_dir=%s backend=%s scenario=%s "
             "seed=%llu speed=%u hours=%u mode=%s epoch_mono_ns=%llu epoch_real_ns=%llu "
             "boot_id=%s heartbeat_sec=%u bin_dir=%s",
             SUP_VERSION, GH_GIT_HASH, (long)s->pid, run_dir, gh_backend_name(s->conf.backend),
             s->conf.scenario, (unsigned long long)s->conf.seed, s->conf.speed, s->hours,
             o.cont ? "continue" : "new-run", (unsigned long long)s->conf.epoch_mono_ns,
             (unsigned long long)s->conf.epoch_real_ns, s->conf.boot_id, s->hb_sec, s->bin_dir);
    LOG_INFO("policy: hung after %llu ms without a heartbeat byte (SIGTERM, SIGKILL after %llu "
             "ms); restart backoff %llu..%llu ms; more than %u deaths in %llu s -> FAILED-BACKOFF "
             "(retry every %llu s); exit 2 -> FAILED-CONFIG (retry every %llu s); exit 3 -> "
             "never restarted",
             (unsigned long long)(SUP_HUNG_NS / 1000000ull),
             (unsigned long long)(SUP_KILL_GRACE_NS / 1000000ull), SUP_BACKOFF_MIN_MS,
             SUP_BACKOFF_MAX_MS, SUP_STORM_DEATHS,
             (unsigned long long)(SUP_STORM_WINDOW_NS / SUP_SEC_NS),
             (unsigned long long)(SUP_FAILED_BACKOFF_RETRY_NS / SUP_SEC_NS),
             (unsigned long long)(SUP_FAILED_CONFIG_RETRY_NS / SUP_SEC_NS));

    init_children(s);
    uint64_t now = mono();
    s->next_hb_line_ns = now + (uint64_t)s->hb_sec * SUP_SEC_NS;
    for (int i = 0; i < SUP_NCHILD; i++) /* hub first */
        start_child(s, &s->ch[i], now);

    const char *why = "?";
    rc = run(s, &why);
    shutdown_all(s, why);
    for (int i = 0; i < SUP_NCHILD; i++)
        if (s->ch[i].hb_fd >= 0) {
            if (close(s->ch[i].hb_fd) != 0)
                log_errno("close(heartbeat read end)");
            s->ch[i].hb_fd = -1;
        }
    return rc;
}

int supervisor_main(int argc, char **argv)
{
    /* Signals first: SIGCHLD, SIGTERM and SIGINT stay blocked and are read
     * from a signalfd in the poll loop, so a stop during startup is handled
     * by the first poll. SIGPIPE must never kill the supervisor; SIGHUP is
     * ignored (a closed terminal does not end a soak run). Children get a
     * clean mask and default dispositions back before exec (sup_spawn). */
    struct sup *s = &g_sup;
    memset(s, 0, sizeof *s);
    s->sfd = -1;
    s->lock_fd = -1;
    s->pid = getpid();
    for (int i = 0; i < SUP_NCHILD; i++)
        s->ch[i].hb_fd = -1;
    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    if (sigprocmask(SIG_BLOCK, &block, NULL) != 0 || sigaction(SIGPIPE, &ign, NULL) != 0 ||
        sigaction(SIGHUP, &ign, NULL) != 0) {
        perror("gh_supervisor: sigprocmask/sigaction");
        return SUP_EXIT_FAILURE;
    }
    s->sfd = signalfd(-1, &block, SFD_NONBLOCK | SFD_CLOEXEC);
    if (s->sfd < 0) {
        perror("gh_supervisor: signalfd");
        return SUP_EXIT_FAILURE;
    }
    s->start_ns = mono();
    int rc = body(s, argc, argv);
    if (close(s->sfd) != 0)
        log_errno("close(signalfd)");
    s->sfd = -1;
    if (s->lock_fd >= 0 && close(s->lock_fd) != 0)
        log_errno("close(supervisor.lock)");
    s->lock_fd = -1;
    free(s->envp);
    s->envp = NULL;
    log_close();
    return rc;
}
