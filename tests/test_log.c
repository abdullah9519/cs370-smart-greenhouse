/* test_log.c - log line format, label, errno helper, file sink. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "runner.h"

static char g_path[256];
static char g_contents[4096];

static void read_back(void)
{
    g_contents[0] = '\0';
    FILE *f = fopen(g_path, "r");
    if (!f)
        return;
    size_t n = fread(g_contents, 1, sizeof g_contents - 1, f);
    g_contents[n] = '\0';
    fclose(f);
}

static void test_line_format_and_label(void)
{
    CHECK_EQ_INT(log_init("testcomp", g_path), 0);
    log_set_stderr(0);
    LOG_INFO("hello %d", 42);
    log_set_label("SIMULATED");
    LOG_WARN("labeled");
    log_set_label(NULL);
    LOG_DEBUG("dropped at default level");
    log_close();
    read_back();

    char pidtag[64];
    snprintf(pidtag, sizeof pidtag, "testcomp[%ld] ", (long)getpid());
    CHECK(strstr(g_contents, "INFO  ") != NULL);
    CHECK(strstr(g_contents, pidtag) != NULL);
    CHECK(strstr(g_contents, "hello 42\n") != NULL);
    CHECK(strstr(g_contents, "WARN  ") != NULL);
    CHECK(strstr(g_contents, "[SIMULATED] labeled\n") != NULL);
    CHECK(strstr(g_contents, "dropped") == NULL);
    /* timestamp shape: YYYY-MM-DDTHH:MM:SS.mmmZ */
    CHECK(strlen(g_contents) > 24 && g_contents[4] == '-' && g_contents[10] == 'T' &&
          g_contents[19] == '.' && g_contents[23] == 'Z');
}

static void test_log_errno_preserves_errno(void)
{
    CHECK_EQ_INT(log_init("errcomp", g_path), 0);
    log_set_stderr(0);
    errno = ENOENT;
    log_errno("open(/nope)");
    CHECK_EQ_INT(errno, ENOENT);
    log_close();
    read_back();
    CHECK(strstr(g_contents, "ERROR errcomp[") != NULL);
    CHECK(strstr(g_contents, "open(/nope): No such file or directory (errno=2)\n") != NULL);
}

static void test_long_message_truncated_with_newline(void)
{
    char big[3000];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    if (truncate(g_path, 0) != 0)
        perror("truncate");
    CHECK_EQ_INT(log_init("big", g_path), 0);
    log_set_stderr(0);
    LOG_INFO("%s", big);
    log_close();
    read_back();
    size_t n = strlen(g_contents);
    CHECK(sizeof big > LOG_LINE_MAX); /* the test really overflows the cap */
    CHECK(n > 0 && n <= LOG_LINE_MAX);
    CHECK(n > 0 && g_contents[n - 1] == '\n');
    CHECK(strchr(g_contents, '\n') == g_contents + n - 1); /* exactly one line */
}

/* A 1700-byte message (longer than a worst-case supervisor heartbeat line)
 * is not cut: its last bytes arrive, then one newline. */
static void test_1700_byte_message_intact(void)
{
    char big[1701];
    memset(big, 'y', sizeof big - 1);
    memcpy(big + sizeof big - 1 - 8, "LASTFLD!", 8);
    big[sizeof big - 1] = '\0';
    if (truncate(g_path, 0) != 0)
        perror("truncate");
    CHECK_EQ_INT(log_init("big", g_path), 0);
    log_set_stderr(0);
    LOG_INFO("%s", big);
    log_close();
    read_back();
    size_t n = strlen(g_contents);
    CHECK(n > 1700);
    CHECK(n >= 10 && strcmp(g_contents + n - 9, "LASTFLD!\n") == 0);
    CHECK(strchr(g_contents, '\n') == g_contents + n - 1);
}

static void test_open_failure_reported(void)
{
    log_set_stderr(0);
    /* Directory that does not exist: must fail cleanly, not crash. */
    CHECK_EQ_INT(log_init("x", "/nonexistent-dir-gh/test.log"), -1);
    LOG_INFO("goes nowhere (stderr disabled)");
    log_close();
}

int main(void)
{
    printf("test_log\n");
    const char *tmp = getenv("TMPDIR");
    snprintf(g_path, sizeof g_path, "%s/gh_test_log_XXXXXX", tmp && *tmp ? tmp : "/tmp");
    int fd = mkstemp(g_path);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);

    RUN(test_line_format_and_label);
    RUN(test_log_errno_preserves_errno);
    RUN(test_long_message_truncated_with_newline);
    RUN(test_1700_byte_message_intact);
    RUN(test_open_failure_reported);

    if (unlink(g_path) != 0)
        perror("unlink");
    log_set_stderr(1);
    return TEST_REPORT();
}
