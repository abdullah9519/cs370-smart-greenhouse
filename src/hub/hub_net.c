/* hub_net.c - the hub's listening socket and connections. See hub.h.
 *
 * _GNU_SOURCE: glibc declares accept4() and struct ucred (SO_PEERCRED)
 * only under __USE_GNU; the project's -D_DEFAULT_SOURCE does not expose
 * them. This file calls no strerror_r (whose GNU variant differs), so the
 * GNU feature set changes nothing else here. */
#define _GNU_SOURCE

#include "hub.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "log.h"

static int make_addr(const char *path, struct sockaddr_un *a)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    size_t n = strlen(path);
    if (n >= sizeof a->sun_path) {
        LOG_ERROR("socket path too long (%zu bytes, limit %zu): %s", n, sizeof a->sun_path - 1,
                  path);
        return -1;
    }
    memcpy(a->sun_path, path, n + 1);
    return 0;
}

/* Is something listening at path? 1 yes, 0 no (stale or absent), -1 error. */
static int someone_listening(const struct sockaddr_un *a, const char *path)
{
    int p = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (p < 0) {
        log_errno("socket(probe)");
        return -1;
    }
    int rc = connect(p, (const struct sockaddr *)a, sizeof *a);
    int e = errno;
    if (close(p) != 0)
        log_errno("close(probe socket)");
    if (rc == 0 || e == EAGAIN) /* EAGAIN: a live listener with a full backlog */
        return 1;
    if (e == ECONNREFUSED || e == ENOENT)
        return 0;
    errno = e;
    char what[HUB_SOCK_PATH_MAX + 32];
    snprintf(what, sizeof what, "connect(%s) probe", path);
    log_errno(what);
    return -1;
}

int hub_net_listen(const char *path, dev_t *dev, ino_t *ino)
{
    struct sockaddr_un a;
    if (make_addr(path, &a) != 0)
        return -1;
    char what[HUB_SOCK_PATH_MAX + 32];
    struct stat sb;
    if (lstat(path, &sb) == 0) {
        int live = someone_listening(&a, path);
        if (live < 0)
            return -1;
        if (live) {
            LOG_ERROR("another hub is already listening on %s; refusing to start", path);
            return -2;
        }
        if (unlink(path) != 0 && errno != ENOENT) {
            snprintf(what, sizeof what, "unlink(%s)", path);
            log_errno(what);
            return -1;
        }
        LOG_INFO("stale socket removed: %s (connect failed: nobody listening)", path);
    } else if (errno != ENOENT) {
        snprintf(what, sizeof what, "lstat(%s)", path);
        log_errno(what);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        log_errno("socket(AF_UNIX, SOCK_SEQPACKET)");
        return -1;
    }
    if (bind(fd, (const struct sockaddr *)&a, sizeof a) != 0) {
        snprintf(what, sizeof what, "bind(%s)", path);
        log_errno(what);
        close(fd);
        return -1;
    }
    if (listen(fd, 16) != 0) {
        log_errno("listen(hub.sock)");
        close(fd);
        unlink(path);
        return -1;
    }
    if (stat(path, &sb) != 0) {
        snprintf(what, sizeof what, "stat(%s)", path);
        log_errno(what);
        close(fd);
        unlink(path);
        return -1;
    }
    *dev = sb.st_dev;
    *ino = sb.st_ino;
    return fd;
}

int hub_net_accept(int lfd, pid_t *pid)
{
    int c;
    do {
        c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    } while (c < 0 && errno == EINTR);
    if (c < 0)
        return -1;
    struct ucred uc;
    socklen_t len = sizeof uc;
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0 && len == sizeof uc) {
        *pid = uc.pid;
    } else {
        log_errno("getsockopt(SO_PEERCRED)");
        *pid = 0;
    }
    return c;
}

ssize_t hub_net_recv(int fd, uint8_t *buf, size_t cap)
{
    ssize_t n;
    do {
        n = recv(fd, buf, cap, MSG_TRUNC | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n;
}

void hub_net_unlink_if_ours(const char *path, dev_t dev, ino_t ino)
{
    struct stat sb;
    if (lstat(path, &sb) != 0) {
        if (errno != ENOENT)
            log_errno("lstat(hub.sock) at shutdown");
        return;
    }
    if (sb.st_dev != dev || sb.st_ino != ino) {
        LOG_WARN("%s is no longer our socket file; leaving it", path);
        return;
    }
    if (unlink(path) != 0)
        log_errno("unlink(hub.sock)");
}
