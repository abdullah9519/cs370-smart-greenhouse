/* msg.c - encode/decode/validate the 64-byte IPC record.
 *
 * Serialization is explicit little-endian, byte by byte, so the wire format
 * does not depend on struct padding, enum size, or host endianness.
 * Layout (docs/CONTRACT.md):
 *   0  u32 magic        12 u64 seq          44 f64 rh_pct
 *   4  u16 version      20 u64 t_sample_ns  52 f64 lux
 *   6  u8  sensor_id    28 f64 soil_pct     60 u32 crc32 of bytes 0..59
 *   7  u8  status       36 f64 temp_c
 *   8  u8  backend
 *   9  u8[3] reserved (0)
 */
#include "msg.h"

#include <math.h>
#include <string.h>

#include "crc32.h"

enum {
    OFF_MAGIC = 0,
    OFF_VERSION = 4,
    OFF_SENSOR = 6,
    OFF_STATUS = 7,
    OFF_BACKEND = 8,
    OFF_RESERVED = 9,
    OFF_SEQ = 12,
    OFF_TIME = 20,
    OFF_SOIL = 28,
    OFF_TEMP = 36,
    OFF_RH = 44,
    OFF_LUX = 52,
    OFF_CRC = 60,
};

_Static_assert(OFF_CRC + 4 == GH_MSG_WIRE_SIZE, "wire layout must fill 64 bytes");
_Static_assert(sizeof(double) == 8, "IEEE-754 binary64 double required");

/* ---- little-endian helpers ---- */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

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

static void put_f64(uint8_t *p, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    put_u64(p, bits);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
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

static double get_f64(const uint8_t *p)
{
    uint64_t bits = get_u64(p);
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

/* ---- name helpers (declared in gh_common.h) ---- */

const char *gh_sensor_name(enum gh_sensor s)
{
    switch (s) {
    case GH_SENSOR_SOIL: return "SOIL";
    case GH_SENSOR_CLIMATE: return "CLIMATE";
    case GH_SENSOR_LIGHT: return "LIGHT";
    default: return "INVALID";
    }
}

const char *gh_status_name(enum gh_status s)
{
    switch (s) {
    case GH_STATUS_OK: return "OK";
    case GH_STATUS_DEGRADED: return "DEGRADED";
    case GH_STATUS_FAULT: return "FAULT";
    default: return "INVALID";
    }
}

const char *gh_backend_name(enum gh_backend b)
{
    switch (b) {
    case GH_BACKEND_SIM: return "SIMULATED";
    case GH_BACKEND_REPLAY: return "REPLAY";
    case GH_BACKEND_REAL: return "REAL";
    default: return "INVALID";
    }
}

/* ---- public API ---- */

void gh_msg_init(struct gh_msg *m, enum gh_sensor s, enum gh_backend b)
{
    if (!m)
        return;
    memset(m, 0, sizeof *m);
    m->version = GH_MSG_VERSION;
    m->sensor_id = s;
    m->status = GH_STATUS_OK;
    m->backend = b;
    m->soil_pct = NAN;
    m->temp_c = NAN;
    m->rh_pct = NAN;
    m->lux = NAN;
}

/* An owned field must be finite, except in a FAULT record where it may be
 * NaN (no reading). An unowned field must always be NaN. */
static int field_ok(double v, int owned, enum gh_status st)
{
    if (!owned)
        return isnan(v);
    if (st == GH_STATUS_FAULT)
        return isnan(v) || isfinite(v);
    return isfinite(v);
}

int gh_msg_validate(const struct gh_msg *m)
{
    if (!m)
        return -GH_MSG_E_NULL;
    if (m->version != GH_MSG_VERSION)
        return -GH_MSG_E_VERSION;
    /* Enums may hold any int in memory; compare as unsigned to catch < 0. */
    if ((unsigned)m->sensor_id >= GH_SENSOR_COUNT ||
        (unsigned)m->status >= GH_STATUS_COUNT ||
        (unsigned)m->backend >= GH_BACKEND_COUNT)
        return -GH_MSG_E_ENUM;

    int soil = m->sensor_id == GH_SENSOR_SOIL;
    int clim = m->sensor_id == GH_SENSOR_CLIMATE;
    int light = m->sensor_id == GH_SENSOR_LIGHT;

    if (!field_ok(m->soil_pct, soil, m->status) ||
        !field_ok(m->temp_c, clim, m->status) ||
        !field_ok(m->rh_pct, clim, m->status) ||
        !field_ok(m->lux, light, m->status))
        return -GH_MSG_E_FIELDS;
    return GH_MSG_OK;
}

int gh_msg_encode(const struct gh_msg *m, uint8_t out[GH_MSG_WIRE_SIZE])
{
    if (!m || !out)
        return -GH_MSG_E_NULL;
    int rc = gh_msg_validate(m);
    if (rc != GH_MSG_OK)
        return rc;

    memset(out, 0, GH_MSG_WIRE_SIZE);
    put_u32(out + OFF_MAGIC, GH_MSG_MAGIC);
    put_u16(out + OFF_VERSION, m->version);
    out[OFF_SENSOR] = (uint8_t)m->sensor_id;
    out[OFF_STATUS] = (uint8_t)m->status;
    out[OFF_BACKEND] = (uint8_t)m->backend;
    /* reserved bytes 9..11 stay zero */
    put_u64(out + OFF_SEQ, m->seq);
    put_u64(out + OFF_TIME, m->t_sample_ns);
    put_f64(out + OFF_SOIL, m->soil_pct);
    put_f64(out + OFF_TEMP, m->temp_c);
    put_f64(out + OFF_RH, m->rh_pct);
    put_f64(out + OFF_LUX, m->lux);
    put_u32(out + OFF_CRC, gh_crc32(out, OFF_CRC));
    return GH_MSG_OK;
}

int gh_msg_decode(const uint8_t *buf, size_t len, struct gh_msg *out)
{
    if (!buf || !out)
        return -GH_MSG_E_NULL;
    if (len != GH_MSG_WIRE_SIZE)
        return -GH_MSG_E_LEN;
    if (get_u32(buf + OFF_MAGIC) != GH_MSG_MAGIC)
        return -GH_MSG_E_MAGIC;
    if (get_u16(buf + OFF_VERSION) != GH_MSG_VERSION)
        return -GH_MSG_E_VERSION;
    if (get_u32(buf + OFF_CRC) != gh_crc32(buf, OFF_CRC))
        return -GH_MSG_E_CRC;
    if (buf[OFF_RESERVED] || buf[OFF_RESERVED + 1] || buf[OFF_RESERVED + 2])
        return -GH_MSG_E_RESERVED;
    /* Range-check raw bytes before converting to enum types. */
    if (buf[OFF_SENSOR] >= GH_SENSOR_COUNT || buf[OFF_STATUS] >= GH_STATUS_COUNT ||
        buf[OFF_BACKEND] >= GH_BACKEND_COUNT)
        return -GH_MSG_E_ENUM;

    memset(out, 0, sizeof *out);
    out->version = GH_MSG_VERSION;
    out->sensor_id = (enum gh_sensor)buf[OFF_SENSOR];
    out->status = (enum gh_status)buf[OFF_STATUS];
    out->backend = (enum gh_backend)buf[OFF_BACKEND];
    out->seq = get_u64(buf + OFF_SEQ);
    out->t_sample_ns = get_u64(buf + OFF_TIME);
    out->soil_pct = get_f64(buf + OFF_SOIL);
    out->temp_c = get_f64(buf + OFF_TEMP);
    out->rh_pct = get_f64(buf + OFF_RH);
    out->lux = get_f64(buf + OFF_LUX);
    return gh_msg_validate(out);
}

const char *gh_msg_strerror(int err)
{
    switch (err < 0 ? -err : err) {
    case GH_MSG_OK: return "ok";
    case GH_MSG_E_NULL: return "null argument";
    case GH_MSG_E_LEN: return "bad length";
    case GH_MSG_E_MAGIC: return "bad magic";
    case GH_MSG_E_VERSION: return "unsupported version";
    case GH_MSG_E_CRC: return "crc mismatch";
    case GH_MSG_E_RESERVED: return "reserved bytes not zero";
    case GH_MSG_E_ENUM: return "enum out of range";
    case GH_MSG_E_FIELDS: return "value fields inconsistent with sensor";
    default: return "unknown error";
    }
}
