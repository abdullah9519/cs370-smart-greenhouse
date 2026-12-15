/* sup_hbline.c - the text of the supervisor's first heartbeat line. Pure:
 * no system calls, so tests can check worst-case values. Every snprintf
 * result is checked: a cut piece is counted, never silently dropped.
 * See supervisor.h. */
#include "supervisor.h"

#include <stdio.h>

#include "log.h"

/* The whole message plus the log prefix (timestamp, level, component, pid,
 * label: under 128 bytes) must fit in one log line. */
_Static_assert(SUP_HB_LINE_MAX + 128 <= LOG_LINE_MAX,
               "a full heartbeat line would be cut by log.c");

/* Advance *pos by snprintf's result k into a buffer of cap. 0, or 1 if the
 * piece was cut (or snprintf failed). */
static int advance(size_t *pos, size_t cap, int k)
{
    if (k < 0)
        return 1;
    if ((size_t)k >= cap - *pos) {
        *pos = cap - 1;
        return 1;
    }
    *pos += (size_t)k;
    return 0;
}

int sup_hb_child_fmt(char *out, size_t cap, const struct sup_hb_child *c)
{
    char pid[24] = "-", rss[24] = "-", cpu[24] = "-"; /* 24 > any long */
    if (c->pid > 0) {
        snprintf(pid, sizeof pid, "%ld", c->pid);
        snprintf(rss, sizeof rss, "%ld", c->rss_kb);
        snprintf(cpu, sizeof cpu, "%lld", c->cpu_ticks);
    }
    int k = snprintf(out, cap,
                     "%s pid=%s alive=%d state=%s restarts=%llu deaths=%llu hung=%llu "
                     "last_exit=%s rss_kb=%s cpu_ticks=%s",
                     c->name, pid, c->pid > 0, sup_state_name(c->state),
                     (unsigned long long)c->restarts, (unsigned long long)c->deaths,
                     (unsigned long long)c->hung, c->last_exit, rss, cpu);
    return k >= 0 && (size_t)k < cap ? 0 : -1;
}

int sup_hb_line_fmt(char *out, size_t cap, const struct sup_hb_totals *t,
                    const struct sup_hb_child *ch, int n)
{
    int cut = 0;
    size_t pos = 0;
    out[0] = '\0';
    cut += advance(&pos, cap,
                   snprintf(out, cap,
                            "heartbeat: uptime_s=%llu sup_pid=%ld sup_rss_kb=%ld "
                            "deaths_total=%llu restarts_total=%llu hung_total=%llu "
                            "sigkills_total=%llu",
                            (unsigned long long)t->uptime_s, t->sup_pid, t->sup_rss_kb,
                            (unsigned long long)t->deaths, (unsigned long long)t->restarts,
                            (unsigned long long)t->hung, (unsigned long long)t->sigkills));
    for (int i = 0; i < n; i++) {
        char part[SUP_HB_CHILD_MAX];
        if (sup_hb_child_fmt(part, sizeof part, &ch[i]) != 0)
            cut++;
        cut += advance(&pos, cap, snprintf(out + pos, cap - pos, " | %s", part));
    }
    return cut;
}
