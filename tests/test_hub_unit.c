/* test_hub_unit.c - pure hub logic: per-connection packet checks, health
 * and staleness. No processes, no sockets; time is a fake clock. */
#include <errno.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "crc32.h"
#include "hub.h"
#include "log.h"
#include "msg.h"
#include "runner.h"
#include "store.h"
#include "tmpdir.h"

#define MS 1000000ull
#define SEC 1000000000ull

/* ---------------------------------------------------------------- helpers */

static void put_u32le(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put_f64le(uint8_t *p, double d)
{
    uint64_t v;
    memcpy(&v, &d, sizeof v);
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void recrc(uint8_t *b)
{
    put_u32le(b + 60, gh_crc32(b, 60));
}

/* A valid encoded record. */
static void pkt(uint8_t b[GH_MSG_WIRE_SIZE], enum gh_sensor s, uint64_t seq, enum gh_status st)
{
    struct gh_msg m;
    gh_msg_init(&m, s, GH_BACKEND_SIM);
    m.seq = seq;
    m.status = st;
    m.t_sample_ns = 1765530000000000000ull + seq;
    if (st != GH_STATUS_FAULT) {
        switch (s) {
        case GH_SENSOR_SOIL: m.soil_pct = 40.0; break;
        case GH_SENSOR_CLIMATE: m.temp_c = 22.0; m.rh_pct = 55.0; break;
        default: m.lux = 1000.0; break;
        }
    }
    if (gh_msg_encode(&m, b) != 0)
        CHECK(0);
}

static int feed(struct hub_conn *c, struct hub_counters *k, enum gh_sensor s, uint64_t seq,
                struct hub_pkt_info *pi)
{
    uint8_t b[GH_MSG_WIRE_SIZE];
    struct gh_msg m;
    pkt(b, s, seq, GH_STATUS_OK);
    return hub_conn_packet(c, k, b, sizeof b, &m, pi);
}

/* ------------------------------------------------------------ connections */

static void test_first_record_binds_and_switch_is_protocol_error(void)
{
    struct hub_conn c;
    struct hub_counters k;
    struct hub_pkt_info pi;
    memset(&k, 0, sizeof k);
    hub_conn_open(&c, 5, 1234, 0);
    CHECK_EQ_INT(c.sensor, -1);
    CHECK_EQ_INT(feed(&c, &k, GH_SENSOR_SOIL, 0, &pi), HUB_PKT_VALID);
    CHECK(pi.first == 1);
    CHECK_EQ_INT(c.sensor, GH_SENSOR_SOIL);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].connections, 1);
    CHECK_EQ_INT(feed(&c, &k, GH_SENSOR_SOIL, 1, &pi), HUB_PKT_VALID);
    CHECK(pi.first == 0);
    /* a valid record for another sensor on a SOIL connection */
    CHECK_EQ_INT(feed(&c, &k, GH_SENSOR_CLIMATE, 0, &pi), HUB_PKT_PROTO);
    CHECK_EQ_INT(pi.wrong_sensor, GH_SENSOR_CLIMATE);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].protocol_errors, 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].records, 2);
    CHECK_EQ_INT(k.s[GH_SENSOR_CLIMATE].records, 0);
    CHECK_EQ_INT(k.s[GH_SENSOR_CLIMATE].connections, 0);
}

static void test_gap_and_regress(void)
{
    struct hub_conn c;
    struct hub_counters k;
    struct hub_pkt_info pi;
    memset(&k, 0, sizeof k);
    hub_conn_open(&c, 5, 1, 0);
    /* a reconnect of a running worker may start at any seq: no gap */
    CHECK_EQ_INT(feed(&c, &k, GH_SENSOR_LIGHT, 7, &pi), HUB_PKT_VALID);
    CHECK_EQ_INT(pi.gap, 0);
    feed(&c, &k, GH_SENSOR_LIGHT, 8, &pi);
    CHECK_EQ_INT(pi.gap, 0);
    feed(&c, &k, GH_SENSOR_LIGHT, 12, &pi); /* 9, 10, 11 lost */
    CHECK_EQ_INT(pi.gap, 3);
    CHECK_EQ_INT(c.gaps, 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_LIGHT].records_lost, 3);
    feed(&c, &k, GH_SENSOR_LIGHT, 10, &pi); /* backwards: counted, resync */
    CHECK(pi.regress == 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_LIGHT].seq_regress, 1);
    feed(&c, &k, GH_SENSOR_LIGHT, 11, &pi);
    CHECK_EQ_INT(pi.gap, 0);
    CHECK_EQ_INT(k.s[GH_SENSOR_LIGHT].seq_gaps, 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_LIGHT].records, 5);
}

/* Every decode failure kind is counted under its code, per sensor once the
 * connection is bound, under "unidentified" before. */
static void test_decode_errors_by_kind(void)
{
    struct hub_conn c;
    struct hub_counters k;
    struct hub_pkt_info pi;
    struct gh_msg m;
    uint8_t b[GH_MSG_WIRE_SIZE + 1];
    memset(&k, 0, sizeof k);
    hub_conn_open(&c, 5, 1, 0);

    pkt(b, GH_SENSOR_SOIL, 0, GH_STATUS_OK);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, 63, &m, &pi), HUB_PKT_BAD); /* unbound */
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_LEN);
    CHECK_EQ_INT(k.unidentified_decode_errors, 1);
    CHECK_EQ_INT(k.unidentified_decode_err[GH_MSG_E_LEN], 1);
    CHECK_EQ_INT(c.sensor, -1);

    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_VALID);
    /* now bound to SOIL */
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, 65, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, 100000, &m, &pi), HUB_PKT_BAD); /* MSG_TRUNC length */

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    b[0] ^= 0xff; /* magic */
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_MAGIC);

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    b[4] = 9; /* version */
    recrc(b);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_VERSION);

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    b[30] ^= 0x01; /* payload bit flip, CRC not fixed */
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_CRC);

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    b[10] = 1; /* reserved */
    recrc(b);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_RESERVED);

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    b[7] = 7; /* status out of range */
    recrc(b);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_ENUM);

    pkt(b, GH_SENSOR_SOIL, 1, GH_STATUS_OK);
    put_f64le(b + 28, NAN); /* owned field NaN in an OK record */
    recrc(b);
    CHECK_EQ_INT(hub_conn_packet(&c, &k, b, GH_MSG_WIRE_SIZE, &m, &pi), HUB_PKT_BAD);
    CHECK_EQ_INT(pi.decode_rc, -GH_MSG_E_FIELDS);

    const struct hub_sensor_counters *s = &k.s[GH_SENSOR_SOIL];
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_LEN], 2);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_MAGIC], 1);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_VERSION], 1);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_CRC], 1);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_RESERVED], 1);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_ENUM], 1);
    CHECK_EQ_INT(s->decode_err[GH_MSG_E_FIELDS], 1);
    CHECK_EQ_INT(s->decode_errors, 8);
    CHECK_EQ_INT(s->records, 1);
    CHECK_EQ_INT(k.unidentified_decode_errors, 1);
    CHECK_EQ_INT(c.decode_errors, 9);
    /* bad packets never touch seq state */
    CHECK_EQ_INT(feed(&c, &k, GH_SENSOR_SOIL, 1, &pi), HUB_PKT_VALID);
    CHECK_EQ_INT(pi.gap, 0);
}

/* Two connections for one sensor (old worker draining, new one starting)
 * keep separate seq state. */
static void test_overlapping_connections_keep_separate_seq(void)
{
    struct hub_conn a, b;
    struct hub_counters k;
    struct hub_pkt_info pi;
    memset(&k, 0, sizeof k);
    hub_conn_open(&a, 5, 100, 0);
    hub_conn_open(&b, 6, 200, 0);
    for (uint64_t i = 0; i < 20; i++) {
        feed(&a, &k, GH_SENSOR_SOIL, 500 + i, &pi); /* old worker, high seq */
        CHECK_EQ_INT(pi.gap, 0);
        CHECK(pi.regress == 0);
        feed(&b, &k, GH_SENSOR_SOIL, i, &pi); /* new worker from 0 */
        CHECK_EQ_INT(pi.gap, 0);
        CHECK(pi.regress == 0);
    }
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].seq_gaps, 0);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].seq_regress, 0);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].connections, 2);
    feed(&b, &k, GH_SENSOR_SOIL, 23, &pi); /* b skips 20..22 */
    CHECK_EQ_INT(pi.gap, 3);
    feed(&a, &k, GH_SENSOR_SOIL, 520, &pi);
    CHECK_EQ_INT(pi.gap, 0);
    CHECK_EQ_INT(a.gaps, 0);
    CHECK_EQ_INT(b.gaps, 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].seq_gaps, 1);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].records_lost, 3);
    CHECK_EQ_INT(k.s[GH_SENSOR_SOIL].records, 42);
}

/* ----------------------------------------------------------------- health */

static void test_stale_threshold(void)
{
    CHECK_EQ_INT(hub_stale_ms(1000, HUB_STALE_MIN_MS_DEFAULT), 10000);
    CHECK_EQ_INT(hub_stale_ms(5000, HUB_STALE_MIN_MS_DEFAULT), 15000);
    CHECK_EQ_INT(hub_stale_ms(1000, 0), 3000);
    CHECK_EQ_INT(hub_stale_ms(200, 500), 600);
    CHECK_EQ_INT(hub_stale_ms(60000, 3600000), 3600000);
}

static void test_health_fault_ok_transitions(void)
{
    struct hub_health h;
    hub_health_init(&h, 1000, 10000, 0);
    CHECK_EQ_INT(h.eff, HUB_HEALTH_UNKNOWN);
    struct hub_hev ev = hub_health_record(&h, GH_STATUS_OK, 1 * SEC);
    CHECK(ev.changed && ev.prev == HUB_HEALTH_UNKNOWN && h.eff == GH_STATUS_OK);
    ev = hub_health_record(&h, GH_STATUS_OK, 2 * SEC);
    CHECK(!ev.changed);
    ev = hub_health_record(&h, GH_STATUS_FAULT, 3 * SEC);
    CHECK(ev.changed && h.eff == GH_STATUS_FAULT);
    ev = hub_health_record(&h, GH_STATUS_FAULT, 4 * SEC);
    CHECK(!ev.changed);
    ev = hub_health_record(&h, GH_STATUS_OK, 5 * SEC);
    CHECK(ev.changed && ev.prev == GH_STATUS_FAULT && h.eff == GH_STATUS_OK);
    ev = hub_health_record(&h, GH_STATUS_DEGRADED, 6 * SEC);
    CHECK(ev.changed && h.eff == GH_STATUS_DEGRADED);
    CHECK_EQ_INT(h.stale_events, 0);
}

static void test_health_staleness(void)
{
    struct hub_health h;
    hub_health_init(&h, 1000, 10000, 0);
    hub_health_record(&h, GH_STATUS_OK, 1 * SEC);
    struct hub_hev ev = hub_health_check(&h, 11 * SEC); /* exactly 10 s: not yet */
    CHECK(!ev.went_stale && !ev.changed);
    ev = hub_health_check(&h, 11 * SEC + 1 * MS);
    CHECK(ev.went_stale && ev.changed && h.eff == GH_STATUS_DEGRADED);
    CHECK_EQ_INT(ev.silent_ms, 10001);
    ev = hub_health_check(&h, 20 * SEC); /* one event only */
    CHECK(!ev.went_stale && !ev.changed);
    CHECK_EQ_INT(h.stale_events, 1);
    ev = hub_health_record(&h, GH_STATUS_OK, 25 * SEC);
    CHECK(ev.recovered && ev.changed && h.eff == GH_STATUS_OK);
    CHECK_EQ_INT(ev.silent_ms, 24000);

    /* FAULT and stale: stays FAULT (the worse one), no change reported */
    hub_health_record(&h, GH_STATUS_FAULT, 30 * SEC);
    ev = hub_health_check(&h, 45 * SEC);
    CHECK(ev.went_stale && !ev.changed && h.eff == GH_STATUS_FAULT);
    ev = hub_health_record(&h, GH_STATUS_FAULT, 46 * SEC);
    CHECK(ev.recovered && !ev.changed);

    /* a sensor that never sends goes stale from hub start */
    struct hub_health n;
    hub_health_init(&n, 1000, 10000, 100 * SEC);
    ev = hub_health_check(&n, 105 * SEC);
    CHECK(!ev.changed && n.eff == HUB_HEALTH_UNKNOWN);
    ev = hub_health_check(&n, 111 * SEC);
    CHECK(ev.went_stale && ev.changed && n.eff == GH_STATUS_DEGRADED);
    /* its first record decides; a FAULT record keeps it FAULT */
    ev = hub_health_record(&n, GH_STATUS_FAULT, 112 * SEC);
    CHECK(ev.recovered && ev.changed && n.eff == GH_STATUS_FAULT);
}

/* A new connection never sets OK on its own: health only follows records,
 * so a worker restarted in the middle of an unplug stays FAULT (its first
 * record is FAULT again). Connection bookkeeping has no health input. */
static void test_restart_alone_never_sets_ok(void)
{
    struct hub_health h;
    hub_health_init(&h, 1000, 10000, 0);
    hub_health_record(&h, GH_STATUS_FAULT, 1 * SEC);
    /* worker restart: new connection, nothing else happens for 5 s */
    struct hub_hev ev = hub_health_check(&h, 6 * SEC);
    CHECK(!ev.changed && h.eff == GH_STATUS_FAULT);
    ev = hub_health_record(&h, GH_STATUS_FAULT, 7 * SEC); /* new worker's first */
    CHECK(!ev.changed && h.eff == GH_STATUS_FAULT);
}

/* The "missing" fault drops 30% of samples at random. At a 1 s period,
 * 3 x period alone would flap every ~40 s; the 10 s floor must not flap
 * at all over 2 hours. Control: the same sequence without the floor does. */
static uint64_t xs_state;
static uint64_t xs_next(void)
{
    xs_state ^= xs_state << 13;
    xs_state ^= xs_state >> 7;
    xs_state ^= xs_state << 17;
    return xs_state;
}

static uint64_t flap_run(uint32_t floor_ms)
{
    xs_state = 0x9E3779B97F4A7C15ull; /* fixed seed: same drops every run */
    struct hub_health h;
    hub_health_init(&h, 1000, floor_ms, 0);
    for (uint64_t k = 0; k < 7200; k++) {
        uint64_t t = k * SEC;
        if (xs_next() % 100 >= 30) /* 70% of slots deliver a record */
            hub_health_record(&h, GH_STATUS_OK, t);
        hub_health_check(&h, t + 500 * MS); /* hub tick, not aligned with slots */
    }
    return h.stale_events;
}

static void test_missing_fault_does_not_flap(void)
{
    CHECK_EQ_INT(flap_run(HUB_STALE_MIN_MS_DEFAULT), 0);
    uint64_t control = flap_run(0);
    CHECK(control > 0);
    printf("    (control without floor: %llu stale events in 2 h)\n",
           (unsigned long long)control);
}

/* ------------------------------------------------------------------ store */

static int count_cb(const struct gh_store_rec *r, void *ctx)
{
    uint64_t *seqmask = ctx;
    if (r->msg.seq < 64)
        *seqmask |= 1ull << r->msg.seq;
    return 0;
}

static void soil_msg(struct gh_msg *m, uint64_t seq)
{
    gh_msg_init(m, GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m->seq = seq;
    m->t_sample_ns = 1765530000000000000ull + seq;
    m->soil_pct = 40.0;
}

/* FAILED store: -2 counted as uncertain (not dropped), DEGRADED, records
 * dropped while down, reopen with backoff 1, 2, 4 ... 30 s, RECOVERED. */
static void test_store_degrade_and_reopen(void)
{
    char dir[512], data[600];
    if (tmp_make(dir, sizeof dir, "hubstore") != 0) {
        CHECK(0);
        return;
    }
    snprintf(data, sizeof data, "%s/data", dir);
    struct gh_store_cfg cfg;
    gh_store_cfg_default(&cfg);
    cfg.batch_records = 1; /* every append flushes */
    cfg.batch_ms = 0;
    static struct hub_store hs;
    struct gh_msg m;
    uint64_t t = 1000 * SEC;
    CHECK_EQ_INT(hub_store_start(&hs, data, &cfg, t), 0);
    soil_msg(&m, 0);
    hub_store_append(&hs, &m, t);
    gh_store_test_fault(GH_STORE_FAULT_FSYNC, 0, EIO);
    soil_msg(&m, 1);
    hub_store_append(&hs, &m, t); /* accepted, flush fails: -2 */
    CHECK_EQ_INT(hs.uncertain, 1);
    CHECK_EQ_INT(hs.dropped_refused, 0);
    CHECK(hs.down == 1);
    CHECK_EQ_INT(hs.degraded_events, 1);
    soil_msg(&m, 2);
    hub_store_append(&hs, &m, t);
    CHECK_EQ_INT(hs.dropped_down, 1);

    /* reopen failures: make the directory unusable (not as root) */
    int can_block = geteuid() != 0;
    if (can_block && chmod(data, 0) == 0) {
        uint64_t want[] = {2000, 4000, 8000, 16000, 30000, 30000};
        uint64_t at = t + 1 * SEC;
        hub_store_poll(&hs, at - 1); /* not due yet */
        CHECK_EQ_INT(hs.reopen_failures, 0);
        for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
            hub_store_poll(&hs, at);
            CHECK(hs.down == 1);
            CHECK_EQ_INT(hs.backoff_ms, want[i]);
            CHECK_EQ_INT(hs.next_reopen_ns, at + want[i] * MS);
            at = hs.next_reopen_ns;
        }
        CHECK_EQ_INT(hs.reopen_failures, 6);
        chmod(data, 0755);
        hub_store_poll(&hs, at);
    } else {
        hub_store_poll(&hs, t + 1 * SEC);
    }
    CHECK(hs.down == 0);
    CHECK_EQ_INT(hs.reopens, 1);
    soil_msg(&m, 3);
    hub_store_append(&hs, &m, t + 100 * SEC);
    struct gh_store_stats tot;
    hub_store_totals(&hs, &tot);
    CHECK(!tot.failed);
    CHECK_EQ_INT(hub_store_stop(&hs), 0);

    uint64_t mask = 0;
    struct gh_store_scan_stats ss;
    CHECK_EQ_INT(gh_store_scan(data, NULL, count_cb, &mask, &ss), 0);
    /* 0 and 3 stored; 2 dropped while down; 1 (uncertain) is in the page
     * cache and recovery covers it (CONTRACT §5 known limitation 1). */
    CHECK(mask & 1ull);
    CHECK(mask & (1ull << 3));
    CHECK(!(mask & (1ull << 2)));
    CHECK_EQ_INT(ss.corrupt_records, 0);
    tmp_rm_rf(dir);
}

/* ----------------------------------------------------------------- status */

static void test_status_format(void)
{
    static struct hub h;
    static char buf[HUB_STATUS_MAX];
    memset(&h, 0, sizeof h);
    for (int i = 0; i < HUB_MAX_CONNS; i++)
        hub_conn_reset(&h.conns[i]);
    simconf_defaults(&h.conf);
    for (int i = 0; i < GH_SENSOR_COUNT; i++)
        hub_health_init(&h.sensors[i].health, h.conf.period_ms[i], 10000, 0);
    h.have_report = 1;
    h.report.backend = GH_BACKEND_SIM;
    snprintf(h.report.diag[0].reason, GH_REASON_MAX, "line one\nkey=injected\r");
    int n = hub_status_format(&h, 1, 5 * SEC, 1234, buf, sizeof buf);
    CHECK(n > 0);
    CHECK(strncmp(buf, "backend=SIMULATED\n", 18) == 0);
    CHECK(strstr(buf, "\nanalysis.SOIL_DRYING.reason=line one key=injected \n") != NULL);
    CHECK(strstr(buf, "\nkey=injected") == NULL);
    CHECK(strstr(buf, "\nsensor.SOIL.state=UNKNOWN\n") != NULL);
    CHECK(strstr(buf, "\nsensor.CLIMATE.temp_c=-\n") != NULL);
    CHECK(strstr(buf, "\nstore.state=OK\n") != NULL);
    CHECK(strstr(buf, "\nrss_kb=1234\n") != NULL);
    CHECK(strstr(buf, "\nuptime_s=5\n") != NULL);
    /* every line is key=value */
    for (char *p = buf; *p;) {
        char *nl = strchr(p, '\n');
        CHECK(nl != NULL);
        if (!nl)
            break;
        char *eq = memchr(p, '=', (size_t)(nl - p));
        CHECK(eq != NULL && eq > p);
        p = nl + 1;
    }
    CHECK_EQ_INT(hub_status_format(&h, 1, 5 * SEC, 1234, buf, 100), -1); /* too small */
}

int main(void)
{
    log_set_stderr(0);
    RUN(test_first_record_binds_and_switch_is_protocol_error);
    RUN(test_gap_and_regress);
    RUN(test_decode_errors_by_kind);
    RUN(test_overlapping_connections_keep_separate_seq);
    RUN(test_stale_threshold);
    RUN(test_health_fault_ok_transitions);
    RUN(test_health_staleness);
    RUN(test_restart_alone_never_sets_ok);
    RUN(test_missing_fault_does_not_flap);
    RUN(test_store_degrade_and_reopen);
    RUN(test_status_format);
    return TEST_REPORT();
}
