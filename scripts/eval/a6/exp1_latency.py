#!/usr/bin/env python3
"""A6 Exp 1: sample-to-storage latency vs store batch_records (Mechanism D).

Direct store-writer harness (store_bench), because gh_hub always uses
gh_store_cfg_default() and the live system only produces ~2.2 records/s, so N
would never be reached before the T = 1000 ms timer. For each condition
(idle, loaded with K = nproc busy loops) and N in {1, 10, 32, 100}: a fresh
store, R records/s for S seconds, then gh_store_scan of the result.

Writes eval/a6/exp1_latency_raw.csv (one row per stored record) and
eval/a6/exp1_runs.csv (one row per configuration, with the writer's counters).
Usage: exp1_latency.py [seconds] [rate_hz]
"""
import csv
import os
import subprocess
import sys
import time

import a6common as c

NS = (1, 10, 32, 100)
BATCH_MS = 1000


def run_one(exe, tmp, cond, n, rate, secs, raw_w, runs_rows):
    st = os.path.join(tmp, f"{cond}-N{n}")
    env = dict(os.environ, A6_LOG=os.path.join(tmp, "store_bench.log"))
    t0 = time.monotonic()
    out = subprocess.run([exe, "write", st, str(n), str(BATCH_MS), str(rate), str(secs)],
                         capture_output=True, text=True, env=env)
    wall = time.monotonic() - t0
    if out.returncode != 0:
        sys.exit(f"writer failed for {cond} N={n}: {out.stdout}{out.stderr}")
    stats = c.kv([ln for ln in out.stdout.splitlines() if ln.startswith("stats ")][0])
    scan_csv = os.path.join(tmp, f"{cond}-N{n}.csv")
    sc = subprocess.run([exe, "scan", st, scan_csv], capture_output=True, text=True, env=env)
    if sc.returncode != 0:
        sys.exit(f"scan failed: {sc.stdout}{sc.stderr}")
    scan = c.kv(sc.stdout.strip())
    flags = {0: 0, 1: 0, -1: 0}
    with open(scan_csv) as f:
        for r in csv.DictReader(f):
            fl = int(r["commit_flags"])
            flags[fl] = flags.get(fl, 0) + 1
            raw_w.writerow([cond, n, r["rec_no"], r["backend"], r["t_sample_ns"],
                            r["t_append_ns"], r["t_commit_ns"], fl])
    runs_rows.append({"condition": cond, "batch_records": n, "batch_ms": BATCH_MS,
                      "rate_hz": rate, "seconds": secs, "wall_s": f"{wall:.3f}",
                      "generated": stats["generated"], "behind": stats["behind"],
                      "fsync_file_before_close": stats["fsync_file"],
                      "batches": stats["batches"], "bytes_written": stats["bytes_written"],
                      "write_errors": stats["write_errors"],
                      "scan_yielded": scan["yielded"], "scan_corrupt": scan["corrupt_records"],
                      "normal": flags[0], "recovery": flags[1], "unknown": flags[-1],
                      "load1_after": c.loadavg()[0]})
    print(f"[exp1] {cond} N={n}: {stats['generated']} recs, fsyncs={stats['fsync_file']}, "
          f"behind={stats['behind']}", file=sys.stderr)


def main():
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 20
    rate = int(sys.argv[2]) if len(sys.argv) > 2 else 200
    tmp = c.tmpdir("exp1")
    exe = c.build_harness(tmp)
    os.makedirs(c.OUT, exist_ok=True)
    c.record_env("exp1", "start", tmp)
    runs = []
    with open(os.path.join(c.OUT, "exp1_latency_raw.csv"), "w", newline="") as rf:
        raw_w = csv.writer(rf)
        raw_w.writerow(["condition", "batch_records", "rec_no", "backend", "t_sample_ns",
                        "t_append_ns", "t_commit_ns", "commit_flags"])
        for n in NS:
            run_one(exe, tmp, "idle", n, rate, secs, raw_w, runs)
        k = os.cpu_count()
        burners = c.Burners(k)
        try:
            # 60 s so the 1-minute load average recorded at start reflects the load
            time.sleep(60)
            c.record_env("exp1-loaded", "start", tmp)
            for n in NS:
                run_one(exe, tmp, "loaded", n, rate, secs, raw_w, runs)
            c.record_env("exp1-loaded", "end", tmp)
        finally:
            burners.stop()
    with open(os.path.join(c.OUT, "exp1_runs.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(runs[0]))
        w.writeheader()
        w.writerows(runs)
    c.record_env("exp1", "end", tmp)
    print(f"[exp1] burners K={os.cpu_count()}; temp dir {tmp}", file=sys.stderr)


if __name__ == "__main__":
    main()
