/* crc32.c - bitwise CRC-32. Records are 64 bytes, so a lookup table buys
 * nothing worth its init/thread-safety questions. */
#include "crc32.h"

uint32_t gh_crc32_update(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

uint32_t gh_crc32(const void *buf, size_t len)
{
    return gh_crc32_update(0, buf, len);
}
