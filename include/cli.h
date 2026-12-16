/* cli.h - greenhousectl, the operator CLI for a run directory.
 * Owner: Abdullah (src/cli). Plan: B4. What it reads: docs/CONTRACT.md §3
 * ("CLI (greenhousectl)"); usage: README.md.
 *
 *   greenhousectl status
 *   greenhousectl history <SOIL|CLIMATE|LIGHT> <minutes>
 *   greenhousectl alerts [hours]
 *   greenhousectl inject <unplug|stuck|spike> <SOIL|CLIMATE|LIGHT> <secs> [--mag X] [--prob P]
 *   greenhousectl heartbeat
 *
 * The run directory is $GH_RUN_DIR (default ./run). Every verb only reads it,
 * except inject, which appends one event to events.txt through
 * evfile_append_checked (the only supported writer). The CLI never writes a
 * log file: its own log lines go to stderr.
 *
 * Every output starts with a "DATA: <label>" line naming where the data
 * came from (SIMULATED, REPLAY or REAL); rows carry the label too. */
#ifndef GH_CLI_H
#define GH_CLI_H

#include <stdio.h>

/* Exit codes of greenhousectl (and return values of ctl_main). */
enum {
    CTL_EXIT_OK = 0,
    CTL_EXIT_ERROR = 1, /* runtime error: unreadable or malformed file, inject refused */
    CTL_EXIT_USAGE = 2, /* bad arguments (usage is printed to err)                      */
    CTL_EXIT_DOWN = 3   /* system not running: run dir, status or log missing, status or
                         * heartbeat stale, hub pid gone, sim.conf of another boot      */
};

/* Run one command. argv[0] is the program name. Normal output goes to out,
 * error messages and usage to err. Returns a CTL_EXIT_* code. Can be called
 * many times in one process (the tests do). */
int ctl_main(int argc, char **argv, FILE *out, FILE *err);

#endif
