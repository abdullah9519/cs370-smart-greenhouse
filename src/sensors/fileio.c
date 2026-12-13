/* fileio.c - see sensors_internal.h. */
#include "sensors_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "log.h"

int sens_write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* fsync the directory that contains path, so a rename() in it is durable. */
static int fsync_parent(const char *path)
{
    char dir[512];
    const char *slash = strrchr(path, '/');
    if (!slash) {
        snprintf(dir, sizeof dir, ".");
    } else if (slash == path) {
        snprintf(dir, sizeof dir, "/");
    } else {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) {
            LOG_ERROR("fsync_parent: path too long: %s", path);
            return -1;
        }
        memcpy(dir, path, n);
        dir[n] = '\0';
    }
    int fd = open(dir, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        char what[600];
        snprintf(what, sizeof what, "open(%s)", dir);
        log_errno(what);
        return -1;
    }
    int rc = 0;
    if (fsync(fd) != 0) {
        char what[600];
        snprintf(what, sizeof what, "fsync(%s)", dir);
        log_errno(what);
        rc = -1;
    }
    if (close(fd) != 0) {
        log_errno("close(directory)");
        rc = -1;
    }
    return rc;
}

int sens_write_atomic(const char *path, const char *data, size_t len)
{
    char tmp[512];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        LOG_ERROR("write_atomic: path too long: %s", path);
        return -1;
    }
    char what[600];
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(what, sizeof what, "open(%s)", tmp);
        log_errno(what);
        return -1;
    }
    if (sens_write_all(fd, data, len) != 0) {
        snprintf(what, sizeof what, "write(%s)", tmp);
        log_errno(what);
        goto fail_open;
    }
    if (fsync(fd) != 0) {
        snprintf(what, sizeof what, "fsync(%s)", tmp);
        log_errno(what);
        goto fail_open;
    }
    if (close(fd) != 0) {
        snprintf(what, sizeof what, "close(%s)", tmp);
        log_errno(what);
        goto fail_closed;
    }
    if (rename(tmp, path) != 0) {
        snprintf(what, sizeof what, "rename(%s, %s)", tmp, path);
        log_errno(what);
        goto fail_closed;
    }
    return fsync_parent(path);

fail_open:
    if (close(fd) != 0)
        log_errno("close(tmp file)");
fail_closed:
    if (unlink(tmp) != 0 && errno != ENOENT) {
        snprintf(what, sizeof what, "unlink(%s)", tmp);
        log_errno(what);
    }
    return -1;
}
