/* ctl_runfile.c - small readers and parsers for greenhousectl.
 * Owner: Abdullah (src/cli). Plan: B4. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cli_internal.h"

int ctl_path(const struct ctl *c, const char *rel, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "%s/%s", c->run_dir, rel);
    if (n < 0 || (size_t)n >= cap) {
        fprintf(c->err, "greenhousectl: run directory path too long: %s\n", c->run_dir);
        return -1;
    }
    return 0;
}

int ctl_read_file(const char *path, size_t max, char **buf, size_t *len)
{
    *buf = NULL;
    *len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    if (!S_ISREG(sb.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    char *b = malloc(max + 1);
    if (!b) {
        close(fd);
        errno = ENOMEM;
        return -1;
    }
    size_t got = 0;
    for (;;) {
        if (got == max + 1)
            break;
        ssize_t n = read(fd, b + got, max + 1 - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            free(b);
            close(fd);
            errno = e;
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd); /* read-only: a close error loses nothing */
    if (got > max) {
        free(b);
        errno = EFBIG;
        return -1;
    }
    b[got] = '\0';
    *buf = b;
    *len = got;
    return 0;
}

int ctl_kv_get(const char *text, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (const char *line = text; line && *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len > klen && memcmp(line, key, klen) == 0 && line[klen] == '=') {
            if (cap == 0)
                return -1;
            size_t n = len - klen - 1;
            if (n >= cap)
                n = cap - 1;
            memcpy(out, line + klen + 1, n);
            out[n] = '\0';
            return 0;
        }
        line = nl ? nl + 1 : NULL;
    }
    return -1;
}

int ctl_parse_u64(const char *s, uint64_t min, uint64_t max, uint64_t *out)
{
    if (!s || !*s || strlen(s) > 19) /* 19 digits always fit in a u64 */
        return -1;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        v = v * 10u + (uint64_t)(*p - '0');
    }
    if (v < min || v > max)
        return -1;
    *out = v;
    return 0;
}

int ctl_parse_double(const char *s, double *out)
{
    if (!s || !*s)
        return -1;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v))
        return -1;
    *out = v;
    return 0;
}

static int digits(const char *p, int n, int *out)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9')
            return -1;
        v = v * 10 + (p[i] - '0');
    }
    *out = v;
    return 0;
}

int ctl_parse_log_time(const char *line, uint64_t *ns)
{
    /* 0123456789012345678901234
     * 2026-12-14T10:00:00.123Z */
    if (strlen(line) < 24 || line[4] != '-' || line[7] != '-' || line[10] != 'T' ||
        line[13] != ':' || line[16] != ':' || line[19] != '.' || line[23] != 'Z')
        return -1;
    int Y, M, D, h, m, s, ms;
    if (digits(line, 4, &Y) || digits(line + 5, 2, &M) || digits(line + 8, 2, &D) ||
        digits(line + 11, 2, &h) || digits(line + 14, 2, &m) || digits(line + 17, 2, &s) ||
        digits(line + 20, 3, &ms))
        return -1;
    if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || m > 59 || s > 60)
        return -1;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = s;
    time_t t = timegm(&tm);
    if (t < 0)
        return -1;
    *ns = (uint64_t)t * CTL_NS_PER_S + (uint64_t)ms * CTL_NS_PER_MS;
    return 0;
}

void ctl_log_label(const char *line, char *out, size_t cap)
{
    if (cap == 0)
        return;
    out[0] = '\0';
    /* "<ts> LEVEL comp[pid] [LABEL] msg": the label is the first " [" after
     * the "comp[pid]" field, which ends in "] ". */
    const char *p = strstr(line, "] [");
    if (!p)
        return;
    p += 3;
    const char *q = strchr(p, ']');
    if (!q)
        return;
    size_t n = (size_t)(q - p);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

void ctl_fmt_time(uint64_t t_ns, char *out, size_t cap)
{
    time_t t = (time_t)(t_ns / CTL_NS_PER_S);
    struct tm tm;
    if (cap == 0)
        return;
    if (!gmtime_r(&t, &tm)) {
        snprintf(out, cap, "?");
        return;
    }
    char base[32];
    if (strftime(base, sizeof base, "%Y-%m-%dT%H:%M:%S", &tm) == 0) {
        snprintf(out, cap, "?");
        return;
    }
    snprintf(out, cap, "%s.%03uZ", base, (unsigned)((t_ns % CTL_NS_PER_S) / CTL_NS_PER_MS));
}

int ctl_backend_parse(const char *name, enum gh_backend *out)
{
    for (int b = 0; b < GH_BACKEND_COUNT; b++)
        if (strcmp(name, gh_backend_name((enum gh_backend)b)) == 0) {
            *out = (enum gh_backend)b;
            return 0;
        }
    return -1;
}

void ctl_print_label(const struct ctl *c, const char *name)
{
    enum gh_backend b;
    if (ctl_backend_parse(name, &b) != 0)
        fprintf(c->out, "DATA: %s (unknown backend label; not known to be real measurements)\n",
                name);
    else if (b == GH_BACKEND_SIM)
        fprintf(c->out, "DATA: SIMULATED (synthesized by the simulator, not real measurements)\n");
    else if (b == GH_BACKEND_REPLAY)
        fprintf(c->out, "DATA: REPLAY (a recorded trace played back, not live measurements)\n");
    else
        fprintf(c->out, "DATA: REAL (hardware measurements)\n");
}

int ctl_sensor_parse(const char *name, enum gh_sensor *out)
{
    for (int s = 0; s < GH_SENSOR_COUNT; s++)
        if (strcmp(name, gh_sensor_name((enum gh_sensor)s)) == 0) {
            *out = (enum gh_sensor)s;
            return 0;
        }
    return -1;
}
