/* tmpdir.h - temp directories for tests: mkdtemp under $TMPDIR, recursive rm. */
#ifndef GH_TEST_TMPDIR_H
#define GH_TEST_TMPDIR_H

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Create a fresh directory; path written to out. 0 or -1. */
static inline int tmp_make(char *out, size_t cap, const char *tag)
{
    const char *base = getenv("TMPDIR");
    if (!base || !*base)
        base = "/tmp";
    snprintf(out, cap, "%s/gh_%s_XXXXXX", base, tag);
    if (!mkdtemp(out)) {
        perror("mkdtemp");
        return -1;
    }
    return 0;
}

static inline int tmp_rm_rf(const char *path)
{
    struct stat sb;
    if (lstat(path, &sb) != 0)
        return -1;
    if (S_ISDIR(sb.st_mode)) {
        DIR *d = opendir(path);
        if (!d)
            return -1;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char sub[1024];
            int n = snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
            if (n < 0 || (size_t)n >= sizeof sub) {
                fprintf(stderr, "tmp_rm_rf: path too long under %s\n", path);
                continue;
            }
            tmp_rm_rf(sub);
        }
        closedir(d);
        return rmdir(path);
    }
    return unlink(path);
}

/* Read a whole file into a malloc'd buffer. 0 or -1. */
static inline int tmp_slurp(const char *path, unsigned char **buf, size_t *len)
{
    *buf = NULL;
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    unsigned char *b = malloc(sz > 0 ? (size_t)sz : 1);
    if (!b) {
        fclose(f);
        return -1;
    }
    size_t got = fread(b, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(b);
        return -1;
    }
    *buf = b;
    *len = got;
    return 0;
}

/* Overwrite a file with exactly buf[0..len). 0 or -1. */
static inline int tmp_write_file(const char *path, const unsigned char *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t put = len ? fwrite(buf, 1, len, f) : 0;
    int rc = (put == len) ? 0 : -1;
    if (fclose(f) != 0)
        rc = -1;
    return rc;
}

static inline int tmp_append_file(const char *path, const unsigned char *buf, size_t len)
{
    FILE *f = fopen(path, "ab");
    if (!f)
        return -1;
    size_t put = fwrite(buf, 1, len, f);
    int rc = (put == len) ? 0 : -1;
    if (fclose(f) != 0)
        rc = -1;
    return rc;
}

#endif
