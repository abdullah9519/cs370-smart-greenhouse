/* sup_spawn.c - start one supervised child: heartbeat pipe, fork, fd
 * hygiene, exec. See supervisor.h and docs/CONTRACT.md §3 ("Supervisor
 * obligations").
 *
 * _GNU_SOURCE: glibc declares pipe2() and close_range() only under
 * __USE_GNU; the project's -D_DEFAULT_SOURCE does not expose them. This file
 * calls no strerror_r (whose GNU variant differs), so the GNU feature set
 * changes nothing else here. It is the only supervisor file that needs it.
 *
 * Between fork and execve the child calls only async-signal-safe functions
 * (the supervisor is single-threaded, but the rule keeps the child safe
 * whatever the parent's state): no malloc, no stdio, no logging. argv and
 * envp are built by the parent beforehand. */
#define _GNU_SOURCE

#include "supervisor.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include "log.h"

/* Child side. Never returns. */
static void child(int wfd, const char *bin, char *const argv[], char *const envp[], int max_fd)
{
    /* Own process group: a terminal Ctrl-C (SIGINT to the foreground group)
     * reaches only the supervisor, which then stops the children in order. */
    (void)setpgid(0, 0);

    /* The supervisor blocks SIGCHLD/SIGTERM/SIGINT (read via signalfd) and
     * ignores SIGPIPE/SIGHUP. A blocked mask and SIG_IGN survive execve, so
     * give the child a clean slate. */
    sigset_t none;
    sigemptyset(&none);
    (void)sigprocmask(SIG_SETMASK, &none, NULL);
    struct sigaction dfl;
    dfl.sa_handler = SIG_DFL;
    dfl.sa_flags = 0;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(SIGPIPE, &dfl, NULL);
    (void)sigaction(SIGHUP, &dfl, NULL);

    /* Heartbeat write end on the fixed fd. dup2 gives a copy without
     * FD_CLOEXEC; if the pipe already is that fd, clear the flag instead. */
    if (wfd == SUP_HB_FD) {
        if (fcntl(wfd, F_SETFD, 0) != 0)
            _exit(127);
    } else if (dup2(wfd, SUP_HB_FD) != SUP_HB_FD) {
        _exit(127);
    }

    /* stdin from /dev/null: a worker never reads the terminal. The fd it
     * gets is >= SUP_HB_FD + 1 and is closed below. */
    int dn = open("/dev/null", O_RDONLY);
    if (dn >= 0)
        (void)dup2(dn, STDIN_FILENO);

    /* Every other descriptor goes: the read end, the signalfd, the log, the
     * run-dir lock, other children's read ends. Most are close-on-exec
     * already; closing all of them does not depend on that. */
    if (close_range(SUP_HB_FD + 1, ~0U, 0) != 0) {
        for (int fd = SUP_HB_FD + 1; fd < max_fd; fd++)
            (void)close(fd);
    }

    /* Directly, no shell: the worker's parent is the supervisor (the
     * workers' getppid() check depends on it). */
    execve(bin, argv, envp);
    _exit(127);
}

pid_t sup_spawn(const char *bin, char *const argv[], char *const envp[], int max_fd, int *hb_rd)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) {
        log_errno("pipe2(heartbeat)");
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        log_errno("fork");
        int e = errno;
        if (close(p[0]) != 0)
            log_errno("close(heartbeat read end)");
        if (close(p[1]) != 0)
            log_errno("close(heartbeat write end)");
        errno = e;
        return -1;
    }
    if (pid == 0)
        child(p[1], bin, argv, envp, max_fd);

    /* Parent. Also set the group here, so it holds before we ever signal
     * the child (whichever of the two calls runs first wins; EACCES after
     * exec and ESRCH after a quick exit are harmless). */
    if (setpgid(pid, pid) != 0 && errno != EACCES && errno != ESRCH)
        log_errno("setpgid(child)");
    /* Close our copy of the write end at once: while the supervisor holds
     * it, the read end never sees EOF when the child dies, and every
     * restart would leak one descriptor. */
    if (close(p[1]) != 0)
        log_errno("close(heartbeat write end)");
    int fl = fcntl(p[0], F_GETFL);
    if (fl < 0 || fcntl(p[0], F_SETFL, fl | O_NONBLOCK) != 0)
        log_errno("fcntl(heartbeat read end, O_NONBLOCK)"); /* drained with poll; still usable */
    *hb_rd = p[0];
    return pid;
}
