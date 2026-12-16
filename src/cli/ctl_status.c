/* ctl_status.c - `greenhousectl status`: the hub's status file, checked for
 * freshness, as a readable summary. Owner: Abdullah (src/cli). Plan: B4.
 * Status keys: docs/CONTRACT.md §3 "Hub process". */
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "analysis.h"
#include "cli_internal.h"

int ctl_load_status(const struct ctl *c, char **text, uint64_t *age_ms)
{
    *text = NULL;
    *age_ms = 0;
    struct stat sb;
    if (stat(c->run_dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
        fprintf(c->err,
                "greenhousectl: run directory %s does not exist: the system is not running "
                "here (set GH_RUN_DIR?)\n",
                c->run_dir);
        return CTL_EXIT_DOWN;
    }
    char path[CTL_PATH_MAX];
    if (ctl_path(c, "status", path, sizeof path) != 0)
        return CTL_EXIT_USAGE;
    char *buf;
    size_t len;
    if (ctl_read_file(path, CTL_STATUS_MAX, &buf, &len) != 0) {
        if (errno == ENOENT) {
            fprintf(c->err,
                    "greenhousectl: no status file at %s: the system is not running (the hub "
                    "writes it every second)\n",
                    path);
            return CTL_EXIT_DOWN;
        }
        fprintf(c->err, "greenhousectl: cannot read %s: %s\n", path, strerror(errno));
        return CTL_EXIT_ERROR;
    }
    char v[64];
    uint64_t ts;
    if (ctl_kv_get(buf, "backend", v, sizeof v) != 0) {
        fprintf(c->err, "greenhousectl: malformed status file %s: no backend= line\n", path);
        free(buf);
        return CTL_EXIT_ERROR;
    }
    if (ctl_kv_get(buf, "timestamp_ns", v, sizeof v) != 0 ||
        ctl_parse_u64(v, 0, UINT64_MAX, &ts) != 0) {
        fprintf(c->err, "greenhousectl: malformed status file %s: no valid timestamp_ns\n", path);
        free(buf);
        return CTL_EXIT_ERROR;
    }
    uint64_t age = c->now_real_ns > ts ? (c->now_real_ns - ts) / CTL_NS_PER_MS : 0;
    *age_ms = age;
    char pidv[32] = "?";
    uint64_t pid = 0;
    int have_pid = ctl_kv_get(buf, "pid", pidv, sizeof pidv) == 0 &&
                   ctl_parse_u64(pidv, 1, 0x7fffffff, &pid) == 0;
    if (age > CTL_STATUS_STALE_MS) {
        fprintf(c->err,
                "greenhousectl: status file is stale: last written %.1f s ago by hub pid %s (it "
                "is rewritten every second; limit %.1f s): the hub is not running or is hung\n",
                (double)age / 1000.0, pidv, CTL_STATUS_STALE_MS / 1000.0);
        free(buf);
        return CTL_EXIT_DOWN;
    }
    if (have_pid && kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
        fprintf(c->err, "greenhousectl: hub pid %s from the status file is not running\n", pidv);
        free(buf);
        return CTL_EXIT_DOWN;
    }
    *text = buf;
    return CTL_EXIT_OK;
}

/* Value of key, or "-" if absent. */
static const char *kv(const char *text, const char *key, char *out, size_t cap)
{
    if (ctl_kv_get(text, key, out, cap) != 0)
        snprintf(out, cap, "-");
    return out;
}

static void print_sensor(const struct ctl *c, const char *st, enum gh_sensor s)
{
    static const char *const fields[GH_SENSOR_COUNT][2] = {
        [GH_SENSOR_SOIL] = {"soil_pct", NULL},
        [GH_SENSOR_CLIMATE] = {"temp_c", "rh_pct"},
        [GH_SENSOR_LIGHT] = {"lux", NULL},
    };
    const char *name = gh_sensor_name(s);
    char key[64], a[32], b[32], d[32], e[32];
    snprintf(key, sizeof key, "sensor.%s.state", name);
    kv(st, key, a, sizeof a);
    snprintf(key, sizeof key, "sensor.%s.last_status", name);
    kv(st, key, b, sizeof b);
    snprintf(key, sizeof key, "sensor.%s.age_ms", name);
    kv(st, key, d, sizeof d);
    snprintf(key, sizeof key, "sensor.%s.backend", name);
    kv(st, key, e, sizeof e);
    fprintf(c->out, "  %-8s %-9s %-11s %-9s %-10s", name, a, b, d, e);
    for (int f = 0; f < 2 && fields[s][f]; f++) {
        char v[32];
        snprintf(key, sizeof key, "sensor.%s.%s", name, fields[s][f]);
        fprintf(c->out, " %s=%s", fields[s][f], kv(st, key, v, sizeof v));
    }
    fputc('\n', c->out);
}

int ctl_cmd_status(const struct ctl *c, int argc, char **argv)
{
    (void)argv;
    if (argc != 0) {
        fprintf(c->err, "greenhousectl: status takes no arguments\n");
        return CTL_EXIT_USAGE;
    }
    char *st;
    uint64_t age_ms;
    int rc = ctl_load_status(c, &st, &age_ms);
    if (rc != CTL_EXIT_OK)
        return rc;

    char v1[64], v2[64], v3[64], v4[64];
    ctl_print_label(c, kv(st, "backend", v1, sizeof v1));
    fprintf(c->out, "run dir: %s\n", c->run_dir);
    fprintf(c->out, "hub: pid %s, up %s s, version %s; status written %.1f s ago\n",
            kv(st, "pid", v1, sizeof v1), kv(st, "uptime_s", v2, sizeof v2),
            kv(st, "hub_version", v3, sizeof v3), (double)age_ms / 1000.0);
    fprintf(c->out, "run: speed %s, sim.conf %s\n", kv(st, "speed", v1, sizeof v1),
            kv(st, "sim_conf", v2, sizeof v2));

    fprintf(c->out, "\nsensors:\n  %-8s %-9s %-11s %-9s %-10s %s\n", "sensor", "health",
            "last_status", "age_ms", "backend", "latest value");
    for (int s = 0; s < GH_SENSOR_COUNT; s++)
        print_sensor(c, st, (enum gh_sensor)s);

    fprintf(c->out, "\nstore: %s (appended %s, committed %s, dropped while down %s)\n",
            kv(st, "store.state", v1, sizeof v1), kv(st, "store.records_appended", v2, sizeof v2),
            kv(st, "store.records_committed", v3, sizeof v3),
            kv(st, "store.records_dropped_store_down", v4, sizeof v4));

    if (ctl_kv_get(st, "analysis.backend", v1, sizeof v1) != 0) {
        fprintf(c->out, "\ndiagnoses: unavailable (the hub has no analysis report yet)\n");
    } else {
        fprintf(c->out, "\ndiagnoses (analysis of %s data, degraded=%s):\n", v1,
                kv(st, "analysis.degraded", v2, sizeof v2));
        fprintf(c->out, "  %-15s %-10s %-6s %-8s %s\n", "diagnosis", "state", "conf", "degraded",
                "reason");
        for (int d = 0; d < GH_DIAG_COUNT; d++) {
            const char *dn = gh_diag_name((enum gh_diag)d);
            char key[64], reason[GH_REASON_MAX + 8];
            snprintf(key, sizeof key, "analysis.%s.state", dn);
            kv(st, key, v2, sizeof v2);
            snprintf(key, sizeof key, "analysis.%s.confidence", dn);
            kv(st, key, v3, sizeof v3);
            snprintf(key, sizeof key, "analysis.%s.degraded", dn);
            kv(st, key, v4, sizeof v4);
            snprintf(key, sizeof key, "analysis.%s.reason", dn);
            kv(st, key, reason, sizeof reason);
            fprintf(c->out, "  %-15s %-10s %-6s %-8s %s\n", dn, v2, v3, v4, reason);
        }
    }
    free(st);
    return CTL_EXIT_OK;
}
