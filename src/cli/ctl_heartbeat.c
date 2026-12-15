/* ctl_heartbeat.c - `greenhousectl heartbeat`: the supervisor's last
 * heartbeat summary, from logs/supervisor.log. Owner: Abdullah (src/cli).
 * Plan: B4. Line formats: docs/CONTRACT.md §3 "Supervisor process" (Logged
 * evidence) and the CLI section there.
 *
 * The supervisor logs, every GH_SUP_HEARTBEAT_SEC seconds, two lines:
 *   heartbeat: uptime_s=.. sup_pid=.. ... | hub pid=.. alive=.. ... | SOIL .. | CLIMATE .. | LIGHT ..
 *   heartbeat: hub_status age_ms=.. SOIL=.. records=.. stale=.. | ... | store=.. ...
 * plus a "startup: gh_supervisor" line when it starts and an
 * "orderly shutdown" line when it stops. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "cli_internal.h"

#define HB_TAG "heartbeat: uptime_s="
#define HB_HUB_TAG "heartbeat: hub_status"
#define STARTUP_TAG "startup: gh_supervisor"
#define SHUTDOWN_TAG "orderly shutdown"
#define HB_DEFAULT_SEC 60u /* the supervisor's default GH_SUP_HEARTBEAT_SEC */
#define HB_MAX_SEC 3600u

/* The newest line of one kind: its text (malloc'd), time and line number. */
struct last_line {
    char *text;
    uint64_t t_ns;
    uint64_t lineno; /* 0 = none seen */
};

static void keep(struct last_line *l, char **line, uint64_t t, uint64_t lineno)
{
    free(l->text);
    l->text = *line; /* take getline's buffer; it allocates a new one */
    *line = NULL;
    l->t_ns = t;
    l->lineno = lineno;
}

/* Heartbeat interval the supervisor uses: GH_SUP_HEARTBEAT_SEC if valid. */
static uint64_t hb_interval_s(void)
{
    const char *e = getenv("GH_SUP_HEARTBEAT_SEC");
    uint64_t v;
    if (e && ctl_parse_u64(e, 1, HB_MAX_SEC, &v) == 0)
        return v;
    return HB_DEFAULT_SEC;
}

static void chomp(char *s)
{
    size_t n = strlen(s);
    if (n > 0 && s[n - 1] == '\n')
        s[n - 1] = '\0';
}

/* Print the " | "-separated parts of the text after tag, one per line. */
static void print_parts(const struct ctl *c, const char *text, const char *tag)
{
    const char *p = strstr(text, tag);
    p = p ? p + strlen("heartbeat: ") : text;
    int first = 1;
    while (*p) {
        const char *bar = strstr(p, " | ");
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        if (first) {
            fprintf(c->out, "supervisor: %.*s\nchildren:\n", (int)n, p);
            first = 0;
        } else {
            const char *sp = memchr(p, ' ', n);
            size_t nl = sp ? (size_t)(sp - p) : n;
            fprintf(c->out, "  %-8.*s %.*s\n", (int)nl, p, sp ? (int)(n - nl - 1) : 0,
                    sp ? sp + 1 : "");
        }
        if (!bar)
            break;
        p = bar + 3;
    }
}

int ctl_cmd_heartbeat(const struct ctl *c, int argc, char **argv)
{
    (void)argv;
    if (argc != 0) {
        fprintf(c->err, "greenhousectl: heartbeat takes no arguments\n");
        return CTL_EXIT_USAGE;
    }
    char path[CTL_PATH_MAX];
    if (ctl_path(c, "logs/supervisor.log", path, sizeof path) != 0)
        return CTL_EXIT_USAGE;
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT) {
            fprintf(c->err,
                    "greenhousectl: no supervisor log at %s: the supervisor has not run here "
                    "(is GH_RUN_DIR right?)\n",
                    path);
            return CTL_EXIT_DOWN;
        }
        fprintf(c->err, "greenhousectl: cannot open %s: %s\n", path, strerror(errno));
        return CTL_EXIT_ERROR;
    }

    struct last_line hb = {0}, hub = {0}, up = {0}, down = {0};
    char *line = NULL;
    size_t cap = 0;
    uint64_t lineno = 0;
    while (getline(&line, &cap, f) >= 0) {
        lineno++;
        uint64_t t;
        if (ctl_parse_log_time(line, &t) != 0)
            continue;
        if (strstr(line, HB_TAG))
            keep(&hb, &line, t, lineno);
        else if (strstr(line, HB_HUB_TAG))
            keep(&hub, &line, t, lineno);
        else if (strstr(line, STARTUP_TAG))
            keep(&up, &line, t, lineno);
        else if (strstr(line, SHUTDOWN_TAG))
            keep(&down, &line, t, lineno);
    }
    int rc = CTL_EXIT_OK;
    if (ferror(f)) {
        fprintf(c->err, "greenhousectl: error reading %s\n", path);
        rc = CTL_EXIT_ERROR;
    }
    free(line);
    fclose(f); /* read-only stream */

    uint64_t interval = hb_interval_s();
    uint64_t limit_ns = (2u * interval + 5u) * CTL_NS_PER_S;
    char label[32], when[40];

    if (rc != CTL_EXIT_OK) {
        /* nothing more to say */
    } else if (hb.lineno == 0 && up.lineno == 0) {
        fprintf(c->err, "greenhousectl: no supervisor heartbeat in %s\n", path);
        rc = CTL_EXIT_DOWN;
    } else if (up.lineno > hb.lineno && up.lineno > down.lineno) {
        /* A supervisor started after the last heartbeat and has not logged
         * one yet (the first comes one interval after startup). */
        uint64_t age = c->now_real_ns > up.t_ns ? c->now_real_ns - up.t_ns : 0;
        ctl_log_label(up.text, label, sizeof label);
        ctl_print_label(c, label[0] ? label : "REAL");
        ctl_fmt_time(up.t_ns, when, sizeof when);
        fprintf(c->out, "supervisor started at %s (%.1f s ago), no heartbeat from it yet "
                        "(interval %llu s)\n",
                when, (double)age / 1e9, (unsigned long long)interval);
        if (age > limit_ns) {
            fprintf(c->err,
                    "greenhousectl: the supervisor started %.1f s ago and never logged a "
                    "heartbeat (limit %llu s): it is not running or is hung\n",
                    (double)age / 1e9, (unsigned long long)(limit_ns / CTL_NS_PER_S));
            rc = CTL_EXIT_DOWN;
        }
    } else if (hb.lineno == 0) {
        fprintf(c->err, "greenhousectl: no supervisor heartbeat in %s\n", path);
        rc = CTL_EXIT_DOWN;
    } else {
        uint64_t age = c->now_real_ns > hb.t_ns ? c->now_real_ns - hb.t_ns : 0;
        ctl_log_label(hb.text, label, sizeof label);
        ctl_print_label(c, label[0] ? label : "REAL");
        ctl_fmt_time(hb.t_ns, when, sizeof when);
        chomp(hb.text);
        fprintf(c->out, "last heartbeat: %s (%.1f s ago; interval %llu s), from %s\n", when,
                (double)age / 1e9, (unsigned long long)interval, path);
        print_parts(c, hb.text, HB_TAG);
        if (hub.lineno > hb.lineno) { /* logged right after it, same round */
            chomp(hub.text);
            /* " age_ms=.. SOIL=.." or "=missing (reason)" */
            const char *p = strstr(hub.text, HB_HUB_TAG) + strlen(HB_HUB_TAG);
            fprintf(c->out, "hub status (as the supervisor read it): %s\n", *p ? p + 1 : "");
        }
        if (down.lineno > hb.lineno) {
            ctl_fmt_time(down.t_ns, when, sizeof when);
            fprintf(c->err, "greenhousectl: the supervisor stopped (orderly shutdown at %s)\n",
                    when);
            rc = CTL_EXIT_DOWN;
        } else if (age > limit_ns) {
            fprintf(c->err,
                    "greenhousectl: the last heartbeat is %.1f s old (limit %llu s = 2 x "
                    "GH_SUP_HEARTBEAT_SEC + 5): the supervisor is not running or is hung\n",
                    (double)age / 1e9, (unsigned long long)(limit_ns / CTL_NS_PER_S));
            rc = CTL_EXIT_DOWN;
        }
    }
    free(hb.text);
    free(hub.text);
    free(up.text);
    free(down.text);
    return rc;
}
