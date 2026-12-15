/* ctl_inject.c - `greenhousectl inject`: add one SIMULATED sensor fault to
 * the running system. Owner: Abdullah (src/cli). Plan: B4.
 *
 * The fault-control file is $GH_RUN_DIR/events.txt (docs/CONTRACT.md §3),
 * the file every gh_sensor worker polls. The only supported writer is
 * evfile_append_checked: under the file's flock it rebuilds the workers'
 * event table (scenario and seed from sim.conf, then every line), refuses an
 * event the workers would reject, appends one line with O_APPEND and fsyncs.
 *
 * Times in events.txt are elapsed SIMULATED seconds since sim t = 0. The
 * CLI turns the user's wall-clock duration into that time base:
 *   now_sim = (CLOCK_MONOTONIC - epoch_mono_ns) * speed
 *   start   = ceil(now_sim + lead * speed),  lead = 1 s + 2 sample periods
 *   end     = start + secs * speed
 * The lead is the contract's rule against retroactive events: workers poll
 * the file about once a second, so an event must start at least one wall
 * second (plus a few periods) ahead of now to be applied by every worker
 * before it begins. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "cli_internal.h"
#include "evfile.h"
#include "sim.h"
#include "simconf.h"

#define INJECT_MAX_SECS 86400u   /* one wall-clock day                  */
#define INJECT_LEAD_MS 1000u     /* plus 2 sample periods of the sensor */
#define SPIKE_DEFAULT_PROB 0.2

/* Default spike size per sensor, in the reading's own unit. */
static const double spike_default_mag[GH_SENSOR_COUNT] = {
    [GH_SENSOR_SOIL] = 40.0,       /* % soil moisture         */
    [GH_SENSOR_CLIMATE] = 15.0,    /* degrees C (temperature) */
    [GH_SENSOR_LIGHT] = 50000.0,   /* lux                     */
};

/* Parse "<type> <SENSOR> <secs> [--mag X] [--prob P]" into *e (times not
 * set yet) and *secs. CTL_EXIT_OK or CTL_EXIT_USAGE (message on err). */
static int parse_args(const struct ctl *c, int argc, char **argv, struct sim_event *e,
                      uint64_t *secs)
{
    if (argc < 3) {
        fprintf(c->err, "greenhousectl: inject needs <unplug|stuck|spike> <SENSOR> <secs>\n");
        return CTL_EXIT_USAGE;
    }
    memset(e, 0, sizeof *e);
    if (sim_event_lookup(argv[0], &e->type) != 0 ||
        (e->type != SIM_EV_UNPLUG && e->type != SIM_EV_STUCK && e->type != SIM_EV_SPIKE)) {
        fprintf(c->err, "greenhousectl: unknown fault '%s' (use unplug, stuck or spike)\n",
                argv[0]);
        return CTL_EXIT_USAGE;
    }
    if (ctl_sensor_parse(argv[1], &e->target) != 0) {
        fprintf(c->err, "greenhousectl: unknown sensor '%s' (use SOIL, CLIMATE or LIGHT)\n",
                argv[1]);
        return CTL_EXIT_USAGE;
    }
    if (ctl_parse_u64(argv[2], 1, INJECT_MAX_SECS, secs) != 0) {
        fprintf(c->err, "greenhousectl: secs must be a whole number 1..%u, not '%s'\n",
                INJECT_MAX_SECS, argv[2]);
        return CTL_EXIT_USAGE;
    }
    int spike = e->type == SIM_EV_SPIKE;
    if (spike) {
        e->mag = spike_default_mag[e->target];
        e->prob = SPIKE_DEFAULT_PROB;
    }
    for (int i = 3; i < argc; i += 2) {
        int is_mag = strcmp(argv[i], "--mag") == 0, is_prob = strcmp(argv[i], "--prob") == 0;
        if (!is_mag && !is_prob) {
            fprintf(c->err, "greenhousectl: unknown inject option '%s'\n", argv[i]);
            return CTL_EXIT_USAGE;
        }
        if (!spike) {
            fprintf(c->err, "greenhousectl: %s is only for spike (%s takes no size)\n", argv[i],
                    argv[0]);
            return CTL_EXIT_USAGE;
        }
        double v;
        if (i + 1 >= argc || ctl_parse_double(argv[i + 1], &v) != 0) {
            fprintf(c->err, "greenhousectl: %s needs a number\n", argv[i]);
            return CTL_EXIT_USAGE;
        }
        if (is_mag && v == 0.0) {
            fprintf(c->err, "greenhousectl: --mag must not be 0\n");
            return CTL_EXIT_USAGE;
        }
        if (is_prob && !(v > 0.0 && v <= 1.0)) {
            fprintf(c->err, "greenhousectl: --prob must be in (0, 1]\n");
            return CTL_EXIT_USAGE;
        }
        if (is_mag)
            e->mag = v;
        else
            e->prob = v;
    }
    return CTL_EXIT_OK;
}

/* Load sim.conf and check it belongs to this boot. CTL_EXIT_* code. */
static int load_conf(const struct ctl *c, struct simconf *conf)
{
    char path[CTL_PATH_MAX], why[160];
    if (ctl_path(c, "sim.conf", path, sizeof path) != 0)
        return CTL_EXIT_USAGE;
    struct stat sb;
    if (stat(path, &sb) != 0 && errno == ENOENT) {
        fprintf(c->err,
                "greenhousectl: no sim.conf at %s: not a SIMULATED run, nothing to inject into\n",
                path);
        return CTL_EXIT_DOWN;
    }
    if (simconf_load(path, conf, why, sizeof why) != 0) {
        fprintf(c->err, "greenhousectl: cannot use %s: %s\n", path, why);
        return CTL_EXIT_ERROR;
    }
    if (conf->boot_id[0]) {
        char local[SIMCONF_BOOT_ID_LEN + 1];
        if (simconf_local_boot_id(local, sizeof local) != 0) {
            fprintf(c->err,
                    "greenhousectl: sim.conf names boot %s but this machine's boot id cannot "
                    "be read, so the run's clock cannot be trusted here\n",
                    conf->boot_id);
            return CTL_EXIT_DOWN;
        }
        if (strcmp(local, conf->boot_id) != 0) {
            fprintf(c->err,
                    "greenhousectl: sim.conf is from another boot (%s, this boot is %s): that "
                    "run is not running\n",
                    conf->boot_id, local);
            return CTL_EXIT_DOWN;
        }
    }
    return CTL_EXIT_OK;
}

int ctl_cmd_inject(const struct ctl *c, int argc, char **argv)
{
    struct sim_event e;
    uint64_t secs;
    int rc = parse_args(c, argc, argv, &e, &secs);
    if (rc != CTL_EXIT_OK)
        return rc;

    /* A fault only means something to a running system. */
    char *st;
    uint64_t age_ms;
    rc = ctl_load_status(c, &st, &age_ms);
    if (rc != CTL_EXIT_OK)
        return rc;
    free(st);

    struct simconf conf;
    rc = load_conf(c, &conf);
    if (rc != CTL_EXIT_OK)
        return rc;

    char evpath[EVFILE_PATH_MAX];
    if (ctl_path(c, EVFILE_NAME, evpath, sizeof evpath) != 0)
        return CTL_EXIT_USAGE;
    struct stat sb;
    if (stat(evpath, &sb) != 0) {
        fprintf(c->err,
                "greenhousectl: no events file at %s (the supervisor creates it at the start "
                "of a run): %s\n",
                evpath, strerror(errno));
        return errno == ENOENT ? CTL_EXIT_DOWN : CTL_EXIT_ERROR;
    }

    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(c->err, "greenhousectl: clock_gettime(CLOCK_MONOTONIC): %s\n", strerror(errno));
        return CTL_EXIT_ERROR;
    }
    uint64_t mono = (uint64_t)ts.tv_sec * CTL_NS_PER_S + (uint64_t)ts.tv_nsec;
    double speed = (double)conf.speed;
    double now_sim = mono >= conf.epoch_mono_ns
                         ? (double)(mono - conf.epoch_mono_ns) / 1e9 * speed
                         : -((double)(conf.epoch_mono_ns - mono) / 1e9 * speed);
    double lead_s = (INJECT_LEAD_MS + 2.0 * conf.period_ms[e.target]) / 1000.0;
    e.start_s = ceil(fmax(0.0, now_sim + lead_s * speed));
    e.end_s = e.start_s + (double)secs * speed;
    if (e.end_s > SIM_MAX_T_S) {
        fprintf(c->err,
                "greenhousectl: the fault would end at simulated t=%.0f s, past the end of the "
                "simulated timeline (%.0f s)\n",
                e.end_s, SIM_MAX_T_S);
        return CTL_EXIT_ERROR;
    }

    struct evfile_admit info;
    int ar = evfile_append_checked(evpath, &e, &info);
    char line[EVFILE_LINE_MAX + 2];
    if (evfile_format_line(&e, line, sizeof line) < 0)
        snprintf(line, sizeof line, "?\n");
    if (ar == EVFILE_APPEND_FULL) {
        fprintf(c->err,
                "greenhousectl: refused, nothing written: the workers' event table is full "
                "(%zu/%zu, %zu from the scenario): %s\n",
                info.used, info.capacity, info.builtin, info.reason);
        return CTL_EXIT_ERROR;
    }
    if (ar == EVFILE_APPEND_REJECTED) {
        fprintf(c->err, "greenhousectl: refused, nothing written: %s\n", info.reason);
        return CTL_EXIT_ERROR;
    }
    if (ar != EVFILE_APPEND_OK) {
        fprintf(c->err, "greenhousectl: could not append to %s (see the log line above)\n",
                evpath);
        return CTL_EXIT_ERROR;
    }

    ctl_print_label(c, gh_backend_name(conf.backend));
    fprintf(c->out, "injected into %s:\n  %s", evpath, line);
    fprintf(c->out,
            "  SIMULATED %s fault on %s: starts in ~%.1f s, lasts %llu s (wall clock; speed %u, "
            "so %.0f simulated s)\n",
            argv[0], gh_sensor_name(e.target), (e.start_s - now_sim) / speed,
            (unsigned long long)secs, conf.speed, e.end_s - e.start_s);
    fprintf(c->out, "  simulated window [%.0f, %.0f) s; simulated now %.1f s\n", e.start_s,
            e.end_s, now_sim);
    fprintf(c->out, "  event table: %zu of %zu used before this one (%zu from the scenario)\n",
            info.used, info.capacity, info.builtin);
    return CTL_EXIT_OK;
}
