/* vpd.h - saturation vapor pressure and vapor pressure deficit (VPD).
 * Owner: Abdullah (src/analysis/vpd.c). Used by the analysis pipeline and by
 * the simulator, so both sides compute VPD with exactly the same formula.
 *
 * Tetens formula over water, with the constants used by FAO-56:
 *   es(T)  = 0.6108 * exp(17.27 * T / (T + 237.3))      [kPa]
 *   VPD    = es(T) * (1 - RH / 100)                      [kPa]
 * Accuracy: best for 0..50 C. Below 0 C it still gives the vapor pressure
 * over (supercooled) water, slightly above the value over ice; the
 * simulator limits air temperature to -20..50 C (sim_params_check).
 * Assumptions: leaf temperature == air temperature; pressure effects ignored.
 * Meaning: VPD says how strongly the air pulls water out of leaves and soil:
 * ~0.4-0.8 kPa humid/low demand, ~0.8-1.2 comfortable, > ~1.6 stressful. */
#ifndef GH_VPD_H
#define GH_VPD_H

/* Saturation vapor pressure in kPa at t_c degrees C. Always > 0 for valid
 * input. Returns NaN if t_c is not finite or t_c <= -237.3 (formula pole). */
double gh_es_kpa(double t_c);

/* Vapor pressure deficit in kPa. rh_pct is clamped to 0..100 first, so the
 * result is in 0..es(t_c) (never negative). Returns NaN if either input is
 * not finite or t_c <= -237.3. */
double gh_vpd_kpa(double t_c, double rh_pct);

/* Dew point in degrees C: the temperature at which the air's water vapor
 * would saturate. It is the inverse of the same Tetens formula:
 *   e  = es(T) * RH / 100                (actual vapor pressure, kPa)
 *   Td = 237.3 * x / (17.27 - x),  x = ln(e / 0.6108)
 * so gh_es_kpa(gh_dewpoint_c(T, RH)) == e (up to rounding). Used by the
 * analysis: the moisture in the air changes slowly, so a dew point that
 * climbs steadily for hours points to a drifting temperature sensor.
 * rh_pct is clamped to at most 100. Returns NaN if either input is not
 * finite, t_c <= -237.3, or rh_pct <= 0 (no vapor: no dew point). */
double gh_dewpoint_c(double t_c, double rh_pct);

#endif
