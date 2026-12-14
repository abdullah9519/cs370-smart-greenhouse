/* test_evfile.c - the shared events file: parsing, ordered and deduplicated
 * application, restart equivalence, rewrites, errors, concurrency (B2). */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "evfile.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "sim.h"
#include "simconf.h"
#include "tmpdir.h"

static char g_dir[256];
static char g_path[512];

/* sim.conf next to events.txt, as in a run directory: the checked
 * evfile_append reads the scenario (built-in events) from it. */
static void write_conf(const char *scenario, uint64_t seed)
{
    struct simconf c;
    simconf_defaults(&c);
    snprintf(c.scenario, sizeof c.scenario, "%s", scenario);
    c.seed = seed;
    c.epoch_mono_ns = 1000000000ull;
    c.epoch_real_ns = 1765530000000000000ull;
    char path[600];
    snprintf(path, sizeof path, "%s/sim.conf", g_dir);
    CHECK_EQ_INT(simconf_write_atomic(path, &c), 0);
}

static void fresh_dir(const char *tag)
{
    if (tmp_make(g_dir, sizeof g_dir, tag) != 0)
        exit(1);
    snprintf(g_path, sizeof g_path, "%s/%s", g_dir, EVFILE_NAME);
    write_conf("normal", 1); /* the scenario the readers below use */
}

static void put(const char *text)
{
    CHECK_EQ_INT(tmp_append_file(g_path, (const unsigned char *)text, strlen(text)), 0);
}

static int same_event(const struct sim_event *a, const struct sim_event *b)
{
    return a->type == b->type && a->target == b->target &&
           memcmp(&a->start_s, &b->start_s, sizeof(double)) == 0 &&
           memcmp(&a->end_s, &b->end_s, sizeof(double)) == 0 &&
           memcmp(&a->mag, &b->mag, sizeof(double)) == 0 &&
           memcmp(&a->prob, &b->prob, sizeof(double)) == 0;
}

static int same_tables(const struct sim *a, const struct sim *b)
{
    const struct sim_event *ea, *eb;
    size_t na = sim_events(a, &ea), nb = sim_events(b, &eb);
    if (na != nb)
        return 0;
    for (size_t i = 0; i < na; i++)
        if (!same_event(&ea[i], &eb[i]))
            return 0;
    return 1;
}

/* Encoded bytes of one measurement; rc says send (1) or missing (0). */
static int measure_bytes(struct sim *s, enum gh_sensor id, double t, uint8_t out[GH_MSG_WIRE_SIZE])
{
    struct gh_msg m;
    int rc = sim_measure(s, id, t, &m);
    if (rc < 0 || gh_msg_encode(&m, out) != 0)
        return -1;
    return rc;
}

static void test_parse_valid(void)
{
    struct sim_event e;
    const char *why = NULL;
    const char *l1 = "heat none 118800 154800 10 0";
    CHECK_EQ_INT(evfile_parse_line(l1, strlen(l1), &e, &why), 0);
    CHECK(e.type == SIM_EV_HEAT && e.target == SIM_TARGET_NONE);
    CHECK(e.start_s == 118800.0 && e.end_s == 154800.0 && e.mag == 10.0 && e.prob == 0.0);
    const char *l2 = "unplug SOIL 72000 72600 0 0";
    CHECK_EQ_INT(evfile_parse_line(l2, strlen(l2), &e, &why), 0);
    CHECK(e.type == SIM_EV_UNPLUG && e.target == GH_SENSOR_SOIL);
    const char *l3 = "  drift\tCLIMATE 0 3600   0.5 0\r";
    CHECK_EQ_INT(evfile_parse_line(l3, strlen(l3), &e, &why), 0);
    CHECK(e.type == SIM_EV_DRIFT && e.target == GH_SENSOR_CLIMATE && e.mag == 0.5);
    const char *l4 = "spike LIGHT 1e3 2e3 -30000 0.25";
    CHECK_EQ_INT(evfile_parse_line(l4, strlen(l4), &e, &why), 0);
    CHECK(e.start_s == 1000.0 && e.mag == -30000.0 && e.prob == 0.25);
}

static void test_parse_invalid(void)
{
    static const struct {
        const char *line;
        const char *why;
    } cases[] = {
        {"heat none 1 2 3", "6 fields"},
        {"heat none 1 2 3 0 9", "6 fields"},
        {"", "6 fields"},
        {"boil none 1 2 3 0", "unknown event type"},
        {"unplug soil 1 2 0 0", "target"},
        {"heat NONE 1 2 3 0", "target"},
        {"heat none nan 2 3 0", "number"},
        {"heat none 1 inf 3 0", "number"},
        {"heat none 1e999 2 3 0", "number"},
        {"heat none 10x 20 1 0", "number"},
        {"heat none 1 2 3 0x", "number"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct sim_event e;
        const char *why = NULL;
        int rc = evfile_parse_line(cases[i].line, strlen(cases[i].line), &e, &why);
        CHECK_EQ_INT(rc, -1);
        if (rc != -1 || !why || !strstr(why, cases[i].why)) {
            fprintf(stderr, "  case %zu \"%s\": why=\"%s\"\n", i, cases[i].line, why ? why : "(null)");
            CHECK(0);
        }
    }
    /* NUL byte inside the line */
    const char nul[] = "heat none 1\0 2 3 0";
    struct sim_event e;
    const char *why = NULL;
    CHECK_EQ_INT(evfile_parse_line(nul, sizeof nul - 1, &e, &why), -1);
    CHECK(why && strstr(why, "control"));
    /* longer than EVFILE_LINE_MAX */
    char big[400];
    memset(big, ' ', sizeof big);
    memcpy(big, "heat none 1 2 3 0", 17);
    CHECK_EQ_INT(evfile_parse_line(big, 256, &e, &why), -1);
    CHECK(why && strstr(why, "too long"));
    CHECK_EQ_INT(evfile_parse_line(big, 255, &e, &why), 0); /* 255 is the limit */
}

static void test_format_round_trip(void)
{
    char buf[EVFILE_LINE_MAX + 2];
    struct sim_event u = {SIM_EV_UNPLUG, GH_SENSOR_SOIL, 72000.0, 72600.0, 0.0, 0.0};
    CHECK_EQ_INT(evfile_format_line(&u, buf, sizeof buf), (int)strlen("unplug SOIL 72000 72600 0 0\n"));
    CHECK(strcmp(buf, "unplug SOIL 72000 72600 0 0\n") == 0);
    struct sim_event h = {SIM_EV_HEAT, SIM_TARGET_NONE, 118800.0, 154800.0, 10.0, 0.0};
    evfile_format_line(&h, buf, sizeof buf);
    CHECK(strcmp(buf, "heat none 118800 154800 10 0\n") == 0);

    const struct sim_event odd[] = {
        {SIM_EV_MISSING, GH_SENSOR_CLIMATE, 0.1, 0.3, 0.0, 0.3},
        {SIM_EV_SPIKE, GH_SENSOR_LIGHT, 1e-7, 1.0 / 3.0, -2.0 / 3.0, 0.05},
        {SIM_EV_DRIFT, GH_SENSOR_SOIL, 123456.789, 9876543.21, 1e4, 0.0},
        {SIM_EV_LOWLIGHT, SIM_TARGET_NONE, 0.0, SIM_MAX_T_S, 0.15, 0.0},
    };
    for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++) {
        int n = evfile_format_line(&odd[i], buf, sizeof buf);
        CHECK(n > 0 && buf[n - 1] == '\n');
        struct sim_event back;
        const char *why = NULL;
        CHECK_EQ_INT(evfile_parse_line(buf, (size_t)n - 1, &back, &why), 0);
        CHECK(same_event(&odd[i], &back)); /* bit for bit */
    }
    /* invalid type / target, tiny buffer */
    struct sim_event bad = u;
    bad.type = SIM_EV_COUNT;
    CHECK_EQ_INT(evfile_format_line(&bad, buf, sizeof buf), -1);
    bad = u;
    bad.target = (enum gh_sensor)7;
    CHECK_EQ_INT(evfile_format_line(&bad, buf, sizeof buf), -1);
    CHECK_EQ_INT(evfile_format_line(&u, buf, 10), -1);
}

static void test_poll_order_and_no_duplicates(void)
{
    fresh_dir("ev_order");
    struct evfile f;
    struct sim s;
    CHECK_EQ_INT(evfile_init(&f, g_path), 0);
    CHECK_EQ_INT(sim_init(&s, "normal", 1, NULL), 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_NOTHING); /* no file yet: no events */
    put(EVFILE_HEADER "unplug SOIL 100 200 0 0\n\n# a comment\nheat none 3600 7200 5 0\n"
        "missing CLIMATE 0 50 0 0.5\n");
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK(f.st.applied == 3 && f.st.invalid == 0 && f.st.rejected == 0);
    CHECK(f.st.lines == 6);
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s, &ev), 3);
    CHECK(ev[0].type == SIM_EV_UNPLUG && ev[1].type == SIM_EV_HEAT && ev[2].type == SIM_EV_MISSING);
    /* polling again applies nothing twice */
    for (int i = 0; i < 5; i++)
        CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_NOTHING);
    CHECK_EQ_INT((int)sim_events(&s, &ev), 3);
    CHECK(f.st.applied == 3);
    put("stuck LIGHT 10 20 0 0\n");
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK_EQ_INT((int)sim_events(&s, &ev), 4);
    CHECK(ev[3].type == SIM_EV_STUCK);
    tmp_rm_rf(g_dir);
}

static void test_split_line_applied_once(void)
{
    fresh_dir("ev_split");
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    sim_init(&s, "normal", 1, NULL);
    put("unplug SOIL 100 ");
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK(f.st.applied == 0 && f.st.lines == 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_NOTHING);
    put("200 0 0\nstuck CLIMATE 1 2 0");
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK(f.st.applied == 1 && f.st.lines == 1);
    put(" 0\n");
    evfile_poll(&f, &s, -1);
    CHECK(f.st.applied == 2 && f.st.invalid == 0);
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s, &ev), 2);
    CHECK(ev[0].start_s == 100.0 && ev[0].end_s == 200.0);
    tmp_rm_rf(g_dir);
}

static void test_overlong_line_in_pieces(void)
{
    fresh_dir("ev_long");
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    sim_init(&s, "normal", 1, NULL);
    char chunk[201];
    memset(chunk, 'x', 200);
    chunk[200] = '\0';
    put(chunk);
    evfile_poll(&f, &s, -1);
    put(chunk);
    evfile_poll(&f, &s, -1);
    put("\nunplug LIGHT 5 6 0 0\n");
    evfile_poll(&f, &s, -1);
    CHECK(f.st.invalid == 1);
    CHECK(f.st.applied == 1);
    CHECK(f.st.lines == 2);
    tmp_rm_rf(g_dir);
}

/* The heart of B2's reproducibility: a worker that saw the events arrive one
 * by one (while simulating in between) must equal a worker that read the
 * whole file at startup, bit for bit. */
static void test_incremental_equals_startup(void)
{
    fresh_dir("ev_equiv");
    static const char *lines[] = {
        "heat none 3600 7200 5 0\n",
        "water none 36000 37800 20 0\n",
        "unplug SOIL 72000 72600 0 0\n",   /* overlaps recovery's stuck soil: rejected */
        "missing CLIMATE 0 3600 0 0.5\n",
        "stuck LIGHT 100000 110000 0 0\n",
        "bogus line\n",                    /* invalid */
        "spike SOIL 150000 160000 5 0.2\n",
        "dryair none 10000 20000 0.7 0\n", /* environment event in the simulated past */
    };
    const size_t n = sizeof lines / sizeof lines[0];
    struct evfile fa, fb;
    struct sim a, b;
    evfile_init(&fa, g_path);
    CHECK_EQ_INT(evfile_load_sim(&fa, &a, "recovery", 77), 0);
    uint8_t tmp[GH_MSG_WIRE_SIZE];
    for (size_t i = 0; i < n; i++) {
        put(lines[i]);
        evfile_poll(&fa, &a, 50000.0 + 1000.0 * (double)i);
        /* simulate in between, so soil caches and stuck latches are warm */
        for (int id = 0; id < GH_SENSOR_COUNT; id++)
            measure_bytes(&a, (enum gh_sensor)id, 50000.0 + 1000.0 * (double)i, tmp);
    }
    CHECK(fa.st.applied == 6 && fa.st.rejected == 1 && fa.st.invalid == 1);

    evfile_init(&fb, g_path);
    CHECK_EQ_INT(evfile_load_sim(&fb, &b, "recovery", 77), 0);
    CHECK(fb.st.applied == 6 && fb.st.rejected == 1 && fb.st.invalid == 1);
    CHECK(same_tables(&a, &b));

    int mismatches = 0;
    for (double t = 0.0; t <= 48.0 * 3600.0; t += 60.0) {
        for (int id = 0; id < GH_SENSOR_COUNT; id++) {
            uint8_t ra[GH_MSG_WIRE_SIZE], rb[GH_MSG_WIRE_SIZE];
            int ca = measure_bytes(&a, (enum gh_sensor)id, t, ra);
            int cb = measure_bytes(&b, (enum gh_sensor)id, t, rb);
            if (ca != cb || ca < 0 || memcmp(ra, rb, sizeof ra) != 0)
                mismatches++;
        }
    }
    CHECK_EQ_INT(mismatches, 0);
    tmp_rm_rf(g_dir);
}

static void test_capacity_is_deterministic(void)
{
    fresh_dir("ev_cap");
    char line[128];
    for (int i = 0; i < 20; i++) {
        snprintf(line, sizeof line, "spike LIGHT %d %d 100 0.5\n", 200000 + i * 1000, 200500 + i * 1000);
        put(line);
    }
    struct evfile f1, f2;
    struct sim s1, s2;
    evfile_init(&f1, g_path);
    evfile_init(&f2, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f1, &s1, "recovery", 5), 0);
    CHECK_EQ_INT(evfile_load_sim(&f2, &s2, "recovery", 5), 0);
    CHECK(f1.st.applied == SIM_MAX_EVENTS - 3);
    CHECK(f1.st.rejected == 20 - (SIM_MAX_EVENTS - 3));
    CHECK(f2.st.applied == f1.st.applied && f2.st.rejected == f1.st.rejected);
    CHECK(same_tables(&s1, &s2));
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s1, &ev), SIM_MAX_EVENTS);
    CHECK(ev[3].start_s == 200000.0 && ev[SIM_MAX_EVENTS - 1].start_s == 212000.0);
    tmp_rm_rf(g_dir);
}

static int file_contains(const char *path, const char *needle)
{
    unsigned char *buf;
    size_t len;
    if (tmp_slurp(path, &buf, &len) != 0)
        return 0;
    char *s = malloc(len + 1);
    if (!s) {
        free(buf);
        return 0;
    }
    memcpy(s, buf, len);
    s[len] = '\0';
    int hit = strstr(s, needle) != NULL;
    free(s);
    free(buf);
    return hit;
}

static void test_overlap_rejected_and_retroactive_logged(void)
{
    fresh_dir("ev_retro");
    char logpath[600];
    snprintf(logpath, sizeof logpath, "%s/test.log", g_dir);
    log_init("test_evfile", logpath);
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    evfile_load_sim(&f, &s, "normal", 3);
    put("unplug CLIMATE 1000 2000 0 0\nstuck CLIMATE 1500 2500 0 0\n");
    evfile_poll(&f, &s, 500.0);
    CHECK(f.st.applied == 1 && f.st.rejected == 1);
    put("heat none 100 900 3 0\n"); /* starts before now = 5000 */
    evfile_poll(&f, &s, 5000.0);
    CHECK(f.st.applied == 2);
    log_init("test_evfile", NULL);
    CHECK(file_contains(logpath, "line 2 rejected: another fault on the same sensor overlaps"));
    CHECK(file_contains(logpath, "retroactive"));
    CHECK(file_contains(logpath, "line 3 applied: heat none 100 900 3 0"));
    tmp_rm_rf(g_dir);
}

static void test_header_versions(void)
{
    static const struct {
        const char *text;
        int applied;
    } cases[] = {
        {EVFILE_HEADER "unplug SOIL 1 2 0 0\n", 1},
        {"unplug SOIL 1 2 0 0\n", 1},
        {"# gh-events v2: future\nunplug SOIL 1 2 0 0\n", 0},
        {"# gh-events v10\nunplug SOIL 1 2 0 0\n", 0},
        {"# just a comment\nunplug SOIL 1 2 0 0\n", 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fresh_dir("ev_hdr");
        put(cases[i].text);
        struct evfile f;
        struct sim s;
        evfile_init(&f, g_path);
        evfile_load_sim(&f, &s, "normal", 1);
        CHECK_EQ_INT((int)f.st.applied, cases[i].applied);
        CHECK_EQ_INT(f.refused, cases[i].applied ? 0 : 1);
        tmp_rm_rf(g_dir);
    }
}

static void test_rewrite_detection(void)
{
    fresh_dir("ev_rewrite");
    put("unplug SOIL 100 200 0 0\nheat none 3600 7200 5 0\n");
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "dropout", 9), 0);
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s, &ev), 3);

    /* shrink (same inode) */
    const char *one = "unplug SOIL 100 200 0 0\n";
    CHECK_EQ_INT(tmp_write_file(g_path, (const unsigned char *)one, strlen(one)), 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_REWRITTEN);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "dropout", 9), 0);
    struct evfile fresh;
    struct sim want;
    evfile_init(&fresh, g_path);
    evfile_load_sim(&fresh, &want, "dropout", 9);
    CHECK(same_tables(&s, &want));
    CHECK_EQ_INT((int)sim_events(&s, &ev), 2);

    /* replaced by rename (new inode), even with a larger size */
    char other[600];
    snprintf(other, sizeof other, "%s/new.txt", g_dir);
    const char *two = "stuck LIGHT 10 20 0 0\nstuck CLIMATE 10 20 0 0\nstuck SOIL 10 20 0 0\n";
    CHECK_EQ_INT(tmp_write_file(other, (const unsigned char *)two, strlen(two)), 0);
    CHECK_EQ_INT(rename(other, g_path), 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_REWRITTEN);
    evfile_load_sim(&f, &s, "dropout", 9);
    CHECK_EQ_INT((int)sim_events(&s, &ev), 4);

    /* deleted after being read */
    CHECK_EQ_INT(unlink(g_path), 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_REWRITTEN);
    evfile_load_sim(&f, &s, "dropout", 9);
    CHECK_EQ_INT((int)sim_events(&s, &ev), 1); /* scenario event only */
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_NOTHING);
    tmp_rm_rf(g_dir);
}

static void test_file_errors(void)
{
    fresh_dir("ev_err");
    struct evfile f;
    struct sim s;
    /* the path is a directory */
    CHECK_EQ_INT(mkdir(g_path, 0755), 0);
    evfile_init(&f, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "recovery", 1), 1);
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s, &ev), 3); /* scenario events only, sim usable */
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), -1);
    CHECK(f.st.read_errors >= 2);
    CHECK_EQ_INT((int)sim_events(&s, &ev), 3);
    CHECK_EQ_INT(rmdir(g_path), 0);
    /* now it becomes a normal file: the next poll picks it up */
    put("unplug SOIL 1 2 0 0\n");
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK(f.st.applied == 1);

    /* the parent is a regular file (ENOTDIR) */
    char notdir[600];
    snprintf(notdir, sizeof notdir, "%s/plain", g_dir);
    CHECK_EQ_INT(tmp_write_file(notdir, (const unsigned char *)"x", 1), 0);
    strncat(notdir, "/events.txt", sizeof notdir - strlen(notdir) - 1);
    evfile_init(&f, notdir);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "normal", 1), 1);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), -1);

    /* bad arguments */
    CHECK_EQ_INT(evfile_init(&f, NULL), -1);
    char longpath[EVFILE_PATH_MAX + 10];
    memset(longpath, 'a', sizeof longpath - 1);
    longpath[sizeof longpath - 1] = '\0';
    CHECK_EQ_INT(evfile_init(&f, longpath), -1);
    evfile_init(&f, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "tornado", 1), -1);
    tmp_rm_rf(g_dir);
}

static void test_create_and_append(void)
{
    fresh_dir("ev_create");
    struct sim_event u = {SIM_EV_UNPLUG, GH_SENSOR_SOIL, 72000.0, 72600.0, 0.0, 0.0};
    /* Injection never creates the file (it would lack its header, and a
     * mistyped run directory would "succeed" with no worker reading). */
    CHECK_EQ_INT(evfile_append(g_path, &u), EVFILE_APPEND_ERROR);
    CHECK_EQ_INT(evfile_append_raw(g_path, &u), EVFILE_APPEND_ERROR);
    struct stat nsb;
    CHECK(stat(g_path, &nsb) != 0 && errno == ENOENT);
    CHECK_EQ_INT(evfile_create(g_path), 0);     /* new run: header only */
    CHECK_EQ_INT(evfile_append(g_path, &u), 0);
    struct sim_event h = {SIM_EV_HEAT, SIM_TARGET_NONE, 118800.0, 154800.0, 10.0, 0.0};
    CHECK_EQ_INT(evfile_append(g_path, &h), 0);
    unsigned char *buf;
    size_t len;
    CHECK_EQ_INT(tmp_slurp(g_path, &buf, &len), 0);
    const char *want = EVFILE_HEADER "unplug SOIL 72000 72600 0 0\nheat none 118800 154800 10 0\n";
    CHECK(len == strlen(want) && memcmp(buf, want, len) == 0);
    free(buf);
    struct sim_event bad = u;
    bad.type = SIM_EV_COUNT;
    CHECK_EQ_INT(evfile_append(g_path, &bad), -1);
    char tmpname[600];
    snprintf(tmpname, sizeof tmpname, "%s.tmp", g_path);
    struct stat sb;
    CHECK(stat(tmpname, &sb) != 0);
    tmp_rm_rf(g_dir);
}

/* A torn append (a writer that crashed mid-line, or a short write) leaves a
 * fragment without '\n'. The next evfile_append must not glue its line onto
 * the fragment: the fragment becomes one INVALID line on its own, the new
 * event is applied. The fragment here would even parse as a valid, WRONG
 * event (prob 0.2 instead of 0.25) if it were terminated by a bare '\n'. */
static void test_torn_fragment_is_isolated(void)
{
    fresh_dir("ev_torn");
    put(EVFILE_HEADER "spike SOIL 0 100 40 0.2"); /* torn: "...0.25\n" never finished */
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "normal", 1), 0);
    CHECK_EQ_INT((int)f.st.applied, 0); /* incomplete: waits */
    struct sim_event u = {SIM_EV_UNPLUG, GH_SENSOR_SOIL, 72000.0, 72600.0, 0.0, 0.0};
    CHECK_EQ_INT(evfile_append(g_path, &u), 0);
    CHECK_EQ_INT(evfile_poll(&f, &s, -1), EVFILE_CHANGED);
    CHECK_EQ_INT((int)f.st.applied, 1);
    CHECK_EQ_INT((int)f.st.invalid, 1);
    const struct sim_event *ev;
    CHECK_EQ_INT((int)sim_events(&s, &ev), 1);
    CHECK(sim_events(&s, &ev) == 1 && same_event(&ev[0], &u));
    /* a fresh reader (restarted worker) agrees */
    struct evfile g;
    struct sim t;
    evfile_init(&g, g_path);
    evfile_load_sim(&g, &t, "normal", 1);
    CHECK(same_tables(&s, &t));
    /* an intact file gets no marker: the next append is a plain line */
    struct sim_event h = {SIM_EV_HEAT, SIM_TARGET_NONE, 118800.0, 154800.0, 10.0, 0.0};
    CHECK_EQ_INT(evfile_append(g_path, &h), 0);
    unsigned char *buf;
    size_t len;
    CHECK_EQ_INT(tmp_slurp(g_path, &buf, &len), 0);
    const char *tail = "unplug SOIL 72000 72600 0 0\nheat none 118800 154800 10 0\n";
    CHECK(len > strlen(tail) && memcmp(buf + len - strlen(tail), tail, strlen(tail)) == 0);
    free(buf);
    tmp_rm_rf(g_dir);
}

/* A REAL short write: RLIMIT_FSIZE lets only 10 bytes of the line land
 * (then EFBIG). evfile_append reports failure; the fragment it left must not
 * corrupt the next append, and the reader never applies a partial event. */
static void test_short_write_does_not_corrupt_next_append(void)
{
    fresh_dir("ev_short");
    CHECK_EQ_INT(evfile_create(g_path), 0);
    struct stat sb;
    CHECK_EQ_INT(stat(g_path, &sb), 0);
    struct sim_event sp = {SIM_EV_SPIKE, GH_SENSOR_SOIL, 0.0, 100.0, 40.0, 0.25};
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGXFSZ, SIG_IGN);
        struct rlimit rl = {(rlim_t)sb.st_size + 10, (rlim_t)sb.st_size + 10};
        if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
            _exit(3);
        _exit(evfile_append(g_path, &sp) == -1 ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0); /* failure was reported */
    CHECK_EQ_INT(stat(g_path, &sb), 0);
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    evfile_load_sim(&f, &s, "normal", 1);
    CHECK_EQ_INT((int)f.st.applied, 0); /* the partial spike is never applied */
    struct sim_event u = {SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 500.0, 900.0, 0.0, 0.0};
    CHECK_EQ_INT(evfile_append(g_path, &u), 0); /* retry by the CLI */
    evfile_poll(&f, &s, -1);
    CHECK_EQ_INT((int)f.st.applied, 1);
    CHECK_EQ_INT((int)f.st.invalid, 1);
    const struct sim_event *ev;
    CHECK(sim_events(&s, &ev) == 1 && same_event(&ev[0], &u));
    tmp_rm_rf(g_dir);
}

/* Numbers are plain decimal: hex floats, inf and nan are invalid. */
static void test_hex_and_special_numbers_invalid(void)
{
    struct sim_event e;
    const char *why;
    CHECK_EQ_INT(evfile_parse_line("heat none 0x10 7200 5 0", strlen("heat none 0x10 7200 5 0"), &e, &why), -1);
    CHECK_EQ_INT(evfile_parse_line("heat none 10 7200 0x1p2 0", strlen("heat none 10 7200 0x1p2 0"), &e, &why), -1);
    CHECK_EQ_INT(evfile_parse_line("heat none 10 inf 5 0", strlen("heat none 10 inf 5 0"), &e, &why), -1);
    CHECK_EQ_INT(evfile_parse_line("heat none 10 7200 5 nan", strlen("heat none 10 7200 5 nan"), &e, &why), -1);
    CHECK_EQ_INT(evfile_parse_line("heat none 1e1 7.2e3 +5 -0", strlen("heat none 1e1 7.2e3 +5 -0"), &e, &why), 0);
    CHECK(e.start_s == 10.0 && e.end_s == 7200.0 && e.mag == 5.0);
}

/* Writers are serialised by flock(LOCK_EX): while another writer holds the
 * lock (in the middle of its own, possibly multi-write, append),
 * evfile_append waits and adds nothing; it completes once the lock is
 * released. */
static void test_append_waits_for_writer_lock(void)
{
    fresh_dir("ev_lock");
    CHECK_EQ_INT(evfile_create(g_path), 0);
    int fd = open(g_path, O_RDWR | O_APPEND);
    CHECK(fd >= 0);
    CHECK_EQ_INT(flock(fd, LOCK_EX), 0); /* another writer is mid-append */
    struct stat before, during;
    CHECK_EQ_INT(stat(g_path, &before), 0);
    pid_t pid = fork();
    if (pid == 0) {
        struct sim_event u = {SIM_EV_UNPLUG, GH_SENSOR_SOIL, 100.0, 200.0, 0.0, 0.0};
        _exit(evfile_append(g_path, &u) == 0 ? 0 : 1);
    }
    usleep(300000);
    int status = 0;
    CHECK_EQ_INT((int)waitpid(pid, &status, WNOHANG), 0); /* still waiting */
    CHECK_EQ_INT(stat(g_path, &during), 0);
    CHECK(during.st_size == before.st_size);              /* wrote nothing yet */
    CHECK_EQ_INT(flock(fd, LOCK_UN), 0);
    close(fd);
    CHECK_EQ_INT((int)waitpid(pid, &status, 0), (int)pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ_INT(stat(g_path, &during), 0);
    CHECK(during.st_size > before.st_size);
    tmp_rm_rf(g_dir);
}

/* A writer process appends while a reader polls: every line is read exactly
 * once, whole, in order. The writer uses evfile_append_raw (no admission
 * check), so 200 lines reach the file and the reader's own capacity
 * rejection is exercised too. */
static void test_concurrent_appends(void)
{
    fresh_dir("ev_conc");
    CHECK_EQ_INT(evfile_create(g_path), 0);
    enum { N = 200 };
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        CHECK(0);
        return;
    }
    if (pid == 0) {
        for (int i = 0; i < N; i++) {
            struct sim_event e = {SIM_EV_SPIKE, GH_SENSOR_CLIMATE, 1000.0 * i, 1000.0 * i + 500.0, 2.5, 0.1};
            if (evfile_append_raw(g_path, &e) != 0)
                _exit(1);
            if (i % 20 == 0)
                usleep(1000);
        }
        _exit(0);
    }
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    sim_init(&s, "normal", 1, NULL);
    int status = 0, done = 0;
    while (!done) {
        evfile_poll(&f, &s, -1);
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            done = 1;
        else if (r < 0 && errno != EINTR)
            break;
    }
    evfile_poll(&f, &s, -1);
    CHECK(done && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(f.st.lines == N + 1); /* + the header */
    CHECK(f.st.invalid == 0);
    CHECK(f.st.applied + f.st.rejected == N);
    CHECK(f.st.applied == SIM_MAX_EVENTS);
    struct evfile g;
    struct sim want;
    evfile_init(&g, g_path);
    evfile_load_sim(&g, &want, "normal", 1);
    CHECK(same_tables(&s, &want));
    tmp_rm_rf(g_dir);
}

/* ---- injection admission (Awwad's B2 finding: the 16-event cap) ---- */

/* An event no other one overlaps: an unplug of LIGHT in slot i, far past
 * every built-in scenario event. */
static struct sim_event slot_event(int i)
{
    struct sim_event e = {SIM_EV_UNPLUG, GH_SENSOR_LIGHT, 300000.0 + 1000.0 * i,
                          300000.0 + 1000.0 * i + 100.0, 0.0, 0.0};
    return e;
}

static off_t file_size(const char *path)
{
    struct stat sb;
    return stat(path, &sb) == 0 ? sb.st_size : -1;
}

/* Built-in + accepted injected events = SIM_MAX_EVENTS exactly: the event
 * that fills the last slot is accepted, the next one is refused with
 * EVFILE_APPEND_FULL and nothing is written. Checked for scenarios with 0,
 * 1 and 3 built-in events. A restarted worker (a fresh reader) then builds
 * the same full table with no rejected line. */
static void test_append_capacity_boundary(void)
{
    static const struct {
        const char *scenario;
        size_t builtin;
    } sc[] = {{"normal", 0}, {"spike", 1}, {"recovery", 3}};
    for (size_t k = 0; k < sizeof sc / sizeof sc[0]; k++) {
        fresh_dir("ev_capb");
        write_conf(sc[k].scenario, 7);
        CHECK_EQ_INT(evfile_create(g_path), 0);
        size_t room = SIM_MAX_EVENTS - sc[k].builtin;
        struct evfile_admit info;
        for (size_t i = 0; i < room; i++) {
            struct sim_event e = slot_event((int)i);
            CHECK_EQ_INT(evfile_append_checked(g_path, &e, &info), EVFILE_APPEND_OK);
            CHECK(info.used == sc[k].builtin + i && info.builtin == sc[k].builtin);
            CHECK(info.capacity == SIM_MAX_EVENTS && info.reason[0] == '\0');
        }
        /* the 16th event (i = room - 1) was the last accepted one above */
        off_t full = file_size(g_path);
        struct sim_event e17 = slot_event((int)room);
        CHECK_EQ_INT(evfile_append_checked(g_path, &e17, &info), EVFILE_APPEND_FULL);
        CHECK(info.used == SIM_MAX_EVENTS && info.builtin == sc[k].builtin);
        CHECK(strstr(info.reason, "event table full") != NULL);
        CHECK_EQ_INT(evfile_append(g_path, &e17), EVFILE_APPEND_FULL); /* 18th try: same */
        CHECK(file_size(g_path) == full);                              /* nothing written */

        struct evfile f;
        struct sim s;
        evfile_init(&f, g_path);
        CHECK_EQ_INT(evfile_load_sim(&f, &s, sc[k].scenario, 7), 0);
        const struct sim_event *ev;
        CHECK_EQ_INT((int)sim_events(&s, &ev), SIM_MAX_EVENTS);
        CHECK(f.st.applied == room && f.st.rejected == 0 && f.st.invalid == 0);
        struct sim_event last = slot_event((int)room - 1);
        CHECK(same_event(&ev[SIM_MAX_EVENTS - 1], &last));
        tmp_rm_rf(g_dir);
    }
}

/* Any other refusal is reported too, with the workers' reason, and
 * nothing is written: an overlapping fault on the same sensor. */
static void test_append_rejected_reason(void)
{
    fresh_dir("ev_rej");
    CHECK_EQ_INT(evfile_create(g_path), 0);
    struct sim_event a = {SIM_EV_UNPLUG, GH_SENSOR_SOIL, 3600.0, 7200.0, 0.0, 0.0};
    struct sim_event b = {SIM_EV_STUCK, GH_SENSOR_SOIL, 5000.0, 9000.0, 0.0, 0.0};
    CHECK_EQ_INT(evfile_append(g_path, &a), 0);
    off_t size = file_size(g_path);
    struct evfile_admit info;
    CHECK_EQ_INT(evfile_append_checked(g_path, &b, &info), EVFILE_APPEND_REJECTED);
    CHECK(strstr(info.reason, "overlap") != NULL);
    CHECK(info.used == 1);
    CHECK(file_size(g_path) == size);
    tmp_rm_rf(g_dir);
}

/* Injection needs a run: the events file, a usable sim.conf, and a header
 * the workers accept. Each missing piece is EVFILE_APPEND_ERROR with no
 * byte written. */
static void test_append_requires_run_files(void)
{
    struct sim_event u = slot_event(0);
    fresh_dir("ev_req");
    CHECK_EQ_INT(evfile_append(g_path, &u), EVFILE_APPEND_ERROR); /* no events.txt */
    CHECK(file_size(g_path) == -1);
    CHECK_EQ_INT(evfile_create(g_path), 0);
    char conf[600];
    snprintf(conf, sizeof conf, "%s/sim.conf", g_dir);
    CHECK_EQ_INT(unlink(conf), 0);
    off_t size = file_size(g_path);
    struct evfile_admit info;
    CHECK_EQ_INT(evfile_append_checked(g_path, &u, &info), EVFILE_APPEND_ERROR); /* no sim.conf */
    CHECK(strstr(info.reason, "sim.conf") != NULL);
    CHECK(file_size(g_path) == size);
    tmp_rm_rf(g_dir);

    fresh_dir("ev_req_hdr");
    put("# gh-events v2: from the future\n");
    size = file_size(g_path);
    CHECK_EQ_INT(evfile_append_checked(g_path, &u, &info), EVFILE_APPEND_ERROR);
    CHECK(strstr(info.reason, "header") != NULL);
    CHECK(file_size(g_path) == size);
    tmp_rm_rf(g_dir);
}

/* Several injectors at once can never overfill the table together: the
 * check and the write are one step under the writer lock. 8 processes try
 * 4 events each (32 attempts, all distinct and valid): exactly
 * SIM_MAX_EVENTS succeed, every other attempt gets EVFILE_APPEND_FULL, and
 * the file holds exactly the accepted lines. */
static void test_concurrent_checked_appends(void)
{
    enum { PROCS = 8, EACH = 4 };
    fresh_dir("ev_cconc");
    CHECK_EQ_INT(evfile_create(g_path), 0);
    pid_t pids[PROCS];
    for (int p = 0; p < PROCS; p++) {
        pids[p] = fork();
        if (pids[p] < 0) {
            perror("fork");
            CHECK(0);
            return;
        }
        if (pids[p] == 0) {
            int ok = 0, full = 0;
            for (int i = 0; i < EACH; i++) {
                struct sim_event e = slot_event(p * EACH + i);
                int rc = evfile_append(g_path, &e);
                if (rc == EVFILE_APPEND_OK)
                    ok++;
                else if (rc == EVFILE_APPEND_FULL)
                    full++;
                else
                    _exit(99); /* anything else is a failure */
            }
            _exit(ok * 10 + full);
        }
    }
    int ok = 0, full = 0;
    for (int p = 0; p < PROCS; p++) {
        int status = 0;
        CHECK_EQ_INT((int)waitpid(pids[p], &status, 0), (int)pids[p]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 99);
        ok += WEXITSTATUS(status) / 10;
        full += WEXITSTATUS(status) % 10;
    }
    CHECK_EQ_INT(ok, SIM_MAX_EVENTS);
    CHECK_EQ_INT(full, PROCS * EACH - SIM_MAX_EVENTS);
    struct evfile f;
    struct sim s;
    evfile_init(&f, g_path);
    CHECK_EQ_INT(evfile_load_sim(&f, &s, "normal", 1), 0);
    CHECK(f.st.lines == 1 + SIM_MAX_EVENTS); /* header + accepted lines only */
    CHECK(f.st.applied == SIM_MAX_EVENTS && f.st.rejected == 0 && f.st.invalid == 0);
    tmp_rm_rf(g_dir);
}

int main(void)
{
    log_set_stderr(0); /* expected warnings would clutter the test output */
    RUN(test_parse_valid);
    RUN(test_parse_invalid);
    RUN(test_format_round_trip);
    RUN(test_poll_order_and_no_duplicates);
    RUN(test_split_line_applied_once);
    RUN(test_overlong_line_in_pieces);
    RUN(test_incremental_equals_startup);
    RUN(test_capacity_is_deterministic);
    RUN(test_overlap_rejected_and_retroactive_logged);
    RUN(test_header_versions);
    RUN(test_rewrite_detection);
    RUN(test_file_errors);
    RUN(test_create_and_append);
    RUN(test_torn_fragment_is_isolated);
    RUN(test_short_write_does_not_corrupt_next_append);
    RUN(test_hex_and_special_numbers_invalid);
    RUN(test_append_waits_for_writer_lock);
    RUN(test_concurrent_appends);
    RUN(test_append_capacity_boundary);
    RUN(test_append_rejected_reason);
    RUN(test_append_requires_run_files);
    RUN(test_concurrent_checked_appends);
    return TEST_REPORT();
}
