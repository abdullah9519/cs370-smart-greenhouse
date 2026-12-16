/* cli_internal.h - shared pieces of greenhousectl (src/cli). Owner: Abdullah.
 * Not part of any contract. */
#ifndef GH_CLI_INTERNAL_H
#define GH_CLI_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cli.h"
#include "gh_common.h"

#define CTL_PATH_MAX 512
#define CTL_STATUS_MAX (64u * 1024u)   /* the hub's status file is ~4 KiB      */
#define CTL_STATUS_STALE_MS 5000u      /* the hub rewrites it every second     */
#define CTL_NS_PER_S 1000000000ull
#define CTL_NS_PER_MS 1000000ull

struct ctl {
    const char *run_dir; /* $GH_RUN_DIR or "./run"     */
    FILE *out, *err;
    uint64_t now_real_ns; /* CLOCK_REALTIME at the start of the command */
};

/* ---- ctl_runfile.c: small readers ---- */

/* buf = run_dir + "/" + rel. 0, or -1 (message on err) if it does not fit. */
int ctl_path(const struct ctl *c, const char *rel, char *buf, size_t cap);

/* Read a whole regular file of at most max bytes into a malloc'd,
 * NUL-terminated buffer. 0; -1 with errno set (ENOENT: missing; EFBIG:
 * larger than max; ENOMEM). Nothing is logged: callers word the message. */
int ctl_read_file(const char *path, size_t max, char **buf, size_t *len);

/* Value of "key=value" (whole line) in text, copied to out (truncated to
 * cap - 1). 0, or -1 if the key is absent. */
int ctl_kv_get(const char *text, const char *key, char *out, size_t cap);

/* Plain decimal digits only (no sign, no spaces), value in [min, max]. 0 or -1. */
int ctl_parse_u64(const char *s, uint64_t min, uint64_t max, uint64_t *out);

/* A finite double that uses the whole string. 0 or -1. */
int ctl_parse_double(const char *s, double *out);

/* Timestamp at the start of a log line, "YYYY-MM-DDTHH:MM:SS.mmmZ" (UTC),
 * as ns since the epoch. 0, or -1 if the line does not start with one. */
int ctl_parse_log_time(const char *line, uint64_t *ns);

/* The "[LABEL]" of a log line ("<ts> LEVEL comp[pid] [LABEL] msg") into out,
 * or "" if the line has none. */
void ctl_log_label(const char *line, char *out, size_t cap);

/* "2026-12-14T10:00:00.123Z" for t (ns since the epoch, UTC). */
void ctl_fmt_time(uint64_t t_ns, char *out, size_t cap);

/* Backend from its canonical name ("SIMULATED", "REPLAY", "REAL").
 * 0 or -1. */
int ctl_backend_parse(const char *name, enum gh_backend *out);

/* The first output line: "DATA: SIMULATED (synthesized ...)". name is the
 * label as found (a canonical backend name, or anything else). */
void ctl_print_label(const struct ctl *c, const char *name);

/* Sensor from its exact upper-case name. 0 or -1. */
int ctl_sensor_parse(const char *name, enum gh_sensor *out);

/* ---- ctl_status.c ---- */

/* Load the status file and check that it is fresh (timestamp age <=
 * CTL_STATUS_STALE_MS, hub pid alive). On success *text is the malloc'd
 * file and *age_ms its age; returns CTL_EXIT_OK. Otherwise a message is on
 * err, *text is NULL, and the exit code is returned. */
int ctl_load_status(const struct ctl *c, char **text, uint64_t *age_ms);

int ctl_cmd_status(const struct ctl *c, int argc, char **argv);

/* ---- ctl_heartbeat.c ---- */
int ctl_cmd_heartbeat(const struct ctl *c, int argc, char **argv);

/* ---- ctl_history.c ---- */
int ctl_cmd_history(const struct ctl *c, int argc, char **argv);
int ctl_cmd_alerts(const struct ctl *c, int argc, char **argv);

/* ---- ctl_inject.c ---- */
int ctl_cmd_inject(const struct ctl *c, int argc, char **argv);

#endif
