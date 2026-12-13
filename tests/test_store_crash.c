/* test_store_crash.c - process-level crash consistency for the store.
 *
 * 1. kill -9: a forked child appends deterministic records in a loop; the
 *    parent SIGKILLs it at a random time, reopens (recovery), and checks that
 *    no corrupt record is ever returned and nothing durable was lost.
 *    SIGKILL keeps the page cache, so this exercises process crashes (lost
 *    batch, missing COMMIT -> RECOVERY), not power-loss tearing; tearing is
 *    covered by the every-offset truncation tests in test_store.c.
 * 2. Live reader: the parent scans repeatedly while a child writes, and
 *    checks that a reader never sees corruption and never logs WARN/ERROR.
 *
 * Seed: GH_CRASH_SEED env var, else time ^ pid (printed for reproduction). */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "runner.h"
#include "store.h"
#include "store_testutil.h"
#include "tmpdir.h"

static char g_root[512];
static unsigned g_seed;

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* Child: append tu_msg(rec_no) forever (rec_no assigned by the store, so the
 * content of every record is a function of its rec_no). Never returns. */
static void child_writer(const char *dir, const struct gh_store_cfg *c)
{
    log_init("crash-child", NULL);
    log_set_stderr(0);
    struct gh_store *st = gh_store_open(dir, c);
    if (!st)
        _exit(2);
    struct gh_store_stats s;
    gh_store_get_stats(st, &s);
    for (uint64_t i = s.next_rec_no;; i++) {
        struct gh_msg m = tu_msg(i);
        if (gh_store_append(st, &m) != 0)
            _exit(3);
        if (gh_store_poll(st) != 0)
            _exit(4);
    }
}

static pid_t spawn_writer(const char *dir, const struct gh_store_cfg *c)
{
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0)
        child_writer(dir, c);
    return pid;
}

/* Kill with sig and confirm the child died from it (not an early exit). */
static int kill_and_reap(pid_t pid, int sig)
{
    if (kill(pid, sig) != 0) {
        perror("kill");
        return -1;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            perror("waitpid");
            return -1;
        }
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == sig)
        return 0;
    if (WIFEXITED(status))
        fprintf(stderr, "  child exited early with status %d\n", WEXITSTATUS(status));
    else
        fprintf(stderr, "  child died from signal %d, expected %d\n",
                WIFSIGNALED(status) ? WTERMSIG(status) : -1, sig);
    return -1;
}

static struct gh_store_cfg crash_cfg(size_t seg, unsigned max_seg)
{
    struct gh_store_cfg c;
    gh_store_cfg_default(&c);
    c.seg_max_bytes = seg;
    c.max_segments = max_seg;
    c.batch_records = 4;
    c.batch_ms = 2;
    return c;
}

/* Every record valid and matching its rec_no; contiguous from `first` if
 * require_contiguous, else strictly increasing and contiguous within each
 * segment. */
static int verify(const struct tu_vec *a, int require_contiguous, uint64_t first)
{
    for (size_t k = 0; k < a->n; k++) {
        const struct gh_store_rec *r = &a->v[k];
        if (!tu_msg_ok(&r->msg, r->rec_no)) {
            fprintf(stderr, "  rec %" PRIu64 ": content mismatch\n", r->rec_no);
            return 0;
        }
        if (r->commit_flags != GH_STORE_COMMIT_NORMAL &&
            r->commit_flags != GH_STORE_COMMIT_RECOVERY &&
            r->commit_flags != GH_STORE_COMMIT_UNKNOWN)
            return 0;
        /* A NORMAL join must carry a real commit time, taken after the
         * record was buffered. */
        if (r->commit_flags == GH_STORE_COMMIT_NORMAL &&
            (r->t_commit_ns == 0 || r->t_commit_ns < r->t_append_ns)) {
            fprintf(stderr, "  rec %" PRIu64 ": NORMAL with t_commit %" PRIu64 " < t_append %" PRIu64
                    "\n", r->rec_no, r->t_commit_ns, r->t_append_ns);
            return 0;
        }
        if (require_contiguous && r->rec_no != first + k) {
            fprintf(stderr, "  index %zu: rec_no %" PRIu64 ", want %" PRIu64 "\n", k, r->rec_no,
                    first + k);
            return 0;
        }
        if (k > 0) {
            const struct gh_store_rec *p = &a->v[k - 1];
            if (r->rec_no <= p->rec_no)
                return 0;
            if (r->seg_no == p->seg_no && r->rec_no != p->rec_no + 1)
                return 0;
        }
    }
    return 1;
}

/* Count log lines containing " WARN " or " ERROR ". */
static int count_warn_error(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[2048];
    int n = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, " WARN ") || strstr(line, " ERROR "))
            n++;
    fclose(f);
    return n;
}

static void test_kill9_loop(void)
{
    char dir[600], logp[600];
    snprintf(dir, sizeof dir, "%s/kill9", g_root);
    snprintf(logp, sizeof logp, "%s/kill9.log", g_root);
    log_init("test_crash", logp);
    log_set_stderr(0);

    /* Small segments and a tight retention cap, so rotation AND retention
     * happen while the child is being killed. Retention moves the head, so
     * records are checked contiguous from the current head, and "nothing
     * durable lost" is checked at the tail (last rec_no never decreases). */
    struct gh_store_cfg c = crash_cfg(4096, 3);

    /* Pre-fill past the cap, so every rotation by the child deletes a
     * segment from the start. */
    struct gh_store *pre = gh_store_open(dir, &c);
    CHECK(pre != NULL);
    if (!pre)
        return;
    for (uint64_t i = 0; i < 400; i++) {
        struct gh_msg m = tu_msg(i);
        CHECK_EQ_INT(gh_store_append(pre, &m), 0);
    }
    CHECK_EQ_INT(gh_store_close(pre), 0);
    CHECK(tu_count_segments(dir) <= 3);
    uint64_t head0 = 0, prev_head = 0, prev_last = 0;
    {
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
        CHECK(a.n > 0 && a.v[0].rec_no > 0); /* retention already ran */
        CHECK(a.n > 0 && verify(&a, 1, a.v[0].rec_no));
        if (a.n > 0) {
            head0 = prev_head = a.v[0].rec_no;
            prev_last = a.v[a.n - 1].rec_no;
        }
        tu_vec_free(&a);
    }
    int iters_ok = 0, recovered_tail = 0, recovery_commits = 0;
    for (int it = 0; it < 20; it++) {
        pid_t pid = spawn_writer(dir, &c);
        CHECK(pid > 0);
        if (pid <= 0)
            return;
        long delay = 5 + (long)(rand() % 146); /* 5..150 ms */
        sleep_ms(delay);
        int k = kill_and_reap(pid, SIGKILL);
        CHECK_EQ_INT(k, 0);
        if (k != 0)
            return;

        /* A reader straight after the crash, before any recovery. */
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
        CHECK(a.n > 0 && verify(&a, 1, a.v[0].rec_no));
        CHECK_EQ_INT(ss.corrupt_records, 0);
        tu_vec_free(&a);

        /* Reopen (recovery), close, scan again. */
        struct gh_store *st = gh_store_open(dir, &c);
        CHECK(st != NULL);
        if (!st)
            return;
        struct gh_store_stats s;
        gh_store_get_stats(st, &s);
        if (s.recovered_bytes_discarded)
            recovered_tail++;
        CHECK_EQ_INT(gh_store_close(st), 0);

        CHECK_EQ_INT(tu_scan_all(dir, &a, &ss, 0), 0);
        int ok = a.n > 0 && verify(&a, 1, a.v[0].rec_no); /* contiguous from the head */
        CHECK(ok);
        CHECK_EQ_INT(ss.corrupt_records + ss.tail_incomplete, 0);
        CHECK_EQ_INT(ss.commit_unknown, 0); /* recovery covered every record */
        uint64_t head = a.n ? a.v[0].rec_no : 0, lastr = a.n ? a.v[a.n - 1].rec_no : 0;
        CHECK(lastr >= prev_last); /* nothing durable lost at the tail */
        CHECK(head >= prev_head);  /* retention only ever moves the head forward */
        for (size_t j = 0; j < a.n; j++)
            if (a.v[j].commit_flags == GH_STORE_COMMIT_RECOVERY) {
                recovery_commits++;
                break;
            }
        printf("    iter %2d: killed after %3ld ms, rec %6" PRIu64 "..%6" PRIu64 ", %s\n", it,
               delay, head, lastr,
               s.recovered_bytes_discarded ? "torn tail truncated" : "clean tail");
        prev_head = head;
        prev_last = lastr;
        tu_vec_free(&a);
        if (ok)
            iters_ok++;
    }
    CHECK_EQ_INT(iters_ok, 20);
    CHECK(prev_last >= 400); /* the child made progress */
    CHECK(prev_head > head0); /* retention really ran under kill -9 */
    printf("    %d/20 iterations needed tail truncation; RECOVERY commits present: %s\n",
           recovered_tail, recovery_commits ? "yes" : "no");
    log_close();
}

static void live_reader(const char *name, struct gh_store_cfg c, int contiguous)
{
    char dir[600], logp[600];
    snprintf(dir, sizeof dir, "%s/%s", g_root, name);
    snprintf(logp, sizeof logp, "%s/%s.log", g_root, name);
    log_init("test_live", logp);
    log_set_stderr(0);
    log_set_level(LOG_LVL_DEBUG); /* so DEBUG tail messages are visible */

    pid_t pid = spawn_writer(dir, &c);
    CHECK(pid > 0);
    if (pid <= 0)
        return;
    /* Wait for the writer to create the directory and first segment. */
    for (int i = 0; i < 400 && tu_count_segments(dir) <= 0; i++)
        sleep_ms(5);

    size_t first_n = 0, last_n = 0;
    uint64_t tails = 0, vanished = 0;
    int bad = 0, scans_ok = 0;
    for (int i = 0; i < 30; i++) {
        struct tu_vec a;
        struct gh_store_scan_stats ss;
        if (tu_scan_all(dir, &a, &ss, 0) != 0) {
            bad++;
            continue;
        }
        uint64_t first = a.n ? a.v[0].rec_no : 0;
        if (!verify(&a, contiguous, contiguous ? 0 : first) || ss.corrupt_records != 0)
            bad++;
        else
            scans_ok++;
        if (i == 0)
            first_n = a.n;
        last_n = a.n ? (size_t)a.v[a.n - 1].rec_no + 1 : 0;
        tails += ss.tail_incomplete;
        vanished += ss.segments_vanished;
        tu_vec_free(&a);
        sleep_ms(10);
    }
    CHECK_EQ_INT(kill_and_reap(pid, SIGTERM), 0);
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(scans_ok, 30);
    CHECK(last_n > first_n); /* the writer really was appending during the scans */
    log_close();
    int we = count_warn_error(logp);
    CHECK_EQ_INT(we, 0);
    printf("    %s: 30 scans, up to rec %zu, in-progress tails seen %" PRIu64
           ", vanished segments %" PRIu64 ", WARN/ERROR lines %d\n",
           name, last_n, tails, vanished, we);
}

static void test_live_reader_no_retention(void)
{
    live_reader("live_big", crash_cfg(1u << 20, 1000), 1);
}

static void test_live_reader_tight_retention(void)
{
    live_reader("live_tight", crash_cfg(4096, 2), 0);
}

int main(void)
{
    printf("test_store_crash\n");
    const char *env = getenv("GH_CRASH_SEED");
    g_seed = env && *env ? (unsigned)strtoul(env, NULL, 10)
                         : (unsigned)time(NULL) ^ (unsigned)getpid();
    printf("  seed %u (set GH_CRASH_SEED to reproduce)\n", g_seed);
    srand(g_seed);
    if (tmp_make(g_root, sizeof g_root, "crash") != 0)
        return 1;

    RUN(test_kill9_loop);
    RUN(test_live_reader_no_retention);
    RUN(test_live_reader_tight_retention);

    int rc = TEST_REPORT();
    if (rc == 0)
        tmp_rm_rf(g_root);
    else
        fprintf(stderr, "  kept %s for inspection\n", g_root);
    return rc;
}
