/* supervisor.h - the supervisor process (gh_supervisor), Mechanism E.
 * Owner: Awwad (src/supervisor). Contract: docs/CONTRACT.md §3, §5.
 *
 * The supervisor creates the run directory, writes sim.conf and events.txt
 * once per run (before any child exists), starts gh_hub and the three
 * gh_sensor workers with fork + exec, watches each child's heartbeat pipe,
 * reaps them, restarts the ones that died or hung, and logs the evidence the
 * soak test needs. It never opens the store (§5 single-writer rule).
 *
 * The parts are split so the restart policy is pure (no system calls, time
 * passed in) and unit-testable:
 *   sup_policy.c   exit classification, backoff, restart-storm limit, speed margin
 *   sup_spawn.c    pipe2 + fork + child fd hygiene + execve
 *   sup_proc.c     /proc readers (RSS, CPU ticks) and the hub status file
 *   sup_hbline.c   the heartbeat line's text, with truncation detection
 *   supervisor.c   the process: options, run dir, signals, poll loop, shutdown */
#ifndef GH_SUPERVISOR_H
#define GH_SUPERVISOR_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define SUP_VERSION "0.3.0 (M3)"

#define SUP_SEC_NS 1000000000ull
#define SUP_HB_FD 3                                /* heartbeat write end in a child  */
#define SUP_HUNG_NS (5ull * SUP_SEC_NS)            /* no heartbeat byte -> hung       */
#define SUP_KILL_GRACE_NS (2ull * SUP_SEC_NS)      /* hung: SIGTERM, then SIGKILL     */
#define SUP_EOF_GRACE_NS (2ull * SUP_SEC_NS)       /* EOF but not reaped -> hung      */
#define SUP_STOP_GRACE_NS (5ull * SUP_SEC_NS)      /* shutdown: SIGTERM, then SIGKILL */
#define SUP_BACKOFF_MIN_MS 1000ull
#define SUP_BACKOFF_MAX_MS 60000ull
#define SUP_STORM_DEATHS 5u                        /* MORE than this many deaths ...  */
#define SUP_STORM_WINDOW_NS (120ull * SUP_SEC_NS)  /* ... within this -> FAILED-BACKOFF */
#define SUP_FAILED_BACKOFF_RETRY_NS (60ull * SUP_SEC_NS)
#define SUP_FAILED_CONFIG_RETRY_NS (300ull * SUP_SEC_NS)
#define SUP_STABLE_NS (60ull * SUP_SEC_NS)         /* up this long: backoff resets    */
#define SUP_EPOCH_AHEAD_NS (3ull * SUP_SEC_NS)     /* new run: sim t = 0 this far ahead */
#define SUP_SIM_MARGIN_DAYS 390ull                 /* sim timeline ends at 400 days   */
#define SUP_HOURS_DEFAULT 72u
#define SUP_HOURS_MAX 100000u
#define SUP_HEARTBEAT_SEC_DEFAULT 60u
#define SUP_HEARTBEAT_SEC_MAX 3600u

enum sup_exit {
    SUP_EXIT_OK = 0,      /* orderly shutdown                                 */
    SUP_EXIT_FAILURE = 1, /* runtime failure (incl. another supervisor's lock) */
    SUP_EXIT_CONFIG = 2   /* bad options/env, refused run (margin, --continue) */
};

enum sup_kind { SUP_KIND_HUB = 0, SUP_KIND_SENSOR = 1 };

/* Lifecycle of one child slot. */
enum sup_state {
    SUP_ST_IDLE = 0,       /* never started                                  */
    SUP_ST_RUNNING,        /* a process exists                               */
    SUP_ST_BACKOFF,        /* died; restart at next_start_ns                 */
    SUP_ST_FAILED_BACKOFF, /* restart storm; retry every 60 s                */
    SUP_ST_FAILED_CONFIG,  /* exit 2; retry at most every 300 s              */
    SUP_ST_DONE,           /* exit 3: simulated timeline exhausted; never restarted */
    SUP_ST_STOPPED         /* stopped by the supervisor (shutdown)           */
};

/* How a child's end is handled. */
enum sup_outcome {
    SUP_OUT_STOPPED = 0, /* the supervisor asked it to stop (shutdown)      */
    SUP_OUT_CONFIG,      /* exit 2                                          */
    SUP_OUT_DONE,        /* exit 3 from a sensor                            */
    SUP_OUT_DEATH        /* anything else: exit 0/1/127, any signal, hung   */
};

/* Restart policy state of one child. Pure: time is passed in. */
struct sup_policy {
    enum sup_state state;
    enum sup_state recovering_from; /* FAILED_* the current run started from, else IDLE */
    uint64_t backoff_ms;            /* delay before the next restart after a death      */
    uint64_t next_start_ns;         /* BACKOFF / FAILED_*: when to start again          */
    uint64_t deaths[SUP_STORM_DEATHS + 1]; /* ring of the newest death times            */
    unsigned ndeaths;               /* entries in the ring (<= SUP_STORM_DEATHS + 1)    */
    unsigned head;                  /* next ring slot to write                          */
    int stable_done;                /* the current run already passed SUP_STABLE_NS     */
};

/* What sup_policy_end decided, for the log. */
struct sup_decision {
    enum sup_state state;    /* new state                                       */
    uint64_t delay_ms;       /* until the next start (0 = never)                */
    int entered;             /* state is FAILED_* and was not before            */
    unsigned window_deaths;  /* deaths in the ring (storm check)                */
    uint64_t window_ms;      /* time from the oldest to the newest of those     */
};

void sup_policy_init(struct sup_policy *p);

/* Classify a child's end. exited: 1 = exit(code), 0 = killed by a signal.
 * requested: the supervisor asked it to stop (shutdown), not a hung kill. */
enum sup_outcome sup_classify(enum sup_kind kind, int exited, int code, int requested);

/* A process was started at now. */
void sup_policy_started(struct sup_policy *p, uint64_t now_ns);

/* The process ended with outcome o at now: next state and start time. */
struct sup_decision sup_policy_end(struct sup_policy *p, enum sup_outcome o, uint64_t now_ns);

/* Called while RUNNING. Once the current process has been up SUP_STABLE_NS,
 * the backoff resets to SUP_BACKOFF_MIN_MS and the death ring is cleared.
 * Returns the FAILED_* state the run recovered from (log "RECOVERED"), or
 * SUP_ST_IDLE (nothing to report). Acts once per process. */
enum sup_state sup_policy_stable(struct sup_policy *p, uint64_t started_ns, uint64_t now_ns);

/* 1 if a run of `hours` more wall-clock hours at `speed`, already
 * elapsed_s wall seconds past sim t = 0, stays below SUP_SIM_MARGIN_DAYS
 * simulated days; 0 if it would reach them. */
int sup_speed_margin_ok(uint32_t speed, uint64_t hours, uint64_t elapsed_s);

/* "RUNNING", "BACKOFF", "FAILED-BACKOFF", ... */
const char *sup_state_name(enum sup_state s);

/* ----------------------------------------------------------- sup_hbline.c */

/* The first heartbeat line, as pure formatting (no I/O), so a test can
 * check that a worst-case line is never cut. Worst case: ~220 bytes per
 * child (u64 counters, FAILED-BACKOFF, code=-2147483648, long rss/cpu), so
 * 320 leaves room; 4 children + ~230 bytes of totals stay below
 * SUP_HB_LINE_MAX, which stays below log.h's LOG_LINE_MAX. */
#define SUP_HB_CHILD_MAX 320  /* one child's part of the line          */
#define SUP_HB_LINE_MAX 1536  /* the whole message, without log prefix */

struct sup_hb_child {
    const char *name;      /* "hub", "SOIL", ...                            */
    long pid;              /* <= 0: no process; pid, rss and cpu print "-"  */
    enum sup_state state;
    uint64_t restarts, deaths, hung;
    const char *last_exit; /* "-", "code=N" or "sig=N"                      */
    long rss_kb;           /* -1 if /proc could not be read                 */
    long long cpu_ticks;   /* -1 likewise                                   */
};

struct sup_hb_totals {
    uint64_t uptime_s;
    long sup_pid, sup_rss_kb;
    uint64_t deaths, restarts, hung, sigkills;
};

/* One child: "<name> pid=.. alive=.. state=.. restarts=.. deaths=.. hung=..
 * last_exit=.. rss_kb=.. cpu_ticks=..". cap >= 1. 0, or -1 if it was cut
 * (out then holds a NUL-terminated prefix). */
int sup_hb_child_fmt(char *out, size_t cap, const struct sup_hb_child *c);

/* "heartbeat: uptime_s=.. ... sigkills_total=.. | <child 0> | ... | <child n-1>",
 * each child formatted in SUP_HB_CHILD_MAX bytes. cap >= 1. Returns how
 * many pieces were cut (0: the line is complete); out is always
 * NUL-terminated. */
int sup_hb_line_fmt(char *out, size_t cap, const struct sup_hb_totals *t,
                    const struct sup_hb_child *ch, int n);

/* ------------------------------------------------------------ sup_spawn.c */

/* pipe2(O_CLOEXEC) + fork + execve(bin, argv, envp). In the child: own
 * process group, signal mask and SIGPIPE/SIGHUP reset, the pipe's write end
 * on SUP_HB_FD, stdin from /dev/null, every fd >= SUP_HB_FD + 1 closed
 * (close_range, else a loop up to max_fd). envp must already contain
 * GH_HEARTBEAT_FD=3. The parent closes the write end at once and returns the
 * pid with the non-blocking read end in *hb_rd; -1 on failure (logged). */
pid_t sup_spawn(const char *bin, char *const argv[], char *const envp[], int max_fd, int *hb_rd);

/* ------------------------------------------------------------- sup_proc.c */

/* VmRSS of pid in KiB from /proc/<pid>/status; -1 with errno on failure. */
long sup_proc_rss_kb(pid_t pid);

/* utime + stime of pid in clock ticks from /proc/<pid>/stat; -1 on failure. */
long long sup_proc_cpu_ticks(pid_t pid);

/* Read a whole small file into buf (NUL-terminated). Length, or -1 with
 * errno (ERANGE if it does not fit). */
long sup_read_file(const char *path, char *buf, size_t cap);

/* Value of key in key=value lines (exact key, value up to the newline) into
 * out. 0, or -1 if absent. */
int sup_kv_get(const char *text, const char *key, char *out, size_t cap);

/* ----------------------------------------------------------- supervisor.c */

/* The whole gh_supervisor process. Returns the exit code (enum sup_exit). */
int supervisor_main(int argc, char **argv);

#endif
