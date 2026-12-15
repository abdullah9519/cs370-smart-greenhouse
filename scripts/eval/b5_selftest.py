#!/usr/bin/env python3
"""b5_selftest.py - checks of the B5 scorer on tiny hand-built cases.
Owner: Abdullah. Usage: python3 b5_selftest.py   (exit 0 = all pass)

Each case has an answer worked out by hand in the comment, so a bug in the
labeling, merging, matching or delay arithmetic fails loudly before any real
number is produced.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import b5_score as S  # noqa: E402

fails = 0


def check(name, got, want):
    global fails
    if got != want:
        fails += 1
        print(f"FAIL {name}: got {got!r}, want {want!r}")


# Labels at the boundaries (the boundary value belongs to the worse class).
check("soil 30 is pos", S.soil_label(30.0), "pos")
check("soil 30.01 is gray", S.soil_label(30.01), "gray")
check("soil 35 is gray", S.soil_label(35.0), "gray")
check("soil 35.01 is neg", S.soil_label(35.01), "neg")
# Night (lux 0): leaf = air. 36 C is extreme on its own.
check("heat 36C night pos", S.heat_label(36.0, 90.0, 0.0), "pos")
# 25 C, 70 % RH, dark: leaf 25, VPD 0.95 kPa -> neg.
check("heat mild neg", S.heat_label(25.0, 70.0, 0.0), "neg")
# 30 C air, 80 % RH, dark: leaf 30 >= 30 -> WATCH band -> gray.
check("heat 30C gray", S.heat_label(30.0, 80.0, 0.0), "gray")
# 30 C air + 30000 lux: sun offset capped at 3 C -> leaf 33; RH 10 %:
# VPD = es(33) - 0.1*es(30) = 5.03 - 0.42 > 3 -> pos.
check("heat sun cap pos", S.heat_label(30.0, 10.0, 30000.0), "pos")

# Runs and merging on a 60 s grid: pos at 0,60 | neg 120..660 (gap 540 s
# measured end-to-start: 660 - 120 = 540 <= 600 -> merged) | pos at 660.
pts = [(0, "pos"), (60, "pos")] + [(t, "neg") for t in range(120, 660, 60)] + [(660, "pos")]
check("merge gap <= 10 min", S.runs_of(pts, {"pos"}), [(0, 720)])
# A gap of 11 min (120 .. 780) is NOT merged.
pts = [(0, "pos"), (60, "pos")] + [(t, "neg") for t in range(120, 780, 60)] + [(780, "pos")]
check("no merge > 10 min", S.runs_of(pts, {"pos"}), [(0, 120), (780, 840)])

# Regions: gray 0..1200 then pos 1200..1800 then neg; and a separate
# gray-only region at 5000.
pts = ([(t, "gray") for t in range(0, 1200, 60)] + [(t, "pos") for t in range(1200, 1800, 60)]
       + [(t, "neg") for t in range(1800, 5000, 60)] + [(t, "gray") for t in range(5000, 5600, 60)])
pos, regs = S.regions_with_pos(pts)
check("pos episode", pos, [(1200, 1800)])
check("regions", regs, [((0, 1800), True), ((5000, 5600), False)])
# A detection in the gray lead-in is TP (early), one in the gray-only region
# is GRAY, one in negative time is FP.
check("TP early", S.classify((600, 700), regs), "TP")
check("GRAY", S.classify((5100, 5200), regs), "GRAY")
check("FP", S.classify((3000, 3100), regs), "FP")
# Delay: earliest onset overlapping [region start 0, episode end 1800) = 600,
# so delay = 600 - 1200 = -600 s (10 min early).
check("delay early", S.score_episodes(pos, regs, [(600, 700), (1300, 1400)]),
      [((1200, 1800), True, -600)])
# A detection starting after the episode ended does not count for it.
check("late miss", S.score_episodes(pos, regs, [(1800, 1900)]), [((1200, 1800), False, None)])

# Intervals from state rows (each holds until the next row; open at the end).
rows = [(0, {"s": "OK"}), (100, {"s": "ALERT"}), (200, {"s": "RECOVERING"}),
        (300, {"s": "ALERT"}), (400, {"s": "ALERT"})]
check("intervals", S.intervals(rows, lambda r: r["s"] == "ALERT", 1000), [(100, 200), (300, 1000)])
check("intervals zero-length dropped", S.intervals([(0, {"s": "OK"}), (5, {"s": "ALERT"})],
                                                   lambda r: r["s"] == "ALERT", 5), [])

# Per-sensor attribution for SENSOR_SUSPECT.
base = {"sensor_suspect": "OK", "sensor_soil": "OK", "sensor_climate": "OK", "sensor_light": "OK"}
r1 = dict(base, sensor_suspect="ALERT", sensor_soil="FAULT")
r2 = dict(base, sensor_suspect="WATCH", sensor_climate="SUSPECT")
r3 = dict(base, sensor_suspect="ALERT")  # no sensor named: unattributed
d = S.detections([(0, base), (10, r1), (20, r2), (30, r3), (40, base)], "SENSOR_SUSPECT", "ALERT", 50)
check("suspect ALERT soil", d["SOIL"], [(10, 20)])
check("suspect ALERT climate (only WATCH)", d["CLIMATE"], [])
check("suspect unattributed", d["unattributed"], [(30, 40)])
d = S.detections([(0, base), (10, r1), (20, r2), (30, r3), (40, base)], "SENSOR_SUSPECT", "WATCH+", 50)
check("suspect WATCH+ climate", d["CLIMATE"], [(20, 30)])

# Quantiles (numpy linear): [1,2,3,4] -> p50 = 2.5, p10 = 1.3.
check("median", S.quantile([4, 1, 3, 2], 0.5), 2.5)
check("p10", round(S.quantile([1, 2, 3, 4], 0.1), 9), 1.3)
check("empty", S.quantile([], 0.5), None)

if fails:
    print(f"b5_selftest: {fails} FAILED")
    sys.exit(1)
print("b5_selftest: all checks pass")
