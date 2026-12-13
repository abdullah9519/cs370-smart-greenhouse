/* test_msg.c - IPC record round trip and corrupted-message rejection. */
#include <math.h>
#include <string.h>

#include "crc32.h"
#include "msg.h"
#include "runner.h"

/* Bit-exact double compare (NaN == NaN with identical payload). */
static int same_bits(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

static struct gh_msg sample(enum gh_sensor s, enum gh_backend b)
{
    struct gh_msg m;
    gh_msg_init(&m, s, b);
    m.seq = 0x0123456789ABCDEFull;
    m.t_sample_ns = 1797000000123456789ull;
    switch (s) {
    case GH_SENSOR_SOIL: m.soil_pct = 41.25; break;
    case GH_SENSOR_CLIMATE: m.temp_c = -3.5; m.rh_pct = 62.125; break;
    case GH_SENSOR_LIGHT: m.lux = 12345.678; break;
    default: break;
    }
    return m;
}

/* Recompute the trailing CRC after deliberately editing a header byte, so the
 * test reaches the check *after* the CRC check. */
static void refresh_crc(uint8_t *buf)
{
    uint32_t c = gh_crc32(buf, 60);
    for (int i = 0; i < 4; i++)
        buf[60 + i] = (uint8_t)(c >> (8 * i));
}

static void test_wire_size_and_header(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    /* little-endian magic 'GHM1' = 0x47484D31 */
    CHECK(buf[0] == 0x31 && buf[1] == 0x4D && buf[2] == 0x48 && buf[3] == 0x47);
    CHECK(buf[4] == GH_MSG_VERSION && buf[5] == 0);
    CHECK(buf[6] == GH_SENSOR_SOIL && buf[7] == GH_STATUS_OK && buf[8] == GH_BACKEND_SIM);
    CHECK(buf[9] == 0 && buf[10] == 0 && buf[11] == 0);
    CHECK(buf[12] == 0xEF && buf[19] == 0x01); /* seq LE */
}

static void test_round_trip_all_sensors_backends(void)
{
    for (int s = 0; s < GH_SENSOR_COUNT; s++) {
        for (int b = 0; b < GH_BACKEND_COUNT; b++) {
            for (int st = 0; st < GH_STATUS_COUNT; st++) {
                struct gh_msg in = sample((enum gh_sensor)s, (enum gh_backend)b);
                in.status = (enum gh_status)st;
                uint8_t buf[GH_MSG_WIRE_SIZE];
                struct gh_msg out;
                memset(&out, 0xA5, sizeof out);
                CHECK_EQ_INT(gh_msg_encode(&in, buf), GH_MSG_OK);
                CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), GH_MSG_OK);
                CHECK(out.version == GH_MSG_VERSION);
                CHECK(out.sensor_id == in.sensor_id);
                CHECK(out.status == in.status);
                CHECK(out.backend == in.backend);
                CHECK(out.seq == in.seq);
                CHECK(out.t_sample_ns == in.t_sample_ns);
                CHECK(same_bits(out.soil_pct, in.soil_pct));
                CHECK(same_bits(out.temp_c, in.temp_c));
                CHECK(same_bits(out.rh_pct, in.rh_pct));
                CHECK(same_bits(out.lux, in.lux));
            }
        }
    }
}

static void test_unused_fields_are_nan_after_decode(void)
{
    struct gh_msg in = sample(GH_SENSOR_LIGHT, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&in, buf), GH_MSG_OK);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), GH_MSG_OK);
    CHECK(isnan(out.soil_pct) && isnan(out.temp_c) && isnan(out.rh_pct));
    CHECK(out.lux == 12345.678);
}

static void test_fault_record_may_carry_nan(void)
{
    struct gh_msg m;
    gh_msg_init(&m, GH_SENSOR_CLIMATE, GH_BACKEND_SIM);
    m.status = GH_STATUS_FAULT; /* no reading at all */
    uint8_t buf[GH_MSG_WIRE_SIZE];
    struct gh_msg out;
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), GH_MSG_OK);
    CHECK(out.status == GH_STATUS_FAULT && isnan(out.temp_c));

    m.status = GH_STATUS_OK; /* same NaN values but claiming OK: invalid */
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_FIELDS);
}

static void test_reject_bad_magic(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    buf[0] ^= 0x01;
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_MAGIC);
    refresh_crc(buf); /* still rejected even with a valid CRC */
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_MAGIC);
}

static void test_reject_bad_version(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    buf[4] = GH_MSG_VERSION + 1;
    refresh_crc(buf);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_VERSION);
    buf[4] = 0;
    refresh_crc(buf);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_VERSION);
}

static void test_reject_every_single_bit_flip(void)
{
    struct gh_msg m = sample(GH_SENSOR_CLIMATE, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    for (size_t i = 0; i < GH_MSG_WIRE_SIZE; i++) {
        for (int b = 0; b < 8; b++) {
            buf[i] ^= (uint8_t)(1u << b);
            int rc = gh_msg_decode(buf, sizeof buf, &out);
            /* magic/version bytes are caught before CRC; everything else by CRC */
            if (i < 4)
                CHECK_EQ_INT(rc, -GH_MSG_E_MAGIC);
            else if (i < 6)
                CHECK_EQ_INT(rc, -GH_MSG_E_VERSION);
            else
                CHECK_EQ_INT(rc, -GH_MSG_E_CRC);
            buf[i] ^= (uint8_t)(1u << b);
        }
    }
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), GH_MSG_OK); /* restored */
}

static void test_reject_bad_length(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE + 1];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    buf[GH_MSG_WIRE_SIZE] = 0;
    CHECK_EQ_INT(gh_msg_decode(buf, GH_MSG_WIRE_SIZE - 1, &out), -GH_MSG_E_LEN);
    CHECK_EQ_INT(gh_msg_decode(buf, GH_MSG_WIRE_SIZE + 1, &out), -GH_MSG_E_LEN);
    CHECK_EQ_INT(gh_msg_decode(buf, 0, &out), -GH_MSG_E_LEN);
}

static void test_reject_reserved_nonzero(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    for (int i = 9; i < 12; i++) {
        CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
        buf[i] = 0x80;
        refresh_crc(buf);
        CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_RESERVED);
    }
}

static void test_reject_enum_out_of_range(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    const int offs[3] = {6, 7, 8};
    const int bad[3] = {GH_SENSOR_COUNT, GH_STATUS_COUNT, GH_BACKEND_COUNT};
    for (int k = 0; k < 3; k++) {
        CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
        buf[offs[k]] = (uint8_t)bad[k];
        refresh_crc(buf);
        CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_ENUM);
        buf[offs[k]] = 0xFF;
        refresh_crc(buf);
        CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_ENUM);
    }
}

static void test_reject_wrong_fields_on_wire(void)
{
    /* Valid CLIMATE record relabeled as SOIL: soil_pct is NaN (owned, OK
     * status) and temp/rh are set (unowned) -> fields error. */
    struct gh_msg m = sample(GH_SENSOR_CLIMATE, GH_BACKEND_SIM), out;
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(&m, buf), GH_MSG_OK);
    buf[6] = GH_SENSOR_SOIL;
    refresh_crc(buf);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, &out), -GH_MSG_E_FIELDS);
}

static void test_encode_rejects_invalid(void)
{
    uint8_t buf[GH_MSG_WIRE_SIZE];
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);

    m.lux = 5.0; /* unused field not NaN */
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_FIELDS);

    m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.soil_pct = INFINITY; /* owned field not finite */
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_FIELDS);

    m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.sensor_id = (enum gh_sensor)-1;
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_ENUM);

    m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.backend = GH_BACKEND_COUNT;
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_ENUM);

    m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.version = 2;
    CHECK_EQ_INT(gh_msg_encode(&m, buf), -GH_MSG_E_VERSION);
}

static void test_null_args(void)
{
    struct gh_msg m = sample(GH_SENSOR_SOIL, GH_BACKEND_SIM);
    uint8_t buf[GH_MSG_WIRE_SIZE];
    CHECK_EQ_INT(gh_msg_encode(NULL, buf), -GH_MSG_E_NULL);
    CHECK_EQ_INT(gh_msg_encode(&m, NULL), -GH_MSG_E_NULL);
    CHECK_EQ_INT(gh_msg_decode(NULL, sizeof buf, &m), -GH_MSG_E_NULL);
    CHECK_EQ_INT(gh_msg_decode(buf, sizeof buf, NULL), -GH_MSG_E_NULL);
    CHECK_EQ_INT(gh_msg_validate(NULL), -GH_MSG_E_NULL);
    gh_msg_init(NULL, GH_SENSOR_SOIL, GH_BACKEND_SIM); /* must not crash */
}

static void test_names_and_strerror(void)
{
    CHECK(strcmp(gh_backend_name(GH_BACKEND_SIM), "SIMULATED") == 0);
    CHECK(strcmp(gh_backend_name((enum gh_backend)99), "INVALID") == 0);
    CHECK(strcmp(gh_sensor_name(GH_SENSOR_CLIMATE), "CLIMATE") == 0);
    CHECK(strcmp(gh_status_name(GH_STATUS_DEGRADED), "DEGRADED") == 0);
    CHECK(strcmp(gh_msg_strerror(-GH_MSG_E_CRC), "crc mismatch") == 0);
    CHECK(gh_msg_strerror(-1000) != NULL);
}

int main(void)
{
    printf("test_msg\n");
    RUN(test_wire_size_and_header);
    RUN(test_round_trip_all_sensors_backends);
    RUN(test_unused_fields_are_nan_after_decode);
    RUN(test_fault_record_may_carry_nan);
    RUN(test_reject_bad_magic);
    RUN(test_reject_bad_version);
    RUN(test_reject_every_single_bit_flip);
    RUN(test_reject_bad_length);
    RUN(test_reject_reserved_nonzero);
    RUN(test_reject_enum_out_of_range);
    RUN(test_reject_wrong_fields_on_wire);
    RUN(test_encode_rejects_invalid);
    RUN(test_null_args);
    RUN(test_names_and_strerror);
    return TEST_REPORT();
}
