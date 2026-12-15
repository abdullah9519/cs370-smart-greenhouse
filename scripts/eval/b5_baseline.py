#!/usr/bin/env python3
"""b5_baseline.py - naive single-threshold baseline for B5. Owner: Abdullah.

Usage: python3 b5_baseline.py DATASET_DIR OUT_CSV

The comparison point for the real analysis: ONE threshold per diagnosis,
applied to each raw reading as it arrives. No dwell, no hysteresis, no
filtering, no cross-sensor checks. NaN readings are ignored (the state is
kept). The thresholds are the analysis's own primary ALERT lines
(src/analysis/analysis_internal.h), so a difference in the results comes from
the logic, not from different numbers:
  SOIL_DRYING    ALERT iff the latest soil reading  <= 30 %   (TH_SOIL_CRIT_PCT)
  HEAT_STRESS    ALERT iff the latest air temp       >= 35 C   (TH_HEAT_EXTREME_C)
  SENSOR_SUSPECT ALERT iff any sensor's latest status == FAULT
The baseline has no WATCH state.

Like gh_analyze it reads ONLY measurements.csv (never a truth_* file, never
meta.txt's scenario), so it cannot see the labels. The output keeps
gh_analyze's column names for the columns it fills, one row per state change
(plus the first row), and its first line is a SIMULATED label.
"""
import csv
import math
import os
import sys

SOIL_ALERT_PCT = 30.0
HEAT_ALERT_C = 35.0
SENSORS = ("SOIL", "CLIMATE", "LIGHT")
HEADER = ["t_sim_ms", "soil_drying", "heat_stress", "sensor_suspect",
          "sensor_soil", "sensor_climate", "sensor_light"]


def run(ds, out):
    path = os.path.join(ds, "measurements.csv")
    soil = heat = "OK"
    sens = {s: "UNKNOWN" for s in SENSORS}
    rows = []
    last = None
    with open(path, newline="") as f:
        first = f.readline()
        if "SIMULATED" not in first:
            raise SystemExit(f"{path}: first line is not a SIMULATED label")
        for r in csv.DictReader(f):
            s = r["sensor"]
            if s not in sens:
                raise SystemExit(f"{path}: unknown sensor {s!r}")
            sens[s] = "FAULT" if r["status"] == "FAULT" else "OK"
            if s == "SOIL":
                v = float(r["soil_pct"])
                if not math.isnan(v):
                    soil = "ALERT" if v <= SOIL_ALERT_PCT else "OK"
            elif s == "CLIMATE":
                v = float(r["temp_c"])
                if not math.isnan(v):
                    heat = "ALERT" if v >= HEAT_ALERT_C else "OK"
            susp = "ALERT" if "FAULT" in sens.values() else "OK"
            state = (soil, heat, susp, sens["SOIL"], sens["CLIMATE"], sens["LIGHT"])
            if state != last:
                rows.append((int(r["t_sim_ms"]),) + state)
                last = state
    tmp = out + ".tmp"
    with open(tmp, "w", newline="") as f:
        f.write("# SIMULATED naive single-threshold baseline decisions (B5): derived from "
                "synthesized data, NOT real measurements\n")
        w = csv.writer(f, lineterminator="\n")
        w.writerow(HEADER)
        w.writerows(rows)
    os.replace(tmp, out)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: b5_baseline.py DATASET_DIR OUT_CSV")
    run(sys.argv[1], sys.argv[2])
