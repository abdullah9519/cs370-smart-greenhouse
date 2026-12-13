/* store_testutil.h - deterministic records, result collection, and an
 * independent segment-file walker for store tests. */
#ifndef GH_TEST_STORE_UTIL_H
#define GH_TEST_STORE_UTIL_H

#include <dirent.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "msg.h"
#include "store.h"
#include "tmpdir.h"

#define T_BASE_NS 1797000000000000000ull /* arbitrary fixed epoch for samples */

/* Record i is fully determined by i, so any returned record can be checked. */
static inline struct gh_msg tu_msg(uint64_t i)
{
    struct gh_msg m;
    enum gh_sensor s = (enum gh_sensor)(i % 3);
    gh_msg_init(&m, s, (i % 5 == 0) ? GH_BACKEND_REPLAY : GH_BACKEND_SIM);
    m.seq = i;
    m.t_sample_ns = T_BASE_NS + i * 1000000ull; /* 1 ms apart */
    switch (s) {
    case GH_SENSOR_SOIL: m.soil_pct = (double)(i % 100) + 0.25; break;
    case GH_SENSOR_CLIMATE:
        m.temp_c = 10.0 + (double)(i % 30) * 0.5;
        m.rh_pct = 30.0 + (double)(i % 50);
        break;
    default: m.lux = (double)i * 3.0; break;
    }
    return m;
}

static inline int tu_same_double(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* 1 if m is exactly tu_msg(i). */
static inline int tu_msg_ok(const struct gh_msg *m, uint64_t i)
{
    struct gh_msg e = tu_msg(i);
    return m->version == e.version && m->sensor_id == e.sensor_id && m->status == e.status &&
           m->backend == e.backend && m->seq == e.seq && m->t_sample_ns == e.t_sample_ns &&
           tu_same_double(m->soil_pct, e.soil_pct) && tu_same_double(m->temp_c, e.temp_c) &&
           tu_same_double(m->rh_pct, e.rh_pct) && tu_same_double(m->lux, e.lux);
}

struct tu_vec {
    struct gh_store_rec *v;
    size_t n, cap;
    int oom;
};

static inline int tu_collect(const struct gh_store_rec *r, void *ctx)
{
    struct tu_vec *a = ctx;
    if (a->n == a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 256;
        struct gh_store_rec *nv = realloc(a->v, nc * sizeof *nv);
        if (!nv) {
            a->oom = 1;
            return 1;
        }
        a->v = nv;
        a->cap = nc;
    }
    a->v[a->n++] = *r;
    return 0;
}

static inline void tu_vec_free(struct tu_vec *a)
{
    free(a->v);
    memset(a, 0, sizeof *a);
}

/* Scan everything into a fresh vector. Returns gh_store_scan's rc. */
static inline int tu_scan_all(const char *dir, struct tu_vec *out, struct gh_store_scan_stats *ss,
                       unsigned pending_cap)
{
    memset(out, 0, sizeof *out);
    struct gh_store_scan_opts o = {0, UINT64_MAX, pending_cap};
    int rc = gh_store_scan(dir, &o, tu_collect, out, ss);
    return out->oom ? -1 : rc;
}

/* Independent walk of one segment file: every record header must have a
 * known length and records must tile the file exactly. Returns the number of
 * records, or -1 if the file does not end on a record boundary. (CRC is not
 * checked here; that is the store's job and is tested separately.) */
static inline long tu_walk_segment(const char *path, size_t *size_out)
{
    unsigned char *b;
    size_t len;
    if (tmp_slurp(path, &b, &len) != 0)
        return -1;
    if (size_out)
        *size_out = len;
    size_t off = 0;
    long cnt = 0;
    while (off + GH_STORE_REC_HDR <= len) {
        uint32_t l = (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 |
                     (uint32_t)b[off + 3] << 24;
        if (l != GH_STORE_DATA_PAYLOAD && l != GH_STORE_COMMIT_PAYLOAD)
            break;
        if (off + GH_STORE_REC_HDR + l > len)
            break;
        off += GH_STORE_REC_HDR + l;
        cnt++;
    }
    free(b);
    return off == len ? cnt : -1;
}

/* Count seg-*.log files in dir. */
static inline int tu_count_segments(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strncmp(e->d_name, "seg-", 4) == 0)
            n++;
    closedir(d);
    return n;
}

static inline void tu_seg_path(char *out, size_t cap, const char *dir, uint64_t seg)
{
    snprintf(out, cap, "%s/seg-%010" PRIu64 ".log", dir, seg);
}

#endif
