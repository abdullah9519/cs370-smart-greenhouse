/* afeed.h - helpers for the analysis tests: build gh_msg records by hand and
 * feed them with CLOCK_REALTIME-style stamps, as the hub would. Time
 * arguments are SIMULATED seconds since the start of the test; with speed S
 * the wall stamp is BASE + t_sim / S seconds (as in sensor.c / gh_simgen). */
#ifndef GH_TEST_AFEED_H
#define GH_TEST_AFEED_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "analysis.h"
#include "msg.h"

#define AF_BASE_NS 1765530000000000000ull

static uint64_t af_seq[GH_SENSOR_COUNT];
static uint32_t af_speed = 1;
static enum gh_backend af_backend = GH_BACKEND_SIM;

static inline uint64_t af_ns(double t_sim)
{
    return AF_BASE_NS + (uint64_t)llround(t_sim / (double)af_speed * 1e9);
}

/* Restart the analysis with speed and periods (0 = default period), as
 * the hub does with sim.conf. */
static inline int af_init(uint32_t speed, uint32_t p_soil, uint32_t p_climate, uint32_t p_light)
{
    struct gh_analysis_cfg c;
    c.backend = GH_BACKEND_SIM;
    c.speed = speed;
    c.period_ms[GH_SENSOR_SOIL] = p_soil ? p_soil : 5000;
    c.period_ms[GH_SENSOR_CLIMATE] = p_climate ? p_climate : 1000;
    c.period_ms[GH_SENSOR_LIGHT] = p_light ? p_light : 1000;
    af_speed = speed;
    af_backend = GH_BACKEND_SIM;
    memset(af_seq, 0, sizeof af_seq);
    return analysis_init(&c);
}

static inline void af_feed(enum gh_sensor s, double t, enum gh_status st, double a, double b)
{
    struct gh_msg m;
    gh_msg_init(&m, s, af_backend);
    m.status = st;
    m.seq = af_seq[s]++;
    m.t_sample_ns = af_ns(t);
    if (st != GH_STATUS_FAULT) {
        switch (s) {
        case GH_SENSOR_SOIL: m.soil_pct = a; break;
        case GH_SENSOR_CLIMATE: m.temp_c = a; m.rh_pct = b; break;
        default: m.lux = a; break;
        }
    }
    analysis_feed(&m);
}

static inline void af_soil(double t, double v) { af_feed(GH_SENSOR_SOIL, t, GH_STATUS_OK, v, 0); }
static inline void af_climate(double t, double tc, double rh) { af_feed(GH_SENSOR_CLIMATE, t, GH_STATUS_OK, tc, rh); }
static inline void af_light(double t, double lux) { af_feed(GH_SENSOR_LIGHT, t, GH_STATUS_OK, lux, 0); }
static inline void af_fault(enum gh_sensor s, double t) { af_feed(s, t, GH_STATUS_FAULT, 0, 0); }
static inline void af_tick(double t) { analysis_tick(af_ns(t)); }

/* Small deterministic "noise" that never repeats exactly (stuck detection
 * must not see it as frozen). */
static inline double af_noise(double t, double amp)
{
    return amp * (0.6 * sin(t * 0.731 + 0.3) + 0.4 * sin(t * 2.917 + 1.1));
}

/* Gaussian noise like the simulator's sensor noise, from a fixed xorshift
 * seed (af_gauss_seed) so every test run is the same. */
static unsigned long long af_rng = 88172645463325252ull;
static inline void af_gauss_seed(unsigned long long s) { af_rng = s ? s : 88172645463325252ull; }
static inline double af_urand(void)
{
    af_rng ^= af_rng << 13;
    af_rng ^= af_rng >> 7;
    af_rng ^= af_rng << 17;
    return ((double)(af_rng >> 11) + 0.5) / 9007199254740992.0;
}
static inline double af_gauss(void) { return sqrt(-2.0 * log(af_urand())) * cos(6.283185307179586 * af_urand()); }

static inline struct gh_report af_report(void)
{
    struct gh_report r;
    memset(&r, 0, sizeof r);
    analysis_report(&r);
    return r;
}

static inline struct gh_sensor_report af_sensor(enum gh_sensor s)
{
    struct gh_sensor_report r;
    memset(&r, 0, sizeof r);
    analysis_sensor_report(s, &r);
    return r;
}

static inline enum gh_state af_state(enum gh_diag d)
{
    return af_report().diag[d].state;
}

/* Environment as functions of simulated time; NULL = that sensor is silent. */
struct af_env {
    double (*soil)(double t);
    double (*temp)(double t);
    double (*rh)(double t);
    double (*lux)(double t);
};

/* Feed every sensor on its own grid (in simulated seconds: soil 5*S,
 * climate and light 1*S, i.e. the default wall periods) and tick once per
 * wall second, over [t_from, t_to). Calls hook(t) after every tick if given. */
static inline void af_run(const struct af_env *e, double t_from, double t_to, void (*hook)(double t))
{
    double step = (double)af_speed; /* one wall second in simulated s */
    long k0 = (long)ceil(t_from / step);
    for (long k = k0; (double)k * step < t_to; k++) {
        double t = (double)k * step;
        af_tick(t);
        if (e->soil && k % 5 == 0)
            af_soil(t, e->soil(t) + af_noise(t, 0.3));
        if (e->temp)
            af_climate(t, e->temp(t) + af_noise(t, 0.1), e->rh(t) + af_noise(t + 7.0, 0.5));
        if (e->lux)
            af_light(t, e->lux(t) + af_noise(t + 3.0, 20.0) + 20.0);
        if (hook)
            hook(t);
    }
}

#endif
