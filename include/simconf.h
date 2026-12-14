/* simconf.h - the run configuration shared by the three sensor workers.
 * Owner: Abdullah (src/sensors). Plan: B2. Contract: docs/CONTRACT.md §3.
 *
 * $GH_RUN_DIR/sim.conf is written once per run by the supervisor (with
 * simconf_write_atomic) before it starts the workers. Every worker reads it
 * once at startup, so all three build the SAME simulated greenhouse (same
 * scenario and seed) on the SAME timeline (same epoch and speed).
 *
 * Format: one key=value per line, no spaces around '='. Lines that are empty
 * or start with '#' are ignored. A trailing '\r' is ignored. Example:
 *
 *   # gh-simconf v1 (SIMULATED run configuration)
 *   version=1
 *   backend=SIMULATED
 *   scenario=normal
 *   seed=42
 *   speed=1
 *   epoch_mono_ns=123456789000
 *   epoch_real_ns=1765530000000000000
 *   period_ms_soil=5000
 *   period_ms_climate=1000
 *   period_ms_light=1000
 *   boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88
 *
 * Every key except the three period_ms_* keys and boot_id is required. Parsing is strict:
 * unknown keys, duplicate keys, a missing required key, version != 1, and any
 * number that is not plain decimal digits (no sign, no spaces, no fraction)
 * are errors.
 *
 * Time: sim t = 0 happens at CLOCK_MONOTONIC epoch_mono_ns (the scheduling
 * clock, shared by every process on this boot). epoch_real_ns is
 * CLOCK_REALTIME at the same moment; it only labels the run (logs, ground
 * truth alignment), it never drives scheduling. speed is simulated seconds
 * per wall second: 1 = real time, 600 = ten simulated minutes per second.
 *
 * boot_id (optional; PROPOSED, pending Awwad): the Linux boot id
 * (/proc/sys/kernel/random/boot_id) of the boot on which epoch_mono_ns was
 * read. CLOCK_MONOTONIC restarts at every boot, so an epoch is meaningless on
 * any other boot. A worker refuses a sim.conf whose boot_id is not this
 * boot's (exit 2). Lower-case 8-4-4-4-12 hex; absent = not checked.
 *
 * A 48-hour wall-clock run needs speed <= 200: the simulator stops at
 * SIM_MAX_T_S (400 simulated days), and 48 h x 200 = 400 days. */
#ifndef GH_SIMCONF_H
#define GH_SIMCONF_H

#include <stddef.h>
#include <stdint.h>

#include "gh_common.h"

#define SIMCONF_VERSION 1u
#define SIMCONF_MAX_BYTES 4096u       /* larger files are refused          */
#define SIMCONF_LINE_MAX 255u         /* longer lines are refused          */
#define SIMCONF_SCENARIO_MAX 31u      /* scenario name length              */
#define SIMCONF_SPEED_MAX 3600u       /* speed is an integer 1..3600       */
#define SIMCONF_PERIOD_MIN_MS 100u    /* sampling period bounds, ms        */
#define SIMCONF_PERIOD_MAX_MS 60000u
#define SIMCONF_BOOT_ID_LEN 36u       /* xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx */

struct simconf {
    enum gh_backend backend;              /* only GH_BACKEND_SIM accepted in B2 */
    char scenario[SIMCONF_SCENARIO_MAX + 1];
    uint64_t seed;
    uint32_t speed;                       /* sim seconds per wall second, 1..3600 */
    uint64_t epoch_mono_ns;               /* CLOCK_MONOTONIC at sim t = 0          */
    uint64_t epoch_real_ns;               /* CLOCK_REALTIME at the same moment     */
    uint32_t period_ms[GH_SENSOR_COUNT];  /* wall-clock sampling period per sensor */
    char boot_id[SIMCONF_BOOT_ID_LEN + 1]; /* "" = absent (not checked)           */
};

/* Defaults: SIM backend, scenario "normal", seed 0, speed 1, epochs 0,
 * periods soil 5000 / climate 1000 / light 1000 ms. */
void simconf_defaults(struct simconf *c);

/* NULL if *c is usable, otherwise a short static reason. */
const char *simconf_check(const struct simconf *c);

/* Parse text[0..len). 0 on success. -1 on error: a reason (with the line
 * number) is written to err, and *out is untouched. */
int simconf_parse(const char *text, size_t len, struct simconf *out, char *err, size_t errcap);

/* simconf_load failures. A worker exits 2 (configuration error, not
 * restarted in a loop) for SIMCONF_LOAD_CONFIG and 1 (runtime failure,
 * restarted with backoff) for SIMCONF_LOAD_IO. */
#define SIMCONF_LOAD_CONFIG (-1) /* missing, not a regular file, too large, bad content */
#define SIMCONF_LOAD_IO (-2)     /* exists but could not be read (EACCES, EMFILE, EIO...) */

/* Read and parse a file (at most SIMCONF_MAX_BYTES). 0, SIMCONF_LOAD_CONFIG
 * or SIMCONF_LOAD_IO (reason in err; system call failures are also logged
 * with log_errno). */
int simconf_load(const char *path, struct simconf *out, char *err, size_t errcap);

/* Write *c in the format above. Returns the length (excluding the NUL), or
 * -1 if c is invalid or buf is too small. */
int simconf_format(const struct simconf *c, char *buf, size_t cap);

/* This machine's current boot id into out (cap >= SIMCONF_BOOT_ID_LEN + 1),
 * lower case, without the newline. 0, or -1 if the system has none (not
 * Linux) or it cannot be read; not logged (callers decide). */
int simconf_local_boot_id(char *out, size_t cap);

/* Write path.tmp, fsync, rename over path, fsync the directory, so readers
 * see the old file or the new one, never a partial one. 0 or -1 (logged).
 * Offered to the supervisor, which owns writing sim.conf. */
int simconf_write_atomic(const char *path, const struct simconf *c);

#endif
