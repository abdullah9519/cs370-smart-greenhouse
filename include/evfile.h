/* evfile.h - the shared, append-only events file $GH_RUN_DIR/events.txt.
 * Owner: Abdullah (src/sensors). Plan: B2. Contract: docs/CONTRACT.md §3.
 *
 * Format (proposed by Awwad in a text message, documented at his request;
 * not yet reviewed by him in the repository, see docs/CONTRACT.md §3), one
 * event per line, whitespace-separated:
 *
 *   # gh-events v1: type target start_s end_s mag prob
 *   heat none 118800 154800 10 0
 *   unplug SOIL 72000 72600 0 0
 *
 *   type    sim_event_name(): heat lowlight clearsky dryair water
 *           unplug missing stuck spike drift
 *   target  "none" for environment events, else gh_sensor_name():
 *           SOIL CLIMATE LIGHT (exact spelling)
 *   start_s, end_s  elapsed SIMULATED seconds since sim t = 0, [start, end)
 *   mag, prob       as in struct sim_event (see sim.h)
 *
 * Rules (added in B2, proposed, pending Awwad; each worker's event table
 * must be a pure function of the scenario
 * and the file's content, so the three workers and any restarted worker
 * always agree):
 *   - Lines are applied with sim_add_event in file order, after the
 *     scenario's built-in events. Startup, restart and live polling all use
 *     this same order.
 *   - A line is identified by its position. The file is append-only, so a
 *     consumed byte is never read again: no event is applied twice.
 *   - A line without its '\n' yet is incomplete and waits for the rest.
 *   - Blank lines and lines starting with '#' are ignored. If line 1 starts
 *     with "# gh-events v", it must say v1; otherwise the whole file is
 *     refused.
 *   - A line that does not parse, or is longer than EVFILE_LINE_MAX bytes, is
 *     INVALID: logged (WARN) and skipped.
 *   - A line that parses but that sim_event_check refuses (table full,
 *     overlapping fault, heat headroom, ranges) is REJECTED: logged with the
 *     reason and skipped. Every worker rejects the same lines.
 *   - An event that starts before the current simulated time is still
 *     applied (WARN "retroactive"): deciding by "now" would make workers
 *     disagree. Refusing such events is the CLI's job.
 *   - If the file shrinks, is replaced (new inode) or is deleted after being
 *     read, append-only was broken: evfile_poll returns EVFILE_REWRITTEN and
 *     the caller rebuilds from scratch (evfile_load_sim), ending up exactly
 *     like a freshly started worker.
 *
 * No heap allocation. The file is opened only while new bytes are read. */
#ifndef GH_EVFILE_H
#define GH_EVFILE_H

#include <stddef.h>
#include <stdint.h>

#include "sim.h"

#define EVFILE_NAME "events.txt"
#define EVFILE_PATH_MAX 256
#define EVFILE_LINE_MAX 255 /* bytes per line, without the '\n' */
#define EVFILE_HEADER "# gh-events v1: type target start_s end_s mag prob\n"
/* Appended after a torn fragment to make it one invalid line (never a
 * number, never a known type, and an extra field). */
#define EVFILE_TORN_MARK " !torn-append"

/* evfile_poll results (>= 0); -1 is a read error. */
enum {
    EVFILE_NOTHING = 0,   /* no new bytes                                      */
    EVFILE_CHANGED = 1,   /* new bytes were read (maybe only part of a line)  */
    EVFILE_REWRITTEN = 2  /* append-only broken: rebuild with evfile_load_sim */
};

struct evfile_stats {
    uint64_t lines;       /* complete lines read (comments included)         */
    uint64_t applied;     /* events added to the simulator                   */
    uint64_t invalid;     /* lines that did not parse                        */
    uint64_t rejected;    /* parsed, but refused by sim_event_check          */
    uint64_t read_errors; /* failed stat/open/read calls                     */
};

struct evfile {
    char path[EVFILE_PATH_MAX];
    int64_t offset;            /* bytes read so far (all consumed, never re-read) */
    int have_id;               /* dev/ino recorded                               */
    uint64_t dev, ino;         /* identity of the file being read                */
    char line[EVFILE_LINE_MAX + 1];
    size_t line_len;           /* bytes of the current, incomplete line          */
    int skipping;              /* inside an overlong line: drop bytes until '\n' */
    int refused;               /* header names an unsupported version            */
    int last_err;              /* errno last logged (repeat errors not re-logged) */
    struct evfile_stats st;
};

/* Set up a reader for path (normally "$GH_RUN_DIR/events.txt"). Nothing is
 * read yet. 0, or -1 if path is NULL or too long. */
int evfile_init(struct evfile *f, const char *path);

/* Forget everything read (back to line 1); the path is kept. */
void evfile_reset(struct evfile *f);

/* Read new complete lines and apply them to *s, in order. now_sim_s is the
 * current simulated time, used only to WARN about retroactive events; pass
 * a negative value to skip that warning (startup replay). Returns
 * EVFILE_NOTHING, EVFILE_CHANGED, EVFILE_REWRITTEN, or -1 on a read error
 * (logged; what was applied stays applied; the next poll retries). */
int evfile_poll(struct evfile *f, struct sim *s, double now_sim_s);

/* Build *s from scratch: sim_init(scenario, seed, default parameters), then
 * every line of the file from the start. Used at startup and after
 * EVFILE_REWRITTEN, so both give the same simulator.
 * Returns 0; 1 if the simulator was built but the file could not be read
 * completely (it is retried by later polls); -1 if sim_init failed (*s and
 * *f untouched). */
int evfile_load_sim(struct evfile *f, struct sim *s, const char *scenario, uint64_t seed);

/* Parse one line (without '\n') into *out. 0, or -1 with *why set to a
 * short static reason. Syntax only: sim_event_check decides if it fits. */
int evfile_parse_line(const char *line, size_t len, struct sim_event *out, const char **why);

/* Canonical line for e, ending in '\n'. Numbers use the shortest form that
 * parses back to the same double, so a written event is read back bit for
 * bit. Returns the length, or -1 (bad type/target, or buf too small). */
int evfile_format_line(const struct sim_event *e, char *buf, size_t cap);

/* Append the canonical line for e on an O_APPEND descriptor, then fsync.
 * Creates the file if needed. This is how the CLI (B4) injects events; it is
 * the ONLY supported writer during a run (no `echo >>`). 0 or -1 (logged).
 *   - Writers hold flock(LOCK_EX) for the whole append, so concurrent CLI
 *     processes never interleave, even if a line needs several write()s.
 *   - Short and interrupted writes are completed (EINTR is retried).
 *   - If the file does not end in '\n' (an earlier append was torn by a
 *     crash or a failed write), EVFILE_TORN_MARK + '\n' is written first:
 *     the fragment becomes one INVALID line and the new line is intact.
 *   - If our own write fails midway (disk full), the fragment is marked
 *     at once if possible, else by the next append; -1 is returned and the
 *     event must be appended again. Readers never apply a partial line. */
int evfile_append(const char *path, const struct sim_event *e);

/* Start a new, empty events file containing only EVFILE_HEADER (atomic
 * replace: tmp + fsync + rename). For the supervisor at the start of a new
 * run. 0 or -1 (logged). */
int evfile_create(const char *path);

#endif
