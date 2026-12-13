/* sensors_internal.h - small file helpers shared inside src/sensors only.
 * Owner: Abdullah. Not a public interface. */
#ifndef GH_SENSORS_INTERNAL_H
#define GH_SENSORS_INTERNAL_H

#include <stddef.h>

/* Write all of buf to fd, retrying on EINTR and short writes. 0 or -1
 * (errno set; not logged, the caller logs with context). */
int sens_write_all(int fd, const void *buf, size_t len);

/* Replace path atomically with data[0..len): write path.tmp, fsync it,
 * rename() over path, fsync the parent directory. 0 or -1; every failing
 * system call is logged with log_errno and path.tmp is removed. */
int sens_write_atomic(const char *path, const char *data, size_t len);

#endif
