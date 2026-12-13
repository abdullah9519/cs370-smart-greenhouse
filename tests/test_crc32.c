/* test_crc32.c - CRC-32 against published check values (same as zlib). */
#include <string.h>

#include "crc32.h"
#include "runner.h"

static void test_known_vectors(void)
{
    CHECK_EQ_U32(gh_crc32("", 0), 0x00000000u);
    CHECK_EQ_U32(gh_crc32("a", 1), 0xE8B7BE43u);
    CHECK_EQ_U32(gh_crc32("123456789", 9), 0xCBF43926u); /* standard check value */
    const char *fox = "The quick brown fox jumps over the lazy dog";
    CHECK_EQ_U32(gh_crc32(fox, strlen(fox)), 0x414FA339u);
}

static void test_all_zero_and_ff_bytes(void)
{
    unsigned char z[32], f[32];
    memset(z, 0x00, sizeof z);
    memset(f, 0xFF, sizeof f);
    /* iSCSI/RFC 3720 test patterns, values for CRC-32 (not CRC-32C). */
    CHECK_EQ_U32(gh_crc32(z, sizeof z), 0x190A55ADu);
    CHECK_EQ_U32(gh_crc32(f, sizeof f), 0xFF6CAB0Bu);
}

static void test_streaming_matches_oneshot(void)
{
    const char *s = "123456789";
    for (size_t split = 0; split <= 9; split++) {
        uint32_t c = gh_crc32_update(0, s, split);
        c = gh_crc32_update(c, s + split, 9 - split);
        CHECK_EQ_U32(c, 0xCBF43926u);
    }
}

static void test_single_bit_flip_changes_crc(void)
{
    unsigned char buf[64];
    for (size_t i = 0; i < sizeof buf; i++)
        buf[i] = (unsigned char)(i * 7u + 3u);
    uint32_t base = gh_crc32(buf, sizeof buf);
    for (size_t i = 0; i < sizeof buf; i++) {
        for (int b = 0; b < 8; b++) {
            buf[i] ^= (unsigned char)(1u << b);
            CHECK(gh_crc32(buf, sizeof buf) != base);
            buf[i] ^= (unsigned char)(1u << b);
        }
    }
}

int main(void)
{
    printf("test_crc32\n");
    RUN(test_known_vectors);
    RUN(test_all_zero_and_ff_bytes);
    RUN(test_streaming_matches_oneshot);
    RUN(test_single_bit_flip_changes_crc);
    return TEST_REPORT();
}
