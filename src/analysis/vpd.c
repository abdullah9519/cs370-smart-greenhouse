/* vpd.c - Tetens saturation vapor pressure and VPD. See vpd.h. */
#include "vpd.h"

#include <math.h>

double gh_es_kpa(double t_c)
{
    if (!isfinite(t_c) || t_c <= -237.3)
        return NAN;
    return 0.6108 * exp(17.27 * t_c / (t_c + 237.3));
}

double gh_vpd_kpa(double t_c, double rh_pct)
{
    if (!isfinite(t_c) || !isfinite(rh_pct))
        return NAN;
    if (rh_pct < 0.0)
        rh_pct = 0.0;
    if (rh_pct > 100.0)
        rh_pct = 100.0;
    return gh_es_kpa(t_c) * (1.0 - rh_pct / 100.0);
}

double gh_dewpoint_c(double t_c, double rh_pct)
{
    if (!isfinite(t_c) || !isfinite(rh_pct) || t_c <= -237.3 || rh_pct <= 0.0)
        return NAN;
    if (rh_pct > 100.0)
        rh_pct = 100.0;
    double x = log(gh_es_kpa(t_c) * rh_pct / 100.0 / 0.6108);
    return 237.3 * x / (17.27 - x);
}
