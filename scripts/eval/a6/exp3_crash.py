#!/usr/bin/env python3
"""A6 Exp 3: crash consistency of the store under kill -9 (Mechanism D).

One persistent store directory. Each trial starts a store_bench writer (ours),
lets it write for U(0.05, 1.0) s, SIGKILLs that pid, then reopens the store
(gh_store_open = recovery) and scans it (gh_store_scan). Writer settings:
N = 32, T = 1000 ms, 2000 rec/s, seg_max_bytes = 64 KiB, max_segments = 8, so
rotation and retention run during the trials.

Per trial checks: scan corrupt_records == 0, rec_no_out_of_order == 0, rec_no
contiguous from the head, last durable rec_no never decreasing, and the killed
writer's records that recovery covered with a RECOVERY COMMIT.
Writes eval/a6/exp3_trials.csv and eval/a6/exp3_store.log (store log lines).
Usage: exp3_crash.py [trials] [seed]
"""
import csv
import os
import random
import shutil
import signal
import subprocess
import sys
import time

import a6common as c

BATCH, BATCH_MS, RATE, SEG_MAX, MAX_SEG = 32, 1000, 2000, 65536, 8


def main():
    trials = int(sys.argv[1]) if len(sys.argv) > 1 else 100
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 370
    rng = random.Random(seed)
    tmp = c.tmpdir("exp3")
    exe = c.build_harness(tmp)
    st = os.path.join(tmp, "store")
    log = os.path.join(tmp, "store_bench.log")
    env = dict(os.environ, A6_LOG=log)
    os.makedirs(c.OUT, exist_ok=True)
    c.record_env("exp3", "start", tmp)
    rows = []
    prev_last = -1
    for i in range(trials):
        delay = rng.uniform(0.05, 1.0)
        w = subprocess.Popen([exe, "write", st, str(BATCH), str(BATCH_MS), str(RATE), "0",
                              str(SEG_MAX), str(MAX_SEG)],
                             stdout=subprocess.PIPE, text=True, env=env)
        first = w.stdout.readline()  # "start first_rec_no=..." once the store is open
        if not first.startswith("start "):
            sys.exit(f"trial {i}: writer did not start: {first!r}")
        first_rec = c.kv(first)["first_rec_no"]
        time.sleep(delay)
        t_kill = time.time_ns()
        os.kill(w.pid, signal.SIGKILL)  # our own child
        w.wait()
        w.stdout.close()
        r = subprocess.run([exe, "reopen", st], capture_output=True, text=True, env=env)
        if r.returncode != 0:
            sys.exit(f"trial {i}: reopen failed: {r.stdout}{r.stderr}")
        rec = c.kv(r.stdout.strip())
        scan_csv = os.path.join(tmp, "scan.csv")
        s = subprocess.run([exe, "scan", st, scan_csv], capture_output=True, text=True, env=env)
        if s.returncode != 0:
            sys.exit(f"trial {i}: scan failed: {s.stdout}{s.stderr}")
        sc = c.kv(s.stdout.strip())
        recs, breaks, recov_this, recov_all, unknown = [], 0, 0, 0, 0
        with open(scan_csv) as f:
            for row in csv.DictReader(f):
                rn, fl = int(row["rec_no"]), int(row["commit_flags"])
                if recs and rn != recs[-1] + 1:
                    breaks += 1
                recs.append(rn)
                if fl == 1:
                    recov_all += 1
                    if rn >= first_rec:
                        recov_this += 1
                elif fl == -1:
                    unknown += 1
        last = recs[-1] if recs else -1
        durable_written = last - first_rec + 1 if last >= first_rec else 0
        row = {"trial": i, "kill_after_s": f"{delay:.3f}", "t_kill_ns": t_kill,
               "writer_exit": w.returncode, "first_rec_no": first_rec,
               "recovered_bytes_discarded": rec["recovered_bytes_discarded"],
               "recovery_corrupt_regions": rec["recovery_corrupt_regions"],
               "recovery_have_last": rec["recovery_have_last"],
               "recovery_last_rec_no": rec["recovery_last_rec_no"],
               "next_rec_no_after_reopen": rec["next_rec_no"],
               "durable_from_killed_writer": durable_written,
               "recovery_records_this_trial": recov_this,
               "recovery_commit_this_trial": int(recov_this > 0),
               "scan_yielded": sc["yielded"], "scan_head_rec_no": recs[0] if recs else -1,
               "scan_last_rec_no": last, "scan_corrupt_records": sc["corrupt_records"],
               "scan_rec_no_out_of_order": sc["rec_no_out_of_order"],
               "scan_commit_unknown": unknown, "scan_tail_incomplete": sc["tail_incomplete"],
               "rec_no_breaks": breaks, "last_rec_no_decreased": int(last < prev_last),
               "segments_on_disk": len([n for n in os.listdir(st) if n.startswith("seg-")])}
        rows.append(row)
        prev_last = max(prev_last, last)
        print(f"[exp3] {i}: kill@{delay:.2f}s +{durable_written} durable, "
              f"discarded={rec['recovered_bytes_discarded']} recov={recov_this} "
              f"corrupt={sc['corrupt_records']} breaks={breaks}", file=sys.stderr)
    with open(os.path.join(c.OUT, "exp3_trials.csv"), "w", newline="") as f:
        wr = csv.DictWriter(f, fieldnames=list(rows[0]))
        wr.writeheader()
        wr.writerows(rows)
    shutil.copy(log, os.path.join(c.OUT, "exp3_store.log"))
    c.record_env("exp3", "end", tmp)


if __name__ == "__main__":
    main()
