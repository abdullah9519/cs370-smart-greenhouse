#!/usr/bin/env python3
"""A6 report: summaries, plots and README.md, derived only from eval/a6/*.csv.

Reads exp1_latency_raw.csv, exp1_runs.csv, exp2_trials.csv, exp2_scans.csv,
exp2_store_real.csv, exp3_trials.csv, env.csv. Writes exp1_summary.csv,
exp2_summary.csv, exp3_summary.csv, *.png and README.md. Percentiles are
nearest-rank (numpy method="inverted_cdf"): every reported value is an
observed sample.
"""
import csv
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import a6common as c  # noqa: E402

OUT = c.OUT
# dataviz reference palette, light mode, fixed slot order (never cycled)
SLOT = ["#257de0", "#f47230", "#00b894", "#f2a600"]
TEXT, TEXT2, GRID, SURF = "#191919", "#666666", "#e5e5e5", "#ffffff"
NS = (1, 10, 32, 100)


def rd(name):
    with open(os.path.join(OUT, name)) as f:
        return list(csv.DictReader(f))


def wr(name, rows):
    with open(os.path.join(OUT, name), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)


def pct(a, q):
    return float(np.percentile(a, q, method="inverted_cdf"))


def dist(a):
    a = np.asarray(a, dtype=float)
    return {"n": len(a), "min": a.min(), "p50": pct(a, 50), "p95": pct(a, 95),
            "p99": pct(a, 99), "max": a.max(), "mean": a.mean()}


def f3(x):
    return f"{x:.3f}"


def md_table(head, rows):
    out = ["| " + " | ".join(head) + " |", "|" + "|".join("---:" for _ in head) + "|"]
    out += ["| " + " | ".join(str(x) for x in r) + " |" for r in rows]
    return "\n".join(out)


def style(ax):
    ax.set_facecolor(SURF)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=TEXT2, labelsize=9)
    ax.grid(True, color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    ax.xaxis.label.set_color(TEXT2)
    ax.yaxis.label.set_color(TEXT2)


# ---------------------------------------------------------------- exp 1
def exp1():
    raw = rd("exp1_latency_raw.csv")
    runs = {(r["condition"], int(r["batch_records"])): r for r in rd("exp1_runs.csv")}
    lat = {}
    excluded = {}
    for r in raw:
        key = (r["condition"], int(r["batch_records"]))
        if r["commit_flags"] != "0":  # NORMAL only; RECOVERY / UNKNOWN excluded
            excluded[key] = excluded.get(key, 0) + 1
            continue
        ts, ta, tc = int(r["t_sample_ns"]), int(r["t_append_ns"]), int(r["t_commit_ns"])
        d = lat.setdefault(key, ([], []))
        d[0].append((tc - ts) / 1e6)
        d[1].append((tc - ta) / 1e6)
    rows = []
    for cond in ("idle", "loaded"):
        for n in NS:
            key = (cond, n)
            ss, sa = dist(lat[key][0]), dist(lat[key][1])
            ru = runs[key]
            rows.append({"condition": cond, "batch_records": n,
                         "records_normal": ss["n"], "records_excluded": excluded.get(key, 0),
                         "sample_p50_ms": f3(ss["p50"]), "sample_p95_ms": f3(ss["p95"]),
                         "sample_p99_ms": f3(ss["p99"]), "sample_max_ms": f3(ss["max"]),
                         "store_p50_ms": f3(sa["p50"]), "store_p95_ms": f3(sa["p95"]),
                         "store_p99_ms": f3(sa["p99"]), "store_max_ms": f3(sa["max"]),
                         "fsyncs": ru["fsync_file_before_close"],
                         "fsyncs_per_s": f"{int(ru['fsync_file_before_close']) / float(ru['seconds']):.2f}",
                         "rate_hz": ru["rate_hz"], "seconds": ru["seconds"],
                         "behind": ru["behind"], "write_errors": ru["write_errors"],
                         "scan_corrupt": ru["scan_corrupt"]})
    # real-system reference (gh_supervisor runs of exp 2, hub defaults N=32 T=1000)
    real = [r for r in rd("exp2_store_real.csv") if r["commit_flags"] == "0"]
    ss = dist([(int(r["t_commit_ns"]) - int(r["t_sample_ns"])) / 1e6 for r in real])
    sa = dist([(int(r["t_commit_ns"]) - int(r["t_append_ns"])) / 1e6 for r in real])
    allreal = rd("exp2_store_real.csv")
    commits = len({(r["run"], r["t_commit_ns"]) for r in real})
    t_span = sum((max(int(r["t_append_ns"]) for r in allreal if r["run"] == k)
                  - min(int(r["t_append_ns"]) for r in allreal if r["run"] == k)) / 1e9
                 for k in {r["run"] for r in allreal})
    real_row = {"condition": "real-system (exp2 runs)", "batch_records": 32,
                "records_normal": ss["n"], "records_excluded": len(allreal) - len(real),
                "sample_p50_ms": f3(ss["p50"]), "sample_p95_ms": f3(ss["p95"]),
                "sample_p99_ms": f3(ss["p99"]), "sample_max_ms": f3(ss["max"]),
                "store_p50_ms": f3(sa["p50"]), "store_p95_ms": f3(sa["p95"]),
                "store_p99_ms": f3(sa["p99"]), "store_max_ms": f3(sa["max"]),
                "fsyncs": "", "fsyncs_per_s": "",
                "rate_hz": f"{len(allreal) / t_span:.2f}", "seconds": f"{t_span:.0f}",
                "behind": "", "write_errors": "", "scan_corrupt": ""}
    wr("exp1_summary.csv", rows + [real_row])

    # ECDF small multiples, idle | loaded, shared x (log)
    fig, axes = plt.subplots(1, 2, figsize=(10, 4), sharey=True, sharex=True)
    fig.patch.set_facecolor(SURF)
    for ax, cond in zip(axes, ("idle", "loaded")):
        style(ax)
        for i, n in enumerate(NS):
            a = np.sort(lat[(cond, n)][0])
            y = np.arange(1, len(a) + 1) / len(a)
            ax.step(a, y, where="post", color=SLOT[i], linewidth=2, label=f"N = {n}")
            j = int(0.5 * len(a))
            ax.annotate(f"N={n}", (a[j], 0.5), xytext=(4, -2 + 9 * (i - 1.5)),
                        textcoords="offset points", fontsize=8, color=TEXT)
        ax.set_xscale("log")
        k = os.cpu_count() if cond == "loaded" else 0
        ax.set_title(f"{cond}" + (f" ({k} CPU burners)" if k else ""), color=TEXT, fontsize=10,
                     loc="left")
        ax.set_xlabel("t_commit − t_sample (ms, log)")
    axes[0].set_ylabel("fraction of records ≤ x")
    axes[1].legend(frameon=False, fontsize=8, labelcolor=TEXT, loc="lower right")
    fig.suptitle("Exp 1: sample-to-storage latency by batch_records (SIMULATED records, "
                 "NORMAL commits, 200 rec/s)", color=TEXT, fontsize=10, x=0.01, ha="left")
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, "exp1_latency_ecdf.png"), dpi=150)
    plt.close(fig)

    # trade-off: fsyncs/s vs p99 (two series: idle, loaded; points labeled by N)
    fig, ax = plt.subplots(figsize=(6, 4))
    fig.patch.set_facecolor(SURF)
    style(ax)
    for i, cond in enumerate(("idle", "loaded")):
        pts = [r for r in rows if r["condition"] == cond]
        x = [float(r["fsyncs_per_s"]) for r in pts]
        y = [float(r["sample_p99_ms"]) for r in pts]
        ax.plot(x, y, color=SLOT[i], linewidth=2, marker="o", markersize=7,
                markeredgecolor=SURF, markeredgewidth=2, label=cond)
        for r, xi, yi in zip(pts, x, y):
            if cond == "loaded":  # label only where loaded departs from idle
                idle = next(q for q in rows if q["condition"] == "idle"
                            and q["batch_records"] == r["batch_records"])
                if abs(yi / float(idle["sample_p99_ms"]) - 1) < 0.2:
                    continue
            ax.annotate(f"N={r['batch_records']}", (xi, yi), xytext=(6, 4 if i == 0 else -11),
                        textcoords="offset points", fontsize=8, color=TEXT)
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("fsyncs per second (log)")
    ax.set_ylabel("p99 t_commit − t_sample (ms, log)")
    ax.set_title("Exp 1: fsync rate vs p99 latency", color=TEXT, fontsize=10, loc="left")
    ax.legend(frameon=False, fontsize=8, labelcolor=TEXT)
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, "exp1_tradeoff.png"), dpi=150)
    plt.close(fig)
    return rows, real_row


# ---------------------------------------------------------------- exp 2
def exp2():
    tr = rd("exp2_trials.csv")
    scans = rd("exp2_scans.csv")
    metrics = [("kill_to_end_logged_ms", "SIGKILL → end logged"),
               ("kill_to_spawned_ms", "SIGKILL → 'spawned' line"),
               ("kill_to_first_append_ms", "SIGKILL → first new record appended"),
               ("kill_to_first_commit_ms", "SIGKILL → that record fsynced (NORMAL)")]
    rows = []
    for tgt in ("hub", "CLIMATE"):
        sub = [t for t in tr if t["target"] == tgt]
        for col, label in metrics:
            v = [float(t[col]) for t in sub if t[col] != ""]
            d = dist(v)
            rows.append({"target": tgt, "metric": col, "label": label, "trials": len(sub),
                         "n": d["n"], "min_ms": f3(d["min"]), "p50_ms": f3(d["p50"]),
                         "p95_ms": f3(d["p95"]), "max_ms": f3(d["max"]),
                         "mean_ms": f3(d["mean"])})
    wr("exp2_summary.csv", rows)

    fig, axes = plt.subplots(1, 2, figsize=(10, 4), sharey=False)
    fig.patch.set_facecolor(SURF)
    rng = np.random.default_rng(0)
    for ax, (col, label) in zip(axes, metrics[1:3]):
        style(ax)
        for i, tgt in enumerate(("hub", "CLIMATE")):
            v = np.array([float(t[col]) for t in tr if t["target"] == tgt and t[col] != ""])
            x = i + rng.uniform(-0.15, 0.15, len(v))
            ax.scatter(x, v, s=28, color=SLOT[0], edgecolors=SURF, linewidths=1.2, zorder=3)
            med = pct(v, 50)
            ax.hlines(med, i - 0.3, i + 0.3, color=TEXT, linewidth=2, zorder=4)
            ax.annotate(f"median {med:.1f} ms", (i + 0.32, med), fontsize=8, color=TEXT,
                        va="center")
        ax.set_xticks([0, 1], ["hub", "CLIMATE sensor"])
        ax.set_xlim(-0.5, 1.9)
        ax.set_ylabel("ms after SIGKILL")
        ax.set_title(label, color=TEXT, fontsize=10, loc="left")
    fig.suptitle(f"Exp 2: supervisor recovery after kill -9 ({len(tr) // 2} trials per target)",
                 color=TEXT, fontsize=10, x=0.01, ha="left")
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, "exp2_recovery.png"), dpi=150)
    plt.close(fig)
    return tr, rows, scans


# ---------------------------------------------------------------- exp 3
def exp3():
    tr = rd("exp3_trials.csv")

    def s(col):
        return sum(int(t[col]) for t in tr)

    summ = {"trials": len(tr),
            "writer_killed_by_sigkill": sum(t["writer_exit"] == "-9" for t in tr),
            "reopens_ok": len(tr),
            "trials_bytes_discarded_gt0": sum(int(t["recovered_bytes_discarded"]) > 0 for t in tr),
            "bytes_discarded_total": s("recovered_bytes_discarded"),
            "trials_with_recovery_commit": s("recovery_commit_this_trial"),
            "records_under_recovery_commit": s("recovery_records_this_trial"),
            "recovery_corrupt_regions_total": s("recovery_corrupt_regions"),
            "scan_corrupt_records_total": s("scan_corrupt_records"),
            "scan_rec_no_out_of_order_total": s("scan_rec_no_out_of_order"),
            "scan_commit_unknown_total": s("scan_commit_unknown"),
            "rec_no_breaks_total": s("rec_no_breaks"),
            "last_rec_no_decreased_total": s("last_rec_no_decreased"),
            "durable_records_total": s("durable_from_killed_writer"),
            "final_last_rec_no": tr[-1]["scan_last_rec_no"],
            "final_head_rec_no": tr[-1]["scan_head_rec_no"],
            "max_segments_on_disk": max(int(t["segments_on_disk"]) for t in tr)}
    wr("exp3_summary.csv", [summ])

    fig, ax = plt.subplots(figsize=(6, 4))
    fig.patch.set_facecolor(SURF)
    style(ax)
    x = [float(t["kill_after_s"]) for t in tr]
    y = [int(t["durable_from_killed_writer"]) for t in tr]
    ax.scatter(x, y, s=28, color=SLOT[0], edgecolors=SURF, linewidths=1.2, zorder=3)
    ax.set_xlabel("writer killed after (s)")
    ax.set_ylabel("records durable after recovery")
    ax.set_title(f"Exp 3: {len(tr)} kill -9 trials, 2000 rec/s, N=32 "
                 f"(corrupt records: {summ['scan_corrupt_records_total']})",
                 color=TEXT, fontsize=10, loc="left")
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, "exp3_durable.png"), dpi=150)
    plt.close(fig)
    return summ


def main():
    rows1, real = exp1()
    tr2, rows2, scans2 = exp2()
    s3 = exp3()
    env = rd("env.csv")
    readme = os.path.join(OUT, "README.md")
    with open(os.path.join(os.path.dirname(__file__), "README.tmpl.md")) as f:
        tmpl = f.read()
    env_t = md_table(["experiment", "phase", "time", "host", "git", "kernel", "nproc", "fs",
                      "load 1/5/15"],
                     [[e["experiment"], e["phase"], e["wall_iso"], e["host"], e["git"],
                       e["kernel"], e["nproc"], e["fs_type"],
                       f"{e['load1']} / {e['load5']} / {e['load15']}"] for e in env])
    t1 = md_table(["condition", "N", "records", "excl.", "p50", "p95", "p99", "max",
                   "store p50", "store p99", "store max", "fsyncs/s", "behind"],
                  [[r["condition"], r["batch_records"], r["records_normal"],
                    r["records_excluded"], r["sample_p50_ms"], r["sample_p95_ms"],
                    r["sample_p99_ms"], r["sample_max_ms"], r["store_p50_ms"],
                    r["store_p99_ms"], r["store_max_ms"], r["fsyncs_per_s"] or "–",
                    r["behind"] or "–"] for r in rows1 + [real]])
    t2 = md_table(["target", "interval", "n", "min", "p50", "p95", "max", "mean"],
                  [[r["target"], r["label"], r["n"], r["min_ms"], r["p50_ms"], r["p95_ms"],
                    r["max_ms"], r["mean_ms"]] for r in rows2])
    hub_seq = sorted({t["first_rec_seq"] for t in tr2 if t["target"] == "hub"})
    cl_seq0 = sum(t["first_rec_seq"] == "0" for t in tr2 if t["target"] == "CLIMATE")
    cl_n = sum(t["target"] == "CLIMATE" for t in tr2)
    t2s = md_table(["run", "supervisor exit", "records", "corrupt", "rec_no out of order",
                    "commit unknown"],
                   [[s["run"], s["supervisor_exit"], s["yielded"], s["corrupt_records"],
                     s["rec_no_out_of_order"], s["commit_unknown"]] for s in scans2])
    t3 = md_table(["quantity", "value"], [[k, v] for k, v in s3.items()])
    r1 = {(r["condition"], r["batch_records"]): r for r in rows1}
    real_excl = real["records_excluded"]
    subs = {"ENV_TABLE": env_t, "EXP1_TABLE": t1, "EXP2_TABLE": t2, "EXP2_SCANS": t2s,
            "EXP3_TABLE": t3, "EXP2_CLIMATE_SEQ0": f"{cl_seq0}/{cl_n}",
            "EXP2_HUB_TRIALS": str(len(tr2) // 2),
            "EXP2_HUB_FIRST_SEQS": ", ".join(hub_seq[:6]) + (" …" if len(hub_seq) > 6 else ""),
            "REAL_RATE": real["rate_hz"], "REAL_P50": real["sample_p50_ms"],
            "REAL_P99": real["sample_p99_ms"], "REAL_N": str(real["records_normal"])}
    for cond in ("idle", "loaded"):
        for n in NS:
            r = r1[(cond, n)]
            for k in ("sample_p50_ms", "sample_p99_ms", "sample_max_ms", "fsyncs_per_s",
                      "behind"):
                subs[f"{cond}_{n}_{k}"] = str(r[k])
    for k, v in s3.items():
        subs[f"EXP3_{k}"] = str(v)
    for r in rows2:
        subs[f"{r['target']}_{r['metric']}_p50"] = f"{float(r['p50_ms']):.0f}"
        subs[f"{r['target']}_{r['metric']}_max"] = f"{float(r['max_ms']):.0f}"
    # real-system records whose store-internal latency exceeds T + 100 ms, and
    # how many of them were appended within 2 s after a hub kill of their run
    kills = [(t["run"], int(t["t_kill_ns"])) for t in tr2 if t["target"] == "hub"]
    real = [r for r in rd("exp2_store_real.csv") if r["commit_flags"] == "0"]
    slow = [r for r in real if int(r["t_commit_ns"]) - int(r["t_append_ns"]) > 1_100_000_000]
    after = [r for r in slow if any(k == r["run"] and 0 < int(r["t_append_ns"]) - tk < 2e9
                                    for k, tk in kills)]
    subs["REAL_SLOW"] = str(len(slow))
    subs["REAL_SLOW_AFTER_HUB"] = str(len(after))
    subs["REAL_SLOW_PCT"] = f"{100 * len(slow) / len(real):.1f}"
    subs["REAL_EXCL"] = str(real_excl)
    for k, v in subs.items():
        tmpl = tmpl.replace("{{" + k + "}}", v)
    if "{{" in tmpl:
        raise SystemExit("unfilled placeholder in README template: " +
                         tmpl[tmpl.index("{{"):tmpl.index("{{") + 40])
    with open(readme, "w") as f:
        f.write(tmpl)
    print("wrote", readme)


if __name__ == "__main__":
    main()
