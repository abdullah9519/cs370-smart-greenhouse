/* msg.h - fixed-size IPC record between sensor processes and the hub.
 * Wire layout and rules: docs/CONTRACT.md section 1. Owner: Awwad. */
#ifndef GH_MSG_H
#define GH_MSG_H

#include <stddef.h>
#include <stdint.h>

#include "gh_common.h"

#define GH_MSG_MAGIC 0x47484D31u /* 'G' 'H' 'M' '1' */
#define GH_MSG_VERSION 1u
#define GH_MSG_WIRE_SIZE 64u

/* In-memory form. Fields not owned by sensor_id are NaN. */
struct gh_msg {
    uint16_t version;     /* GH_MSG_VERSION                       */
    enum gh_sensor sensor_id;
    enum gh_status status;
    enum gh_backend backend;
    uint64_t seq;         /* per-sensor-process, starts at 0      */
    uint64_t t_sample_ns; /* CLOCK_REALTIME at sample time, ns    */
    double soil_pct;      /* 0..100, SOIL only                    */
    double temp_c;        /* degrees C, CLIMATE only              */
    double rh_pct;        /* 0..100 relative humidity, CLIMATE    */
    double lux;           /* >= 0, LIGHT only                     */
};

/* Error codes, returned negated (e.g. -GH_MSG_E_CRC). */
enum gh_msg_err {
    GH_MSG_OK = 0,
    GH_MSG_E_NULL,     /* NULL argument                          */
    GH_MSG_E_LEN,      /* buffer length != GH_MSG_WIRE_SIZE      */
    GH_MSG_E_MAGIC,    /* wrong magic                            */
    GH_MSG_E_VERSION,  /* unsupported version                    */
    GH_MSG_E_CRC,      /* checksum mismatch                      */
    GH_MSG_E_RESERVED, /* reserved bytes not zero                */
    GH_MSG_E_ENUM,     /* sensor/status/backend out of range     */
    GH_MSG_E_FIELDS,   /* value fields inconsistent with sensor  */
    GH_MSG_E_COUNT
};

/* Zero the record, set version/sensor/backend, status OK, all values NaN. */
void gh_msg_init(struct gh_msg *m, enum gh_sensor s, enum gh_backend b);

/* Validate then serialize into exactly GH_MSG_WIRE_SIZE bytes. 0 or -err. */
int gh_msg_encode(const struct gh_msg *m, uint8_t out[GH_MSG_WIRE_SIZE]);

/* Check length, magic, version, CRC, reserved, then validate. 0 or -err.
 * On error *out is left unspecified and must not be used. */
int gh_msg_decode(const uint8_t *buf, size_t len, struct gh_msg *out);

/* Semantic checks on an in-memory record. 0 or -err. */
int gh_msg_validate(const struct gh_msg *m);

/* Human-readable text for 0 or a negative error code. Never NULL. */
const char *gh_msg_strerror(int err);

#endif
