/* crc32.h - standard CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320,
 * init/xorout 0xFFFFFFFF). Same result as zlib crc32(). Owner: Awwad. */
#ifndef GH_CRC32_H
#define GH_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* One-shot CRC of len bytes. */
uint32_t gh_crc32(const void *buf, size_t len);

/* Streaming: start with crc = 0, feed chunks, result equals the one-shot CRC
 * of the concatenation. */
uint32_t gh_crc32_update(uint32_t crc, const void *buf, size_t len);

#endif
