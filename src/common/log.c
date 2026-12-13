/* log.c - see log.h for the line format and guarantees. */
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_LINE_MAX 1024

static char g_component[32] = "?";
static char g_label[32] = "";
static int g_fd = -1;
static int g_to_stderr = 1;
static int g_write_failed_reported = 0;
static enum log_level g_min = LOG_LVL_INFO;

static const char *level_name(enum log_level l)
{
    switch (l) {
    case LOG_LVL_DEBUG: return "DEBUG";
    case LOG_LVL_INFO: return "INFO ";
    case LOG_LVL_WARN: return "WARN ";
    case LOG_LVL_ERROR: return "ERROR";
    default: return "?????";
    }
}

/* Write all of buf, retrying on EINTR and short writes. 0 or -1 (errno set). */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Last-resort report when logging itself fails; cannot use log_msg. */
static void report_raw(const char *what, int err)
{
    char ebuf[128];
    if (strerror_r(err, ebuf, sizeof ebuf) != 0)
        snprintf(ebuf, sizeof ebuf, "errno %d", err);
    char line[256];
    int n = snprintf(line, sizeof line, "log[%ld]: %s: %s\n", (long)getpid(), what, ebuf);
    if (n > 0)
        (void)write_all(STDERR_FILENO, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

static void copy_trunc(char *dst, size_t cap, const char *src)
{
    if (!src)
        src = "";
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int log_init(const char *component, const char *path)
{
    copy_trunc(g_component, sizeof g_component, component && *component ? component : "?");
    if (g_fd >= 0) {
        if (close(g_fd) != 0)
            report_raw("close(previous log file)", errno);
        g_fd = -1;
    }
    g_write_failed_reported = 0;
    if (!path)
        return 0;
    g_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_fd < 0) {
        int e = errno;
        char what[300];
        snprintf(what, sizeof what, "open(%s)", path);
        report_raw(what, e);
        return -1;
    }
    return 0;
}

void log_set_label(const char *label)
{
    copy_trunc(g_label, sizeof g_label, label);
}

void log_set_level(enum log_level lvl)
{
    g_min = lvl;
}

void log_set_stderr(int enabled)
{
    g_to_stderr = enabled ? 1 : 0;
}

static void vlog(enum log_level lvl, const char *fmt, va_list ap)
{
    if (lvl < g_min)
        return;
    int saved = errno;

    char line[LOG_LINE_MAX];
    size_t pos = 0;

    struct timespec ts;
    struct tm tm;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || !gmtime_r(&ts.tv_sec, &tm)) {
        memset(&tm, 0, sizeof tm);
        ts.tv_nsec = 0;
    }
    pos += strftime(line, sizeof line, "%Y-%m-%dT%H:%M:%S", &tm);

    int n = snprintf(line + pos, sizeof line - pos, ".%03ldZ %s %s[%ld] ",
                     ts.tv_nsec / 1000000L, level_name(lvl), g_component, (long)getpid());
    if (n > 0)
        pos += (size_t)n < sizeof line - pos ? (size_t)n : sizeof line - pos - 1;

    if (g_label[0] && pos < sizeof line - 1) {
        n = snprintf(line + pos, sizeof line - pos, "[%s] ", g_label);
        if (n > 0)
            pos += (size_t)n < sizeof line - pos ? (size_t)n : sizeof line - pos - 1;
    }

    if (pos < sizeof line - 1) {
        n = vsnprintf(line + pos, sizeof line - pos, fmt, ap);
        if (n > 0)
            pos += (size_t)n < sizeof line - pos ? (size_t)n : sizeof line - pos - 1;
    }

    /* Always end with exactly one newline, truncating if needed. */
    if (pos >= sizeof line - 1)
        pos = sizeof line - 2;
    line[pos++] = '\n';

    if (g_fd >= 0 && write_all(g_fd, line, pos) != 0 && !g_write_failed_reported) {
        g_write_failed_reported = 1;
        report_raw("write(log file)", errno);
    }
    if (g_to_stderr)
        (void)write_all(STDERR_FILENO, line, pos); /* nowhere left to report */

    errno = saved;
}

void log_msg(enum log_level lvl, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(lvl, fmt, ap);
    va_end(ap);
}

void log_errno(const char *what)
{
    int e = errno;
    char ebuf[128];
    if (strerror_r(e, ebuf, sizeof ebuf) != 0)
        snprintf(ebuf, sizeof ebuf, "unknown error");
    log_msg(LOG_LVL_ERROR, "%s: %s (errno=%d)", what ? what : "?", ebuf, e);
    errno = e;
}

void log_close(void)
{
    if (g_fd >= 0) {
        if (close(g_fd) != 0)
            report_raw("close(log file)", errno);
        g_fd = -1;
    }
}
