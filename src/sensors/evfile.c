/* evfile.c - reader and writer for the shared events file. See evfile.h for
 * the format and the rules that keep every worker's event table identical. */
#include "evfile.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gh_common.h"
#include "log.h"
#include "sensors_internal.h"
#include "simconf.h"

#define READ_CHUNK 4096

int evfile_init(struct evfile *f, const char *path)
{
    if (!f || !path)
        return -1;
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof f->path)
        return -1;
    memset(f, 0, sizeof *f);
    memcpy(f->path, path, n + 1);
    return 0;
}

void evfile_reset(struct evfile *f)
{
    uint64_t read_errors = f->st.read_errors; /* cumulative across rebuilds */
    f->offset = 0;
    f->have_id = 0;
    f->dev = f->ino = 0;
    f->line_len = 0;
    f->skipping = 0;
    f->refused = 0;
    memset(&f->st, 0, sizeof f->st);
    f->st.read_errors = read_errors;
}

/* ---- parsing ---- */

/* A finite decimal number using the whole token. Only digits, sign, '.'
 * and an exponent are allowed, so strtod's hex floats ("0x10", "0x1p2"),
 * "inf" and "nan" are refused before strtod sees them. */
static int parse_num(const char *tok, double *out)
{
    for (const char *p = tok; *p; p++)
        if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == '+' || *p == '-' || *p == 'e' ||
              *p == 'E'))
            return -1;
    errno = 0;
    char *end = NULL;
    double v = strtod(tok, &end);
    if (end == tok || *end != '\0' || errno == ERANGE || !isfinite(v))
        return -1;
    *out = v;
    return 0;
}

int evfile_parse_line(const char *line, size_t len, struct sim_event *out, const char **why)
{
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    if (!line || !out) {
        *why = "NULL argument";
        return -1;
    }
    if (len > EVFILE_LINE_MAX) {
        *why = "line too long (limit 255 bytes)";
        return -1;
    }
    char buf[EVFILE_LINE_MAX + 1];
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)line[i];
        if ((c < 0x20 && c != '\t' && c != '\r') || c == 0x7f) {
            *why = "control byte in line";
            return -1;
        }
    }
    memcpy(buf, line, len);
    buf[len] = '\0';

    char *tok[7];
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, " \t\r", &save); t; t = strtok_r(NULL, " \t\r", &save)) {
        if (n == 7)
            break;
        tok[n++] = t;
    }
    if (n != 6) {
        *why = "expected 6 fields: type target start_s end_s mag prob";
        return -1;
    }

    struct sim_event e;
    memset(&e, 0, sizeof e);
    if (sim_event_lookup(tok[0], &e.type) != 0) {
        *why = "unknown event type";
        return -1;
    }
    if (strcmp(tok[1], "none") == 0) {
        e.target = SIM_TARGET_NONE;
    } else {
        int found = 0;
        for (int i = 0; i < GH_SENSOR_COUNT; i++) {
            if (strcmp(tok[1], gh_sensor_name((enum gh_sensor)i)) == 0) {
                e.target = (enum gh_sensor)i;
                found = 1;
            }
        }
        if (!found) {
            *why = "target must be none, SOIL, CLIMATE or LIGHT";
            return -1;
        }
    }
    if (parse_num(tok[2], &e.start_s) != 0) {
        *why = "start_s is not a finite decimal number";
        return -1;
    }
    if (parse_num(tok[3], &e.end_s) != 0) {
        *why = "end_s is not a finite decimal number";
        return -1;
    }
    if (parse_num(tok[4], &e.mag) != 0) {
        *why = "mag is not a finite decimal number";
        return -1;
    }
    if (parse_num(tok[5], &e.prob) != 0) {
        *why = "prob is not a finite decimal number";
        return -1;
    }
    *out = e;
    return 0;
}

/* ---- formatting ---- */

/* Shortest text that reads back as exactly v. Whole numbers print plainly
 * (72000, not 7.2e+04), so hand-written and generated lines look alike. */
static int fmt_num(double v, char *out, size_t cap)
{
    if (!isfinite(v))
        return -1;
    int n;
    if (v == floor(v) && fabs(v) < 1e15) {
        n = snprintf(out, cap, "%.0f", v);
        return (n < 0 || (size_t)n >= cap) ? -1 : n;
    }
    for (int p = 1; p <= 17; p++) {
        n = snprintf(out, cap, "%.*g", p, v);
        if (n < 0 || (size_t)n >= cap)
            return -1;
        if (strtod(out, NULL) == v)
            return n;
    }
    return -1; /* not reached: 17 significant digits always round-trip */
}

int evfile_format_line(const struct sim_event *e, char *buf, size_t cap)
{
    if (!e || !buf)
        return -1;
    if ((unsigned)e->type >= SIM_EV_COUNT)
        return -1;
    const char *target;
    if (e->target == SIM_TARGET_NONE)
        target = "none";
    else if ((unsigned)e->target < GH_SENSOR_COUNT)
        target = gh_sensor_name(e->target);
    else
        return -1;
    char a[40], b[40], c[40], d[40];
    if (fmt_num(e->start_s, a, sizeof a) < 0 || fmt_num(e->end_s, b, sizeof b) < 0 ||
        fmt_num(e->mag, c, sizeof c) < 0 || fmt_num(e->prob, d, sizeof d) < 0)
        return -1;
    int n = snprintf(buf, cap, "%s %s %s %s %s %s\n", sim_event_name(e->type), target, a, b, c, d);
    if (n < 0 || (size_t)n >= cap || n - 1 > EVFILE_LINE_MAX)
        return -1;
    return n;
}

/* ---- reading ---- */

/* Count and log a failed system call; the same errno is logged only once in
 * a row, so a persistent problem does not flood the log. */
static void read_error(struct evfile *f, const char *call)
{
    int e = errno;
    f->st.read_errors++;
    if (e != f->last_err) {
        char what[EVFILE_PATH_MAX + 32];
        snprintf(what, sizeof what, "%s(%s)", call, f->path);
        log_errno(what);
        f->last_err = e;
    }
    errno = e;
}

/* Line 1 "# gh-events v<N>...": N must be 1 (followed by ':' ' ' or end). */
static int header_ok(const char *line, size_t len)
{
    static const char pfx[] = "# gh-events v";
    size_t pl = sizeof pfx - 1;
    if (len < pl || memcmp(line, pfx, pl) != 0)
        return 1; /* not a version header: an ordinary comment */
    size_t i = pl, digits = 0;
    unsigned long v = 0;
    while (i < len && line[i] >= '0' && line[i] <= '9' && digits < 6) {
        v = v * 10 + (unsigned long)(line[i] - '0');
        i++;
        digits++;
    }
    if (digits == 0 || v != 1)
        return 0;
    return i == len || line[i] == ':' || line[i] == ' ' || line[i] == '\r';
}

static void process_line(struct evfile *f, struct sim *s, const char *line, size_t len, double now)
{
    uint64_t no = f->st.lines; /* 1-based, already counted */
    if (no == 1 && !header_ok(line, len)) {
        f->refused = 1;
        if (!f->quiet)
            LOG_ERROR("%s: unsupported header \"%.60s\": whole file refused (this build reads "
                  "gh-events v1)", EVFILE_NAME, line);
        return;
    }
    if (f->refused)
        return;
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r'))
        i++;
    if (i == len || line[i] == '#')
        return; /* blank line or comment */

    struct sim_event e;
    const char *why = NULL;
    if (evfile_parse_line(line, len, &e, &why) != 0) {
        f->st.invalid++;
        if (!f->quiet)
            LOG_WARN("%s line %llu invalid: %s: \"%.80s\"", EVFILE_NAME, (unsigned long long)no, why, line);
        return;
    }
    why = sim_event_check(s, &e);
    if (why) {
        f->st.rejected++;
        if (!f->quiet)
            LOG_WARN("%s line %llu rejected: %s", EVFILE_NAME, (unsigned long long)no, why);
        return;
    }
    if (sim_add_event(s, &e) != 0) { /* cannot happen after the check above */
        f->st.rejected++;
        LOG_ERROR("%s line %llu: sim_add_event failed after sim_event_check passed", EVFILE_NAME,
                  (unsigned long long)no);
        return;
    }
    f->st.applied++;
    if (f->quiet)
        return;
    char canon[EVFILE_LINE_MAX + 2];
    int n = evfile_format_line(&e, canon, sizeof canon);
    if (n > 0)
        canon[n - 1] = '\0';
    else
        snprintf(canon, sizeof canon, "?");
    LOG_INFO("%s line %llu applied: %s", EVFILE_NAME, (unsigned long long)no, canon);
    if (now >= 0.0 && e.start_s < now)
        LOG_WARN("%s line %llu: retroactive event (starts at sim t=%.3f s, now %.3f s); applied "
                 "anyway so every worker agrees", EVFILE_NAME, (unsigned long long)no, e.start_s, now);
}

/* Feed new bytes into the line assembler. */
static void feed(struct evfile *f, struct sim *s, const char *p, size_t n, double now)
{
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == '\n') {
            f->st.lines++;
            if (f->skipping) {
                f->skipping = 0;
                if (!f->refused) {
                    f->st.invalid++;
                    if (!f->quiet)
                        LOG_WARN("%s line %llu invalid: line too long (limit %d bytes)", EVFILE_NAME,
                             (unsigned long long)f->st.lines, EVFILE_LINE_MAX);
                }
            } else {
                f->line[f->line_len] = '\0';
                process_line(f, s, f->line, f->line_len, now);
            }
            f->line_len = 0;
            continue;
        }
        if (f->skipping)
            continue;
        if (f->line_len == EVFILE_LINE_MAX) {
            f->skipping = 1; /* drop the rest of this line, up to its '\n' */
            f->line_len = 0;
            continue;
        }
        f->line[f->line_len++] = c;
    }
}

int evfile_poll(struct evfile *f, struct sim *s, double now_sim_s)
{
    if (!f || !s)
        return -1;
    struct stat sb;
    if (stat(f->path, &sb) != 0) {
        if (errno == ENOENT) {
            f->last_err = 0;
            if (f->have_id || f->offset > 0) {
                LOG_ERROR("%s deleted after it was read: append-only contract broken; rebuilding "
                          "the simulator from scratch", EVFILE_NAME);
                return EVFILE_REWRITTEN;
            }
            return EVFILE_NOTHING; /* no events file (yet): no events */
        }
        read_error(f, "stat");
        return -1;
    }
    if (!S_ISREG(sb.st_mode)) {
        errno = EISDIR;
        if (!S_ISDIR(sb.st_mode))
            errno = EINVAL;
        read_error(f, "stat (not a regular file)");
        return -1;
    }
    if (f->have_id && ((uint64_t)sb.st_dev != f->dev || (uint64_t)sb.st_ino != f->ino)) {
        LOG_ERROR("%s was replaced (new inode): append-only contract broken; rebuilding the "
                  "simulator from scratch", EVFILE_NAME);
        return EVFILE_REWRITTEN;
    }
    if ((int64_t)sb.st_size < f->offset) {
        LOG_ERROR("%s shrank from %lld to %lld bytes: append-only contract broken; rebuilding "
                  "the simulator from scratch", EVFILE_NAME, (long long)f->offset,
                  (long long)sb.st_size);
        return EVFILE_REWRITTEN;
    }
    f->have_id = 1;
    f->dev = (uint64_t)sb.st_dev;
    f->ino = (uint64_t)sb.st_ino;
    if ((int64_t)sb.st_size == f->offset) {
        f->last_err = 0;
        return EVFILE_NOTHING;
    }

    int fd = open(f->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        read_error(f, "open");
        return -1;
    }
    int rc = EVFILE_CHANGED;
    int64_t end = (int64_t)sb.st_size; /* read up to the size we saw; more next time */
    char buf[READ_CHUNK];
    while (f->offset < end) {
        size_t want = (size_t)(end - f->offset < READ_CHUNK ? end - f->offset : READ_CHUNK);
        ssize_t n = pread(fd, buf, want, (off_t)f->offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            read_error(f, "pread");
            rc = -1;
            break;
        }
        if (n == 0)
            break; /* shrank under us: the next poll sees it */
        f->offset += n;
        feed(f, s, buf, (size_t)n, now_sim_s);
    }
    if (close(fd) != 0)
        read_error(f, "close");
    if (rc != -1)
        f->last_err = 0;
    return rc;
}

int evfile_load_sim(struct evfile *f, struct sim *s, const char *scenario, uint64_t seed)
{
    if (!f || !s || !scenario)
        return -1;
    struct sim base;
    int irc = sim_init(&base, scenario, seed, NULL);
    if (irc != 0) {
        LOG_ERROR("sim_init(scenario=%s, seed=%llu) failed (%d)", scenario,
                  (unsigned long long)seed, irc);
        return -1;
    }
    /* If the file is rewritten while we read it, start over (bounded). */
    struct sim tmp;
    int rc = EVFILE_NOTHING;
    for (int attempt = 0; attempt < 3; attempt++) {
        tmp = base;
        evfile_reset(f);
        rc = evfile_poll(f, &tmp, -1.0);
        if (rc != EVFILE_REWRITTEN)
            break;
    }
    *s = tmp;
    return (rc < 0 || rc == EVFILE_REWRITTEN) ? 1 : 0;
}

/* ---- writing ---- */

/* Write all of buf[0..len) to fd, retrying EINTR and short writes. Returns
 * the number of bytes written (len on success); errno is set if less. */
static size_t write_some(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, buf + done, len - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (w == 0) {
            errno = EIO;
            break;
        }
        done += (size_t)w;
    }
    return done;
}

/* Admission (caller holds the writer lock): would every worker apply e
 * after the current file? EVFILE_APPEND_OK, _FULL, _REJECTED or _ERROR. */
static int admit(const char *path, const struct sim_event *e, struct evfile_admit *info)
{
    char conf[EVFILE_PATH_MAX + 16];
    const char *slash = strrchr(path, '/');
    if (slash)
        snprintf(conf, sizeof conf, "%.*s/sim.conf", (int)(slash - path), path);
    else
        snprintf(conf, sizeof conf, "sim.conf");
    struct simconf sc;
    char err[256];
    if (simconf_load(conf, &sc, err, sizeof err) != 0) {
        LOG_ERROR("cannot inject into %s: %s (the run's scenario decides how many event slots "
                  "are free)", path, err);
        snprintf(info->reason, sizeof info->reason, "no usable sim.conf next to the events file");
        return EVFILE_APPEND_ERROR;
    }
    /* Exactly what a worker builds at startup, without its per-line log. */
    struct evfile chk;
    struct sim tab;
    if (evfile_init(&chk, path) != 0)
        return EVFILE_APPEND_ERROR;
    chk.quiet = 1;
    if (evfile_load_sim(&chk, &tab, sc.scenario, sc.seed) != 0) {
        LOG_ERROR("cannot inject into %s: could not read it completely", path);
        snprintf(info->reason, sizeof info->reason, "events file could not be read");
        return EVFILE_APPEND_ERROR;
    }
    if (chk.refused) {
        LOG_ERROR("cannot inject into %s: its header is not gh-events v1, so the workers "
                  "refuse the whole file", path);
        snprintf(info->reason, sizeof info->reason, "events file header is not gh-events v1");
        return EVFILE_APPEND_ERROR;
    }
    const struct sim_event *ev;
    info->used = sim_events(&tab, &ev);
    info->builtin = info->used >= chk.st.applied ? info->used - (size_t)chk.st.applied : 0;
    info->capacity = SIM_MAX_EVENTS;
    if (info->used >= SIM_MAX_EVENTS) {
        snprintf(info->reason, sizeof info->reason,
                 "event table full: %zu of %d slots used (%zu by scenario %s)", info->used,
                 SIM_MAX_EVENTS, info->builtin, sc.scenario);
        LOG_ERROR("event NOT injected into %s: %s", path, info->reason);
        return EVFILE_APPEND_FULL;
    }
    const char *why = sim_event_check(&tab, e);
    if (why) {
        snprintf(info->reason, sizeof info->reason, "%s", why);
        LOG_ERROR("event NOT injected into %s: the workers would reject it: %s", path, why);
        return EVFILE_APPEND_REJECTED;
    }
    return EVFILE_APPEND_OK;
}

static int append_line(const char *path, const struct sim_event *e, struct evfile_admit *info)
{
    /* room for the torn-line marker + '\n' in front of the line */
    char out[sizeof EVFILE_TORN_MARK + EVFILE_LINE_MAX + 2];
    size_t pre = 0;
    char line[EVFILE_LINE_MAX + 2];
    int n = evfile_format_line(e, line, sizeof line);
    if (!path || n < 0) {
        LOG_ERROR("evfile_append: invalid event or path");
        return -1;
    }
    char what[EVFILE_PATH_MAX + 32];
    /* O_RDWR: the last byte is read back to detect a torn line. No O_CREAT:
     * the supervisor creates the file with its header (evfile_create); a
     * file created here would lack it, and a typo'd run directory would
     * "succeed" with nobody reading. */
    int fd = open(path, O_RDWR | O_APPEND | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        snprintf(what, sizeof what, "open(%s)", path);
        log_errno(what);
        if (err == ENOENT)
            LOG_ERROR("%s does not exist: events are injected only into a run whose supervisor "
                      "created it", path);
        return -1;
    }
    int rc = 0;
    /* Writers are serialised: the torn check and the append below are one
     * step, and a line that needs two write() calls is never interleaved
     * with another writer's. Readers take no lock: they only ever consume
     * complete lines, so a line that lands in pieces is still read once. */
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR)
            continue;
        snprintf(what, sizeof what, "flock(%s)", path);
        log_errno(what);
        rc = -1;
        goto out;
    }
    if (info) {
        rc = admit(path, e, info);
        if (rc != EVFILE_APPEND_OK)
            goto out;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        snprintf(what, sizeof what, "fstat(%s)", path);
        log_errno(what);
        rc = -1;
        goto out;
    }
    if (sb.st_size > 0) {
        char last = '\n';
        ssize_t r;
        do {
            r = pread(fd, &last, 1, (off_t)(sb.st_size - 1));
        } while (r < 0 && errno == EINTR);
        if (r != 1) {
            snprintf(what, sizeof what, "pread(%s)", path);
            if (r < 0)
                log_errno(what);
            else
                LOG_ERROR("%s: could not read the last byte", what);
            rc = -1;
            goto out;
        }
        if (last != '\n') {
            /* An earlier append was torn (crash or short write). Close
             * that fragment with a token no parser accepts, so it becomes
             * ONE invalid line on its own: it can never merge with our
             * line, and a truncated number in it can never be read as a
             * different, valid event. */
            LOG_WARN("%s ends with an incomplete line (torn append); marking it invalid "
                     "before appending", path);
            memcpy(out, EVFILE_TORN_MARK "\n", sizeof EVFILE_TORN_MARK);
            pre = sizeof EVFILE_TORN_MARK; /* marker + '\n' (sizeof counts the NUL) */
        }
    }
    memcpy(out + pre, line, (size_t)n);
    size_t len = pre + (size_t)n;
    size_t done = write_some(fd, out, len);
    if (done < len) {
        int err = errno;
        snprintf(what, sizeof what, "write(%s)", path);
        errno = err;
        log_errno(what);
        LOG_ERROR("%s: append incomplete (%zu of %zu bytes)", path, done, len);
        if (done > pre) {
            /* Part of OUR line landed: close it as invalid at once. If this
             * fails too (disk full), the next append repairs it. */
            static const char mark[] = EVFILE_TORN_MARK "\n";
            if (write_some(fd, mark, sizeof mark - 1) != sizeof mark - 1)
                LOG_ERROR("%s: could not mark the torn line; the next append will", path);
        }
        rc = -1;
    }
    if (rc == 0 && fsync(fd) != 0) {
        snprintf(what, sizeof what, "fsync(%s)", path);
        log_errno(what);
        rc = -1;
    }
out:
    if (close(fd) != 0) { /* also releases the lock */
        snprintf(what, sizeof what, "close(%s)", path);
        log_errno(what);
        if (rc == 0)
            rc = -1;
    }
    return rc;
}

int evfile_append_checked(const char *path, const struct sim_event *e, struct evfile_admit *info)
{
    struct evfile_admit local;
    if (!info)
        info = &local;
    memset(info, 0, sizeof *info);
    return append_line(path, e, info);
}

int evfile_append(const char *path, const struct sim_event *e)
{
    return evfile_append_checked(path, e, NULL);
}

int evfile_append_raw(const char *path, const struct sim_event *e)
{
    return append_line(path, e, NULL);
}

int evfile_create(const char *path)
{
    if (!path)
        return -1;
    return sens_write_atomic(path, EVFILE_HEADER, strlen(EVFILE_HEADER));
}
