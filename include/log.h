/* log.h - timestamped, leveled logging to a file and stderr. Owner: Awwad.
 *
 * Line format (UTC, millisecond precision):
 *   2026-12-12T10:00:00.123Z INFO  hub[1234] [SIMULATED] message
 * The [label] part appears only after log_set_label(). Each line is emitted
 * with a single write() per sink so lines from several processes appending to
 * the same O_APPEND file do not interleave. Not thread-safe (single-threaded
 * processes by design). */
#ifndef GH_LOG_H
#define GH_LOG_H

enum log_level { LOG_LVL_DEBUG = 0, LOG_LVL_INFO, LOG_LVL_WARN, LOG_LVL_ERROR };

/* Longest line, prefix and newline included. A longer message is cut and
 * still ends with exactly one newline. Callers that must not be cut (the
 * supervisor heartbeat line) check their size against this. */
#define LOG_LINE_MAX 2048

/* component: short name shown in every line (copied, truncated to 31 chars).
 * path: log file opened O_APPEND|O_CREAT, or NULL for stderr only.
 * Returns 0, or -1 if the file could not be opened (logging then continues
 * to stderr only and the failure is reported there). Safe to call again
 * (e.g. after fork) — the previous file is closed. */
int log_init(const char *component, const char *path);

/* Tag every subsequent line, e.g. "SIMULATED". NULL or "" clears it. */
void log_set_label(const char *label);

/* Lines below this level are dropped. Default LOG_LVL_INFO. */
void log_set_level(enum log_level lvl);

/* Also copy lines to stderr (default 1). */
void log_set_stderr(int enabled);

void log_msg(enum log_level lvl, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Log "<what>: <strerror(errno)> (errno=N)" at ERROR. errno is preserved. */
void log_errno(const char *what);

void log_close(void);

#define LOG_DEBUG(...) log_msg(LOG_LVL_DEBUG, __VA_ARGS__)
#define LOG_INFO(...) log_msg(LOG_LVL_INFO, __VA_ARGS__)
#define LOG_WARN(...) log_msg(LOG_LVL_WARN, __VA_ARGS__)
#define LOG_ERROR(...) log_msg(LOG_LVL_ERROR, __VA_ARGS__)

#endif
