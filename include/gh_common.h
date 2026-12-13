/* gh_common.h - enums shared by the IPC message format and the analysis API.
 * Contract: docs/CONTRACT.md. Owner: Awwad (src/common). */
#ifndef GH_COMMON_H
#define GH_COMMON_H

/* Which physical (or simulated) sensor produced a record. */
enum gh_sensor {
    GH_SENSOR_SOIL = 0,    /* soil moisture: soil_pct            */
    GH_SENSOR_CLIMATE = 1, /* BME280-style: temp_c, rh_pct       */
    GH_SENSOR_LIGHT = 2,   /* light: lux                         */
    GH_SENSOR_COUNT
};

/* Health of a reading as judged by the producing sensor process. */
enum gh_status {
    GH_STATUS_OK = 0,
    GH_STATUS_DEGRADED = 1, /* value present but suspect (noisy, retried) */
    GH_STATUS_FAULT = 2,    /* no usable value; owned fields may be NaN   */
    GH_STATUS_COUNT
};

/* Where the data came from. Anything but REAL must be labeled. */
enum gh_backend {
    GH_BACKEND_SIM = 0,    /* synthesized by src/sim      -> "SIMULATED" */
    GH_BACKEND_REPLAY = 1, /* replayed from a trace file  -> "REPLAY"    */
    GH_BACKEND_REAL = 2,   /* real hardware               -> "REAL"      */
    GH_BACKEND_COUNT
};

/* Name helpers. Never return NULL; out-of-range values give "INVALID". */
const char *gh_sensor_name(enum gh_sensor s);
const char *gh_status_name(enum gh_status s);
const char *gh_backend_name(enum gh_backend b); /* "SIMULATED", "REPLAY", "REAL" */

#endif
