/* store_internal.h - shared by store.c (writer/recovery) and store_scan.c. */
#ifndef GH_STORE_INTERNAL_H
#define GH_STORE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "store.h"

enum st_kind { ST_KIND_DATA = 1, ST_KIND_COMMIT = 2 };

struct st_commit {
    uint64_t first_rec, last_rec, t_commit_ns;
    uint8_t flags; /* GH_STORE_COMMIT_NORMAL / _RECOVERY */
};

struct st_rec {
    enum st_kind kind;
    uint64_t rec_no, t_append_ns; /* DATA */
    struct gh_msg msg;            /* DATA */
    struct st_commit c;           /* COMMIT */
};

/* Encode into out (must hold the record size). Return bytes written, or 0
 * if m fails gh_msg validation. */
size_t st_encode_data(uint8_t *out, uint64_t rec_no, uint64_t t_append_ns, const struct gh_msg *m);
size_t st_encode_commit(uint8_t *out, const struct st_commit *c);

enum st_parse_rc { ST_PARSE_OK = 0, ST_PARSE_INCOMPLETE = 1, ST_PARSE_BAD = 2 };

/* Parse one record from buf[0..avail). On OK fills *out and *size. */
enum st_parse_rc st_parse(const uint8_t *buf, size_t avail, struct st_rec *out, size_t *size);

/* Result of scanning one segment buffer.
 * A bad record with a valid record somewhere after it is a corrupt region:
 * the scan resyncs at that next valid record and goes on. A bad or
 * incomplete record with nothing valid after it is the tail. */
struct st_seg_result {
    size_t good_off;          /* offset just past the last valid record     */
    size_t size;              /* buffer length                              */
    enum st_parse_rc end;     /* tail: OK = clean end; else why it is bad   */
    unsigned corrupt_regions; /* bad regions followed by a valid record     */
    size_t first_bad_off;     /* offset of the first one (if any)           */
};

/* Callback per valid record (off = its offset). Nonzero stops the scan. */
typedef int (*st_rec_fn)(const struct st_rec *r, size_t off, void *ctx);

/* Walk valid records from offset 0, resyncing past corrupt regions.
 * Returns 0, or the callback's nonzero. */
int st_scan_buf(const uint8_t *buf, size_t len, st_rec_fn fn, void *ctx, struct st_seg_result *res);

/* "seg-0000000042.log" into buf (>= 32 bytes). */
void st_seg_name(char *buf, size_t cap, uint64_t seg_no);

/* Sorted ascending list of segment numbers in dirfd. *out malloc'd (may be
 * NULL when *n == 0). 0 or -1 (logged). */
int st_list_segments(int dirfd, const char *dirname, uint64_t **out, size_t *n);

/* Read a whole segment. 0 ok, 1 = ENOENT (not logged), -1 = error (logged).
 * *buf malloc'd (NULL for an empty file). */
int st_read_segment(int dirfd, uint64_t seg_no, uint8_t **buf, size_t *len);

uint64_t st_now_real_ns(void);
uint64_t st_now_mono_ns(void);

#endif
