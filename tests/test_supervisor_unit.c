/* test_supervisor_unit.c - the supervisor's pure restart policy and speed
 * margin, driven by a fake clock, and its heartbeat line text. No processes. */
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "runner.h"
#include "supervisor.h"

#define S SUP_SEC_NS
#define T0 (1000ull * S) /* fake monotonic start */

static void test_classify(void)
{
    /* requested (shutdown) wins over everything */
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 0, 1) == SUP_OUT_STOPPED);
    CHECK(sup_classify(SUP_KIND_SENSOR, 0, 9, 1) == SUP_OUT_STOPPED);
    CHECK(sup_classify(SUP_KIND_HUB, 1, 2, 1) == SUP_OUT_STOPPED);
    /* not requested */
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 0, 0) == SUP_OUT_DEATH); /* stray SIGTERM */
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 1, 0) == SUP_OUT_DEATH);
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 2, 0) == SUP_OUT_CONFIG);
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 3, 0) == SUP_OUT_DONE);
    CHECK(sup_classify(SUP_KIND_SENSOR, 1, 127, 0) == SUP_OUT_DEATH);
    CHECK(sup_classify(SUP_KIND_SENSOR, 0, 9, 0) == SUP_OUT_DEATH);
    CHECK(sup_classify(SUP_KIND_SENSOR, 0, 15, 0) == SUP_OUT_DEATH);
    /* signal number 2 or 3 is not an exit code */
    CHECK(sup_classify(SUP_KIND_SENSOR, 0, 2, 0) == SUP_OUT_DEATH);
    CHECK(sup_classify(SUP_KIND_SENSOR, 0, 3, 0) == SUP_OUT_DEATH);
    CHECK(sup_classify(SUP_KIND_HUB, 1, 2, 0) == SUP_OUT_CONFIG);
    CHECK(sup_classify(SUP_KIND_HUB, 1, 3, 0) == SUP_OUT_DEATH); /* the hub has no exit 3 */
}

/* Deaths far apart (beyond the storm window): 1, 2, 4 ... 60 s, capped. */
static void test_backoff_sequence(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    const uint64_t want[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000, 60000};
    uint64_t now = T0;
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        sup_policy_started(&p, now);
        CHECK(p.state == SUP_ST_RUNNING);
        now += 30 * S; /* dies after 30 s: never stable, outside a storm */
        struct sup_decision d = sup_policy_end(&p, SUP_OUT_DEATH, now);
        CHECK(d.state == SUP_ST_BACKOFF);
        CHECK_EQ_INT(d.delay_ms, want[i]);
        CHECK_EQ_INT(p.next_start_ns, now + want[i] * 1000000ull);
        CHECK(!d.entered);
        now = p.next_start_ns;
    }
}

/* Five deaths in 120 s are tolerated, the sixth is a storm. */
static void test_storm(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    uint64_t now = T0;
    struct sup_decision d = {0};
    for (int i = 1; i <= 5; i++) {
        sup_policy_started(&p, now);
        now += 1 * S;
        d = sup_policy_end(&p, SUP_OUT_DEATH, now);
        CHECK(d.state == SUP_ST_BACKOFF);
        CHECK_EQ_INT(d.window_deaths, i);
        now = p.next_start_ns;
    }
    /* deaths at 1, 3, 6, 11, 20 s; the sixth at 37 s: 6 within 36 s */
    sup_policy_started(&p, now);
    now += 1 * S;
    d = sup_policy_end(&p, SUP_OUT_DEATH, now);
    CHECK(d.state == SUP_ST_FAILED_BACKOFF);
    CHECK(d.entered);
    CHECK_EQ_INT(d.window_deaths, 6);
    CHECK_EQ_INT(d.window_ms, 36000);
    CHECK_EQ_INT(d.delay_ms, 60000);
    CHECK_EQ_INT(p.next_start_ns, now + 60 * S);

    /* the retry dies again before it is stable: still FAILED-BACKOFF, not
     * "entered" again, retry 60 s later */
    now = p.next_start_ns;
    sup_policy_started(&p, now);
    CHECK(p.recovering_from == SUP_ST_FAILED_BACKOFF);
    now += 5 * S;
    d = sup_policy_end(&p, SUP_OUT_DEATH, now);
    CHECK(d.state == SUP_ST_FAILED_BACKOFF);
    CHECK(!d.entered);
    CHECK_EQ_INT(d.delay_ms, 60000);

    /* the next retry stays up 60 s: RECOVERED from FAILED-BACKOFF, once */
    now = p.next_start_ns;
    uint64_t started = now;
    sup_policy_started(&p, now);
    CHECK(sup_policy_stable(&p, started, now + 59 * S) == SUP_ST_IDLE);
    CHECK(sup_policy_stable(&p, started, now + 60 * S) == SUP_ST_FAILED_BACKOFF);
    CHECK(sup_policy_stable(&p, started, now + 61 * S) == SUP_ST_IDLE);
    CHECK_EQ_INT(p.backoff_ms, SUP_BACKOFF_MIN_MS);
    CHECK_EQ_INT(p.ndeaths, 0);
    /* a death after that starts again at 1 s */
    now += 100 * S;
    d = sup_policy_end(&p, SUP_OUT_DEATH, now);
    CHECK(d.state == SUP_ST_BACKOFF);
    CHECK_EQ_INT(d.delay_ms, 1000);
    CHECK_EQ_INT(d.window_deaths, 1);
}

/* Six deaths spread over more than 120 s are no storm. */
static void test_storm_window(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    uint64_t now = T0;
    struct sup_decision d = {0};
    for (int i = 0; i < 12; i++) {
        sup_policy_started(&p, now);
        now += 25 * S; /* a death every ~25 s + backoff: 6 deaths span > 120 s */
        d = sup_policy_end(&p, SUP_OUT_DEATH, now);
        CHECK(d.state == SUP_ST_BACKOFF);
        if (i >= 5)
            CHECK(d.window_ms > 120000);
        now = p.next_start_ns;
    }
}

/* Exactly at the window edge counts as within it (">5 deaths in 2 min"). */
static void test_storm_edge(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    uint64_t t[6] = {T0, T0 + 10 * S, T0 + 20 * S, T0 + 30 * S, T0 + 40 * S, T0 + 120 * S};
    struct sup_decision d = {0};
    for (int i = 0; i < 6; i++) {
        sup_policy_started(&p, t[i] - S / 2);
        d = sup_policy_end(&p, SUP_OUT_DEATH, t[i]);
    }
    CHECK(d.state == SUP_ST_FAILED_BACKOFF);
    sup_policy_init(&p);
    t[5] = T0 + 120 * S + 1;
    for (int i = 0; i < 6; i++) {
        sup_policy_started(&p, t[i] - S / 2);
        d = sup_policy_end(&p, SUP_OUT_DEATH, t[i]);
    }
    CHECK(d.state == SUP_ST_BACKOFF);
}

static void test_config_done_stopped(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    sup_policy_started(&p, T0);
    struct sup_decision d = sup_policy_end(&p, SUP_OUT_CONFIG, T0 + S);
    CHECK(d.state == SUP_ST_FAILED_CONFIG);
    CHECK(d.entered);
    CHECK_EQ_INT(d.delay_ms, 300000);
    CHECK_EQ_INT(p.next_start_ns, T0 + S + 300 * S);
    /* the retry also exits 2: same state, not entered again */
    sup_policy_started(&p, p.next_start_ns);
    CHECK(p.recovering_from == SUP_ST_FAILED_CONFIG);
    d = sup_policy_end(&p, SUP_OUT_CONFIG, T0 + 302 * S);
    CHECK(d.state == SUP_ST_FAILED_CONFIG);
    CHECK(!d.entered);
    /* a retry that runs: RECOVERED from FAILED-CONFIG after 60 s */
    uint64_t st = p.next_start_ns;
    sup_policy_started(&p, st);
    CHECK(sup_policy_stable(&p, st, st + 60 * S) == SUP_ST_FAILED_CONFIG);

    sup_policy_init(&p);
    sup_policy_started(&p, T0);
    d = sup_policy_end(&p, SUP_OUT_DONE, T0 + S);
    CHECK(d.state == SUP_ST_DONE);
    CHECK_EQ_INT(d.delay_ms, 0);
    CHECK_EQ_INT(p.next_start_ns, 0);

    sup_policy_init(&p);
    sup_policy_started(&p, T0);
    d = sup_policy_end(&p, SUP_OUT_STOPPED, T0 + S);
    CHECK(d.state == SUP_ST_STOPPED);
    CHECK_EQ_INT(p.next_start_ns, 0);
}

/* A stable run with no failure before reports nothing but still resets. */
static void test_stable_plain(void)
{
    struct sup_policy p;
    sup_policy_init(&p);
    sup_policy_started(&p, T0);
    (void)sup_policy_end(&p, SUP_OUT_DEATH, T0 + S);
    (void)sup_policy_end(&p, SUP_OUT_DEATH, T0 + 2 * S);
    CHECK_EQ_INT(p.backoff_ms, 4000);
    sup_policy_started(&p, T0 + 10 * S);
    CHECK(sup_policy_stable(&p, T0 + 10 * S, T0 + 70 * S) == SUP_ST_IDLE);
    CHECK_EQ_INT(p.backoff_ms, 1000);
    CHECK_EQ_INT(p.ndeaths, 0);
    CHECK(p.stable_done);
}

static void test_speed_margin(void)
{
    CHECK(!sup_speed_margin_ok(195, 48, 0)); /* 195 x 48 h = 390 days exactly */
    CHECK(sup_speed_margin_ok(194, 48, 0));  /* 388 days */
    CHECK(!sup_speed_margin_ok(200, 48, 0)); /* 400 days: workers would exit 3 */
    CHECK(!sup_speed_margin_ok(3600, 72, 0));
    CHECK(sup_speed_margin_ok(1, 72, 0));
    CHECK(sup_speed_margin_ok(600, 1, 0));
    /* a continued run counts what already elapsed: 194 x (48 h + 1 h) > 390 d */
    CHECK(!sup_speed_margin_ok(194, 48, 3600));
    CHECK(!sup_speed_margin_ok(130, 48, 24 * 3600)); /* 130 x (24 + 48) h = 390 days */
    CHECK(sup_speed_margin_ok(129, 48, 24 * 3600));  /* 387 days */
    CHECK(!sup_speed_margin_ok(0, 1, 0));
    CHECK(!sup_speed_margin_ok(1, SUP_HOURS_MAX + 1, 0));
    CHECK(!sup_speed_margin_ok(1, 1, UINT64_MAX)); /* no overflow */
}

static void test_names(void)
{
    CHECK(sup_state_name(SUP_ST_FAILED_BACKOFF)[0] == 'F');
    CHECK(sup_state_name((enum sup_state)99)[0] == 'I');
}

/* ------------------------------------------------------ heartbeat line */

/* Largest value of every field: the longest line the supervisor can log. */
static struct sup_hb_child worst_child(const char *name)
{
    return (struct sup_hb_child){.name = name,
                                 .pid = LONG_MAX,
                                 .state = SUP_ST_FAILED_BACKOFF,
                                 .restarts = UINT64_MAX,
                                 .deaths = UINT64_MAX,
                                 .hung = UINT64_MAX,
                                 .last_exit = "code=-2147483648",
                                 .rss_kb = LONG_MAX,
                                 .cpu_ticks = LLONG_MAX};
}

static const struct sup_hb_totals WORST_TOT = {UINT64_MAX, LONG_MAX,   LONG_MAX,  UINT64_MAX,
                                               UINT64_MAX, UINT64_MAX, UINT64_MAX};

static int ends_with(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* All four children at their longest: nothing is cut, and the line ends
 * with LIGHT's last field complete. */
static void test_hb_line_worst_case_intact(void)
{
    struct sup_hb_child ch[4] = {worst_child("hub"), worst_child("SOIL"),
                                 worst_child("CLIMATE"), worst_child("LIGHT")};
    static char line[SUP_HB_LINE_MAX];
    CHECK_EQ_INT(sup_hb_line_fmt(line, sizeof line, &WORST_TOT, ch, 4), 0);
    size_t n = strlen(line);
    printf("    (worst-case heartbeat message: %zu bytes, limit %d)\n", n, SUP_HB_LINE_MAX);
    CHECK(n < sizeof line - 1);
    CHECK(ends_with(line, " | LIGHT pid=9223372036854775807 alive=1 state=FAILED-BACKOFF "
                          "restarts=18446744073709551615 deaths=18446744073709551615 "
                          "hung=18446744073709551615 last_exit=code=-2147483648 "
                          "rss_kb=9223372036854775807 cpu_ticks=9223372036854775807"));
    CHECK(strstr(line, "heartbeat: uptime_s=18446744073709551615 ") == line);
    CHECK(strstr(line, " sigkills_total=18446744073709551615 | hub pid=") != NULL);
}

/* The old 160-byte child buffer could not hold a worst-case child; the cut
 * is now reported, and the 320-byte one holds it. */
static void test_hb_child_cut_detected(void)
{
    struct sup_hb_child c = worst_child("CLIMATE");
    char small[160], big[SUP_HB_CHILD_MAX];
    CHECK_EQ_INT(sup_hb_child_fmt(small, sizeof small, &c), -1);
    CHECK_EQ_INT(strlen(small), sizeof small - 1); /* NUL-terminated prefix */
    CHECK_EQ_INT(sup_hb_child_fmt(big, sizeof big, &c), 0);
    CHECK(ends_with(big, "cpu_ticks=9223372036854775807"));

    /* a line buffer too small: the cut pieces are counted */
    struct sup_hb_child ch[4] = {c, c, c, c};
    char line[600];
    int cut = sup_hb_line_fmt(line, sizeof line, &WORST_TOT, ch, 4);
    CHECK(cut >= 2); /* at least the third and fourth children */
    CHECK(strlen(line) == sizeof line - 1);
    char tiny[1];
    CHECK_EQ_INT(sup_hb_line_fmt(tiny, sizeof tiny, &WORST_TOT, ch, 4), 5);
    CHECK(tiny[0] == '\0');
}

/* Exact text, same as before the formatter was split out; no process
 * prints "-" for pid, rss and cpu. */
static void test_hb_line_exact(void)
{
    struct sup_hb_child ch[2] = {
        {"hub", 4242, SUP_ST_RUNNING, 1, 1, 0, "sig=9", 2048, 17},
        {"SOIL", 0, SUP_ST_BACKOFF, 0, 2, 1, "code=1", -1, -1},
    };
    struct sup_hb_totals t = {61, 4000, 1500, 3, 1, 1, 2};
    char line[SUP_HB_LINE_MAX];
    CHECK_EQ_INT(sup_hb_line_fmt(line, sizeof line, &t, ch, 2), 0);
    CHECK(strcmp(line, "heartbeat: uptime_s=61 sup_pid=4000 sup_rss_kb=1500 deaths_total=3 "
                       "restarts_total=1 hung_total=1 sigkills_total=2"
                       " | hub pid=4242 alive=1 state=RUNNING restarts=1 deaths=1 hung=0 "
                       "last_exit=sig=9 rss_kb=2048 cpu_ticks=17"
                       " | SOIL pid=- alive=0 state=BACKOFF restarts=0 deaths=2 hung=1 "
                       "last_exit=code=1 rss_kb=- cpu_ticks=-") == 0);
    ch[0].rss_kb = -1; /* /proc unreadable while running: -1, as before */
    CHECK_EQ_INT(sup_hb_line_fmt(line, sizeof line, &t, ch, 1), 0);
    CHECK(ends_with(line, "rss_kb=-1 cpu_ticks=17"));
}

int main(void)
{
    RUN(test_classify);
    RUN(test_backoff_sequence);
    RUN(test_storm);
    RUN(test_storm_window);
    RUN(test_storm_edge);
    RUN(test_config_done_stopped);
    RUN(test_stable_plain);
    RUN(test_speed_margin);
    RUN(test_names);
    RUN(test_hb_line_worst_case_intact);
    RUN(test_hb_child_cut_detected);
    RUN(test_hb_line_exact);
    return TEST_REPORT();
}
