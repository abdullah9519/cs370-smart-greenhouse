/* simconf.c - parse, check and write $GH_RUN_DIR/sim.conf. See simconf.h. */
#include "simconf.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "sensors_internal.h"
#include "sim.h"

void simconf_defaults(struct simconf *c)
{
    memset(c, 0, sizeof *c);
    c->backend = GH_BACKEND_SIM;
    snprintf(c->scenario, sizeof c->scenario, "normal");
    c->seed = 0;
    c->speed = 1;
    c->period_ms[GH_SENSOR_SOIL] = 5000;
    c->period_ms[GH_SENSOR_CLIMATE] = 1000;
    c->period_ms[GH_SENSOR_LIGHT] = 1000;
}

/* Lower-case 8-4-4-4-12 hex, exactly SIMCONF_BOOT_ID_LEN characters. */
static int boot_id_ok(const char *v)
{
    if (strlen(v) != SIMCONF_BOOT_ID_LEN)
        return 0;
    for (size_t i = 0; i < SIMCONF_BOOT_ID_LEN; i++) {
        char ch = v[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-')
                return 0;
        } else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

int simconf_local_boot_id(char *out, size_t cap)
{
    if (!out || cap < SIMCONF_BOOT_ID_LEN + 1)
        return -1;
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[64];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof buf - 1); /* /proc reports size 0: just read */
    } while (n < 0 && errno == EINTR);
    int e = errno;
    if (close(fd) != 0 && n >= 0)
        e = errno;
    if (n < (ssize_t)SIMCONF_BOOT_ID_LEN) {
        errno = e;
        return -1;
    }
    buf[SIMCONF_BOOT_ID_LEN] = '\0'; /* drop the newline */
    if (!boot_id_ok(buf))
        return -1;
    memcpy(out, buf, SIMCONF_BOOT_ID_LEN + 1);
    return 0;
}

const char *simconf_check(const struct simconf *c)
{
    if (!c)
        return "NULL configuration";
    if (c->backend == GH_BACKEND_REPLAY)
        return "backend=REPLAY is not supported by the B2 sensor workers (only SIMULATED)";
    if (c->backend == GH_BACKEND_REAL)
        return "backend=REAL is not supported by the B2 sensor workers (only SIMULATED)";
    if (c->backend != GH_BACKEND_SIM)
        return "backend must be SIMULATED";
    enum sim_scenario sc;
    if (memchr(c->scenario, '\0', sizeof c->scenario) == NULL ||
        sim_scenario_lookup(c->scenario, &sc) != 0)
        return "scenario is not a known simulator scenario";
    if (c->speed < 1 || c->speed > SIMCONF_SPEED_MAX)
        return "speed must be an integer in 1..3600";
    if (memchr(c->boot_id, '\0', sizeof c->boot_id) == NULL ||
        (c->boot_id[0] && !boot_id_ok(c->boot_id)))
        return "boot_id must be a lower-case UUID (8-4-4-4-12 hex digits)";
    static const char *const why[GH_SENSOR_COUNT] = {
        "period_ms_soil must be in 100..60000",
        "period_ms_climate must be in 100..60000",
        "period_ms_light must be in 100..60000",
    };
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        if (c->period_ms[i] < SIMCONF_PERIOD_MIN_MS || c->period_ms[i] > SIMCONF_PERIOD_MAX_MS)
            return why[i];
    return NULL;
}

/* Plain decimal digits only (strtoull alone would accept "-1", " 1", "+1"). */
static int parse_u64(const char *v, uint64_t *out)
{
    if (!*v)
        return -1;
    for (const char *p = v; *p; p++)
        if (*p < '0' || *p > '9')
            return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long x = strtoull(v, &end, 10);
    if (errno == ERANGE || *end != '\0')
        return -1;
    *out = (uint64_t)x;
    return 0;
}

enum {
    K_VERSION,
    K_BACKEND,
    K_SCENARIO,
    K_SEED,
    K_SPEED,
    K_EPOCH_MONO,
    K_EPOCH_REAL,
    K_PERIOD_SOIL,
    K_PERIOD_CLIMATE,
    K_PERIOD_LIGHT,
    K_BOOT_ID,
    K_COUNT,
    K_FIRST_OPTIONAL = K_PERIOD_SOIL
};

static const char *const key_names[K_COUNT] = {
    "version", "backend", "scenario", "seed", "speed", "epoch_mono_ns", "epoch_real_ns",
    "period_ms_soil", "period_ms_climate", "period_ms_light", "boot_id",
};

/* Apply one key=value to c. NULL or a reason. */
static const char *apply_key(int k, const char *v, struct simconf *c)
{
    uint64_t x;
    switch (k) {
    case K_VERSION:
        if (parse_u64(v, &x) != 0 || x != SIMCONF_VERSION)
            return "version must be 1";
        return NULL;
    case K_BACKEND:
        if (strcmp(v, "SIMULATED") == 0)
            c->backend = GH_BACKEND_SIM;
        else if (strcmp(v, "REPLAY") == 0)
            c->backend = GH_BACKEND_REPLAY;
        else if (strcmp(v, "REAL") == 0)
            c->backend = GH_BACKEND_REAL;
        else
            return "backend must be SIMULATED, REPLAY or REAL";
        return NULL;
    case K_SCENARIO: {
        size_t n = strlen(v);
        enum sim_scenario sc;
        if (n == 0 || n > SIMCONF_SCENARIO_MAX || sim_scenario_lookup(v, &sc) != 0)
            return "scenario is not a known simulator scenario";
        memcpy(c->scenario, v, n + 1);
        return NULL;
    }
    case K_SEED:
        if (parse_u64(v, &c->seed) != 0)
            return "seed must be a decimal integer in 0..18446744073709551615";
        return NULL;
    case K_SPEED:
        if (parse_u64(v, &x) != 0 || x < 1 || x > SIMCONF_SPEED_MAX)
            return "speed must be an integer in 1..3600";
        c->speed = (uint32_t)x;
        return NULL;
    case K_EPOCH_MONO:
        if (parse_u64(v, &c->epoch_mono_ns) != 0)
            return "epoch_mono_ns must be a decimal integer (ns)";
        return NULL;
    case K_EPOCH_REAL:
        if (parse_u64(v, &c->epoch_real_ns) != 0)
            return "epoch_real_ns must be a decimal integer (ns)";
        return NULL;
    case K_BOOT_ID:
        if (!boot_id_ok(v))
            return "boot_id must be a lower-case UUID (8-4-4-4-12 hex digits)";
        memcpy(c->boot_id, v, SIMCONF_BOOT_ID_LEN + 1);
        return NULL;
    default: { /* the three periods */
        int s = k - K_PERIOD_SOIL;
        static const char *const why[GH_SENSOR_COUNT] = {
            "period_ms_soil must be an integer in 100..60000",
            "period_ms_climate must be an integer in 100..60000",
            "period_ms_light must be an integer in 100..60000",
        };
        if (parse_u64(v, &x) != 0 || x < SIMCONF_PERIOD_MIN_MS || x > SIMCONF_PERIOD_MAX_MS)
            return why[s];
        c->period_ms[s] = (uint32_t)x;
        return NULL;
    }
    }
}

int simconf_parse(const char *text, size_t len, struct simconf *out, char *err, size_t errcap)
{
    char dummy[8];
    if (!err || errcap == 0) {
        err = dummy;
        errcap = sizeof dummy;
    }
    err[0] = '\0';
    if (!text || !out) {
        snprintf(err, errcap, "NULL argument");
        return -1;
    }
    if (len > SIMCONF_MAX_BYTES) {
        snprintf(err, errcap, "sim.conf too large (%zu bytes, limit %u)", len, SIMCONF_MAX_BYTES);
        return -1;
    }

    struct simconf c; /* built here, copied to *out only on success */
    simconf_defaults(&c);
    int seen[K_COUNT] = {0};
    size_t pos = 0;
    int line_no = 0;
    while (pos < len) {
        line_no++;
        const char *line = text + pos;
        const char *nl = memchr(line, '\n', len - pos);
        size_t n = nl ? (size_t)(nl - line) : len - pos;
        pos += n + (nl ? 1 : 0);
        if (n > 0 && line[n - 1] == '\r')
            n--;
        if (n > SIMCONF_LINE_MAX) {
            snprintf(err, errcap, "line %d: line too long (limit %u)", line_no, SIMCONF_LINE_MAX);
            return -1;
        }
        char buf[SIMCONF_LINE_MAX + 1];
        memcpy(buf, line, n);
        buf[n] = '\0';
        for (size_t i = 0; i < n; i++) {
            unsigned char ch = (unsigned char)line[i];
            if (ch < 0x20 && ch != '\t') {
                snprintf(err, errcap, "line %d: control byte 0x%02x", line_no, ch);
                return -1;
            }
        }
        if (n == 0 || buf[0] == '#')
            continue;
        char *eq = strchr(buf, '=');
        if (!eq) {
            snprintf(err, errcap, "line %d: expected key=value", line_no);
            return -1;
        }
        *eq = '\0';
        const char *key = buf, *val = eq + 1;
        int k = -1;
        for (int i = 0; i < K_COUNT; i++)
            if (strcmp(key, key_names[i]) == 0)
                k = i;
        if (k < 0) {
            snprintf(err, errcap, "line %d: unknown key \"%.40s\"", line_no, key);
            return -1;
        }
        if (seen[k]) {
            snprintf(err, errcap, "line %d: duplicate key %s", line_no, key);
            return -1;
        }
        seen[k] = 1;
        const char *why = apply_key(k, val, &c);
        if (why) {
            snprintf(err, errcap, "line %d: %s", line_no, why);
            return -1;
        }
    }
    for (int k = 0; k < K_FIRST_OPTIONAL; k++) {
        if (!seen[k]) {
            snprintf(err, errcap, "missing required key %s", key_names[k]);
            return -1;
        }
    }
    const char *why = simconf_check(&c);
    if (why) {
        snprintf(err, errcap, "%s", why);
        return -1;
    }
    *out = c;
    return 0;
}

int simconf_load(const char *path, struct simconf *out, char *err, size_t errcap)
{
    char dummy[8];
    if (!err || errcap == 0) {
        err = dummy;
        errcap = sizeof dummy;
    }
    if (!path || !out) {
        snprintf(err, errcap, "NULL argument");
        return -1;
    }
    char what[400];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        snprintf(what, sizeof what, "open(%s)", path);
        log_errno(what);
        snprintf(err, errcap, "cannot open %s: %s", path, strerror(e));
        /* Missing is a configuration error; anything else (EACCES, EMFILE,
         * EIO...) may pass, so the caller may retry. */
        return (e == ENOENT || e == ENOTDIR || e == ENAMETOOLONG || e == ELOOP)
                   ? SIMCONF_LOAD_CONFIG
                   : SIMCONF_LOAD_IO;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        int e = errno;
        snprintf(what, sizeof what, "fstat(%s)", path);
        log_errno(what);
        snprintf(err, errcap, "cannot stat %s: %s", path, strerror(e));
        if (close(fd) != 0)
            log_errno("close(sim.conf)");
        return SIMCONF_LOAD_IO;
    }
    if (!S_ISREG(sb.st_mode)) {
        snprintf(err, errcap, "%s is not a regular file", path);
        if (close(fd) != 0)
            log_errno("close(sim.conf)");
        return SIMCONF_LOAD_CONFIG;
    }
    char buf[SIMCONF_MAX_BYTES + 1];
    size_t got = 0;
    int rc = 0;
    while (got < sizeof buf) {
        ssize_t n = read(fd, buf + got, sizeof buf - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            snprintf(what, sizeof what, "read(%s)", path);
            log_errno(what);
            snprintf(err, errcap, "cannot read %s: %s", path, strerror(e));
            rc = -1;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    if (close(fd) != 0) {
        snprintf(what, sizeof what, "close(%s)", path);
        log_errno(what);
    }
    if (rc != 0)
        return SIMCONF_LOAD_IO;
    if (got > SIMCONF_MAX_BYTES) {
        snprintf(err, errcap, "%s too large (limit %u bytes)", path, SIMCONF_MAX_BYTES);
        return -1;
    }
    return simconf_parse(buf, got, out, err, errcap);
}

int simconf_format(const struct simconf *c, char *buf, size_t cap)
{
    if (!buf || simconf_check(c) != NULL)
        return -1;
    int n = snprintf(buf, cap,
                     "# gh-simconf v1 (SIMULATED run configuration; written by the supervisor)\n"
                     "version=%u\n"
                     "backend=%s\n"
                     "scenario=%s\n"
                     "seed=%llu\n"
                     "speed=%u\n"
                     "epoch_mono_ns=%llu\n"
                     "epoch_real_ns=%llu\n"
                     "period_ms_soil=%u\n"
                     "period_ms_climate=%u\n"
                     "period_ms_light=%u\n",
                     SIMCONF_VERSION, gh_backend_name(c->backend), c->scenario,
                     (unsigned long long)c->seed, c->speed,
                     (unsigned long long)c->epoch_mono_ns, (unsigned long long)c->epoch_real_ns,
                     c->period_ms[GH_SENSOR_SOIL], c->period_ms[GH_SENSOR_CLIMATE],
                     c->period_ms[GH_SENSOR_LIGHT]);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    if (c->boot_id[0]) {
        int m = snprintf(buf + n, cap - (size_t)n, "boot_id=%s\n", c->boot_id);
        if (m < 0 || (size_t)m >= cap - (size_t)n)
            return -1;
        n += m;
    }
    return n;
}

int simconf_write_atomic(const char *path, const struct simconf *c)
{
    char buf[1024];
    int n = simconf_format(c, buf, sizeof buf);
    if (n < 0) {
        LOG_ERROR("simconf_write_atomic(%s): invalid configuration: %s", path ? path : "?",
                  simconf_check(c) ? simconf_check(c) : "does not fit");
        return -1;
    }
    if (!path)
        return -1;
    return sens_write_atomic(path, buf, (size_t)n);
}
