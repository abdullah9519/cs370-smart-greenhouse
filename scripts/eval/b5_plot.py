#!/usr/bin/env python3
"""b5_plot.py - PNG plots of the B5 results. Owner: Abdullah.

Usage: python3 b5_plot.py OUT_DIR   (reads OUT_DIR/*.csv, writes OUT_DIR/plots/*.png)

Plots only what the CSVs contain (no number is computed here except box-plot
statistics drawn from delays.csv). Every title says SIMULATED.
"""
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

DIAGS = ("SOIL_DRYING", "HEAT_STRESS", "SENSOR_SUSPECT")
METHODS = (("system", "ALERT"), ("system", "WATCH+"), ("baseline", "ALERT"))
MNAME = {("system", "ALERT"): "system ALERT", ("system", "WATCH+"): "system WATCH+",
         ("baseline", "ALERT"): "baseline (1 threshold)"}
COLOR = {("system", "ALERT"): "#2a6f97", ("system", "WATCH+"): "#8ab6d6",
         ("baseline", "ALERT"): "#c8553d"}
TAG = "SIMULATED data (gh_simgen), held-out seeds"
META = {"Software": None}  # no version string: same input, same bytes


def read(out, name):
    with open(os.path.join(out, name), newline="") as f:
        if "SIMULATED" not in f.readline():
            raise SystemExit(f"{name}: no SIMULATED label")
        return list(csv.DictReader(f))


def num(s):
    return float(s) if s != "" else None


def save(fig, out, name):
    fig.tight_layout()
    fig.savefig(os.path.join(out, "plots", name), dpi=110, metadata=META)
    plt.close(fig)


def metric(rows, diag, method, level, speed, group, col):
    for r in rows:
        if (r["diagnosis"], r["method"], r["level"], r["speed"], r["group"]) == \
                (diag, method, level, speed, group):
            return num(r[col])
    return None


def bars(ax, rows, col, speed, group, ylabel):
    w = 0.26
    for i, m in enumerate(METHODS):
        vals = [metric(rows, d, m[0], m[1], speed, group, col) for d in DIAGS]
        xs = [j + (i - 1) * w for j in range(len(DIAGS))]
        ax.bar(xs, [v if v is not None else 0 for v in vals], w, label=MNAME[m], color=COLOR[m])
        for x, v in zip(xs, vals):
            ax.text(x, (v or 0), "n/a" if v is None else f"{v:.2f}", ha="center", va="bottom",
                    fontsize=7)
    ax.set_xticks(range(len(DIAGS)))
    ax.set_xticklabels(DIAGS, fontsize=8)
    ax.set_ylabel(ylabel)


def main(out):
    os.makedirs(os.path.join(out, "plots"), exist_ok=True)
    m = read(out, "metrics.csv")
    speeds = sorted({r["speed"] for r in m}, key=int)
    head = "60" if "60" in speeds else speeds[0]

    # 1. precision and recall, all scenarios, headline speed
    fig, axs = plt.subplots(1, 2, figsize=(11, 4))
    bars(axs[0], m, "precision", head, "all", "precision")
    axs[0].set_ylim(0, 1.15)
    axs[0].set_title(f"Precision (speed {head})")
    bars(axs[1], m, "recall", head, "all", "recall")
    axs[1].set_ylim(0, 1.15)
    axs[1].set_title(f"Recall (speed {head})")
    axs[1].legend(fontsize=7, loc="upper center", bbox_to_anchor=(-0.1, -0.1), ncol=3)
    fig.suptitle(f"B5 detection vs ground truth: {TAG}", fontsize=10)
    save(fig, out, "precision_recall.png")

    # 2. false alarms per simulated day, per speed
    fig, axs = plt.subplots(1, len(speeds), figsize=(4 * len(speeds), 4), sharey=True)
    axs = axs if len(speeds) > 1 else [axs]
    for ax, sp in zip(axs, speeds):
        bars(ax, m, "fa_per_day", sp, "all", "false alarms per simulated day")
        ax.set_title(f"speed {sp}")
    axs[-1].legend(fontsize=7)
    fig.suptitle(f"B5 false alarms (FP detections / simulated day): {TAG}", fontsize=10)
    save(fig, out, "false_alarms_per_day.png")

    # 3. detection-delay distributions, headline speed
    d = read(out, "delays.csv")
    fig, axs = plt.subplots(1, len(DIAGS), figsize=(13, 4))
    for ax, diag in zip(axs, DIAGS):
        data, labels = [], []
        for mm in METHODS:
            xs = [float(r["delay_h"]) for r in d if r["speed"] == head and r["diagnosis"] == diag
                  and (r["method"], r["level"]) == mm]
            data.append(xs)
            labels.append(f"{MNAME[mm]}\n(n={len(xs)})")
        ax.boxplot([x if x else [float("nan")] for x in data], whis=(10, 90), showfliers=True)
        ax.set_xticks(range(1, len(labels) + 1))
        ax.set_xticklabels(labels, fontsize=7)
        ax.axhline(0, color="grey", lw=0.8, ls="--")
        ax.set_title(diag, fontsize=9)
        ax.set_ylabel("delay after true onset (simulated h)")
    fig.suptitle(f"B5 detection delay, speed {head} (whiskers p10-p90; < 0 = early, in the gray "
                 f"zone): {TAG}", fontsize=10)
    save(fig, out, "detection_delay.png")

    # 4. false plant alerts in sensor-fault runs
    f = [r for r in read(out, "fault_plant_summary.csv") if r["speed"] == head]
    labels = list(dict.fromkeys(r["label"] for r in f))
    fig, ax = plt.subplots(figsize=(12, 4.5))
    w = 0.2
    series = [("system", "SOIL_DRYING"), ("system", "HEAT_STRESS"),
              ("baseline", "SOIL_DRYING"), ("baseline", "HEAT_STRESS")]
    cols = ["#2a6f97", "#8ab6d6", "#c8553d", "#e9a38f"]
    for i, (meth, diag) in enumerate(series):
        vals = []
        for lab in labels:
            v = [int(r["fp_alerts"]) for r in f if (r["label"], r["method"], r["diagnosis"]) ==
                 (lab, meth, diag)]
            vals.append(v[0] if v else 0)
        xs = [j + (i - 1.5) * w for j in range(len(labels))]
        ax.bar(xs, vals, w, label=f"{meth} {diag}", color=cols[i])
        for x, v in zip(xs, vals):
            if v:
                ax.text(x, v, str(v), ha="center", va="bottom", fontsize=6)
    ax.set_xticks(range(len(labels)))
    ax.set_xticklabels(labels, rotation=30, ha="right", fontsize=8)
    ax.set_ylabel("false plant ALERTs (sum over seeds)")
    ax.legend(fontsize=7)
    ax.set_title(f"B5 false plant alerts during sensor faults, speed {head}: {TAG}", fontsize=10)
    save(fig, out, "fault_plant_alerts.png")

    # 5. recall by speed
    fig, axs = plt.subplots(1, len(DIAGS), figsize=(13, 3.8), sharey=True)
    for ax, diag in zip(axs, DIAGS):
        for mm in METHODS:
            ys = [metric(m, diag, mm[0], mm[1], sp, "all", "recall") for sp in speeds]
            ax.plot([int(s) for s in speeds], [y if y is not None else float("nan") for y in ys],
                    marker="o", label=MNAME[mm], color=COLOR[mm])
        ax.set_xscale("log")
        ax.set_xticks([int(s) for s in speeds])
        ax.set_xticklabels(speeds)
        ax.set_ylim(0, 1.05)
        ax.set_xlabel("speed (simulated s per wall s)")
        ax.set_title(diag, fontsize=9)
    axs[0].set_ylabel("recall")
    axs[-1].legend(fontsize=7)
    fig.suptitle(f"B5 recall by replay speed: {TAG}", fontsize=10)
    save(fig, out, "recall_by_speed.png")
    print("b5_plot: 5 plots written")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: b5_plot.py OUT_DIR")
    main(sys.argv[1])
