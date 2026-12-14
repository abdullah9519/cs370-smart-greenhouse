/* hubstub.h - a TEMPORARY test hub for the sensor worker tests (B2).
 * Owner: Abdullah (tests). It stands in for Awwad's real hub until that
 * exists: it listens on <dir>/hub.sock (AF_UNIX SOCK_SEQPACKET), accepts any
 * number of workers, and checks every packet the way the contract says the
 * hub must: exactly 64 bytes, then gh_msg_decode == 0. It is test code only
 * and is never linked into a product binary. */
#ifndef GH_TEST_HUBSTUB_H
#define GH_TEST_HUBSTUB_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "msg.h"

#define HUB_MAX_CLIENTS 8

struct hubstub {
    char path[108];
    int lfd;
    int cfd[HUB_MAX_CLIENTS];
    int n;
    unsigned long eofs;       /* clients that closed their connection */
    unsigned long bad_len;    /* packets that were not exactly 64 bytes */
    unsigned long bad_decode; /* packets gh_msg_decode refused          */
    unsigned long accepted;
};

static inline int hub_set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* Listen on dir/hub.sock (a stale file is removed first). 0 or -1. */
static inline int hub_open(struct hubstub *h, const char *dir)
{
    memset(h, 0, sizeof *h);
    h->lfd = -1;
    int n = snprintf(h->path, sizeof h->path, "%s/hub.sock", dir);
    if (n < 0 || (size_t)n >= sizeof h->path)
        return -1;
    unlink(h->path);
    h->lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (h->lfd < 0) {
        perror("hubstub socket");
        return -1;
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, h->path, strlen(h->path) + 1);
    if (bind(h->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(h->lfd, 16) != 0 ||
        hub_set_nonblock(h->lfd) != 0) {
        perror("hubstub bind/listen");
        close(h->lfd);
        h->lfd = -1;
        return -1;
    }
    return 0;
}

/* Close every connection and the listener, and remove hub.sock: what a
 * crashed-and-cleaned-up hub looks like to the workers. */
static inline void hub_close(struct hubstub *h)
{
    for (int i = 0; i < h->n; i++)
        close(h->cfd[i]);
    h->n = 0;
    if (h->lfd >= 0) {
        close(h->lfd);
        h->lfd = -1;
        unlink(h->path);
    }
}

static inline void hub_accept_all(struct hubstub *h)
{
    while (h->lfd >= 0 && h->n < HUB_MAX_CLIENTS) {
        int c = accept(h->lfd, NULL, NULL);
        if (c < 0)
            return;
        hub_set_nonblock(c);
        h->cfd[h->n++] = c;
        h->accepted++;
    }
}

/* A misbehaving hub: accept every pending connection and close it at once,
 * unread. The listener stays open. Returns how many were dropped. */
static inline int hub_drop_all(struct hubstub *h)
{
    hub_accept_all(h);
    int n = h->n;
    for (int i = 0; i < h->n; i++)
        close(h->cfd[i]);
    h->n = 0;
    return n;
}

/* Wait up to timeout_ms for one valid record. 1 = *out filled, 0 = none.
 * New connections are accepted and EOFs counted along the way. */
static inline long long hub_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static inline int hub_recv(struct hubstub *h, struct gh_msg *out, int timeout_ms)
{
    long long deadline = hub_now_ms() + timeout_ms;
    for (;;) {
        struct pollfd p[HUB_MAX_CLIENTS + 1];
        int np = 0;
        if (h->lfd >= 0)
            p[np++] = (struct pollfd){.fd = h->lfd, .events = POLLIN};
        for (int i = 0; i < h->n; i++)
            p[np++] = (struct pollfd){.fd = h->cfd[i], .events = POLLIN};
        int r = poll(p, (nfds_t)np, timeout_ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return 0;
        hub_accept_all(h);
        for (int i = 0; i < h->n; i++) {
            uint8_t buf[128];
            ssize_t got = recv(h->cfd[i], buf, sizeof buf, MSG_DONTWAIT);
            if (got < 0)
                continue; /* EAGAIN: nothing from this one */
            if (got == 0) {
                close(h->cfd[i]);
                h->cfd[i] = h->cfd[--h->n];
                h->eofs++;
                i--;
                continue;
            }
            if (got != GH_MSG_WIRE_SIZE) {
                h->bad_len++;
                continue;
            }
            if (gh_msg_decode(buf, (size_t)got, out) != 0) {
                h->bad_decode++;
                continue;
            }
            return 1;
        }
        /* only accepts or EOFs happened: wait for the rest of the time */
        long long left = deadline - hub_now_ms();
        timeout_ms = left > 0 ? (int)left : 0;
    }
}

#endif
