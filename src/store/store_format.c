/* store_format.c - record encode/parse, segment listing and reading.
 *
 * Record: [len u32 LE][crc u32 LE][payload]. crc = CRC-32 over the 4 length
 * bytes followed by the payload, so a corrupted length cannot validate.
 * DATA payload (88):   kind=1, pad[7], rec_no u64, t_append_ns u64, gh_msg[64]
 * COMMIT payload (32): kind=2, flags u8, pad[6], first u64, last u64, t_commit u64
 */
#include "store_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "crc32.h"
#include "log.h"

_Static_assert(GH_STORE_DATA_PAYLOAD == 24 + GH_MSG_WIRE_SIZE, "DATA payload layout");

/* Largest segment we will read into memory (seg_max_bytes is capped below
 * this in cfg validation). */
#define ST_READ_MAX ((size_t)1 << 30)

static void put_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static uint64_t get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* Fill header for a payload already placed at out + 8. */
static void finish_record(uint8_t *out, uint32_t len)
{
    put_u32(out, len);
    uint32_t crc = gh_crc32_update(0, out, 4);
    crc = gh_crc32_update(crc, out + GH_STORE_REC_HDR, len);
    put_u32(out + 4, crc);
}

size_t st_encode_data(uint8_t *out, uint64_t rec_no, uint64_t t_append_ns, const struct gh_msg *m)
{
    uint8_t *p = out + GH_STORE_REC_HDR;
    memset(p, 0, GH_STORE_DATA_PAYLOAD);
    if (gh_msg_encode(m, p + 24) != GH_MSG_OK)
        return 0;
    p[0] = ST_KIND_DATA;
    put_u64(p + 8, rec_no);
    put_u64(p + 16, t_append_ns);
    finish_record(out, GH_STORE_DATA_PAYLOAD);
    return GH_STORE_DATA_REC_SIZE;
}

size_t st_encode_commit(uint8_t *out, const struct st_commit *c)
{
    uint8_t *p = out + GH_STORE_REC_HDR;
    memset(p, 0, GH_STORE_COMMIT_PAYLOAD);
    p[0] = ST_KIND_COMMIT;
    p[1] = c->flags;
    put_u64(p + 8, c->first_rec);
    put_u64(p + 16, c->last_rec);
    put_u64(p + 24, c->t_commit_ns);
    finish_record(out, GH_STORE_COMMIT_PAYLOAD);
    return GH_STORE_COMMIT_REC_SIZE;
}

static int pad_zero(const uint8_t *p, size_t from, size_t to)
{
    for (size_t i = from; i < to; i++)
        if (p[i])
            return 0;
    return 1;
}

enum st_parse_rc st_parse(const uint8_t *buf, size_t avail, struct st_rec *out, size_t *size)
{
    if (avail < GH_STORE_REC_HDR)
        return ST_PARSE_INCOMPLETE;
    uint32_t len = get_u32(buf);
    if (len != GH_STORE_DATA_PAYLOAD && len != GH_STORE_COMMIT_PAYLOAD)
        return ST_PARSE_BAD;
    if (avail - GH_STORE_REC_HDR < len)
        return ST_PARSE_INCOMPLETE;

    uint32_t crc = gh_crc32_update(0, buf, 4);
    crc = gh_crc32_update(crc, buf + GH_STORE_REC_HDR, len);
    if (crc != get_u32(buf + 4))
        return ST_PARSE_BAD;

    const uint8_t *p = buf + GH_STORE_REC_HDR;
    memset(out, 0, sizeof *out);
    if (p[0] == ST_KIND_DATA && len == GH_STORE_DATA_PAYLOAD) {
        if (!pad_zero(p, 1, 8))
            return ST_PARSE_BAD;
        out->kind = ST_KIND_DATA;
        out->rec_no = get_u64(p + 8);
        out->t_append_ns = get_u64(p + 16);
        if (gh_msg_decode(p + 24, GH_MSG_WIRE_SIZE, &out->msg) != GH_MSG_OK)
            return ST_PARSE_BAD;
    } else if (p[0] == ST_KIND_COMMIT && len == GH_STORE_COMMIT_PAYLOAD) {
        if (!pad_zero(p, 2, 8) || p[1] > GH_STORE_COMMIT_RECOVERY)
            return ST_PARSE_BAD;
        out->kind = ST_KIND_COMMIT;
        out->c.flags = p[1];
        out->c.first_rec = get_u64(p + 8);
        out->c.last_rec = get_u64(p + 16);
        out->c.t_commit_ns = get_u64(p + 24);
        if (out->c.first_rec > out->c.last_rec)
            return ST_PARSE_BAD;
    } else {
        return ST_PARSE_BAD;
    }
    *size = GH_STORE_REC_HDR + len;
    return ST_PARSE_OK;
}

/* First offset > from where a valid record starts, or len if none. Byte by
 * byte (not 8-aligned) so a shifted region is still found; it only runs
 * after a bad record, and the CRC is computed only where len matches. */
static size_t next_valid(const uint8_t *buf, size_t len, size_t from)
{
    for (size_t o = from + 1; o + GH_STORE_REC_HDR <= len; o++) {
        struct st_rec r;
        size_t sz;
        if (st_parse(buf + o, len - o, &r, &sz) == ST_PARSE_OK)
            return o;
    }
    return len;
}

int st_scan_buf(const uint8_t *buf, size_t len, st_rec_fn fn, void *ctx, struct st_seg_result *res)
{
    size_t off = 0, good = 0;
    res->size = len;
    res->end = ST_PARSE_OK;
    res->corrupt_regions = 0;
    res->first_bad_off = 0;
    while (off < len) {
        struct st_rec r;
        size_t sz = 0;
        enum st_parse_rc rc = st_parse(buf + off, len - off, &r, &sz);
        if (rc != ST_PARSE_OK) {
            size_t next = next_valid(buf, len, off);
            if (next == len) { /* nothing valid after it: the tail */
                res->end = rc;
                break;
            }
            if (res->corrupt_regions++ == 0)
                res->first_bad_off = off;
            off = next;
            continue;
        }
        if (fn) {
            int stop = fn(&r, off, ctx);
            if (stop) {
                res->good_off = off + sz;
                return stop;
            }
        }
        off += sz;
        good = off;
    }
    res->good_off = good;
    return 0;
}

void st_seg_name(char *buf, size_t cap, uint64_t seg_no)
{
    snprintf(buf, cap, "seg-%010" PRIu64 ".log", seg_no);
}

/* Parse "seg-NNNNNNNNNN.log" exactly; 1 on match. */
static int parse_seg_name(const char *name, uint64_t *out)
{
    if (strlen(name) != 18 || strncmp(name, "seg-", 4) != 0 || strcmp(name + 14, ".log") != 0)
        return 0;
    uint64_t v = 0;
    for (int i = 4; i < 14; i++) {
        if (name[i] < '0' || name[i] > '9')
            return 0;
        v = v * 10 + (uint64_t)(name[i] - '0');
    }
    *out = v;
    return 1;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int st_list_segments(int dirfd, const char *dirname, uint64_t **out, size_t *n)
{
    *out = NULL;
    *n = 0;
    int fd = dup(dirfd);
    if (fd < 0) {
        log_errno("dup(store dir fd)");
        return -1;
    }
    DIR *d = fdopendir(fd);
    if (!d) {
        log_errno("fdopendir(store dir)");
        close(fd);
        return -1;
    }
    rewinddir(d); /* the dup shares the offset with any earlier listing */

    size_t cap = 0, cnt = 0;
    uint64_t *v = NULL;
    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) {
                LOG_ERROR("readdir(%s): %s", dirname, strerror(errno));
                rc = -1;
            }
            break;
        }
        uint64_t seg;
        if (!parse_seg_name(e->d_name, &seg))
            continue;
        if (cnt == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            uint64_t *nv = realloc(v, ncap * sizeof *nv);
            if (!nv) {
                LOG_ERROR("out of memory listing segments in %s", dirname);
                rc = -1;
                break;
            }
            v = nv;
            cap = ncap;
        }
        v[cnt++] = seg;
    }
    if (closedir(d) != 0)
        log_errno("closedir(store dir)");
    if (rc != 0) {
        free(v);
        return -1;
    }
    if (cnt > 1)
        qsort(v, cnt, sizeof *v, cmp_u64);
    *out = v;
    *n = cnt;
    return 0;
}

int st_read_segment(int dirfd, uint64_t seg_no, uint8_t **buf, size_t *len)
{
    *buf = NULL;
    *len = 0;
    char name[32];
    st_seg_name(name, sizeof name, seg_no);
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 1;
        LOG_ERROR("open(%s): %s", name, strerror(errno));
        return -1;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        LOG_ERROR("fstat(%s): %s", name, strerror(errno));
        close(fd);
        return -1;
    }
    if (sb.st_size < 0 || (uint64_t)sb.st_size > ST_READ_MAX) {
        LOG_ERROR("%s: size %lld out of range", name, (long long)sb.st_size);
        close(fd);
        return -1;
    }
    size_t want = (size_t)sb.st_size;
    uint8_t *b = NULL;
    if (want > 0) {
        b = malloc(want);
        if (!b) {
            LOG_ERROR("out of memory reading %s (%zu bytes)", name, want);
            close(fd);
            return -1;
        }
    }
    /* A live writer may append after fstat: read only what fstat saw, and
     * accept a short read (file shrank only via recovery, which needs the
     * writer lock, so this is just defensive). */
    size_t got = 0;
    while (got < want) {
        ssize_t r = read(fd, b + got, want - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            LOG_ERROR("read(%s): %s", name, strerror(errno));
            free(b);
            close(fd);
            return -1;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    if (close(fd) != 0)
        LOG_WARN("close(%s): %s", name, strerror(errno));
    *buf = b;
    *len = got;
    return 0;
}

/* clock_gettime does not fail for these clocks on Linux, but if it ever
 * does, log it once per clock (the store reads the clock per record, so
 * per-call logging could flood a 48 h soak) and return 0 ("unknown time"). */
static uint64_t now_ns(clockid_t clk, const char *what, int *logged)
{
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) {
        if (!*logged) {
            *logged = 1;
            log_errno(what);
        }
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t st_now_real_ns(void)
{
    static int logged;
    return now_ns(CLOCK_REALTIME, "clock_gettime(CLOCK_REALTIME) (logged once)", &logged);
}

uint64_t st_now_mono_ns(void)
{
    static int logged;
    return now_ns(CLOCK_MONOTONIC, "clock_gettime(CLOCK_MONOTONIC) (logged once)", &logged);
}
