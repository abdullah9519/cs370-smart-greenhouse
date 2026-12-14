/* sup_proc.c - small readers for the supervisor's heartbeat line: a child's
 * RSS and CPU ticks from /proc, and key=value lines of the hub's status
 * file. See supervisor.h. Nothing here logs: the caller decides (failures
 * are expected when a child has just died). */
#include "supervisor.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

long sup_read_file(const char *path, char *buf, size_t cap)
{
    if (cap == 0) {
        errno = ERANGE;
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    /* /proc files report size 0: read until EOF */
    size_t len = 0;
    for (;;) {
        if (len == cap - 1) {
            char extra;
            ssize_t m = read(fd, &extra, 1);
            int e = errno;
            (void)close(fd);
            if (m == 0)
                break;
            errno = m < 0 ? e : ERANGE;
            return -1;
        }
        ssize_t n = read(fd, buf + len, cap - 1 - len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int e = errno;
            (void)close(fd);
            errno = e;
            return -1;
        }
        if (n == 0) {
            (void)close(fd);
            break;
        }
        len += (size_t)n;
    }
    buf[len] = '\0';
    return (long)len;
}

long sup_proc_rss_kb(pid_t pid)
{
    char path[64], buf[4096];
    snprintf(path, sizeof path, "/proc/%ld/status", (long)pid);
    if (sup_read_file(path, buf, sizeof buf) < 0)
        return -1;
    const char *p = strstr(buf, "\nVmRSS:");
    if (!p) {
        errno = ENOENT; /* kernel thread or zombie: no VmRSS line */
        return -1;
    }
    char *end;
    long kb = strtol(p + 7, &end, 10);
    if (end == p + 7 || kb < 0) {
        errno = EINVAL;
        return -1;
    }
    return kb;
}

long long sup_proc_cpu_ticks(pid_t pid)
{
    char path[64], buf[1024];
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
    if (sup_read_file(path, buf, sizeof buf) < 0)
        return -1;
    /* comm (field 2) may contain spaces and ')': parse after the last ')'.
     * Then: state(3) ppid pgrp session tty_nr tpgid flags minflt cminflt
     * majflt cmajflt utime(14) stime(15). */
    const char *q = strrchr(buf, ')');
    unsigned long long ut = 0, st = 0;
    if (!q || sscanf(q + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut,
                     &st) != 2) {
        errno = EINVAL;
        return -1;
    }
    return (long long)(ut + st);
}

int sup_kv_get(const char *text, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (const char *line = text; line && *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len > klen && memcmp(line, key, klen) == 0 && line[klen] == '=') {
            size_t n = len - klen - 1;
            if (cap == 0)
                return -1;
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
