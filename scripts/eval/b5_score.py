#!/usr/bin/env python3
"""b5_score.py - score analysis decisions against SIMULATED ground truth (B5).
Owner: Abdullah.

Usage: python3 b5_score.py WORK_DIR OUT_DIR
  WORK_DIR: build/eval (manifest.tsv, ds/<run>/, dec/<run>.csv, base/<run>.csv)
  OUT_DIR:  eval/b5 (writes runs.csv, metrics.csv, delays.csv,
            fault_plant_alerts.csv, raw/truth_episodes.csv, raw/detections.csv)

This is the ONLY B5 step that opens truth files (truth_env.csv,
truth_events.csv). Everything here is SIMULATED and every output says so.

Ground truth (decided with the user: a gray zone between "fine" and "needs
attention", so the deliberate "act sooner" rules are neither rewarded nor
punished):
  SOIL_DRYING     true soil <= 30 % positive, 30-35 % gray, > 35 % negative.
                  (30 % = TH_SOIL_CRIT_PCT; 35 % = the owner's watering line.)
  HEAT_STRESS     true leaf temperature = true air + min(true lux * 2/20000, 3) C,
                  leaf VPD = es(leaf) - RH/100 * es(air) (Tetens), exactly as
                  src/analysis/diagnose.c:101-106 does with measured values.
                  Positive = the ALERT condition on TRUE values
                  ((leaf >= 32 and VPD >= 3.0) or leaf >= 35); gray = the WATCH
                  band (leaf >= 30 or VPD >= 2.6); else negative.
                  Constants: src/analysis/analysis_internal.h:109-131.
  SENSOR_SUSPECT  each injected sensor-fault window in truth_events.csv
                  ([start_s, end_s), clipped to the dataset) is a positive
                  episode for that sensor; no gray zone.
Episodes: maximal runs of positive 60 s truth points (each covers [t, t+60 s)),
with gaps <= 10 min merged. A "region" is a maximal run of positive-or-gray
points (same merging); a region is "hot" if it contains a positive episode.

Detections: intervals during which a method's state is at the scored level:
  ALERT  state == ALERT
  WATCH+ state in {WATCH, ALERT}   (the system only; the baseline has no WATCH)
For SENSOR_SUSPECT a detection is per sensor: the global sensor_suspect state
is at the level AND that sensor's state is SUSPECT, FAULT, STALE or DOWN.
A global level with no such sensor is an "unattributed" detection.

Matching:
  TP    the detection overlaps a hot region (of the same sensor, for SUSPECT)
  GRAY  it overlaps only gray-only regions (reported, not scored)
  FP    it overlaps no region
  recall    = positive episodes with a detection overlapping [region start,
              episode end) / positive episodes
  precision = TP / (TP + FP)
  FA/day    = FP / simulated days
  delay     = first such detection's onset - positive episode start
              (negative = early, during the gray lead-in)
"""
import csv
import math
import os
import sys

DT_S = 60                 # truth_env.csv grid (gh_simgen --truth-period-s 60)
MERGE_S = 600             # gaps <= 10 min are merged
SOIL_POS, SOIL_GRAY = 30.0, 35.0
LEAF_C_PER_LUX, LEAF_SUN_CAP_C = 2.0 / 20000.0, 3.0
HEAT_ALERT_LEAF, HEAT_ALERT_VPD, HEAT_EXTREME = 32.0, 3.0, 35.0
HEAT_WATCH_LEAF, HEAT_WATCH_VPD = 30.0, 2.6
BAD_SENSOR = {"SUSPECT", "FAULT", "STALE", "DOWN"}
SENSORS = ("SOIL", "CLIMATE", "LIGHT")
DIAGS = ("SOIL_DRYING", "HEAT_STRESS", "SENSOR_SUSPECT")
COL = {"SOIL_DRYING": "soil_drying", "HEAT_STRESS": "heat_stress",
       "SENSOR_SUSPECT": "sensor_suspect"}
LEVELS = {"ALERT": {"ALERT"}, "WATCH+": {"WATCH", "ALERT"}}
GROUPS = {
    "clean": {"normal", "lowlight", "overwater"},
    "plant": {"drought", "heat", "combined"},
    "fault": {"dropout", "missing", "stuck", "spike", "drift", "recovery"},
    "heldout": {"ho_drift_slow", "ho_drift_down", "ho_light_stuck_night", "ho_loss60",
                "ho_spike_soil_down", "ho_spike_climate_up", "ho_drift_climate_up"},
}
LABEL = "# SIMULATED"


# ------------------------------------------------------------ ground truth

def es_kpa(t):
    return 0.6108 * math.exp(17.27 * t / (t + 237.3))


def soil_label(soil):
    if soil <= SOIL_POS:
        return "pos"
    return "gray" if soil <= SOIL_GRAY else "neg"


def heat_label(temp, rh, lux):
    leaf = temp + min(lux * LEAF_C_PER_LUX, LEAF_SUN_CAP_C)
    vpd = es_kpa(leaf) - rh / 100.0 * es_kpa(temp)
    if (leaf >= HEAT_ALERT_LEAF and vpd >= HEAT_ALERT_VPD) or leaf >= HEAT_EXTREME:
        return "pos"
    if leaf >= HEAT_WATCH_LEAF or vpd >= HEAT_WATCH_VPD:
        return "gray"
    return "neg"


def runs_of(points, want, dt=DT_S, merge=MERGE_S):
    """points: [(t_s, label)] on a regular grid. Intervals [a, b) where the
    label is in `want`, with gaps <= merge joined."""
    out = []
    for t, lab in points:
        if lab not in want:
            continue
        if out and t - out[-1][1] <= merge:
            out[-1][1] = t + dt
        else:
            out.append([t, t + dt])
    return [tuple(x) for x in out]


def merge_windows(wins, merge=MERGE_S):
    out = []
    for a, b in sorted(wins):
        if out and a - out[-1][1] <= merge:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return [tuple(x) for x in out]


def regions_with_pos(points):
    """(positive episodes, [(region, hot)]) from labeled grid points."""
    pos = runs_of(points, {"pos"})
    regs = runs_of(points, {"pos", "gray"})
    return pos, [(r, any(overlaps(p, r) for p in pos)) for r in regs]


def overlaps(x, y):
    return x[0] < y[1] and x[1] > y[0]


# -------------------------------------------------------------- detections

def intervals(rows, pred, end_s):
    """rows: [(t_s, row)] in time order, each state holding until the next row.
    Intervals [a, b) where pred(row) is true; zero-length ones dropped."""
    out = []
    cur = None
    for i, (t, r) in enumerate(rows):
        on = pred(r)
        if on and cur is None:
            cur = t
        elif not on and cur is not None:
            if t > cur:
                out.append((cur, t))
            cur = None
    if cur is not None and end_s > cur:
        out.append((cur, end_s))
    return out


def classify(det, regions):
    """regions: [((a, b), hot)]. TP / GRAY / FP."""
    hit = [hot for r, hot in regions if overlaps(det, r)]
    if any(hit):
        return "TP"
    return "GRAY" if hit else "FP"


def score_episodes(pos, regions, dets):
    """For each positive episode: (episode, detected, delay_s or None)."""
    res = []
    for p in pos:
        reg = next(r for r, _ in regions if overlaps(p, r))
        window = (reg[0], p[1])
        onsets = [d[0] for d in dets if overlaps(d, window)]
        if onsets:
            res.append((p, True, min(onsets) - p[0]))
        else:
            res.append((p, False, None))
    return res


def quantile(xs, q):
    """Linear interpolation between closest ranks (numpy's default)."""
    xs = sorted(xs)
    if not xs:
        return None
    k = (len(xs) - 1) * q
    lo = math.floor(k)
    hi = min(lo + 1, len(xs) - 1)
    return xs[lo] + (xs[hi] - xs[lo]) * (k - lo)


# ------------------------------------------------------------------- input

def read_csv(path, label_required=True):
    with open(path, newline="") as f:
        first = f.readline()
        if label_required and "SIMULATED" not in first:
            raise SystemExit(f"{path}: first line is not a SIMULATED label")
        return list(csv.DictReader(f))


def read_meta(ds):
    meta = {}
    with open(os.path.join(ds, "meta.txt")) as f:
        for line in f:
            if "=" in line and not line.startswith("#"):
                k, v = line.rstrip("\n").split("=", 1)
                meta[k] = v
    if meta.get("data") != "SIMULATED" or meta.get("complete") != "1":
        raise SystemExit(f"{ds}: meta.txt is not a complete SIMULATED dataset")
    return meta


def load_truth(ds, end_s):
    env = read_csv(os.path.join(ds, "truth_env.csv"))
    soil_pts, heat_pts = [], []
    series = {"SOIL_DRYING": [], "HEAT_STRESS": []}  # (t_s, true soil %) / (t_s, true leaf C)
    for r in env:
        t = int(r["t_sim_ms"]) // 1000
        temp, rh, lux = float(r["temp_c"]), float(r["rh_pct"]), float(r["lux"])
        soil_pts.append((t, soil_label(float(r["soil_pct"]))))
        heat_pts.append((t, heat_label(temp, rh, lux)))
        series["SOIL_DRYING"].append((t, float(r["soil_pct"])))
        series["HEAT_STRESS"].append((t, temp + min(lux * LEAF_C_PER_LUX, LEAF_SUN_CAP_C)))
    faults = {s: [] for s in SENSORS}
    fault_rows = []
    for r in read_csv(os.path.join(ds, "truth_events.csv")):
        if r["kind"] != "fault" or r["in_dataset"] != "1":
            continue
        a, b = int(float(r["start_s"])), min(int(float(r["end_s"])), end_s)
        if b > a:
            faults[r["target"]].append((a, b))
            fault_rows.append((r["target"], r["type"], a, b))
    truth = {}
    truth["SOIL_DRYING"] = {"-": regions_with_pos(soil_pts)}
    truth["HEAT_STRESS"] = {"-": regions_with_pos(heat_pts)}
    truth["SENSOR_SUSPECT"] = {}
    for s in SENSORS:
        w = merge_windows(faults[s])
        truth["SENSOR_SUSPECT"][s] = (w, [(x, True) for x in w])
    return truth, fault_rows, series


def truth_extreme(series, diag, d):
    """The worst true value during detection d: min true soil (SOIL_DRYING) or
    max true leaf temperature (HEAT_STRESS); None for SENSOR_SUSPECT."""
    if diag not in series:
        return None
    vals = [v for t, v in series[diag] if d[0] - DT_S < t < d[1]]
    if not vals:
        return None
    return min(vals) if diag == "SOIL_DRYING" else max(vals)


def truth_at(series, diag, t):
    """True soil % / leaf C at simulated time t (the grid point covering t)."""
    if diag not in series:
        return None
    v = None
    for ts, x in series[diag]:
        if ts > t:
            break
        v = x
    return v


def load_decisions(path):
    rows = read_csv(path)
    return [(int(r["t_sim_ms"]) // 1000, r) for r in rows]


def detections(rows, diag, level, end_s):
    """{sensor_or_dash: [intervals]} at one level."""
    ok = LEVELS[level]
    col = COL[diag]
    if diag != "SENSOR_SUSPECT":
        return {"-": intervals(rows, lambda r: r[col] in ok, end_s)}
    out = {}
    for s in SENSORS:
        sc = "sensor_" + s.lower()
        out[s] = intervals(rows, lambda r, sc=sc: r[col] in ok and r[sc] in BAD_SENSOR, end_s)
    out["unattributed"] = intervals(
        rows, lambda r: r[col] in ok and not any(r["sensor_" + s.lower()] in BAD_SENSOR
                                                 for s in SENSORS), end_s)
    return out


# ------------------------------------------------------------------- score

def fmt(x, nd):
    if x is None:
        return ""
    return f"{x:.{nd}f}"


def group_of(label):
    for g, members in GROUPS.items():
        if label in members:
            return g
    raise SystemExit(f"scenario label {label!r} is in no group")


def main(work, out):
    manifest = []
    with open(os.path.join(work, "manifest.tsv"), newline="") as f:
        manifest = list(csv.DictReader(f, delimiter="\t"))

    runs_rows, det_rows, ep_rows, delay_rows, fpa_rows = [], [], [], [], []
    margin = {}  # (speed, method, level) -> SOIL FP counts by lowest true soil
    # acc[(diag, method, level, speed, group)] -> counters
    acc = {}

    def bump(key, **kw):
        a = acc.setdefault(key, {"runs": 0, "sim_s": 0, "pos": 0, "detected": 0, "dets": 0,
                                 "tp": 0, "gray": 0, "fp": 0, "delays": []})
        for k, v in kw.items():
            if k == "delays":
                a["delays"].extend(v)
            else:
                a[k] += v

    for m in manifest:
        rid, label, speed = m["run_id"], m["label"], m["speed"]
        ok = m["gen_rc"] == "0" and m["ana_rc"] == "0" and m["base_rc"] == "0"
        ds = os.path.join(work, "ds", rid)
        meta = read_meta(ds) if m["gen_rc"] == "0" else {}
        runs_rows.append([rid, label, m["scenario"], m["seed"], speed,
                          os.path.basename(m["events"]) if m["events"] != "-" else "",
                          m["gen_rc"], m["ana_rc"], m["base_rc"],
                          meta.get("rows_measurements", ""), meta.get("crc32_measurements.csv", ""),
                          meta.get("crc32_truth_env.csv", ""), meta.get("crc32_truth_events.csv", ""),
                          meta.get("reproduce", "")])
        if not ok:
            continue
        end_s = int(meta["duration_ms"]) // 1000
        truth, fault_rows, series = load_truth(ds, end_s)
        for diag in DIAGS:
            for sensor, (pos, regs) in truth[diag].items():
                for p in pos:
                    ep_rows.append([rid, diag, sensor, "positive", p[0], p[1]])
                for r, hot in regs:
                    if diag != "SENSOR_SUSPECT":
                        ep_rows.append([rid, diag, sensor, "region_hot" if hot else "region_gray",
                                        r[0], r[1]])
        methods = {"system": load_decisions(os.path.join(work, "dec", rid + ".csv")),
                   "baseline": load_decisions(os.path.join(work, "base", rid + ".csv"))}
        group = group_of(label)
        for method, rows in methods.items():
            for level in ("ALERT", "WATCH+"):
                if method == "baseline" and level != "ALERT":
                    continue
                for diag in DIAGS:
                    dets = detections(rows, diag, level, end_s)
                    tp = gray = fp = ndet = 0
                    pos_n = det_n = 0
                    delays = []
                    for sensor, ivs in dets.items():
                        pos, regs = truth[diag].get(sensor, ([], []))
                        for d in ivs:
                            c = classify(d, regs)
                            ndet += 1
                            tp += c == "TP"
                            gray += c == "GRAY"
                            fp += c == "FP"
                            in_fault = any(overlaps(d, (a, b)) for _, _, a, b in fault_rows)
                            ext = truth_extreme(series, diag, d)
                            at0 = truth_at(series, diag, d[0])
                            det_rows.append([rid, method, level, diag, sensor, d[0], d[1], c,
                                             int(in_fault), fmt(at0, 3), fmt(ext, 3)])
                            if diag == "SOIL_DRYING" and c == "FP":
                                k = (speed, method, level)
                                b = margin.setdefault(k, [0, 0, 0, 0])
                                b[0] += 1
                                b[1] += at0 <= 35.5
                                b[2] += 35.5 < at0 <= 36.0
                                b[3] += at0 > 36.0
                        for p, hit, dl in score_episodes(pos, regs, ivs):
                            pos_n += 1
                            det_n += hit
                            if hit:
                                delays.append(dl)
                                delay_rows.append([rid, label, speed, method, level, diag, sensor,
                                                   p[0], dl, fmt(dl / 3600.0, 3)])
                    for g in ("all", group, label):
                        bump((diag, method, level, speed, g), runs=1, sim_s=end_s, pos=pos_n,
                             detected=det_n, dets=ndet, tp=tp, gray=gray, fp=fp, delays=delays)
                    if group in ("fault", "heldout") and diag != "SENSOR_SUSPECT" and level == "ALERT":
                        fps = [d for d in dets["-"] if classify(d, truth[diag]["-"][1]) == "FP"]
                        in_f = [d for d in fps if any(overlaps(d, (a, b)) for _, _, a, b in fault_rows)]
                        fpa_rows.append([rid, label, speed, method, diag, len(fps), len(in_f)])

    os.makedirs(os.path.join(out, "raw"), exist_ok=True)

    def write(path, comment, header, rows):
        with open(os.path.join(out, path), "w", newline="") as f:
            f.write(f"{LABEL} {comment}\n")
            w = csv.writer(f, lineterminator="\n")
            w.writerow(header)
            w.writerows(rows)

    write("runs.csv", "B5 runs: one per (scenario, seed, speed); datasets synthesized by gh_simgen, "
          "NOT real measurements",
          ["run_id", "label", "scenario", "seed", "speed", "events", "gen_rc", "ana_rc", "base_rc",
           "rows_measurements", "crc32_measurements", "crc32_truth_env", "crc32_truth_events",
           "reproduce"], runs_rows)
    write("raw/truth_episodes.csv", "B5 ground-truth episodes from truth_env.csv / truth_events.csv "
          "(times in simulated seconds)",
          ["run_id", "diagnosis", "sensor", "kind", "start_s", "end_s"], ep_rows)
    write("raw/detections.csv", "B5 detection intervals of the system and the baseline (simulated "
          "seconds); class TP/GRAY/FP; in_fault = overlaps an injected sensor-fault window; truth_at_onset / truth_extreme = true soil % "
          "(SOIL_DRYING) or true leaf C (HEAT_STRESS) at the onset / worst during the detection",
          ["run_id", "method", "level", "diagnosis", "sensor", "onset_s", "end_s", "class",
           "in_fault", "truth_at_onset", "truth_extreme"], det_rows)
    write("soil_fp_margin.csv", "B5 post-hoc diagnostic (not a metric): SOIL_DRYING false "
          "positives by the TRUE soil at the alert's onset (gray zone ends at 35 %)",
          ["speed", "method", "level", "fp", "true_onset_le_35_5", "true_onset_35_5_to_36",
           "true_onset_gt_36"],
          [[k[0], k[1], k[2]] + v for k, v in sorted(
              margin.items(), key=lambda kv: (int(kv[0][0]), kv[0][1] != "system",
                                              kv[0][2] != "ALERT"))])
    write("delays.csv", "B5 detection delay per detected positive episode (simulated time; "
          "negative = before the episode, during its gray lead-in)",
          ["run_id", "label", "speed", "method", "level", "diagnosis", "sensor",
           "episode_start_s", "delay_s", "delay_h"], delay_rows)
    write("fault_plant_alerts.csv", "B5 false plant ALERTs (SOIL_DRYING/HEAT_STRESS FP) in "
          "sensor-fault runs; fp_in_fault = overlapping an injected fault window",
          ["run_id", "label", "speed", "method", "diagnosis", "fp_alerts", "fp_in_fault"], fpa_rows)
    # The same, summed per (label, speed, method, diagnosis), so the summary only copies cells.
    fsum = {}
    for rid, label, speed, method, diag, n, nf in fpa_rows:
        a = fsum.setdefault((label, speed, method, diag), [0, 0, 0])
        a[0] += 1
        a[1] += n
        a[2] += nf
    lorder = sorted(GROUPS["fault"]) + sorted(GROUPS["heldout"])
    write("fault_plant_summary.csv", "B5 false plant ALERTs in sensor-fault runs, summed over seeds "
          "(SIMULATED)",
          ["label", "speed", "method", "diagnosis", "runs", "fp_alerts", "fp_in_fault"],
          [[k[0], k[1], k[2], k[3]] + v for k, v in sorted(
              fsum.items(), key=lambda kv: (lorder.index(kv[0][0]), int(kv[0][1]),
                                            kv[0][2] != "system", DIAGS.index(kv[0][3])))])

    order = ["all", "clean", "plant", "fault", "heldout"] + \
        [l for g in ("clean", "plant", "fault", "heldout") for l in sorted(GROUPS[g])]
    mrows = []
    for (diag, method, level, speed, g), a in sorted(
            acc.items(), key=lambda kv: (DIAGS.index(kv[0][0]), kv[0][1] != "system",
                                         kv[0][2] != "ALERT", int(kv[0][3]), order.index(kv[0][4]))):
        days = a["sim_s"] / 86400.0
        rec = a["detected"] / a["pos"] if a["pos"] else None
        prec = a["tp"] / (a["tp"] + a["fp"]) if a["tp"] + a["fp"] else None
        dh = [d / 3600.0 for d in a["delays"]]
        mrows.append([diag, method, level, speed, g, a["runs"], fmt(days, 2), a["pos"],
                      a["detected"], fmt(rec, 4), a["dets"], a["tp"], a["gray"], a["fp"],
                      fmt(prec, 4), fmt(a["fp"] / days, 4),
                      fmt(a["tp"] / a["detected"], 2) if a["detected"] else "", len(dh),
                      fmt(min(dh), 3) if dh else "", fmt(quantile(dh, 0.10), 3),
                      fmt(quantile(dh, 0.25), 3), fmt(quantile(dh, 0.50), 3),
                      fmt(quantile(dh, 0.75), 3), fmt(quantile(dh, 0.90), 3),
                      fmt(max(dh), 3) if dh else ""])
    write("metrics.csv", "B5 detection metrics against SIMULATED ground truth; precision and "
          "recall blank when undefined (0/0); delays in simulated hours; tp_per_detected_episode > 1 = the alert flaps",
          ["diagnosis", "method", "level", "speed", "group", "runs", "sim_days", "pos_episodes",
           "detected", "recall", "detections", "tp", "gray", "fp", "precision", "fa_per_day",
           "tp_per_detected_episode", "delay_n", "delay_min_h", "delay_p10_h", "delay_p25_h", "delay_median_h",
           "delay_p75_h", "delay_p90_h", "delay_max_h"], mrows)
    failed = [r[0] for r in runs_rows if r[6:9] != ["0", "0", "0"]]
    print(f"b5_score: {len(runs_rows)} runs, {len(failed)} failed"
          + (f": {' '.join(failed)}" if failed else ""))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: b5_score.py WORK_DIR OUT_DIR")
    main(sys.argv[1], sys.argv[2])
