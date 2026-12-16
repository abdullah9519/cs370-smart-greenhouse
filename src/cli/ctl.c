/* ctl.c - greenhousectl: argument dispatch and usage. Owner: Abdullah
 * (src/cli). Plan: B4. The verbs are in ctl_status.c, ctl_history.c,
 * ctl_heartbeat.c and ctl_inject.c. */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cli_internal.h"
#include "log.h"

static void usage(FILE *f)
{
    fprintf(f,
            "usage: greenhousectl <command> [args]\n"
            "  status                     sensors, health, latest values, diagnoses\n"
            "  history <SENSOR> <minutes> stored readings of one sensor, with min/mean/max\n"
            "  alerts [hours]             diagnosis state changes (default: last 24 h)\n"
            "  inject <unplug|stuck|spike> <SENSOR> <secs> [--mag X] [--prob P]\n"
            "                             inject a SIMULATED sensor fault for <secs> wall seconds\n"
            "  heartbeat                  the supervisor's last heartbeat summary\n"
            "SENSOR is SOIL, CLIMATE or LIGHT. The run directory is $GH_RUN_DIR (default ./run).\n"
            "Exit codes: 0 ok, 1 error or inject refused, 2 bad arguments, 3 system not running\n"
            "(run dir, status or log missing, or stale).\n");
}

struct verb {
    const char *name;
    int (*fn)(const struct ctl *c, int argc, char **argv);
};

static const struct verb verbs[] = {
    {"status", ctl_cmd_status},
    {"history", ctl_cmd_history},
    {"alerts", ctl_cmd_alerts},
    {"heartbeat", ctl_cmd_heartbeat},
    {"inject", ctl_cmd_inject},
};

int ctl_main(int argc, char **argv, FILE *out, FILE *err)
{
    struct ctl c;
    memset(&c, 0, sizeof c);
    c.out = out;
    c.err = err;
    const char *rd = getenv("GH_RUN_DIR");
    c.run_dir = rd && *rd ? rd : "./run";

    /* Library code (store reader, events file) logs through log.h: stderr
     * only, never a file in the run directory. */
    log_init("greenhousectl", NULL);

    if (argc < 2) {
        fprintf(err, "greenhousectl: missing command\n");
        usage(err);
        return CTL_EXIT_USAGE;
    }
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "help") == 0) {
        usage(out);
        return CTL_EXIT_OK;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        log_errno("clock_gettime(CLOCK_REALTIME)");
        return CTL_EXIT_ERROR;
    }
    c.now_real_ns = (uint64_t)ts.tv_sec * CTL_NS_PER_S + (uint64_t)ts.tv_nsec;

    for (size_t i = 0; i < sizeof verbs / sizeof verbs[0]; i++)
        if (strcmp(argv[1], verbs[i].name) == 0) {
            int rc = verbs[i].fn(&c, argc - 2, argv + 2);
            if (rc == CTL_EXIT_USAGE)
                usage(err);
            if (fflush(out) != 0 && rc == CTL_EXIT_OK) {
                fprintf(err, "greenhousectl: cannot write the output\n");
                rc = CTL_EXIT_ERROR;
            }
            return rc;
        }
    fprintf(err, "greenhousectl: unknown command '%s'\n", argv[1]);
    usage(err);
    return CTL_EXIT_USAGE;
}
